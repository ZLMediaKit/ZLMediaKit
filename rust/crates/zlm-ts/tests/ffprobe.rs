//! Local interoperability check. Requires ffmpeg (libx264, AAC) and ffprobe.
use std::fs;
use std::path::PathBuf;
use std::process::Command;
use std::time::{SystemTime, UNIX_EPOCH};
use zlm_ts::{
    hls::HlsSegmenter,
    ts::{MpegTsMuxer, TsMuxer},
};

struct Scratch(PathBuf);

impl Drop for Scratch {
    fn drop(&mut self) {
        fs::remove_dir_all(&self.0).unwrap();
    }
}

impl Scratch {
    fn run(&self, program: &str, args: &str) -> String {
        let output = Command::new(program)
            .current_dir(&self.0)
            .args(args.split_ascii_whitespace())
            .output()
            .unwrap();
        assert!(
            output.status.success() && output.stderr.is_empty(),
            "{program} {args}: {}",
            String::from_utf8_lossy(&output.stderr)
        );
        String::from_utf8(output.stdout).unwrap()
    }

    fn probe(&self, name: &str, start: u64, end: u64, video_codec: &str) {
        let report = self.run("ffprobe", &format!("-v error -show_packets -show_entries packet=codec_type,pts,dts,flags:stream=codec_name,time_base -of compact {name}"));
        for (kind, codec, step) in [("video", video_codec, 3600), ("audio", "aac", 1920)] {
            assert!(
                report.lines().any(|line| line.starts_with("stream|")
                    && line.contains(&format!("codec_name={codec}|"))
                    && line.contains("time_base=1/90000")),
                "{name} missing {codec}"
            );
            let mut expected = start.div_ceil(step) * step;
            let mut count = 0;
            for row in report
                .lines()
                .filter(|line| line.starts_with("packet|") && line.contains(kind))
            {
                let field = |key: &str| {
                    row.split('|')
                        .find_map(|item| item.strip_prefix(key))
                        .unwrap()
                };
                assert_eq!(
                    field("pts=").parse::<u64>().unwrap(),
                    expected + if codec == "hevc" { 1800 } else { 0 },
                    "{name} {row}"
                );
                assert_eq!(
                    field("dts=").parse::<u64>().unwrap(),
                    expected,
                    "{name} {row}"
                );
                if kind == "video" {
                    assert_eq!(
                        field("flags=").contains('K'),
                        expected.is_multiple_of(90_000)
                    );
                }
                expected += step;
                count += 1;
            }
            assert_eq!(
                expected,
                end.div_ceil(step) * step,
                "{name} {kind} missing or extra packets"
            );
            eprintln!("{name} {codec} {count} packets, DTS {start}..{end} step {step} @ 90 kHz");
        }
    }
}

#[test]
fn real_h264_and_aac_timestamps_survive_each_segment_and_whole_playlist() {
    check_segments("h264", false);
}

#[test]
fn registered_avc_aac_without_aud() {
    check_segments("h264", true);
}

#[test]
fn registered_hevc_aac_with_distinct_pts_and_dts() {
    if Command::new("ffmpeg")
        .args(["-hide_banner", "-encoders"])
        .output()
        .unwrap()
        .stdout
        .windows(7)
        .any(|text| text == b"libx265")
    {
        check_segments("hevc", true);
    } else {
        eprintln!("libx265 unavailable: skipping HEVC fixture generation");
    }
}

fn check_segments(codec: &str, registered: bool) {
    let stamp = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap()
        .as_nanos();
    let path = std::env::temp_dir().join(format!(
        "zlm-ts-{}-{stamp}-{codec}-{registered}",
        std::process::id()
    ));
    fs::create_dir(&path).unwrap();
    let tmp = Scratch(path);
    let encoder = match (codec, registered) {
        ("hevc", _) => "-c:v libx265 -x265-params log-level=error:pools=none:frame-threads=1:scenecut=0:aud=0:repeat-headers=1",
        (_, true) => "-c:v libx264 -x264-params aud=0:repeat-headers=1",
        _ => "-c:v libx264 -x264-params aud=1:repeat-headers=1",
    };
    let video_file = format!("video.{codec}");
    tmp.run(
        "ffmpeg",
        &format!(
            "-nostdin -v error -f lavfi -i testsrc2=size=128x96:rate=25:duration=3
        -f lavfi -i sine=frequency=440:sample_rate=48000:duration=3
        -map 0:v {encoder} -preset ultrafast -threads 1 -g 25 -bf 0 -sc_threshold 0
        -f {codec} {video_file}
        -map 1:a -c:a aac -f adts audio.aac"
        ),
    );

    // Use the original elementary stream packet boundaries, not an FFmpeg muxer.
    let mut frames = Vec::new();
    for (file, video, step) in [
        (video_file.as_str(), true, 3600),
        ("audio.aac", false, 1920),
    ] {
        let data = fs::read(tmp.0.join(file)).unwrap();
        let info = tmp.run(
            "ffprobe",
            &format!("-v error -show_packets -show_entries packet=size,flags -of csv=p=0 {file}"),
        );
        let mut offset = 0;
        for (i, row) in info.lines().enumerate() {
            let (size, flags) = row.split_once(',').unwrap();
            let end = offset + size.parse::<usize>().unwrap();
            let pts = i as u64 * step;
            if pts < 270_000 {
                frames.push((
                    pts,
                    video,
                    video && flags.contains('K'),
                    data[offset..end].to_vec(),
                ));
            }
            offset = end;
        }
        assert_eq!(offset, data.len());
    }
    frames.sort_by_key(|frame| frame.0);
    let mut mux = TsMuxer::new();
    mux.set_tracks(true, true);
    let mut program = MpegTsMuxer::default();
    let kind = if codec == "hevc" { 0x24 } else { 0x1b };
    let video_pid = if registered { 0x101u16 } else { 0x100 };
    if registered {
        assert!(program.add_stream(video_pid, kind));
        assert!(program.add_stream(video_pid + 1, 0x0f));
    }
    let mut hls = HlsSegmenter::new(1000, 3);
    hls.set_program_date_time(true);
    for (dts, video, key, data) in frames {
        let ts = if registered {
            let mut bytes = Vec::new();
            let pts = dts + if video && codec == "hevc" { 1800 } else { 0 };
            let pid = video_pid + u16::from(!video);
            assert!(program.write(pid, &data, pts, dts, key, |packet| bytes
                .extend_from_slice(packet)));
            bytes
        } else if video {
            mux.write_video(&data, dts, dts, key)
        } else {
            mux.write_audio(&data, dts)
        };
        hls.push(&ts, dts / 90, key);
    }
    hls.finish().unwrap();
    assert_eq!(hls.segments().len(), 3);
    let mut continuity = std::collections::HashMap::new();
    for segment in hls.segments() {
        let name = format!("seg_{}.ts", segment.sequence);
        let start = segment.sequence * 90_000;
        let (packets, remaining) = segment.data.as_chunks::<188>();
        assert!(remaining.is_empty());
        let pat = usize::from(registered && start == 0); // initial SDT
        let pmt = &packets[pat + 1];
        assert_eq!(&packets[pat][..3], &[0x47, 0x40, 0]);
        assert_eq!(&pmt[..3], &[0x47, if registered { 0x41 } else { 0x50 }, 0]);
        let lo = video_pid as u8;
        assert_eq!(
            &pmt[17..27],
            &[kind, 0xe1, lo, 0xf0, 0, 0x0f, 0xe1, lo + 1, 0xf0, 0]
        );
        let mut next_pcr = start;
        for packet in packets {
            assert_eq!(packet[0], 0x47);
            let pid = u16::from_be_bytes([packet[1], packet[2]]) & 0x1fff;
            let cc = continuity
                .entry(pid)
                .or_insert(u8::from(registered && pid == 0));
            assert_eq!(packet[3] & 15, *cc, "{name} PID {pid}");
            *cc = (*cc + 1) & 15;
            if pid == video_pid && packet[1] & 0x40 != 0 {
                assert_ne!(packet[5] & 0x10, 0);
                let pcr = u32::from_be_bytes(packet[6..10].try_into().unwrap()) as u64 * 2
                    + u64::from(packet[10] >> 7);
                assert_eq!(pcr, next_pcr);
                next_pcr += 3600;
            }
        }
        assert_eq!(next_pcr, start + 90_000);
        fs::write(tmp.0.join(&name), &segment.data).unwrap();
        tmp.probe(&name, start, start + 90_000, codec);
    }
    fs::write(tmp.0.join("index.m3u8"), hls.m3u8("")).unwrap();
    tmp.probe("index.m3u8", 0, 270_000, codec);
}

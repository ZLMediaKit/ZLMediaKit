use std::time::{SystemTime, UNIX_EPOCH};
use zlm_ts::hls::HlsSegmenter;

// TestHlsMaker::makeM3u8 from test_hls_program_date_time.cpp.
fn make_m3u8(enabled: bool) -> String {
    let mut s = HlsSegmenter::new(1000, 3);
    s.set_program_date_time(enabled);
    for stamp in [0, 1000, 2000] {
        s.push(&[0; 188], stamp, true);
        s.push(&[0; 188], stamp + 1000, false);
    }
    s.finish();
    s.m3u8("")
}

#[test]
fn disabled_by_config_keeps_media_entries() {
    let text = make_m3u8(false);
    assert!(!text.contains("#EXT-X-PROGRAM-DATE-TIME"));
    assert_eq!(text.matches("#EXTINF:1.000,\n").count(), 3);
}

#[test]
fn each_segment_is_preceded_by_millisecond_utc_wall_clock() {
    let now = || {
        SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_secs()
    };
    let before = now();
    let text = make_m3u8(true);
    let after = now();
    let mut lines = text.lines();
    let mut pairs = 0;
    while let Some(line) = lines.next() {
        let Some(utc) = line.strip_prefix("#EXT-X-PROGRAM-DATE-TIME:") else {
            continue;
        };
        assert_eq!(lines.next(), Some("#EXTINF:1.000,"));
        assert_eq!(utc.len(), 24);
        assert_eq!(
            utc.chars()
                .filter(|c| !c.is_ascii_digit())
                .collect::<String>(),
            "--T::.Z"
        );
        let year: u64 = utc[..4].parse().unwrap();
        let month: usize = utc[5..7].parse().unwrap();
        let day: u64 = utc[8..10].parse().unwrap();
        let hour: u64 = utc[11..13].parse().unwrap();
        let min: u64 = utc[14..16].parse().unwrap();
        let sec: u64 = utc[17..19].parse().unwrap();
        let _: u16 = utc[20..23].parse().unwrap();
        // Count forward from 1970 independently of the production UTC formatter.
        let leap = |y: u64| {
            u64::from(y.is_multiple_of(4) && (!y.is_multiple_of(100) || y.is_multiple_of(400)))
        };
        let months = [31, 28 + leap(year), 31, 30, 31, 30, 31, 31, 30, 31, 30, 31];
        let days = (1970..year).map(|y| 365 + leap(y)).sum::<u64>()
            + months[..month - 1].iter().sum::<u64>()
            + day
            - 1;
        let parsed = ((days * 24 + hour) * 60 + min) * 60 + sec;
        assert!((before - 2..=after + 2).contains(&parsed), "{utc}");
        pairs += 1;
    }
    assert_eq!(pairs, 3);
}

#[test]
fn zlm_uses_the_previous_packet_on_both_sides_of_each_cut() {
    let mut s = HlsSegmenter::for_zlm(1000, 3);
    s.set_program_date_time(true);
    s.push(&[0], 4500, false);
    s.push(&[1], 5000, true);
    s.push(&[2], 5960, false);
    let first = s.push(&[3], 6000, true);
    assert_eq!(first[0].data, [1, 2]);
    assert_eq!(first[0].duration_ms, 960);
    s.push(&[4], 6920, false);
    assert_eq!(s.push(&[5], 6960, true)[0].duration_ms, 960);
    s.push(&[6], 7960, false);
    assert_eq!(s.finish().unwrap().duration_ms, 1040);

    let text = s.m3u8("");
    assert!(text.starts_with("#EXTM3U\n#EXT-X-VERSION:4\n"));
    assert!(text.contains("#EXT-X-TARGETDURATION:2\n"));
    for (seg, duration) in s.segments().iter().zip(["0.96", "0.96", "1.04"]) {
        let utc = seg.program_date_time.as_deref().unwrap();
        assert_eq!(utc.len(), 24);
        assert!(utc.ends_with('Z'));
        assert!(text.contains(&format!(
            "#EXT-X-PROGRAM-DATE-TIME:{utc}\n#EXTINF:{duration},\nseg_{}.ts\n",
            seg.sequence
        )));
    }
}

#[test]
fn zlm_rollback_restarts_timing_without_discarding_the_open_segment() {
    let mut s = HlsSegmenter::for_zlm(1000, 3);
    s.push(&[1], 5000, true);
    s.push(&[2], 5900, false);
    s.push(&[3], 10, false);
    assert!(s.push(&[4], 1000, true).is_empty());
    let closed = s.push(&[5], 1010, true);
    assert_eq!(closed[0].duration_ms, 990);
    assert_eq!(closed[0].data, [1, 2, 3, 4]);
    assert!(s.push(&[6], 0, true).is_empty());
    assert_eq!(s.push(&[7], 1000, true)[0].duration_ms, 100);
    s.push(&[8], 1250, false);
    assert_eq!(s.finish().unwrap().duration_ms, 250);
    assert!(s.finish().is_none());
}

#[test]
fn zlm_empty_input_flushes_but_keeps_the_last_packet_clock() {
    let mut s = HlsSegmenter::for_zlm(1000, 3);
    s.push(&[1], 5000, true);
    s.push(&[2], 5600, false);
    assert_eq!(s.push(&[], 0, false)[0].duration_ms, 600);
    assert!(s.push(&[3], 5800, true).is_empty());
    s.push(&[4], 5900, false);
    assert!(s.push(&[5], 6000, true).is_empty());
    let last = s.finish().unwrap();
    assert_eq!(last.data, [5]);
    assert_eq!(last.duration_ms, 400);
}

#[test]
fn zlm_extinf_uses_three_significant_digits() {
    for (ms, duration) in [
        (1, "0.001"),
        (100, "0.1"),
        (1000, "1"),
        (1234, "1.23"),
        (12_345, "12.3"),
        (123_456, "123"),
        (999_500, "1e+03"),
    ] {
        let mut s = HlsSegmenter::for_zlm(1000, 3);
        s.push(&[1], 0, true);
        s.push(&[2], ms, false);
        s.finish();
        let text = s.m3u8("");
        assert!(!text.contains("#EXT-X-PROGRAM-DATE-TIME"));
        assert!(text.contains(&format!("#EXTINF:{duration},\n")), "{text}");
    }
}

//! HlsMaker owns the files and DASH timeline. Only borrow the selected index entries.

use std::io::{self, Write};

pub enum PlaylistMode {
    Live {
        file_index: u64,
        window: u32,
        delay: u32,
    },
    Event,
    Directory,
}

pub struct Entry<'a> {
    pub duration_ms: i32,
    pub uri: &'a [u8],
    pub program_date_time: &'a [u8],
}

/// Write directly into the caller's output. URIs are bytes, including any query string.
pub fn write_playlist<'a>(
    mut out: impl Write,
    entries: impl Iterator<Item = Entry<'a>> + Clone,
    mode: PlaylistMode,
    fmp4: bool,
    eof: bool,
) -> io::Result<()> {
    let longest = entries
        .clone()
        .map(|e| e.duration_ms)
        .max()
        .unwrap_or(0)
        .max(0) as u32;
    let (tag, sequence) = match mode {
        PlaylistMode::Live {
            file_index,
            window,
            delay,
        } => (
            "#EXT-X-ALLOW-CACHE:NO",
            file_index.saturating_sub(u64::from(window) + u64::from(delay)),
        ),
        PlaylistMode::Event => ("#EXT-X-PLAYLIST-TYPE:EVENT", 0),
        PlaylistMode::Directory => ("#EXT-X-ALLOW-CACHE:YES", 0),
    };
    let version = if fmp4 { 7 } else { 4 };
    writeln!(out, "#EXTM3U\n#EXT-X-VERSION:{version}\n{tag}")?;
    writeln!(out, "#EXT-X-TARGETDURATION:{}", longest.div_ceil(1000))?;
    writeln!(out, "#EXT-X-MEDIA-SEQUENCE:{sequence}")?;
    if fmp4 {
        out.write_all(b"#EXT-X-MAP:URI=\"init.mp4\"\n")?;
    }
    for entry in entries {
        if !entry.program_date_time.is_empty() {
            out.write_all(b"#EXT-X-PROGRAM-DATE-TIME:")?;
            out.write_all(entry.program_date_time)?;
            out.write_all(b"\n")?;
        }
        let sign = if entry.duration_ms < 0 { "-" } else { "" };
        let value = super::zlm_extinf(u64::from(entry.duration_ms.unsigned_abs()));
        writeln!(out, "#EXTINF:{sign}{value},")?;
        out.write_all(entry.uri)?;
        out.write_all(b"\n")?;
    }
    if eof {
        out.write_all(b"#EXT-X-ENDLIST\n")?;
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn directory_keeps_original_uri_and_cached_date_time() {
        let mut text = Vec::new();
        let entries = [
            (
                1234,
                b"2024-06-30T01:02:03.004Z".as_slice(),
                b"a.m4s?x=1&y=2".as_slice(),
            ),
            (0, b"", b"b\xff.m4s"),
        ];
        write_playlist(
            &mut text,
            entries
                .into_iter()
                .map(|(duration_ms, program_date_time, uri)| Entry {
                    duration_ms,
                    program_date_time,
                    uri,
                }),
            PlaylistMode::Directory,
            true,
            true,
        )
        .unwrap();
        assert_eq!(
            text,
            b"#EXTM3U\n#EXT-X-VERSION:7\n#EXT-X-ALLOW-CACHE:YES\n\
            #EXT-X-TARGETDURATION:2\n#EXT-X-MEDIA-SEQUENCE:0\n#EXT-X-MAP:URI=\"init.mp4\"\n\
            #EXT-X-PROGRAM-DATE-TIME:2024-06-30T01:02:03.004Z\n#EXTINF:1.23,\na.m4s?x=1&y=2\n\
            #EXTINF:0,\nb\xff.m4s\n#EXT-X-ENDLIST\n"
        );
    }

    #[test]
    fn delayed_live_uses_file_index_not_retained_entry_count() {
        let mut text = Vec::new();
        let entries = [999_500, 10, 100, 50].into_iter().map(|duration_ms| Entry {
            duration_ms,
            uri: b"s.ts",
            program_date_time: b"",
        });
        let mode = PlaylistMode::Live {
            file_index: 4,
            window: 2,
            delay: 1,
        };
        write_playlist(&mut text, entries, mode, false, false).unwrap();
        assert_eq!(
            text,
            b"#EXTM3U\n#EXT-X-VERSION:4\n#EXT-X-ALLOW-CACHE:NO\n\
            #EXT-X-TARGETDURATION:1000\n#EXT-X-MEDIA-SEQUENCE:1\n\
            #EXTINF:1e+03,\ns.ts\n#EXTINF:0.01,\ns.ts\n#EXTINF:0.1,\ns.ts\n#EXTINF:0.05,\ns.ts\n"
        );
    }
}

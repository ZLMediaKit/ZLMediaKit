use zlm_ts::hls::{HlsPlaylistParser, PlaylistError};

// Original fixtures from tests/test_hls_master_playlist.cpp. A returned URL is
// the single follow-up request; no network access is required.
const URL: &str = "http://127.0.0.1/master.m3u8";
const CHILD: &str = "http://127.0.0.1/child.m3u8";
const MASTER: &str = "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-STREAM-INF:BANDWIDTH=800000,RESOLUTION=640x360\nchild.m3u8\n";
const SELF: &str = "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=800000\nhttp://127.0.0.1/self.m3u8\n";
const MEDIA: &str = "#EXTM3U\n#EXT-X-TARGETDURATION:10\n#EXT-X-ENDLIST\n";

#[test]
fn empty_master_does_not_schedule_a_request() {
    let mut parser = HlsPlaylistParser::default();
    assert_eq!(
        parser.parse(URL, "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=800000\n"),
        Err(PlaylistError::MissingUri)
    );
    assert_eq!(parser.parse(URL, MASTER).unwrap().as_deref(), Some(CHILD));
}

#[test]
fn follow_only_one_master_even_for_self_or_mutual_references() {
    let this = "http://127.0.0.1/self.m3u8";
    for (first, second, text, expected) in [
        (URL, URL, MASTER, CHILD),
        (this, this, SELF, this),
        (
            "http://127.0.0.1/a.m3u8",
            "http://127.0.0.1/b.m3u8",
            MASTER,
            CHILD,
        ),
    ] {
        let mut parser = HlsPlaylistParser::default();
        assert_eq!(
            parser.parse(first, text).unwrap().as_deref(),
            Some(expected)
        );
        assert_eq!(parser.parse(second, text), Err(PlaylistError::NestedMaster));
    }
}

#[test]
fn master_to_media_is_allowed() {
    let mut parser = HlsPlaylistParser::default();
    let next = parser.parse(URL, MASTER).unwrap().unwrap();
    assert_eq!(next, CHILD);
    assert_eq!(parser.parse(&next, MEDIA), Ok(None));
}

#[test]
fn select_highest_bandwidth_and_resolve_relative_uri() {
    let mut parser = HlsPlaylistParser::default();
    let text = "#EXTM3U\r\n#EXT-X-STREAM-INF:CODECS=\"avc1,mp4a\",BANDWIDTH=1200000\r\n../hd/live.m3u8?level=2\r\n#EXT-X-STREAM-INF:BANDWIDTH=800000\r\nsd.m3u8\r\n";
    assert_eq!(
        parser
            .parse("https://example.org/dir/list.m3u8?q=/", text)
            .unwrap()
            .as_deref(),
        Some("https://example.org/hd/live.m3u8?level=2")
    );
}

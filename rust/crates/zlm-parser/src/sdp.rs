//! SDP 解析（阶段 3）。
//!
//! 对应 ZLMediaKit `webrtc/Sdp.h/.cpp`（RFC 4566 + WebRTC 扩展）。
//! 逐行解析，未知 `a=` 属性存入 `SdpAttribute::Raw`，不返回错误。

use alloc::{string::String, vec::Vec};
use core::{fmt, ops::Range};

pub struct SdpLine {
    pub line: Range<usize>,
    pub consumed: usize,
    pub is_media: bool,
}

/// Preserve opaque bytes and unknown fields for the C++ SDP item factories.
/// RTSP permits empty values; only WebRTC treats upper-case M as a new section.
pub fn next_line(input: &[u8], webrtc: bool) -> Option<SdpLine> {
    let mut offset = 0;
    for raw in input.split_inclusive(|&c| c == b'\n') {
        let blank = |c: &u8| matches!(c, b' ' | b'\r' | b'\n' | b'\t');
        let start = offset + raw.iter().take_while(|c| blank(c)).count();
        offset += raw.len();
        let end = offset - raw.iter().rev().take_while(|c| blank(c)).count();
        if end < start + 2 + usize::from(webrtc) || input[start + 1] != b'=' {
            continue;
        }
        return Some(SdpLine {
            line: start..end,
            consumed: offset,
            is_media: input[start] == b'm' || (webrtc && input[start] == b'M'),
        });
    }
    None
}

/// `findSubString` in RTSP only sees bytes up to NUL. WebRTC uses string::find.
pub fn attribute(input: &[u8], webrtc: bool) -> (Range<usize>, Range<usize>) {
    let end = if webrtc {
        input.len()
    } else {
        input.iter().position(|&b| b == 0).unwrap_or(input.len())
    };
    match input[..end].iter().position(|&c| c == b':') {
        Some(i) if webrtc || i > 0 => (0..i, i + 1..end),
        _ => (0..input.len(), input.len()..input.len()),
    }
}

pub struct MediaFields {
    pub media_type: Range<usize>,
    pub port: u16,
    pub proto: Range<usize>,
    pub formats: Range<usize>,
    pub pt: i32,
}

// RTSP scans two width-limited tokens and only the first numeric payload.
// WebRTC splits on literal spaces, preserving the full list (including SCTP).
pub fn media_fields(input: &[u8], webrtc: bool) -> Option<MediaFields> {
    let token = |rest: &'_ [u8]| {
        let offset = input.len() - rest.len();
        let skip = if webrtc {
            rest.iter().take_while(|&&b| b == b' ').count()
        } else {
            rest.len() - rest.trim_ascii_start().len()
        };
        let width = if webrtc { rest.len() } else { 15 };
        let len = rest[skip..]
            .iter()
            .take(width)
            .take_while(|&&b| b != b' ' && (webrtc || b != 0))
            .count();
        let start = offset + skip;
        (len > 0).then_some(start..start + len)
    };
    let media_type = token(input)?;
    let rest = &input[media_type.end..];
    if webrtc {
        let port = token(rest)?;
        let proto = token(&input[port.end..])?;
        let first = token(&input[proto.end..])?;
        return Some(MediaFields {
            media_type,
            port: decimal(&input[port]).map_or(0, |(n, _)| n as u16),
            proto,
            formats: first.start..input.len(),
            pt: 0,
        });
    }
    let (port, rest) = decimal(rest)?;
    let payload = |bytes: &[u8]| {
        let proto = token(bytes)?;
        let (pt, _) = decimal(&input[proto.end..])?;
        Some((proto, pt))
    };
    let (proto, pt) = payload(rest).or_else(|| {
        let (_, rest) = decimal(rest.strip_prefix(b"/")?)?;
        payload(rest)
    })?;
    Some(MediaFields {
        media_type,
        port: port as u16,
        proto,
        formats: 0..0,
        pt,
    })
}

pub struct FmtpFields {
    pub pt: i32,
    pub params: Option<Range<usize>>,
}

pub fn fmtp_fields(input: &[u8], webrtc: bool) -> Option<FmtpFields> {
    if input.is_empty() {
        return None;
    }
    let end = if webrtc {
        input.len()
    } else {
        input.iter().position(|&b| b == 0).unwrap_or(input.len())
    };
    let space = input[..end].iter().position(|&b| b == b' ');
    let pt = if webrtc {
        decimal(&input[..space.unwrap_or(end)]).map_or(0, |(n, _)| n)
    } else {
        decimal(input)?.0
    };
    Some(FmtpFields {
        pt,
        params: space.map(|i| i + 1..end),
    })
}

pub struct RtpMapFields {
    pub pt: i32,
    pub codec: Range<usize>,
    pub clock_rate: i32,
    pub channels: Option<i32>,
}

// Unlike parse_sdp's strict integer fields, sscanf accepts signs, leading
// whitespace and a decimal prefix. Keep the remainder for the next conversion.
fn decimal(input: &[u8]) -> Option<(i32, &[u8])> {
    let input = input.trim_ascii_start();
    let sign = usize::from(matches!(input.first(), Some(b'+' | b'-')));
    let end = sign
        + input[sign..]
            .iter()
            .take_while(|c| c.is_ascii_digit())
            .count();
    let number = core::str::from_utf8(&input[..end])
        .ok()?
        .parse::<i64>()
        .ok()?;
    Some((number as i32, &input[end..]))
}

/// RTSP also needs the payload type of an incomplete mapping for its track
/// filter. An empty codec means only the payload type was parsed.
pub fn rtpmap_fields(input: &[u8], webrtc: bool) -> Option<RtpMapFields> {
    let (pt, rest) = decimal(input)?;
    let mut fields = RtpMapFields {
        pt,
        codec: 0..0,
        clock_rate: 0,
        channels: None,
    };
    let codec = rest.trim_ascii_start();
    let width = if webrtc { 31 } else { 15 };
    if let Some(end) = codec
        .iter()
        .take(width + 1)
        .position(|&b| b == b'/' || b == 0)
    {
        if end > 0 && codec[end] == b'/' {
            if let Some((clock, tail)) = decimal(&codec[end + 1..]) {
                let start = input.len() - codec.len();
                fields.codec = start..start + end;
                fields.clock_rate = clock;
                fields.channels = tail.strip_prefix(b"/").and_then(decimal).map(|(n, _)| n);
            }
        }
    }
    Some(fields)
}

#[derive(Debug, Clone, Default)]
pub struct SessionDescription {
    pub version: u8,
    pub origin: String,
    pub session_name: String,
    pub timing: String,
    pub connection: Option<String>,
    pub bandwidth: Option<String>,
    pub media: Vec<MediaDescription>,
    pub attributes: Vec<SdpAttribute>,
}

#[derive(Debug, Clone, Default)]
pub struct MediaDescription {
    pub media_type: String,
    pub port: u16,
    pub proto: String,
    pub formats: Vec<String>,
    pub attributes: Vec<SdpAttribute>,
    pub connection: Option<String>,
    pub bandwidth: Option<String>,
}

#[derive(Debug, Clone, PartialEq)]
pub enum SdpAttribute {
    RtpMap {
        pt: u8,
        encoding: String,
        clock_rate: u32,
        channels: Option<u8>,
    },
    Fmtp {
        pt: u8,
        params: String,
    },
    IceUfrag(String),
    IcePwd(String),
    Fingerprint {
        hash: String,
        value: String,
    },
    Setup(String),
    Candidate(String),
    Ssrc {
        id: u32,
        attr: String,
        value: Option<String>,
    },
    Group(String),
    MsidSemantic(String),
    SendRecv,
    SendOnly,
    RecvOnly,
    Inactive,
    Mid(String),
    Extmap {
        id: u8,
        uri: String,
    },
    Rtcp(String),
    Raw {
        key: String,
        value: String,
    },
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum SdpError {
    InvalidLine(String),
}

impl fmt::Display for SdpError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::InvalidLine(reason) => write!(f, "invalid SDP {reason}"),
        }
    }
}

impl core::error::Error for SdpError {}

pub fn parse_sdp(input: &str) -> Result<SessionDescription, SdpError> {
    let mut sdp = SessionDescription::default();
    for (index, raw) in input.lines().enumerate() {
        let line = raw.trim();
        if line.is_empty() {
            continue;
        }
        let invalid = || SdpError::InvalidLine(format!("line {}", index + 1));
        let (key, value) = line
            .split_once('=')
            .filter(|(key, _)| key.len() == 1)
            .ok_or_else(invalid)?;
        let value = value.trim_start();
        match key {
            "v" => sdp.version = value.parse().map_err(|_| invalid())?,
            "o" => sdp.origin = value.into(),
            "s" => sdp.session_name = value.into(),
            "t" => sdp.timing = value.into(),
            "m" => {
                let mut media = parse_m_line(value).ok_or_else(invalid)?;
                media.connection.clone_from(&sdp.connection);
                sdp.media.push(media);
            }
            "c" => match sdp.media.last_mut() {
                Some(media) => media.connection = Some(value.into()),
                None => sdp.connection = Some(value.into()),
            },
            "b" => match sdp.media.last_mut() {
                Some(media) => media.bandwidth = Some(value.into()),
                None => sdp.bandwidth = Some(value.into()),
            },
            "a" => {
                let attr = parse_a_line(value).ok_or_else(invalid)?;
                match sdp.media.last_mut() {
                    Some(media) => media.attributes.push(attr),
                    None => sdp.attributes.push(attr),
                }
            }
            _ => {}
        }
    }
    for media in &mut sdp.media {
        resolve_clock_rates(media);
    }
    Ok(sdp)
}

fn resolve_clock_rates(media: &mut MediaDescription) {
    use SdpAttribute::*;
    // fmtp 和 rtpmap 顺序不固定，payload type 仅在当前媒体段内有效。
    let mut aac_rates = [0; 256];
    if media.media_type.eq_ignore_ascii_case("audio") {
        for attr in &media.attributes {
            if let Fmtp { pt, params } = attr {
                if let Some(rate) = aac_clock_rate(params) {
                    aac_rates[usize::from(*pt)] = rate;
                }
            }
        }
    }
    for attr in &mut media.attributes {
        let RtpMap {
            pt,
            encoding,
            clock_rate,
            ..
        } = attr
        else {
            continue;
        };
        if *clock_rate != 0 {
            continue;
        }
        if media.media_type.eq_ignore_ascii_case("video") {
            *clock_rate = 90000;
        } else if encoding.eq_ignore_ascii_case("mpeg4-generic") {
            *clock_rate = aac_rates[usize::from(*pt)];
        }
    }
}

fn aac_clock_rate(params: &str) -> Option<u32> {
    const RATES: [u32; 13] = [
        96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350,
    ];
    let config = params.split(';').find_map(|field| {
        let (key, value) = field.split_once('=')?;
        key.trim()
            .eq_ignore_ascii_case("config")
            .then(|| value.trim())
    })?;
    // ext-codec/AAC.cpp 只取 AudioSpecificConfig 的前两个字节，跳过 5 位对象类型。
    let bits = u16::from_str_radix(config.get(..4).unwrap_or(config), 16).ok()?;
    RATES.get(usize::from((bits >> 7) & 15)).copied()
}

fn parse_m_line(value: &str) -> Option<MediaDescription> {
    let mut fields = value.split_ascii_whitespace();
    let media_type = fields.next()?;
    let mut ports = fields.next()?.split('/');
    let port = ports.next()?.parse().ok()?;
    if let Some(count) = ports.next() {
        if count.parse::<u16>().ok()? == 0 || ports.next().is_some() {
            return None;
        }
    }
    let proto = fields.next()?;
    let formats: Vec<_> = fields.map(String::from).collect();
    if formats.is_empty() {
        return None;
    }
    Some(MediaDescription {
        media_type: media_type.into(),
        port,
        proto: proto.into(),
        formats,
        ..Default::default()
    })
}

fn parse_a_line(line: &str) -> Option<SdpAttribute> {
    use SdpAttribute::*;
    let (key, raw) = attribute(line.as_bytes(), true);
    let key = &line[key];
    let raw = &line[raw];
    let value = raw.trim_start();
    Some(match key {
        "" => return None,
        "rtpmap" => return parse_rtpmap(value),
        "fmtp" => {
            // 部分摄像机只发送 payload type，不携带参数。
            let (pt, params) = value.split_once([' ', '\t']).unwrap_or((value, ""));
            Fmtp {
                pt: pt.parse().ok()?,
                params: params.trim_start().into(),
            }
        }
        "ice-ufrag" => IceUfrag(value.into()),
        "ice-pwd" => IcePwd(value.into()),
        "fingerprint" => {
            let mut fields = value.split_ascii_whitespace();
            let hash = fields.next()?;
            let fingerprint = fields.next()?;
            if fields.next().is_some() {
                return None;
            }
            Fingerprint {
                hash: hash.into(),
                value: fingerprint.into(),
            }
        }
        "setup" => Setup(value.into()),
        "candidate" => Candidate(value.into()),
        "ssrc" => {
            let (id, rest) = value.split_once([' ', '\t'])?;
            let mut parts = rest.trim_start().splitn(2, ':');
            let attr = parts.next()?.trim();
            if attr.is_empty() {
                return None;
            }
            Ssrc {
                id: id.parse().ok()?,
                attr: attr.into(),
                value: parts.next().map(String::from),
            }
        }
        "group" => Group(value.into()),
        "msid-semantic" => MsidSemantic(value.into()),
        "sendrecv" => SendRecv,
        "sendonly" => SendOnly,
        "recvonly" => RecvOnly,
        "inactive" => Inactive,
        "mid" => Mid(value.into()),
        "extmap" => {
            let mut fields = value.split_ascii_whitespace();
            let id = fields.next()?.split('/').next()?.parse().ok()?;
            Extmap {
                id,
                uri: fields.next()?.into(),
            }
        }
        "rtcp" => Rtcp(value.into()),
        _ => Raw {
            key: key.into(),
            value: raw.into(),
        },
    })
}

fn parse_rtpmap(value: &str) -> Option<SdpAttribute> {
    let mut fields = value.split_ascii_whitespace();
    let pt = fields.next()?.parse().ok()?;
    let mut codec = fields.next()?.split('/');
    let encoding = codec.next()?;
    let clock_rate = codec.next()?.parse().ok()?;
    let channels = codec.next().map(str::parse).transpose().ok()?;
    if encoding.is_empty() || codec.next().is_some() || fields.next().is_some() {
        return None;
    }
    Some(SdpAttribute::RtpMap {
        pt,
        encoding: encoding.into(),
        clock_rate,
        channels,
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    const SIMPLE_SDP: &str = "v=0\r\n\
        o=- 123 1 IN IP4 127.0.0.1\r\n\
        s=Test\r\n\
        t=0 0\r\n\
        m=audio 9 RTP/AVP 0 8\r\n\
        a=rtpmap:0 PCMU/8000\r\n\
        a=rtpmap:8 PCMA/8000\r\n";

    const WEBRTC_SDP: &str = "v=0\r\n\
        o=- 1 2 IN IP4 0.0.0.0\r\n\
        s=WebRTC\r\n\
        t=0 0\r\n\
        m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n\
        a=rtpmap:111 opus/48000/2\r\n\
        a=ice-ufrag:abc123\r\n\
        a=ice-pwd:def456\r\n\
        a=fingerprint:sha-256 AA:BB:CC\r\n\
        a=candidate:1 1 UDP 2130706431 192.168.1.1 60000 typ host\r\n";

    #[test]
    fn cpp_line_and_attribute_profiles() {
        let input = b"\n  \r\nbroken\n s= \r\n M=video 9 RTP/AVP 96\t\na=unknown:\xfe";
        let rtsp = next_line(input, false).unwrap();
        assert_eq!(&input[rtsp.line], b"s=");
        let rtc = next_line(input, true).unwrap();
        assert!(rtc.is_media);
        assert_eq!(&input[rtc.line], b"M=video 9 RTP/AVP 96");
        let tail = &input[rtc.consumed..];
        assert_eq!(
            &tail[next_line(tail, true).unwrap().line],
            b"a=unknown:\xfe"
        );
        assert_eq!(attribute(b"key:with:colon", false), (0..3, 4..14));
        assert_eq!(attribute(b":empty", true), (0..0, 1..6));
        assert_eq!(attribute(b":empty", false), (0..6, 6..6));
        assert_eq!(attribute(b"value:x\0y", false), (0..5, 6..7));
        assert!(next_line(b" \n\n\t", false).is_none());
    }

    #[test]
    fn cpp_media_formats_and_empty_fmtp() {
        let input = b" audio 5004/2 RTP/AVP 97 98";
        let rtsp = media_fields(input, false).unwrap();
        assert_eq!(&input[rtsp.media_type], b"audio");
        assert_eq!((rtsp.port, rtsp.pt), (5004, 97));
        let rtc = media_fields(input, true).unwrap();
        assert_eq!(&input[rtc.formats], b"97 98");
        assert_eq!(&input[rtc.proto], b"RTP/AVP");
        let data = b"application 9 UDP/DTLS/SCTP webrtc-datachannel";
        assert!(media_fields(data, false).is_none());
        assert_eq!(
            &data[media_fields(data, true).unwrap().formats],
            b"webrtc-datachannel"
        );
        assert!(media_fields(b"video 0 RTP/AVP", true).is_none());
        assert_eq!(fmtp_fields(b"97", true).unwrap().params, None);
        assert_eq!(fmtp_fields(b"97 ", true).unwrap().params, Some(3..3));
        assert_eq!(
            fmtp_fields(b"97 config=1210", false).unwrap().params,
            Some(3..14)
        );
        assert!(fmtp_fields(b"", true).is_none());
    }

    #[test]
    fn cpp_payload_filter_and_tolerant_clock_fields() {
        let raw = b" 97 mpeg4-generic/0/2";
        let map = rtpmap_fields(raw, false).unwrap();
        assert_eq!(&raw[map.codec], b"mpeg4-generic");
        assert_eq!((map.pt, map.clock_rate, map.channels), (97, 0, Some(2)));
        let map = rtpmap_fields(b"111 opus/48000/extra", true).unwrap();
        assert_eq!((map.pt, map.clock_rate, map.channels), (111, 48000, None));
        let wide = b"96 sixteencharacters/90000";
        assert!(rtpmap_fields(wide, false).unwrap().codec.is_empty());
        assert!(!rtpmap_fields(wide, true).unwrap().codec.is_empty());
        assert!(rtpmap_fields(b"96", false).unwrap().codec.is_empty());
        assert!(rtpmap_fields(b"bad", true).is_none());
    }

    #[test]
    fn cpp_sdp_parser_sample_rate() {
        // tests/test_sdp_parser.cpp 的两个原始 media，均使用相同的会话前缀。
        let prefix = "v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=test\r\nt=0 0\r\n";
        for (media, pt, codec, rate, channels) in [
            ("m=audio 0 RTP/AVP 97\r\na=rtpmap:97 mpeg4-generic/0/2\r\na=fmtp:97 streamtype=5;config=1210\r\n", 97, "mpeg4-generic", 44100, Some(2)),
            ("m=audio 0 RTP/AVP 96\r\na=rtpmap:96 H264/0\r\n\
              a=fmtp:96 packetization-mode=1;sprop-parameter-sets=Z0LAH9oBQBboQAAAAwBAAAAPI8YMqA==,aM48gA==\r\n", 96, "H264", 0, None),
        ] {
            let sdp = parse_sdp(&format!("{prefix}{media}")).unwrap();
            assert_eq!(sdp.media.len(), 1);
            let track = &sdp.media[0];
            assert_eq!(track.media_type, "audio");
            assert_eq!(track.port, 0);
            assert_eq!(track.proto, "RTP/AVP");
            assert_eq!(track.formats, [format!("{pt}")]);
            assert_eq!(track.attributes[0], SdpAttribute::RtpMap {
                pt, encoding: codec.into(), clock_rate: rate, channels,
            });
        }
    }

    #[test]
    fn session_and_media_connection_and_bandwidth() {
        let sdp = parse_sdp(
            "c=IN IP4 192.0.2.1\nb=AS:512\nm=audio 9 RTP/AVP 0\n\
             m=video 9 RTP/AVP 96\nc=IN IP4 192.0.2.2\nb=AS:384\n",
        )
        .unwrap();
        assert_eq!(sdp.connection.as_deref(), Some("IN IP4 192.0.2.1"));
        assert_eq!(sdp.bandwidth.as_deref(), Some("AS:512"));
        assert_eq!(sdp.media[0].connection, sdp.connection);
        assert_eq!(sdp.media[0].bandwidth, None);
        assert_eq!(sdp.media[1].connection.as_deref(), Some("IN IP4 192.0.2.2"));
        assert_eq!(sdp.media[1].bandwidth.as_deref(), Some("AS:384"));
    }

    #[test]
    fn missing_rates_are_resolved_by_media_and_payload() {
        let sdp = parse_sdp(
            "m=audio 9 RTP/AVP 96 97 98 99\r\n\
             a=fmtp:97 streamtype=5; config=1190; mode=AAC-hbr\r\n\
             a=rtpmap:96 mpeg4-generic/0/2\r\n\
             a=rtpmap:97 MPEG4-GENERIC/0/2\r\n\
             a=rtpmap:98 mpeg4-generic/32000/1\r\na=fmtp:98 config=1210\r\n\
             a=rtpmap:99 mpeg4-generic/0/2\r\na=fmtp:99 config=invalid\r\n\
             m=audio 9 RTP/AVP 97\r\na=rtpmap:97 mpeg4-generic/0/2\r\n\
             m=video 9 RTP/AVP 96\r\na=rtpmap:96 H264/0\r\n",
        )
        .unwrap();
        let rates: Vec<_> = sdp
            .media
            .iter()
            .flat_map(|m| &m.attributes)
            .filter_map(|a| match a {
                SdpAttribute::RtpMap { clock_rate, .. } => Some(*clock_rate),
                _ => None,
            })
            .collect();
        assert_eq!(rates, [0, 48000, 32000, 0, 0, 90000]);
    }

    #[test]
    fn janus_offer_ssrc_and_application() {
        // webrtc/janus_offer.sdp 的媒体、codec 和 SSRC 行。
        let sdp = parse_sdp(
            "m=video 9 UDP/TLS/RTP/SAVPF 120 121 126 97 122 123 127 98\r\n\
             a=rtpmap:120 VP8/90000\r\na=rtpmap:121 VP9/90000\r\n\
             a=ssrc-group:FID 3581519470 2258376012\r\n\
             a=ssrc:3581519470 cname:janus\r\na=ssrc:3581519470 msid:janus janusv0\r\n\
             m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n",
        )
        .unwrap();
        assert_eq!(sdp.media.len(), 2);
        assert_eq!(sdp.media[0].media_type, "video");
        assert_eq!(
            sdp.media[0].attributes[4],
            SdpAttribute::Ssrc {
                id: 3581519470,
                attr: "msid".into(),
                value: Some("janus janusv0".into()),
            }
        );
        assert_eq!(sdp.media[1].formats, ["webrtc-datachannel"]);
        assert!(sdp.media[1].attributes.is_empty());
    }

    #[test]
    fn parses_simple_audio_sdp() {
        let sdp = parse_sdp(SIMPLE_SDP).unwrap();
        assert_eq!(sdp.version, 0);
        assert_eq!(sdp.media.len(), 1);
        let m = &sdp.media[0];
        assert_eq!(m.media_type, "audio");
        assert_eq!(m.port, 9);
        assert_eq!(m.formats, vec!["0", "8"]);
    }

    #[test]
    fn rtpmap_parsed_correctly() {
        let sdp = parse_sdp(SIMPLE_SDP).unwrap();
        let m = &sdp.media[0];
        assert!(m.attributes.iter().any(|a| matches!(a,
            SdpAttribute::RtpMap { pt: 0, encoding, clock_rate: 8000, channels: None }
            if encoding == "PCMU"
        )));
    }

    #[test]
    fn parses_webrtc_ice_fingerprint_candidate() {
        let sdp = parse_sdp(WEBRTC_SDP).unwrap();
        let m = &sdp.media[0];
        assert!(m
            .attributes
            .iter()
            .any(|a| matches!(a, SdpAttribute::IceUfrag(s) if s == "abc123")));
        assert!(m
            .attributes
            .iter()
            .any(|a| matches!(a, SdpAttribute::IcePwd(s) if s == "def456")));
        assert!(m
            .attributes
            .iter()
            .any(|a| matches!(a, SdpAttribute::Fingerprint { hash, .. } if hash == "sha-256")));
        assert!(m
            .attributes
            .iter()
            .any(|a| matches!(a, SdpAttribute::Candidate(c) if c == "1 1 UDP 2130706431 192.168.1.1 60000 typ host")));
    }

    #[test]
    fn multiple_media_sections() {
        let sdp_text = "v=0\r\no=- 1 1 IN IP4 0.0.0.0\r\ns=-\r\nt=0 0\r\n\
            m=audio 9 RTP/AVP 8\r\na=rtpmap:8 PCMA/8000\r\n\
            m=video 9 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\n";
        let sdp = parse_sdp(sdp_text).unwrap();
        assert_eq!(sdp.media.len(), 2);
        assert_eq!(sdp.media[0].media_type, "audio");
        assert_eq!(sdp.media[1].media_type, "video");
    }

    #[test]
    fn opus_clock_rate_and_channels() {
        let sdp = parse_sdp(WEBRTC_SDP).unwrap();
        let m = &sdp.media[0];
        let rtpmap = m.attributes.iter().find_map(|a| {
            if let SdpAttribute::RtpMap {
                pt: 111,
                encoding,
                clock_rate,
                channels,
            } = a
            {
                Some((encoding.as_str(), *clock_rate, *channels))
            } else {
                None
            }
        });
        assert_eq!(rtpmap, Some(("opus", 48000, Some(2))));
    }

    #[test]
    fn attribute_scope_and_whitespace() {
        use SdpAttribute::*;
        let sdp = parse_sdp(
            "v=0\na=group:BUNDLE 0\nm=audio  5004/2 RTP/AVP 111\n\
            c=IN IP4 192.0.2.1\nb=AS:64\na=rtpmap:111\topus/48000/2\na=fmtp:111\n\
            a=extmap:3/sendonly urn:example:audio extra\na=ssrc:42 msid:stream track\n\
            a=rtcp-mux\na=x-test:a:b",
        )
        .unwrap();
        assert_eq!(sdp.attributes, [Group("BUNDLE 0".into())]);
        let audio = &sdp.media[0];
        assert_eq!(audio.port, 5004);
        assert_eq!(audio.proto, "RTP/AVP");
        assert_eq!(audio.connection.as_deref(), Some("IN IP4 192.0.2.1"));
        assert_eq!(audio.bandwidth.as_deref(), Some("AS:64"));
        assert_eq!(
            audio.attributes,
            [
                RtpMap {
                    pt: 111,
                    encoding: "opus".into(),
                    clock_rate: 48000,
                    channels: Some(2)
                },
                Fmtp {
                    pt: 111,
                    params: String::new()
                },
                Extmap {
                    id: 3,
                    uri: "urn:example:audio".into()
                },
                Ssrc {
                    id: 42,
                    attr: "msid".into(),
                    value: Some("stream track".into())
                },
                Raw {
                    key: "rtcp-mux".into(),
                    value: String::new()
                },
                Raw {
                    key: "x-test".into(),
                    value: "a:b".into()
                },
            ]
        );
    }

    #[test]
    fn invalid_fields_are_not_silently_zeroed() {
        for invalid in [
            "v=x",
            "m=audio 65536 RTP/AVP 0",
            "m=video 9 RTP/AVP",
            "a=rtpmap:x PCMU/8000",
            "a=rtpmap:96 H264",
            "a=ssrc:abc cname:test",
        ] {
            assert!(parse_sdp(invalid).is_err(), "{invalid}");
        }
    }
}

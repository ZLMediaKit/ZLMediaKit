//! HTTP 报文增量拆分（阶段 3）。
//!
//! 对应 ZLMediaKit `src/Http/HttpRequestSplitter.h/.cpp` 的三态状态机：
//! 头部（找 `\r\n\r\n`）→ 定长 body（Content-Length）或 chunked body → 回到头部。
//! 支持粘包 pipeline 与半包重组。

use alloc::{string::String, vec::Vec};
use core::{mem, ops::Range};

/// The C++ splitter shares its input with RTSP and must stop at an embedded NUL,
/// just like its original strstr. Body framing is decided by onRecvHeader.
pub fn header_end(data: &[u8]) -> Option<usize> {
    data.windows(4)
        .take_while(|w| w[0] != 0)
        .position(|w| w == b"\r\n\r\n")
        .map(|i| i + 4)
}

/// Parser::parse accepts LF inside the header but requires a final empty CRLF.
fn line(data: &[u8]) -> Option<(&[u8], usize)> {
    let end = data.iter().position(|&b| b == b'\n' || b == 0)?;
    if data[end] != b'\n' {
        return None;
    }
    let bytes = &data[..end];
    Some((bytes.strip_suffix(b"\r").unwrap_or(bytes), end + 1))
}

pub struct StartLine {
    pub method: Range<usize>,
    pub url: Range<usize>,
    pub params: Range<usize>,
    pub protocol: Range<usize>,
    pub consumed: usize,
}

/// Also covers status lines: the reason phrase can contain spaces.
pub fn start_line(data: &[u8]) -> Option<StartLine> {
    let (line, consumed) = line(data)?;
    let mut spaces = line.iter().enumerate().filter(|(_, b)| **b == b' ');
    let (first, _) = spaces.next().filter(|&(i, _)| i > 0)?;
    let (second, _) = spaces.next()?;
    let target = first + 1..second;
    let query = line[target.clone()].iter().position(|&b| b == b'?');
    let (url, params) = match query {
        Some(pos) => (
            target.start..target.start + pos,
            target.start + pos + 1..second,
        ),
        None => (target, second..second),
    };
    Some(StartLine {
        method: 0..first,
        url,
        params,
        protocol: second + 1..line.len(),
        consumed,
    })
}

pub struct HeaderField {
    pub key: Range<usize>,
    pub value: Range<usize>,
    pub consumed: usize,
}

/// An empty key denotes the terminator. Keep trimming and duplicate-key policy
/// in the caller's StrCaseMap adapter, including keys made only of spaces.
pub fn header_field(data: &[u8]) -> Option<HeaderField> {
    if data.starts_with(b"\r\n") {
        return Some(HeaderField {
            key: 0..0,
            value: 0..0,
            consumed: 2,
        });
    }
    let (line, consumed) = line(data)?;
    let colon = line.iter().position(|&b| b == b':').filter(|&i| i > 0)?;
    Some(HeaderField {
        key: 0..colon,
        value: colon + 1..line.len(),
        consumed,
    })
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum HttpError {
    /// 缓存超限（对应 C++ max_cache_size 防内存攻击）。
    CacheOverflow,
    /// 非法 HTTP 长度或分块格式。
    BadChunk,
}

/// Parse a chunk-size line without its trailing CRLF. Extensions are opaque.
pub fn chunk_size(line: &[u8]) -> Result<usize, HttpError> {
    let digits = line.split(|&b| b == b';').next().unwrap();
    if digits.is_empty() || !digits.iter().all(u8::is_ascii_hexdigit) {
        return Err(HttpError::BadChunk);
    }
    usize::from_str_radix(core::str::from_utf8(digits).unwrap(), 16)
        .map_err(|_| HttpError::BadChunk)
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct HttpMessage {
    /// 请求行 + 全部头部（不含结尾的 `\r\n\r\n`）。
    pub header: String,
    pub body: Vec<u8>,
}

#[derive(Debug, PartialEq, Eq, Clone, Copy)]
enum State {
    Header,
    Body(usize),
    ChunkSize,
    ChunkData(usize),
    ChunkEnd,
    ChunkTrailer,
}

pub struct HttpSplitter {
    cache: Vec<u8>,
    pending: HttpMessage,
    state: State,
    max_cache: usize,
}

impl HttpSplitter {
    /// 限制单条未完成消息的头、正文和临时行；0 沿用 C++ 的 4 MiB 默认值。
    pub fn new(max_cache: usize) -> Self {
        Self {
            cache: Vec::new(),
            pending: HttpMessage::default(),
            state: State::Header,
            max_cache: if max_cache == 0 {
                4 * 1024 * 1024
            } else {
                max_cache
            },
        }
    }

    pub fn reset(&mut self) {
        *self = Self::new(self.max_cache);
    }

    /// 推入数据，返回本次完整解析出的 HTTP 消息；出错后可直接开始新消息。
    pub fn input(&mut self, data: &[u8]) -> Result<Vec<HttpMessage>, HttpError> {
        let result = self.parse(data);
        if result.is_err() {
            self.reset();
        }
        result
    }

    fn parse(&mut self, mut data: &[u8]) -> Result<Vec<HttpMessage>, HttpError> {
        let mut out = Vec::new();
        while !data.is_empty() {
            match self.state {
                State::Body(remaining) | State::ChunkData(remaining) => {
                    let n = remaining.min(data.len());
                    self.pending.body.extend_from_slice(&data[..n]);
                    data = &data[n..];
                    self.state = match (self.state, remaining - n) {
                        (State::Body(_), 0) => State::Header,
                        (State::Body(_), left) => State::Body(left),
                        (_, 0) => State::ChunkEnd,
                        (_, left) => State::ChunkData(left),
                    };
                }
                State::Header | State::ChunkSize | State::ChunkEnd | State::ChunkTrailer => {
                    // 只扫描新到达的字节，不能先把整个 pipeline 拷进缓存。
                    let room = self.max_cache
                        - self.pending.header.len()
                        - self.pending.body.len()
                        - self.cache.len();
                    if room == 0 {
                        return Err(HttpError::CacheOverflow);
                    }
                    let part = &data[..room.min(data.len())];
                    let n = part
                        .iter()
                        .position(|&b| b == b'\n')
                        .map_or(part.len(), |i| i + 1);
                    self.cache.extend_from_slice(&part[..n]);
                    data = &data[n..];
                    if self.state == State::ChunkEnd && !b"\r\n".starts_with(&self.cache) {
                        return Err(HttpError::BadChunk);
                    }
                    if !self.cache.ends_with(b"\n") {
                        continue;
                    }
                    if !self.cache.ends_with(b"\r\n") {
                        return Err(HttpError::BadChunk);
                    }
                    if self.state == State::Header && !self.cache.ends_with(b"\r\n\r\n") {
                        continue;
                    }
                    self.state = self.finish_line()?;
                    self.cache.clear();
                }
            }
            if self.state == State::Header {
                out.push(mem::take(&mut self.pending));
            }
        }
        Ok(out)
    }

    fn finish_line(&mut self) -> Result<State, HttpError> {
        let line = &self.cache[..self.cache.len() - 2];
        let state = match self.state {
            State::Header => {
                self.pending.header = String::from_utf8_lossy(&line[..line.len() - 2]).into_owned();
                body_state(&self.pending.header)?
            }
            State::ChunkSize => {
                let size = chunk_size(line)?;
                if size == 0 {
                    State::ChunkTrailer
                } else {
                    State::ChunkData(size)
                }
            }
            State::ChunkEnd => State::ChunkSize,
            State::ChunkTrailer if line.is_empty() => State::Header,
            State::ChunkTrailer if line.contains(&b':') => State::ChunkTrailer,
            State::ChunkTrailer => return Err(HttpError::BadChunk),
            State::Body(_) | State::ChunkData(_) => unreachable!(),
        };
        let size = match state {
            State::Body(n) | State::ChunkData(n) => n,
            _ => 0,
        };
        let room = self
            .max_cache
            .checked_sub(self.pending.header.len())
            .ok_or(HttpError::CacheOverflow)?;
        if size > room - self.pending.body.len() {
            return Err(HttpError::CacheOverflow);
        }
        Ok(state)
    }
}

fn body_state(header: &str) -> Result<State, HttpError> {
    let mut lines = header.split("\r\n");
    let start = lines.next().unwrap();
    if start.starts_with("HTTP/") {
        let status = start
            .split_ascii_whitespace()
            .nth(1)
            .and_then(|s| s.parse::<u16>().ok());
        if matches!(status, Some(100..=199 | 204 | 304)) {
            return Ok(State::Header);
        }
    }
    let mut length = None;
    let mut chunked = false;
    for line in lines {
        let Some((key, value)) = line.split_once(':') else {
            continue;
        };
        if key.trim().eq_ignore_ascii_case("Transfer-Encoding") {
            for coding in value.split(',') {
                if chunked {
                    return Err(HttpError::BadChunk);
                }
                chunked = coding.trim().eq_ignore_ascii_case("chunked");
            }
        } else if key.trim().eq_ignore_ascii_case("Content-Length") {
            for v in value.split(',').map(str::trim) {
                if !v.bytes().all(|b| b.is_ascii_digit()) {
                    return Err(HttpError::BadChunk);
                }
                let n = v.parse::<usize>().map_err(|_| HttpError::BadChunk)?;
                if length.is_some_and(|prev| prev != n) {
                    return Err(HttpError::BadChunk);
                }
                length = Some(n);
            }
        }
    }
    Ok(match (chunked, length) {
        (true, _) => State::ChunkSize,
        (_, None | Some(0)) => State::Header,
        (_, Some(n)) => State::Body(n),
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn cpp_header_and_start_line_boundaries() {
        let request = b"GET /a?b=1&b=2 HTTP/1.1\nSet-Cookie: a:b\r\n\r\n\0body";
        let end = header_end(request).unwrap();
        assert_eq!(&request[end..], b"\0body");
        for cutoff in 0..end {
            assert_eq!(header_end(&request[..cutoff]), None);
        }
        assert_eq!(header_end(b"\0\r\n\r\n"), None);
        let first = start_line(request).unwrap();
        assert_eq!(&request[first.method], b"GET");
        assert_eq!(&request[first.url], b"/a");
        assert_eq!(&request[first.params], b"b=1&b=2");
        assert_eq!(&request[first.protocol], b"HTTP/1.1");
        let rest = &request[first.consumed..];
        let field = header_field(rest).unwrap();
        assert_eq!(&rest[field.key], b"Set-Cookie");
        assert_eq!(&rest[field.value], b" a:b");
        assert!(header_field(&rest[field.consumed..])
            .unwrap()
            .key
            .is_empty());
        let response = b"RTSP/1.0 404 Not Found\r\n";
        assert_eq!(
            &response[start_line(response).unwrap().protocol],
            b"Not Found"
        );
        assert!(start_line(b"GET /\r\n").is_none());
        assert!(header_field(b"bad\nX: yes\r\n").is_none());
        assert!(header_field(b": value\r\n").is_none());
        assert!(header_field(b"K: v\0\r\n").is_none());
        assert!(header_field(b"K: v\r").is_none());
    }

    #[test]
    fn simple_get_without_body() {
        let mut s = HttpSplitter::new(64 * 1024);
        let raw = b"GET /index.html HTTP/1.1\r\nHost: a.com\r\n\r\n";
        let msgs = s.input(raw).unwrap();
        assert_eq!(msgs.len(), 1);
        assert!(msgs[0].header.starts_with("GET /index.html"));
        assert!(msgs[0].header.contains("Host: a.com"));
        assert!(msgs[0].body.is_empty());
    }

    #[test]
    fn post_with_content_length() {
        let mut s = HttpSplitter::new(64 * 1024);
        let raw = b"POST /api HTTP/1.1\r\nContent-Length: 5\r\n\r\nhello";
        let msgs = s.input(raw).unwrap();
        assert_eq!(msgs.len(), 1);
        assert_eq!(msgs[0].body, b"hello");
    }

    #[test]
    fn split_arrival_reassembles() {
        let mut s = HttpSplitter::new(64 * 1024);
        let raw = b"POST /api HTTP/1.1\r\nContent-Length: 10\r\n\r\n0123456789";
        assert!(s.input(&raw[..20]).unwrap().is_empty());
        assert!(s.input(&raw[20..40]).unwrap().is_empty());
        let msgs = s.input(&raw[40..]).unwrap();
        assert_eq!(msgs.len(), 1);
        assert_eq!(msgs[0].body, b"0123456789");
    }

    #[test]
    fn pipelined_requests_in_one_input() {
        let mut s = HttpSplitter::new(64 * 1024);
        let mut raw = Vec::new();
        raw.extend_from_slice(b"GET /a HTTP/1.1\r\n\r\nGET /b HTTP/1.1\r\n\r\n");
        let msgs = s.input(&raw).unwrap();
        assert_eq!(msgs.len(), 2);
        assert!(msgs[0].header.starts_with("GET /a"));
        assert!(msgs[1].header.starts_with("GET /b"));
    }

    #[test]
    fn chunked_body_reassembled() {
        let mut s = HttpSplitter::new(64 * 1024);
        let raw = b"POST /c HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n";
        let msgs = s.input(raw).unwrap();
        assert_eq!(msgs.len(), 1);
        assert_eq!(msgs[0].body, b"hello world");
        assert!(msgs[0].header.contains("chunked"));
    }

    #[test]
    fn chunked_every_split_and_pipeline() {
        let raw = b"POST /c HTTP/1.1\r\nTransfer-Encoding: Chunked\r\n\r\n\
                    3;foo=bar\r\na\0b\r\n2\r\n\xff!\r\n0\r\nX-Reply: ok\r\n\r\n\
                    POST /b HTTP/1.1\r\nContent-Length: 1\r\n\r\nz";
        for split in 0..=raw.len() {
            let mut s = HttpSplitter::new(1024);
            let mut msgs = s.input(&raw[..split]).unwrap();
            msgs.extend(s.input(&raw[split..]).unwrap());
            assert_eq!(msgs.len(), 2, "split {split}");
            assert_eq!(msgs[0].body, b"a\0b\xff!");
            assert_eq!(msgs[1].body, b"z");
        }
    }

    #[test]
    fn cache_limit_is_not_a_pipeline_limit() {
        // tests/test_session_media_info.cpp 中连续发送的两个原始请求。
        let raw = b"GET /live/play_a.live.flv HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n\
                    GET /live/play_b.live.flv HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
        let msgs = HttpSplitter::new(64).input(raw).unwrap();
        assert_eq!(msgs.len(), 2);
        assert!(msgs[0].header.starts_with("GET /live/play_a.live.flv "));
        assert!(msgs[1].header.starts_with("GET /live/play_b.live.flv "));
    }

    const CHUNKED: &[u8] = b"POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n";

    #[test]
    fn invalid_chunks_reset_pending_message() {
        let mut s = HttpSplitter::new(128);
        for bad in [
            "zz\r\n",
            "+1\r\n",
            " 1\r\n",
            "\r\n",
            "1\r\nx!!",
            "10000000000000000\r\n",
        ] {
            assert!(s.input(CHUNKED).unwrap().is_empty());
            assert_eq!(s.input(bad.as_bytes()), Err(HttpError::BadChunk), "{bad:?}");
            let msgs = s.input(b"GET / HTTP/1.1\r\n\r\n").unwrap();
            assert_eq!(msgs.len(), 1);
            assert_eq!(msgs[0].header, "GET / HTTP/1.1");
        }
    }

    #[test]
    fn cache_bound_includes_accumulated_body_and_recovers() {
        let mut s = HttpSplitter::new(96);
        s.input(CHUNKED).unwrap();
        let chunk = b"20\r\n0123456789abcdef0123456789abcdef\r\n";
        assert!(s.input(chunk).unwrap().is_empty());
        assert_eq!(s.input(chunk), Err(HttpError::CacheOverflow));
        assert_eq!(
            s.input(b"POST / HTTP/1.1\r\nContent-Length: 100\r\n\r\n"),
            Err(HttpError::CacheOverflow)
        );
        assert_eq!(s.input(&[b'x'; 97]), Err(HttpError::CacheOverflow));
        assert_eq!(s.input(b"GET / HTTP/1.1\r\n\r\n").unwrap().len(), 1);
    }

    #[test]
    fn cpp_head_request_and_hls_playlists() {
        // test_http_head.cpp 给出方法和 URL，test_hls_master_playlist.cpp 给出正文；补齐 HTTP 封装。
        let mut s = HttpSplitter::new(0);
        let messages = s
            .input(b"HEAD / HTTP/1.1\r\nHost: baidu.com\r\n\r\n")
            .unwrap();
        assert_eq!(messages.len(), 1);
        assert_eq!(messages[0].header, "HEAD / HTTP/1.1\r\nHost: baidu.com");
        assert!(messages[0].body.is_empty());
        for playlist in [
            "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-STREAM-INF:BANDWIDTH=800000,RESOLUTION=640x360\nchild.m3u8\n",
            "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=800000\nhttp://127.0.0.1/self.m3u8\n",
            "#EXTM3U\n#EXT-X-TARGETDURATION:10\n#EXT-X-ENDLIST\n",
            "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=800000\n",
        ] {
            let raw = format!("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n{:X}\r\n{playlist}\r\n0\r\n\r\n", playlist.len());
            let mut messages = Vec::new();
            for byte in raw.as_bytes().chunks(1) {
                messages.extend(s.input(byte).unwrap());
            }
            assert_eq!(messages.len(), 1);
            assert!(messages[0].header.starts_with("HTTP/1.1 200 OK"));
            assert_eq!(messages[0].body, playlist.as_bytes());
        }
    }

    #[test]
    fn cpp_http_string_body_fragment_sizes() {
        // test_http_string_body.cpp 的所有长度、分片大小及字节生成规则。
        for (total, read_size) in [
            (0, 1024),
            (1, 1024),
            (1024, 1024),
            (1025, 1024),
            (1024 * 1024 + 1, 64 * 1024),
        ] {
            let body: Vec<_> = (0..total).map(|i| (i * 31 + i / 256) as u8).collect();
            let mut s = HttpSplitter::new(0);
            let header = format!("HTTP/1.1 200 OK\r\nContent-Length: {total}\r\n\r\n");
            let mut msgs = s.input(header.as_bytes()).unwrap();
            for fragment in body.chunks(read_size) {
                assert!(msgs.is_empty());
                msgs.extend(s.input(fragment).unwrap());
            }
            assert_eq!(msgs.len(), 1);
            assert_eq!(msgs[0].body, body);
        }
    }

    #[test]
    fn chunked_partial_input_emits_only_after_final_crlf() {
        let mut s = HttpSplitter::new(128);
        assert!(s.input(CHUNKED).unwrap().is_empty());
        for part in ["4\r\nWi", "ki\r\n5\r", "\npedia\r\n0\r\n\r"] {
            assert!(s.input(part.as_bytes()).unwrap().is_empty());
        }
        let msgs = s.input(b"\n").unwrap();
        assert_eq!(msgs.len(), 1);
        assert_eq!(msgs[0].body, b"Wikipedia");
    }

    #[test]
    fn invalid_framing_and_extreme_sizes_do_not_poison_next_request() {
        let mut s = HttpSplitter::new(128);
        for headers in [
            "Content-Length: x",
            "Content-Length: -1",
            "Content-Length: 3\r\nContent-Length: 4",
            "Transfer-Encoding: chunked, gzip",
        ] {
            let raw = format!("POST / HTTP/1.1\r\n{headers}\r\n\r\n");
            assert_eq!(s.input(raw.as_bytes()), Err(HttpError::BadChunk));
        }
        s.input(CHUNKED).unwrap();
        assert_eq!(
            s.input(format!("{:x}\r\n", usize::MAX).as_bytes()),
            Err(HttpError::CacheOverflow)
        );
        assert_eq!(s.input(b"GET / HTTP/1.1\r\n\r\n").unwrap().len(), 1);
    }

    #[test]
    fn cache_overflow_detected() {
        let mut s = HttpSplitter::new(16);
        assert!(s.input(&[b'x'; 32]).is_err());
    }
}

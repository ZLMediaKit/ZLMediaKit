//! Percent encoding matching strCoding::Url{Encode,Decode}{Path,Component}.

use alloc::{
    string::{FromUtf8Error, String},
    vec::Vec,
};

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum UrlPart {
    Path,
    Component,
    UserInfo,
}

/// The C++ API accepts arbitrary bytes. Write directly into the caller's buffer.
pub fn encode_bytes(input: &[u8], part: UrlPart, mut put: impl FnMut(u8)) {
    const HEX: &[u8] = b"0123456789ABCDEF";
    let unescaped: &[u8] = match part {
        UrlPart::Path => b"!#&'*+:=?@/._-$,;~()",
        UrlPart::Component => b"!'()*-._~",
        UrlPart::UserInfo => b"$&+,;=-._~",
    };
    for &byte in input {
        // strchr in strCoding also matches the terminating NUL.
        if byte.is_ascii_alphanumeric() || byte == 0 || unescaped.contains(&byte) {
            put(byte);
        } else {
            put(b'%');
            put(HEX[(byte >> 4) as usize]);
            put(HEX[(byte & 15) as usize]);
        }
    }
}

fn encode(input: &str, part: UrlPart) -> String {
    let mut output = String::with_capacity(input.len());
    encode_bytes(input.as_bytes(), part, |byte| output.push(char::from(byte)));
    output
}

pub fn encode_path(input: &str) -> String {
    encode(input, UrlPart::Path)
}

pub fn encode_component(input: &str) -> String {
    encode(input, UrlPart::Component)
}

pub fn decode_bytes(mut bytes: &[u8], part: UrlPart, mut put: impl FnMut(u8)) {
    let reserved: &[u8] = match part {
        UrlPart::Path => b"\0#$&+,/:;=?@",
        UrlPart::Component => b"",
        UrlPart::UserInfo => b"\0",
    };
    while let Some((&byte, rest)) = bytes.split_first() {
        if byte != b'%' {
            put(if part == UrlPart::Component && byte == b'+' {
                b' '
            } else {
                byte
            });
            bytes = rest;
            continue;
        }
        let Some((&[_, hi, lo], rest)) = bytes.split_first_chunk::<3>() else {
            bytes.iter().copied().for_each(put);
            break;
        };
        let high = char::from(hi).to_digit(16);
        let low = char::from(lo).to_digit(16);
        let decoded = high.zip(low).map(|(h, l)| (h << 4 | l) as u8);
        match decoded {
            // HexStrToBin returns signed -1 for malformed hex and for FF.
            Some(ch) if ch != 0xff && !reserved.contains(&ch) => put(ch),
            _ => bytes[..3].iter().copied().for_each(&mut put),
        }
        bytes = rest;
    }
}

fn decode(input: &str, part: UrlPart) -> Result<String, FromUtf8Error> {
    let mut output = Vec::with_capacity(input.len());
    decode_bytes(input.as_bytes(), part, |byte| output.push(byte));
    String::from_utf8(output)
}

/// Keep escaped path delimiters verbatim. Invalid UTF-8 is recoverable via into_bytes().
pub fn decode_path(input: &str) -> Result<String, FromUtf8Error> {
    decode(input, UrlPart::Path)
}

/// Only a literal plus sign means a space; %2B decodes to a literal plus.
pub fn decode_component(input: &str) -> Result<String, FromUtf8Error> {
    decode(input, UrlPart::Component)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn cpp_delete_webrtc_query_round_trip() {
        // tests/test_webrtc_regression.cpp: testDeleteWebrtcLocationQueryRoundTrip
        for (raw, encoded) in [("Ab+/9", "Ab%2B%2F9"), ("token+/9", "token%2B%2F9")] {
            assert_eq!(encode_component(raw), encoded);
            assert_eq!(decode_component(encoded).unwrap(), raw);
        }
    }

    #[test]
    fn path_delimiters_and_component_plus() {
        let reserved = "#$&+,/:;=?@";
        let escaped = "%23%24%26%2B%2C%2F%3A%3B%3D%3F%40";
        assert_eq!(encode_path(reserved), reserved);
        assert_eq!(decode_path(escaped).unwrap(), escaped);
        assert_eq!(encode_component(reserved), escaped);
        assert_eq!(decode_component(escaped).unwrap(), reserved);
        assert_eq!(decode_path("a+b%2fc%20d").unwrap(), "a+b%2fc d");
        assert_eq!(decode_component("a+b%2bc%20d").unwrap(), "a b+c d");
        assert_eq!(encode_component("!'()*-._~"), "!'()*-._~");
        assert_eq!(encode_path("/a b%?c=1&d=e"), "/a%20b%25?c=1&d=e");
    }

    #[test]
    fn utf8_and_ascii_round_trip() {
        let ascii: String = (0..=127).map(char::from).collect();
        let utf8 = "\u{4e16}\u{754c}";
        assert_eq!(encode_path(utf8), "%E4%B8%96%E7%95%8C");
        for raw in ["", ascii.as_str(), utf8, "%20", "a/b+c?key=a b#x"] {
            assert_eq!(decode_path(&encode_path(raw)).unwrap(), raw);
            assert_eq!(decode_component(&encode_component(raw)).unwrap(), raw);
        }
    }

    #[test]
    fn user_info_and_opaque_input_bytes() {
        let mut encoded = Vec::new();
        encode_bytes(b"a:b@c/?+$&\0\x80", UrlPart::UserInfo, |c| encoded.push(c));
        assert_eq!(encoded, b"a%3Ab%40c%2F%3F+$&\0%80");
        let mut decoded = Vec::new();
        decode_bytes(b"a+b%3a%2F%40%00%FF%80\xfe", UrlPart::UserInfo, |c| {
            decoded.push(c)
        });
        assert_eq!(decoded, b"a+b:/@%00%FF\x80\xfe");
    }

    #[test]
    fn incomplete_hex_and_invalid_utf8() {
        for raw in ["%", "%2", "%+", "%xx", "%G0", "%ff", "%FF", "%%20"] {
            assert_eq!(decode_component(raw).unwrap(), raw);
            assert_eq!(decode_path(raw).unwrap(), raw);
        }
        assert_eq!(decode_path("%00").unwrap(), "%00");
        assert_eq!(decode_component("%00").unwrap(), "\0");
        assert_eq!(
            decode_component("%c3%28").unwrap_err().into_bytes(),
            [0xc3, 0x28]
        );
    }
}

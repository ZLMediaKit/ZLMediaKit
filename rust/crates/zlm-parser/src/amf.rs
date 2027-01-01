//! AMF0 wire values and RTMP metadata prefixes (src/Rtmp/amf.cpp).

use crate::amf3::{self, Amf3Value};
use alloc::{string::String, vec::Vec};

pub(crate) const MAX_DEPTH: usize = 64;

#[derive(Debug, Clone, PartialEq)]
pub enum Amf0Value {
    Number(f64),
    Boolean(bool),
    String(String),
    Object(Vec<(String, Amf0Value)>),
    Null,
    Undefined,
    Reference(u16),
    EcmaArray(Vec<(String, Amf0Value)>),
    /// Some publishers set the advisory count to zero even for nonempty arrays.
    EcmaArrayWithCount {
        count: u32,
        entries: Vec<(String, Amf0Value)>,
    },
    StrictArray(Vec<Amf0Value>),
    Date {
        ms: f64,
        tz: i16,
    },
    LongString(String),
    Amf3(Amf3Value),
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum AmfError {
    TooShort,
    UnknownType(u8),
    InvalidString,
    InvalidObjectEnd,
    InvalidReference,
    ExpectedString,
    DepthExceeded,
    LengthOverflow,
    IntegerOutOfRange,
    Unsupported,
}

pub(crate) struct Reader<'a>(pub(crate) &'a [u8]);

impl Reader<'_> {
    pub(crate) fn read<const N: usize>(&mut self) -> Result<[u8; N], AmfError> {
        let (value, rest) = self.0.split_first_chunk().ok_or(AmfError::TooShort)?;
        self.0 = rest;
        Ok(*value)
    }

    pub(crate) fn byte(&mut self) -> Result<u8, AmfError> {
        Ok(self.read::<1>()?[0])
    }

    fn bytes(&mut self, len: usize) -> Result<&[u8], AmfError> {
        let (bytes, rest) = self.0.split_at_checked(len).ok_or(AmfError::TooShort)?;
        self.0 = rest;
        Ok(bytes)
    }

    pub(crate) fn string(&mut self, len: usize) -> Result<&str, AmfError> {
        core::str::from_utf8(self.bytes(len)?).map_err(|_| AmfError::InvalidString)
    }

    fn short_len(&mut self) -> Result<u16, AmfError> {
        Ok(u16::from_be_bytes(self.read()?))
    }

    fn count(&mut self) -> Result<u32, AmfError> {
        Ok(u32::from_be_bytes(self.read()?))
    }

    pub(crate) fn number(&mut self) -> Result<f64, AmfError> {
        Ok(f64::from_be_bytes(self.read()?))
    }

    fn short_string(&mut self) -> Result<String, AmfError> {
        let len = self.short_len()?;
        Ok(self.string(len as usize)?.into())
    }
}

/// Scalar or container prefix for consumers that already own a value tree. Strings
/// remain arbitrary bytes (std::string); the owning Rust decoder also checks UTF-8.
#[derive(Default, Debug, PartialEq)]
pub struct WireField {
    pub number: f64,
    pub value: u32,
    pub timezone: i16,
}

/// Read the body after the marker. On truncation only complete fields are consumed.
/// AMF3 string/array values retain the U29 reference bit for the caller's scope.
pub fn read_field(input: &mut &[u8], version: u8, marker: u8) -> Result<WireField, AmfError> {
    let mut reader = Reader(input);
    let result = (|| {
        let mut field = WireField::default();
        match (version, marker) {
            (0, 0) | (3, 5) => field.number = reader.number()?,
            (0, 1) => field.value = u32::from(reader.byte()? != 0),
            (0, 2 | 12) => {
                field.value = if marker == 2 {
                    u32::from(reader.short_len()?)
                } else {
                    reader.count()?
                };
                reader.bytes(field.value as usize)?;
            }
            (0, 7) => field.value = u32::from(reader.short_len()?),
            (0, 8 | 10) => field.value = reader.count()?,
            (0, 11) => {
                field.number = reader.number()?;
                field.timezone = i16::from_be_bytes(reader.read()?);
            }
            (3, 4 | 6 | 9) => {
                field.value = amf3::read_u29(&mut reader)?;
                if marker == 4 {
                    field.number = f64::from(amf3::signed_u29(field.value));
                }
                if marker == 6 && field.value & 1 != 0 {
                    reader.bytes((field.value >> 1) as usize)?;
                }
            }
            _ => return Err(AmfError::Unsupported),
        }
        Ok(field)
    })();
    *input = reader.0;
    result
}

pub struct Amf0Decoder<'a> {
    reader: Reader<'a>,
    refs: amf3::References,
}

impl<'a> Amf0Decoder<'a> {
    pub fn new(buf: &'a [u8]) -> Self {
        Self {
            reader: Reader(buf),
            refs: amf3::References::default(),
        }
    }

    pub fn remaining(&self) -> usize {
        self.reader.0.len()
    }

    /// Skip only the two fixed-size numeric prefixes tolerated by amfLoadLeadingString.
    pub fn load_leading_string(&mut self) -> Result<String, AmfError> {
        for _ in 0..2 {
            if self.reader.0.first() != Some(&0) {
                break;
            }
            self.reader.read::<9>()?;
        }
        match self.reader.0.first() {
            None => Ok(String::new()),
            Some(2) => {
                self.reader.byte()?;
                self.reader.short_string()
            }
            Some(0x11) => {
                self.reader.byte()?;
                self.refs.leading_string(&mut self.reader)
            }
            _ => Err(AmfError::ExpectedString),
        }
    }

    fn read_pairs(&mut self, depth: usize) -> Result<Vec<(String, Amf0Value)>, AmfError> {
        let mut pairs = Vec::new();
        loop {
            let key = self.reader.short_string()?;
            if key.is_empty() {
                return match self.reader.byte()? {
                    9 => Ok(pairs),
                    _ => Err(AmfError::InvalidObjectEnd),
                };
            }
            pairs.push((key, self.read_value(depth)?));
        }
    }

    pub fn decode(&mut self) -> Result<Amf0Value, AmfError> {
        self.read_value(0)
    }

    fn read_value(&mut self, depth: usize) -> Result<Amf0Value, AmfError> {
        use Amf0Value::*;
        Ok(match self.reader.byte()? {
            0x00 => Number(self.reader.number()?),
            0x01 => Boolean(self.reader.byte()? != 0),
            0x02 => String(self.reader.short_string()?),
            0x03 | 0x08 | 0x0a if depth >= MAX_DEPTH => return Err(AmfError::DepthExceeded),
            0x03 => Object(self.read_pairs(depth + 1)?),
            0x05 => Null,
            0x06 => Undefined,
            0x07 => Reference(self.reader.short_len()?),
            0x08 => {
                let count = self.reader.count()?;
                let entries = self.read_pairs(depth + 1)?;
                if entries.len() == count as usize {
                    EcmaArray(entries)
                } else {
                    EcmaArrayWithCount { count, entries }
                }
            }
            0x0a => {
                let count = self.reader.count()? as usize;
                if count > self.remaining() {
                    return Err(AmfError::TooShort);
                }
                let mut items = Vec::new();
                for _ in 0..count {
                    items.push(self.read_value(depth + 1)?);
                }
                StrictArray(items)
            }
            0x0b => Date {
                ms: self.reader.number()?,
                tz: i16::from_be_bytes(self.reader.read()?),
            },
            0x0c => {
                let len = self.reader.count()?;
                LongString(self.reader.string(len as usize)?.into())
            }
            0x11 => Amf3(self.refs.decode(&mut self.reader, depth)?),
            other => return Err(AmfError::UnknownType(other)),
        })
    }
}

/// Emit one AMF0 scalar or the prefix before a string/container. The longest
/// fixed part is a Date (one marker, eight bytes of milliseconds, two of zone).
pub fn encode_prefix(
    out: &mut [u8; 11],
    marker: u8,
    value: usize,
    number: f64,
    timezone: i16,
) -> Result<&[u8], AmfError> {
    out[0] = marker;
    let len = match marker {
        0 | 11 => {
            out[1..9].copy_from_slice(&number.to_be_bytes());
            if marker == 11 {
                out[9..].copy_from_slice(&timezone.to_be_bytes());
                11
            } else {
                9
            }
        }
        1 => {
            out[1] = u8::from(value != 0);
            2
        }
        2 | 7 => {
            let value = u16::try_from(value).map_err(|_| AmfError::LengthOverflow)?;
            out[1..3].copy_from_slice(&value.to_be_bytes());
            3
        }
        3 | 5 | 6 => 1,
        8 | 10 | 12 => {
            let value = u32::try_from(value).map_err(|_| AmfError::LengthOverflow)?;
            out[1..5].copy_from_slice(&value.to_be_bytes());
            5
        }
        9 => {
            out[..3].copy_from_slice(&[0, 0, 9]);
            3
        }
        _ => return Err(AmfError::Unsupported),
    };
    Ok(&out[..len])
}

fn encode_to<'a>(
    out: &mut Vec<u8>,
    value: &'a Amf0Value,
    depth: usize,
    refs: &mut amf3::Encoder<'a>,
) -> Result<(), AmfError> {
    use Amf0Value::*;
    let mut buf = [0; 11];
    match value {
        Number(n) => out.extend_from_slice(encode_prefix(&mut buf, 0, 0, *n, 0)?),
        Boolean(b) => out.extend_from_slice(encode_prefix(&mut buf, 1, usize::from(*b), 0., 0)?),
        String(s) | LongString(s) => {
            let marker = if matches!(value, LongString(_)) || s.len() > u16::MAX as usize {
                12
            } else {
                2
            };
            out.extend_from_slice(encode_prefix(&mut buf, marker, s.len(), 0., 0)?);
            out.extend_from_slice(s.as_bytes());
        }
        Object(_) | EcmaArray(_) | EcmaArrayWithCount { .. } | StrictArray(_)
            if depth >= MAX_DEPTH =>
        {
            return Err(AmfError::DepthExceeded)
        }
        Object(pairs) | EcmaArray(pairs) | EcmaArrayWithCount { entries: pairs, .. } => {
            if matches!(value, Object(_)) {
                out.push(3);
            } else {
                let count = if let EcmaArrayWithCount { count, .. } = value {
                    *count as usize
                } else {
                    pairs.len()
                };
                out.extend_from_slice(encode_prefix(&mut buf, 8, count, 0., 0)?);
            }
            for (key, item) in pairs {
                if key.is_empty() {
                    return Err(AmfError::InvalidObjectEnd);
                }
                out.extend_from_slice(&encode_prefix(&mut buf, 2, key.len(), 0., 0)?[1..]);
                out.extend_from_slice(key.as_bytes());
                encode_to(out, item, depth + 1, refs)?;
            }
            out.extend_from_slice(encode_prefix(&mut buf, 9, 0, 0., 0)?);
        }
        Null => out.push(5),
        Undefined => out.push(6),
        Reference(index) => {
            out.extend_from_slice(encode_prefix(&mut buf, 7, *index as usize, 0., 0)?)
        }
        StrictArray(items) => {
            out.extend_from_slice(encode_prefix(&mut buf, 10, items.len(), 0., 0)?);
            for item in items {
                encode_to(out, item, depth + 1, refs)?;
            }
        }
        Date { ms, tz } => out.extend_from_slice(encode_prefix(&mut buf, 11, 0, *ms, *tz)?),
        Amf3(v) => {
            out.push(0x11);
            refs.encode(out, v, depth)?;
        }
    }
    Ok(())
}

pub fn try_encode(value: &Amf0Value) -> Result<Vec<u8>, AmfError> {
    let mut out = Vec::new();
    encode_to(&mut out, value, 0, &mut amf3::Encoder::default())?;
    Ok(out)
}

/// For values with validated field lengths and nesting. Use try_encode for untrusted input.
pub fn encode(value: &Amf0Value) -> Vec<u8> {
    try_encode(value).expect("value cannot be encoded as AMF0")
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::string::ToString;

    // tests/test_amf.cpp: make_nested_container, accepts_nesting_limit, rejects_excessive_nesting.
    #[test]
    fn cpp_container_nesting() {
        for prefix in [
            &b"\x03\0\x01x"[..],
            b"\x08\0\0\0\x01\0\x01x",
            b"\x0a\0\0\0\x01",
        ] {
            for depth in [64, 65] {
                let mut wire = prefix.repeat(depth);
                wire.push(5);
                if prefix[0] != 10 {
                    wire.extend(b"\0\0\x09".repeat(depth));
                }
                let mut decoder = Amf0Decoder::new(&wire);
                let result = decoder.decode();
                if depth == 64 {
                    assert_eq!(encode(&result.unwrap()), wire);
                    assert_eq!(decoder.remaining(), 0);
                } else {
                    assert_eq!(result, Err(AmfError::DepthExceeded));
                }
            }
        }
    }

    #[test]
    fn cpp_metadata_prefixes() {
        let metadata = b"\x02\0\x0aonMetaData";
        for count in 0..=2 {
            let mut raw = vec![0; 9 * count];
            raw.extend_from_slice(metadata);
            let mut decoder = Amf0Decoder::new(&raw);
            assert_eq!(decoder.load_leading_string().unwrap(), "onMetaData");
            assert_eq!(decoder.remaining(), 0);
            let mut decoder = Amf0Decoder::new(&raw);
            let mut encoded = Vec::new();
            while decoder.remaining() > 0 {
                encoded.extend(encode(&decoder.decode().unwrap()));
            }
            assert_eq!(encoded, raw);
        }
        for prefix in [&b"\x0a\0\0\0\x01\x05"[..], &[0; 27]] {
            let raw = [prefix, metadata].concat();
            let mut decoder = Amf0Decoder::new(&raw);
            assert_eq!(decoder.load_leading_string(), Err(AmfError::ExpectedString));
            assert_eq!(
                decoder.remaining(),
                metadata.len() + if prefix[0] == 10 { 6 } else { 9 }
            );
        }
        let mut switched = Amf0Decoder::new(b"\x11\x06\x15onMetaData");
        assert_eq!(switched.load_leading_string().unwrap(), "onMetaData");
        assert_eq!(switched.remaining(), 0);
        assert_eq!(
            Amf0Decoder::new(&[0]).load_leading_string(),
            Err(AmfError::TooShort)
        );
    }

    #[test]
    fn wire_lengths_references_and_dates() {
        for wire in [
            &b"\x03\0\x01x\x07\0\0\0\0\x09"[..],
            b"\x08\0\0\0\0\0\x01x\x05\0\0\x09",
            b"\x0b\x3f\xf0\0\0\0\0\0\0\xff\xc4",
            b"\x02\0\0",
        ] {
            for n in 0..wire.len() {
                assert_eq!(
                    Amf0Decoder::new(&wire[..n]).decode(),
                    Err(AmfError::TooShort)
                );
            }
            assert_eq!(encode(&Amf0Decoder::new(wire).decode().unwrap()), wire);
        }
        let value = "x".repeat(65536);
        let wire = encode(&Amf0Value::String(value.clone()));
        assert_eq!(&wire[..5], &[12, 0, 1, 0, 0]);
        assert_eq!(
            Amf0Decoder::new(&wire).decode(),
            Ok(Amf0Value::LongString(value.clone()))
        );
        let object = Amf0Value::Object(vec![(value, Amf0Value::Null)]);
        assert_eq!(try_encode(&object), Err(AmfError::LengthOverflow));
    }

    #[test]
    fn malformed_strings_arrays_and_object_end() {
        for marker in [10, 12] {
            let wire = [marker, 255, 255, 255, 255];
            assert_eq!(Amf0Decoder::new(&wire).decode(), Err(AmfError::TooShort));
        }
        assert_eq!(
            Amf0Decoder::new(&[2, 0, 1, 255]).decode(),
            Err(AmfError::InvalidString)
        );
        assert_eq!(
            Amf0Decoder::new(&[3, 0, 0, 5]).decode(),
            Err(AmfError::InvalidObjectEnd)
        );
        assert_eq!(
            Amf0Decoder::new(&[17, 10]).decode(),
            Err(AmfError::Unsupported)
        );
    }

    #[test]
    fn long_string_and_switched_amf3_wire() {
        for wire in [&b"\x0c\0\0\0\x01x"[..], b"\x11\x06\x15onMetaData"] {
            assert_eq!(encode(&Amf0Decoder::new(wire).decode().unwrap()), wire);
        }
    }

    fn roundtrip(val: Amf0Value) {
        let bytes = encode(&val);
        let back = Amf0Decoder::new(&bytes).decode().unwrap();
        assert_eq!(back, val);
    }

    #[test]
    fn number_roundtrip() {
        roundtrip(Amf0Value::Number(123.456_789));
    }

    #[test]
    fn boolean_roundtrip() {
        roundtrip(Amf0Value::Boolean(true));
        roundtrip(Amf0Value::Boolean(false));
    }

    #[test]
    fn string_roundtrip_utf8() {
        roundtrip(Amf0Value::String("hello 世界".to_string()));
    }

    #[test]
    fn object_nested_roundtrip() {
        let inner = Amf0Value::Object(vec![
            ("x".to_string(), Amf0Value::Number(1.0)),
            ("y".to_string(), Amf0Value::Boolean(false)),
        ]);
        roundtrip(Amf0Value::Object(vec![
            ("key".to_string(), Amf0Value::String("val".to_string())),
            ("nested".to_string(), inner),
        ]));
    }

    #[test]
    fn multiple_sequential_values() {
        // RTMP connect 命令：String "connect" + Number 1.0 + Object
        let values = vec![
            Amf0Value::String("connect".to_string()),
            Amf0Value::Number(1.0),
            Amf0Value::Object(vec![(
                "app".to_string(),
                Amf0Value::String("live".to_string()),
            )]),
        ];
        let bytes: Vec<u8> = values.iter().flat_map(encode).collect();
        let mut dec = Amf0Decoder::new(&bytes);
        for expected in &values {
            assert_eq!(dec.decode().unwrap(), *expected);
        }
        assert_eq!(dec.remaining(), 0);
    }

    #[test]
    fn ecma_array_roundtrip() {
        roundtrip(Amf0Value::EcmaArray(vec![
            ("width".to_string(), Amf0Value::Number(1920.0)),
            ("height".to_string(), Amf0Value::Number(1080.0)),
        ]));
    }

    #[test]
    fn strict_array_roundtrip() {
        roundtrip(Amf0Value::StrictArray(vec![
            Amf0Value::Number(1.0),
            Amf0Value::Null,
            Amf0Value::Boolean(true),
        ]));
    }

    #[test]
    fn null_undefined_date() {
        roundtrip(Amf0Value::Null);
        roundtrip(Amf0Value::Undefined);
        roundtrip(Amf0Value::Date {
            ms: 1_000_000.0,
            tz: 0,
        });
    }
}

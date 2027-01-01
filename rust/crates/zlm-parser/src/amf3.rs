//! AMF3 scalars and associative/dense arrays. A decoder owns one reference scope.

use crate::amf::{AmfError, Reader, MAX_DEPTH};
use alloc::{collections::BTreeMap, string::String, sync::Arc, vec::Vec};

#[derive(Debug, Clone, PartialEq)]
pub enum Amf3Value {
    Undefined,
    Null,
    Boolean(bool),
    Integer(i32),
    Double(f64),
    String(Arc<str>),
    Array {
        associative: Vec<(Arc<str>, Amf3Value)>,
        dense: Vec<Amf3Value>,
    },
    /// Preserve shared or cyclic arrays without recursively expanding them.
    ArrayReference(u32),
}

pub(crate) fn read_u29(reader: &mut Reader<'_>) -> Result<u32, AmfError> {
    let mut value = 0;
    for _ in 0..3 {
        let byte = reader.byte()?;
        value = (value << 7) | u32::from(byte & 0x7f);
        if byte < 0x80 {
            return Ok(value);
        }
    }
    Ok((value << 8) | u32::from(reader.byte()?))
}

pub(crate) fn signed_u29(value: u32) -> i32 {
    ((value << 3) as i32) >> 3
}

#[derive(Default)]
pub(crate) struct References {
    strings: Vec<Arc<str>>,
    arrays: usize,
}

impl References {
    fn string(&mut self, reader: &mut Reader<'_>) -> Result<Arc<str>, AmfError> {
        let header = read_u29(reader)?;
        let length_or_index = (header >> 1) as usize;
        if header & 1 == 0 {
            return self
                .strings
                .get(length_or_index)
                .cloned()
                .ok_or(AmfError::InvalidReference);
        }
        let text: Arc<str> = reader.string(length_or_index)?.into();
        if !text.is_empty() {
            self.strings.push(text.clone());
        }
        Ok(text)
    }

    pub(crate) fn leading_string(&mut self, reader: &mut Reader<'_>) -> Result<String, AmfError> {
        if reader.byte()? != 6 {
            return Err(AmfError::ExpectedString);
        }
        Ok(self.string(reader)?.as_ref().into())
    }

    pub(crate) fn decode(
        &mut self,
        reader: &mut Reader<'_>,
        depth: usize,
    ) -> Result<Amf3Value, AmfError> {
        use Amf3Value::*;
        Ok(match reader.byte()? {
            0 => Undefined,
            1 => Null,
            2 => Boolean(false),
            3 => Boolean(true),
            4 => Integer(signed_u29(read_u29(reader)?)),
            5 => Double(reader.number()?),
            6 => String(self.string(reader)?),
            9 => {
                let header = read_u29(reader)?;
                let count = header >> 1;
                if header & 1 == 0 {
                    if count as usize >= self.arrays {
                        return Err(AmfError::InvalidReference);
                    }
                    return Ok(ArrayReference(count));
                }
                if depth >= MAX_DEPTH {
                    return Err(AmfError::DepthExceeded);
                }
                self.arrays += 1;
                let mut associative = Vec::new();
                loop {
                    let key = self.string(reader)?;
                    if key.is_empty() {
                        break;
                    }
                    associative.push((key, self.decode(reader, depth + 1)?));
                }
                if count as usize > reader.0.len() {
                    return Err(AmfError::TooShort);
                }
                let mut dense = Vec::new();
                for _ in 0..count {
                    dense.push(self.decode(reader, depth + 1)?);
                }
                Array { associative, dense }
            }
            _ => return Err(AmfError::Unsupported),
        })
    }
}

pub struct Amf3Decoder<'a> {
    reader: Reader<'a>,
    refs: References,
}

impl<'a> Amf3Decoder<'a> {
    pub fn new(buf: &'a [u8]) -> Self {
        Self {
            reader: Reader(buf),
            refs: References::default(),
        }
    }

    pub fn remaining(&self) -> usize {
        self.reader.0.len()
    }

    pub fn decode(&mut self) -> Result<Amf3Value, AmfError> {
        self.refs.decode(&mut self.reader, 0)
    }

    pub fn load_leading_string(&mut self) -> Result<String, AmfError> {
        if self.remaining() == 0 {
            return Ok(String::new());
        }
        self.refs.leading_string(&mut self.reader)
    }
}

fn write_u29(out: &mut Vec<u8>, value: u32) {
    let continuation = |shift: u32| ((value >> shift) as u8) | 0x80;
    if value >= 1 << 21 {
        // In the four-byte form the last byte contributes all eight bits.
        out.extend_from_slice(&[continuation(22), continuation(15), continuation(8)]);
    } else {
        if value >= 1 << 14 {
            out.push(continuation(14));
        }
        if value >= 1 << 7 {
            out.push(continuation(7));
        }
    }
    out.push(value as u8 & if value >= 1 << 21 { 0xff } else { 0x7f });
}

fn inline_header(len: usize) -> Result<u32, AmfError> {
    if len >= 1 << 28 {
        return Err(AmfError::LengthOverflow);
    }
    Ok((len as u32) << 1 | 1)
}

#[derive(Default)]
pub(crate) struct Encoder<'a> {
    strings: BTreeMap<&'a str, u32>,
    arrays: usize,
}

impl<'a> Encoder<'a> {
    fn string(&mut self, out: &mut Vec<u8>, text: &'a str) -> Result<(), AmfError> {
        if let Some(index) = self.strings.get(text) {
            write_u29(out, index << 1);
            return Ok(());
        }
        write_u29(out, inline_header(text.len())?);
        out.extend_from_slice(text.as_bytes());
        if !text.is_empty() && self.strings.len() < 1 << 28 {
            self.strings.insert(text, self.strings.len() as u32);
        }
        Ok(())
    }

    pub(crate) fn encode(
        &mut self,
        out: &mut Vec<u8>,
        value: &'a Amf3Value,
        depth: usize,
    ) -> Result<(), AmfError> {
        use Amf3Value::*;
        match value {
            Undefined => out.push(0),
            Null => out.push(1),
            Boolean(b) => out.push(2 + u8::from(*b)),
            Integer(n) => {
                if !(-(1 << 28)..1 << 28).contains(n) {
                    return Err(AmfError::IntegerOutOfRange);
                }
                out.push(4);
                write_u29(out, *n as u32 & 0x1fff_ffff);
            }
            Double(n) => {
                out.push(5);
                out.extend_from_slice(&n.to_be_bytes());
            }
            String(s) => {
                out.push(6);
                self.string(out, s)?;
            }
            Array { associative, dense } => {
                if depth >= MAX_DEPTH {
                    return Err(AmfError::DepthExceeded);
                }
                out.push(9);
                write_u29(out, inline_header(dense.len())?);
                self.arrays += 1;
                for (key, item) in associative {
                    if key.is_empty() {
                        return Err(AmfError::InvalidString);
                    }
                    self.string(out, key)?;
                    self.encode(out, item, depth + 1)?;
                }
                out.push(1);
                for item in dense {
                    self.encode(out, item, depth + 1)?;
                }
            }
            ArrayReference(index) => {
                if *index >= 1 << 28 || *index as usize >= self.arrays {
                    return Err(AmfError::InvalidReference);
                }
                out.push(9);
                write_u29(out, index << 1);
            }
        }
        Ok(())
    }
}

pub fn encode(value: &Amf3Value) -> Result<Vec<u8>, AmfError> {
    let mut out = Vec::new();
    Encoder::default().encode(&mut out, value, 0)?;
    Ok(out)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn signed_u29_widths_and_bounds() {
        for (n, bytes) in [
            (0, &b"\x00"[..]),
            (127, b"\x7f"),
            (128, b"\x81\x00"),
            (0x3fff, b"\xff\x7f"),
            (0x4000, b"\x81\x80\x00"),
            (0x1f_ffff, b"\xff\xff\x7f"),
            (0x20_0000, b"\x80\xc0\x80\x00"),
            (0x0fff_ffff, b"\xbf\xff\xff\xff"),
            (-0x1000_0000, b"\xc0\x80\x80\x00"),
            (-1, b"\xff\xff\xff\xff"),
        ] {
            let mut wire = vec![4];
            wire.extend_from_slice(bytes);
            let v = Amf3Value::Integer(n);
            assert_eq!(Amf3Decoder::new(&wire).decode(), Ok(v.clone()));
            assert_eq!(encode(&v), Ok(wire));
        }
        for n in [-0x1000_0001, 0x1000_0000] {
            assert_eq!(
                encode(&Amf3Value::Integer(n)),
                Err(AmfError::IntegerOutOfRange)
            );
        }
    }

    #[test]
    fn cpp_string_and_reference_scope() {
        let raw = b"\x06\x15onMetaData";
        assert_eq!(
            Amf3Decoder::new(raw).load_leading_string().unwrap(),
            "onMetaData"
        );
        let mut decoder = Amf3Decoder::new(b"\x06\x15onMetaData\x06\x01\x06\x00");
        let metadata = decoder.decode().unwrap();
        assert_eq!(metadata, Amf3Value::String("onMetaData".into()));
        assert_eq!(encode(&metadata).unwrap(), raw);
        assert_eq!(decoder.decode().unwrap(), Amf3Value::String("".into()));
        assert_eq!(decoder.decode().unwrap(), metadata);
        assert_eq!(decoder.remaining(), 0);
    }

    #[test]
    fn mixed_array_double_and_self_reference() {
        let wire = b"\x09\x07\x03x\x04\x7f\x01\x06\x00\x05\x3f\xf8\0\0\0\0\0\0\x09\x00";
        let expected = Amf3Value::Array {
            associative: vec![("x".into(), Amf3Value::Integer(127))],
            dense: vec![
                Amf3Value::String("x".into()),
                Amf3Value::Double(1.5),
                Amf3Value::ArrayReference(0),
            ],
        };
        for n in 0..wire.len() {
            assert_eq!(
                Amf3Decoder::new(&wire[..n]).decode(),
                Err(AmfError::TooShort)
            );
        }
        assert_eq!(Amf3Decoder::new(wire).decode(), Ok(expected.clone()));
        assert_eq!(encode(&expected).unwrap(), wire);
    }

    #[test]
    fn malformed_and_unsupported_values() {
        for marker in [7, 8, 10, 11, 12] {
            assert_eq!(
                Amf3Decoder::new(&[marker]).decode(),
                Err(AmfError::Unsupported)
            );
        }
        for marker in [6, 9] {
            assert_eq!(
                Amf3Decoder::new(&[marker, 0]).decode(),
                Err(AmfError::InvalidReference)
            );
        }
        assert_eq!(
            Amf3Decoder::new(&[6, 3, 0xff]).decode(),
            Err(AmfError::InvalidString)
        );
        for wire in [&[4, 0x80, 0x80, 0x80][..], &[9, 255, 255, 255, 255, 1]] {
            assert_eq!(Amf3Decoder::new(wire).decode(), Err(AmfError::TooShort));
        }
        let mut nested = [9, 3, 1].repeat(MAX_DEPTH + 1);
        nested.push(1);
        assert_eq!(
            Amf3Decoder::new(&nested).decode(),
            Err(AmfError::DepthExceeded)
        );
    }
}

//! 解析错误类型。约定：所有校验只在 `parse` 边界做一次，内部直接信任。

use core::fmt;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Error {
    TooShort { need: usize, got: usize },
    InvalidVersion(u8),
    UnknownRtcpType(u8),
    InvalidRtcpLength,
    InvalidPadding { pad: usize, len: usize },
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Error::TooShort { need, got } => {
                write!(f, "packet too short: need {need} bytes, got {got}")
            }
            Error::InvalidVersion(v) => write!(f, "invalid RTP/RTCP version: {v}"),
            Error::UnknownRtcpType(t) => write!(f, "unknown RTCP packet type: {t}"),
            Error::InvalidRtcpLength => write!(f, "RTCP declared length exceeds input"),
            Error::InvalidPadding { pad, len } => {
                write!(f, "invalid padding count {pad} for packet of {len} bytes")
            }
        }
    }
}

impl core::error::Error for Error {}

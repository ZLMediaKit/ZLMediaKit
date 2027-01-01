//! zlm-rtp：ZLMediaKit 渐进式 Rust 迁移的第一阶段实现。
//!
//! 覆盖源仓库三块纯逻辑代码：
//! - `src/Rtsp/Rtsp.h` 中的 `RtpHeader` 二进制布局 -> [`rtp`]
//! - `src/Rtcp/Rtcp.h` 中的 `RtcpHeader` 与复合包拆分 -> [`rtcp`]
//! - `src/Rtsp/RtpReceiver.h` 中的 `PacketSortor` 乱序缓冲 -> [`sorter`]
//!
//! 本 crate 不含任何 unsafe、外部依赖与异步运行时，可独立编译并通过
//! FFI 嵌回 ZLMediaKit 主进程。

#![no_std]
#![forbid(unsafe_code)]

#[macro_use]
extern crate alloc;
#[cfg(test)]
extern crate std;

pub mod error;
pub mod rtcp;
pub mod rtcp_context;
pub mod rtcp_fci;
pub mod rtp;
pub mod sorter;
pub mod stamp;

pub use error::Error;
pub use rtcp::{RtcpHeader, RtcpPacket, RtcpType};
pub use rtp::{RtpHeader, RtpPacket, RtpPacketOwned};
pub use sorter::PacketSorter;

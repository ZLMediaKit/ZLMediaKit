//! zlm-ts：MPEG-TS 封装与 HLS 分片（阶段 4）。
//!
//! - `ts`：PAT/PMT/PES 打包，188 字节 TS 包，CRC32（MPEG 多项式）
//! - `hls`：按 IDR 对齐的切片控制与 M3U8 生成

#![forbid(unsafe_code)]

pub mod hls;
pub mod ts;

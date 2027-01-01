//! zlm-parser：协议解析层（阶段 3）。
//!
//! - `http`：增量 HTTP 报文拆分（对应 `src/Http/HttpRequestSplitter`）
//! - `amf`、`amf3`：AMF0 和 AMF3 编解码（对应 `src/Rtmp/amf.h`）
//! - `rtmp`：按 chunk stream 解析 RTMP 分块头
//! - `sdp`：SDP 解析（对应 `webrtc/Sdp.h`）
//! - `url`：URL 路径与组件编解码（对应 `src/Common/strCoding.cpp`）

#![no_std]
#![forbid(unsafe_code)]

#[macro_use]
extern crate alloc;
#[cfg(test)]
extern crate std;

pub mod amf;
pub mod amf3;
pub mod http;
pub mod rtmp;
pub mod sdp;
pub mod url;

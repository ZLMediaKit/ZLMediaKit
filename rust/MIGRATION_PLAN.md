# ZLMRust 渐进式迁移计划

## 2027-01-01 验收记录

以下为 2027-01-01 第二轮集成验收，接入范围扩展到 RTP 校验与序号窗口、RTCP 统计与反馈、Stamp/DtsGenerator、音视频 RTP 载荷编解包（H.264/H.265/AAC/Opus/G711/MP3/MP2A/MP2V/JPEG/VP8/VP9/AV1 及 CommonRtp）、HTTP/RTSP 行解析、URL 编解码、SDP、RTMP chunk 头与 AMF0/AMF3、MPEG-TS 封装和 HLS 分片与播放列表渲染；C++ 继续持有包与帧、缓存、事件回调、文件 I/O 和跨轨同步，PS、Rust 不支持的 TS 组合与 DASH 走原实现。上游基线为 `5f77a5eb`，macOS arm64，Rust 1.99.1。`ENABLE_RUST_PARSER` 默认关闭，源码随主仓库 `rust/` 提供。

| 检查 | 结果 | 证据与限制 |
|---|---|---|
| Rust workspace | PASS | Debug、Release 各 277 项通过，无忽略；fmt、全目标 Clippy（-D warnings）、Release 构建、cargo deny 全通过。另以 `-Zsanitizer=address` + LSan 全量跑通 277 项，含 HLS 10,001 段滑窗有界性。仅 workspace 内部依赖。 |
| 媒体对照 | PASS（实测样本） | C++ 与 Rust 比较 H.264 参数集插入、完整 RTP 包、临界 MTU、HLS 分片时长与 M3U8 全文；`tests/test_rust_*` 共 9 个对照程序进入 CTest。FFmpeg 回环采集 225 个 RTP 包（含 STAP-A、FU-A、seq 回绕），Release 与 ASan 下 111 个 Annex B 帧与 OFF 构建逐字节一致；`test_rtp_pcap --h264-frames` 提供离线回放入口。HLS 实录在 OFF/ON/ASan 三种构建下段数、EXTINF、PROGRAM-DATE-TIME 与 ffprobe 包计数一致。上游 pcap 程序不含固定抓包；本组样本为自生成流，不代表现场 pcap。 |
| 5.1 / 5.2 | PASS | 上游基线 39、开关 OFF 39、ON 51、ASan ON 46 项 CTest 通过（白名单新增 test_vp9_rtp、test_rtcp_nack、test_hls_program_date_time，均实测通过）；7 个 C 示例在回环沙箱内全部通过（含 FFmpeg 播放器），Go 原测试 3 项通过，含 300 秒服务测试。 |
| 5.3 | N/A | 未发现独立的 Python SDK 测试套件；Python 插件需要 pybind11（子模块未初始化），不在本次范围内。 |
| 5.5-WebRTC | PASS | 安装 libsrtp2 后以 ENABLE_WEBRTC=ON 构建，39/39 CTest 通过，含 test_webrtc_regression 和 test_webrtc_username_bounds。 |
| 5.4 | PASS | 判据为「CPU 与内存相对基线不得劣化超过 5%，改善不设下限」（见下）。第二轮集成后两轮 CPU 相对偏差 -0.40% / -0.19%，平均 RSS +0.85% / +0.33%，全部在阈值内。未由单机结果推断迁移加速比。 |
| 5.5 | PASS（本机） | ASan ON 46 个 CTest 通过；另跑 64 路 RTSP 与 64 路 HTTP-FLV 75 秒无 ASan 报错。基线与混合版在 ASan 与 jemalloc 同启时均出现释放错误，ASan 验证使用系统分配器。曾出现 `test_player_proxy_multi_track` container-overflow，在纯 C++ 基线同样复现，根因为 ZLToolKit/mk_api 未随主库统一插桩；已改用 `add_compile_options` 全局插桩，混合版连跑 5 次 PASS。 |
| 5.6 | PASS | cbindgen --verify 通过，clang-format 后用 C11 与 C++11 对照手写与生成声明；84 个函数、1 个回调类型逐项一致，首批 24 个旧签名未变；`nm` 确认静态库导出与头文件一致。基线、OFF、ON、ASan 四种构建 `libmk_api` 的 372 个 mk_* 导出名完全一致。C++ SDK 安装新增 `ZLMFeatures.h`、`zlm_ffi.h` 与 `libzlm_ffi.a`，ON/OFF 两套安装均通过外部消费者编译链接（AMF 解码 + RTP 校验）与运行。 |
| 5.7 | PASS | cargo deny check 的 advisories、bans、licenses、sources 均通过，RustSec 快照 2c08579b（2026-12-31）。 |

每轮同时运行两组服务，每组各 1,000 路 RTSP 和 1,000 路 HTTP-FLV。源为同一段 128×72、10 fps、目标约 70 kbps 的 H.264 测试视频。每组 360 次采样，协议读者数最小值均为 1,000。CPU 按进程累计 CPU 秒数除以墙钟秒数计算，RSS 为采样均值。脚本：`tools/compare-streams.cjs`。

首轮（首版集成，仅 RTP 接入）期间另有编译任务，CPU -7.26% / -8.57%、RSS -0.08% / +0.19%，仅作历史记录。下表为第二轮集成（全部纯计算路径接入 Rust）后的复测，两轮均使用固定的服务端二进制：

| 轮次 | 满载秒数 | CPU 基线 / 混合 | CPU 相对偏差 | RSS 基线 / 混合（KiB） | RSS 相对偏差 |
|---|---:|---:|---:|---:|---:|
| 1 | 1800.36 | 35.77% / 35.63% | -0.40% | 27916 / 28153 | +0.85% |
| 2 | 1804.99 | 34.44% / 34.38% | -0.19% | 34084 / 34196 | +0.33% |

两轮混合版均与同批基线二进制对照，读者数全程维持 1,000，采样无中断；压测路径覆盖 RTP 校验/排序、RTCP 统计、音视频载荷编解包、TS 封装与 HLS 渲染。

---

> 基于 ZLMediaKit commit `5f77a5eb`（2026-12）代码调研结果编写。
> 总规模：约 10 万行 C/C++，353 个源文件；Rust 侧仅迁移纯计算边界，不迁移网络层。

---

## 一、总体策略与永久边界

### 迁移原则

| 原则 | 说明 |
|---|---|
| 只迁移纯计算层 | 无网络 I/O、无事件循环依赖的模块 |
| 借用式 API 优先 | 返回 `&[u8]` 切片，不做无谓拷贝 |
| 边界校验唯一化 | 只在 `parse` 入口做一次；内部不重复检查 |
| 无外部依赖为首要约束 | 阶段 0–3 的 crate `cargo tree` 为空，确保可交叉编译 |
| FFI 渐进 | 最后一个阶段才导出 C ABI，不提前破坏契约 |

### 永久保留 C++（不迁移）

| 模块 | 原因 |
|---|---|
| **ZLToolKit**（EventPoller / TcpSession / 线程池） | 整个业务层的 async 骨架，替换等价于全量重写；风险极高 |
| **WebRTC 子系统**（ICE/DTLS/SRTP/SCTP，`webrtc/` 19k 行） | 自研实现，依赖 libsrtp2 + OpenSSL + libsctp；webrtc-rs 生产成熟度不足 |
| **src/Codec/Transcode**（FFmpeg 转码封装） | unsafe 包裹收益为负；libavcodec ABI 不稳定 |
| **SRT 传输层**（`srt/SrtTransport.cpp` 等） | 依赖 OpenSSL AES-CTR；待 srt-rs 生态成熟后再评估 |
| **src/Rtp/RtpServer / RtspSession / HttpSession / RtmpSession** | 网络会话状态机，强耦合 ZLToolKit |
| **GB28181 / PSDecoder**（`src/Rtp/` 288 行） | 依赖 media-server 纯 C 库，`bindgen` 包裹成本低于重写 |

---

## 二、阶段概览

```
阶段 0  [已完成]  zlm-rtp v0.1 ─── RTP/RTCP 头解析 + PacketSorter
阶段 1            zlm-rtp v0.2 ─── RTCP 统计层（RtcpContext + FCI + Stamp）
阶段 2            zlm-codec    ─── ext-codec RTP 打包 / 解包（无编解码）
阶段 3            zlm-parser   ─── HTTP / RTMP-AMF / SDP 无状态解析
阶段 4            zlm-ts       ─── HLS 分片 + MPEG-TS 封装
阶段 5            zlm-ffi      ─── C ABI 导出 + 集成验证（合并门禁）
```

---

## 三、各阶段详细计划

---

### 阶段 0 · 已完成 ✅

**crate：** `zlm-rtp v0.1`

**迁移源文件：**

| Rust 模块 | C++ 对应 |
|---|---|
| `src/rtp.rs` | `src/Rtsp/Rtsp.h` → `RtpHeader`（`#pragma pack`） |
| `src/rtcp.rs` | `src/Rtcp/Rtcp.h` → `RtcpHeader` + `RTCP_PT_MAP` |
| `src/sorter.rs` | `src/Rtsp/RtpReceiver.h` → `PacketSortor<T, uint16_t>` |

**验收结果：** `cargo test` 13 项全部通过。外部依赖为零。

---

### 阶段 1 · RTCP 统计层

**目标：** 实现 RTCP 收发统计、丢包计算、RTT 测量和 FCI（反馈控制信息）序列化，使 zlm-rtp 具备完整的 RTCP 状态机能力。

**迁移源文件：**

| Rust 模块 | C++ 对应 | 行数 |
|---|---|---|
| `src/rtcp_context.rs` | `src/Rtcp/RtcpContext.h/.cpp` | ~600 |
| `src/rtcp_fci.rs` | `src/Rtcp/RtcpFCI.h/.cpp` | ~800 |
| `src/stamp.rs` | `src/Common/Stamp.h/.cpp`（DeltaStamp / Stamp / DtsGenerator） | ~500 |

**实现要点：**

1. `RtcpContextForRecv`：追踪 `expected_packets`（`seq_cycles * 65536 + last_seq`）、`received_packets`，实现 `create_rtcp_rr()` 返回序列化的 Receiver Report。
2. `RtcpContextForSend`：记录发出包数 / 字节数，解析对端 SR 中的 NTP 时间戳，计算 RTT（`delay_since_last_sr` 字段）。
3. `FCI_NACK`：`pid`（16 bit）+ `blp`（16 bit 位图），实现 `encode()` / `decode()`。
4. `FCI_PLI` / `FCI_FIR`：固定格式序列化。
5. `FCI_REMB`：SSRC 列表 + 比特率（指数编码），解析与构建。
6. `Stamp`：DTS/PTS 修正（防回绕 + 防跳变），`revise()` 核心逻辑用 `i64` 避免溢出。
7. `DtsGenerator`：从 B 帧 PTS 恢复 DTS，使用滑动窗口排序（对齐 `_dts_pts_offset` 逻辑）。

**外部依赖：** 零。

**规模估算：** 约 1,500 有效行 + 400 行测试。

**验收条件（全部 PASS 才算完成）：**

| # | 条件 | 验证命令 / 方法 |
|---|---|---|
| 1.1 | `cargo test -p zlm-rtp` 全绿，包含：NACK BLP 编解码往返、REMB 比特率精度（误差 < 1 kbps）、RTT 计算（误差 ≤ 0.5 ms） | `cargo test` |
| 1.2 | 从 `tests/test_rtcp_nack.cpp` 和 `tests/test_rtcp_sdes_bounds.cpp` 提取的原始字节向量，Rust 解析结果与 C++ 一致（字段级对比） | 手工提取向量写入 Rust 测试 |
| 1.3 | `DtsGenerator` 对 `tests/test_dts_generator.cpp` 中所有测试向量的 DTS 输出，与 C++ 实现值完全相同 | 同上 |
| 1.4 | `cargo clippy -- -D warnings` 无 warning | CI |

---

### 阶段 2 · ext-codec RTP 打包层

**目标：** 实现 `ext-codec/` 下所有编解码器的 RTP 打包（Encoder）与解包（Decoder），不涉及实际编解码运算（不依赖 libavcodec）。

**迁移源文件：**

| Rust 模块 | C++ 对应文件 | 优先级 |
|---|---|---|
| `codec/frame.rs` | `src/Extension/Frame.h` → CodecId / TrackType / Frame | P0 |
| `codec/track.rs` | `src/Extension/Track.h` → Track / CodecInfo | P0 |
| `codec/h264/` | `ext-codec/H264Rtp.h/.cpp` | P0 |
| `codec/h265/` | `ext-codec/H265Rtp.h/.cpp` | P0 |
| `codec/aac/` | `ext-codec/AACRtp.h/.cpp` | P1 |
| `codec/opus/` | `ext-codec/OpusRtp.h` (预测较简单) | P1 |
| `codec/g711/` | `ext-codec/G711Rtp.h/.cpp` | P1 |
| `codec/vp8/` `codec/vp9/` | `ext-codec/VP8Rtp.h`, `VP9Rtp.h` | P2 |
| `codec/av1/` | `ext-codec/AV1Rtp.h/.cpp` | P2 |
| `codec/mp3/` `codec/mp2v/` 等 | 剩余 9 个编解码器 | P3 |

**总 C++ 源文件数：** 29 个 `.h`，29 个 `.cpp`，约 10,000 行。

**实现要点：**

- H.264 Encoder：分片模式 Single NALU（≤MTU）→ 直接封装；大帧 → FU-A 分片（`fu_indicator` + `fu_header`）；SPS/PPS → STAP-A。
- H.264 Decoder：识别 FU-A（`0x1C`）重组、STAP-A（`0x18`）拆分，输出完整 NAL 流。
- H.265 Encoder/Decoder：AP（Aggregation Packet）和 FU（Fragmentation Unit），RFC 7798。
- AAC RTP：MPEG-4 Generic mode，AU-Header-Section（`sizelength=13;indexlength=3`）。
- 所有 Encoder 接受 `payload: &[u8]` + `pts: u64` + `mtu: usize`，返回 `Vec<RtpPacket>`.
- 所有 Decoder 接受 `RtpPacket`，通过回调 `fn(Frame)` 输出帧（无异步）。

**外部依赖：** 零。

**规模估算：** 约 5,000 有效行 + 1,500 行测试。

**验收条件：**

| # | 条件 | 验证方法 |
|---|---|---|
| 2.1 | H.264 Encoder：给定一组 SPS/PPS/IDR NAL，输出 RTP 包序列（payload、marker bit）与 C++ `H264RtpEncoder` 字节对齐 | 从 `tests/test_rtp_encoder_safety.cpp` 提取向量 |
| 2.2 | H.264 Decoder：给定 FU-A 分片序列，重组结果与原始 NAL 完全一致 | 单元测试，分别测试跨 MTU 和单包情况 |
| 2.3 | H.265、AAC、Opus：同 2.1 / 2.2 | 同上，各增加 ≥ 5 个测试向量 |
| 2.4 | `tests/test_rtp_pcap.cpp` 中的 pcap 测试向量，Rust 解包后 frame 内容与 C++ 一致 | 提取 pcap 字节到 Rust 测试 |
| 2.5 | MTU 边界：1500 字节帧被正确分片，重组后无字节丢失 | 属性测试（proptest 或手工参数化） |
| 2.6 | `cargo test -p zlm-codec` 全绿；`cargo clippy -p zlm-codec -- -D warnings` 无 warning | CI |

---

### 阶段 3 · 无状态协议解析层

**目标：** 实现 HTTP 请求解析、RTMP chunk 头解析、AMF0/AMF3 编解码、SDP 解析四个无状态模块，统一在 `zlm-parser` crate。

**迁移源文件：**

| Rust 子模块 | C++ 对应 | 行数 |
|---|---|---|
| `parser/http.rs` | `src/Http/HttpRequestSplitter.h/.cpp`（182 行核心）+ `src/Common/Parser.h` | ~600 |
| `parser/rtmp.rs` | `src/Rtmp/Rtmp.h`（`RtmpHeader` / `FLVHeader` 二进制结构）+ `src/Rtmp/amf.h/.cpp`（`AMFValue` / Encoder / Decoder） | ~1,500 |
| `parser/sdp.rs` | `webrtc/Sdp.h/.cpp` | ~800 |
| `parser/url.rs` | `src/Common/strCoding.h`（URL encode/decode，纯字符串变换） | ~200 |

**实现要点：**

- HTTP：增量解析状态机（`headers-done` / `reading-body` / `chunked`），与 C++ `HttpRequestSplitter` 相同三状态；`onRecvHeader` 返回 Content-Length 触发切换。
- RTMP chunk header：4 种 format（fmt=0/1/2/3），解析 `basic_header` + `message_header` + `extended_timestamp`；不实现握手（握手依赖 OpenSSL，保留 C++）。
- AMF0：完整实现 Number / Boolean / String / Object / Array / Null / Undefined / Date 等 11 种类型；AMFDecoder 读偏移、AMFEncoder 写 buffer。
- AMF3：仅实现 ZLMediaKit 实际使用的类型（String / Integer / Double / Array），复杂类型（Traits / XML / ByteArray）返回 `Error::Unsupported`。
- SDP：实现 `v=` / `o=` / `s=` / `m=` / `a=` / `c=` / `b=` 行解析，`a=rtpmap`、`a=fmtp`、`a=ice-ufrag/pwd`，输出结构化 `SessionDescription`。

**外部依赖：** 零。

**规模估算：** 约 3,000 有效行 + 1,000 行测试。

**验收条件：**

| # | 条件 | 验证方法 |
|---|---|---|
| 3.1 | HTTP 解析：通过 `tests/test_http_head.cpp`、`tests/test_http_string_body.cpp`、`tests/test_hls_*.cpp` 中所有原始 HTTP 报文向量 | 提取向量写入 Rust 测试 |
| 3.2 | HTTP chunked 分块：发送不完整数据（半包）后追加剩余数据，输出完整 body | 单元测试（分步 input） |
| 3.3 | AMF0 往返：`AMFEncoder::encode(AMFDecoder::decode(raw)) == raw`（roundtrip） | 对 `tests/test_amf.cpp` 中全部测试向量 |
| 3.4 | RTMP chunk header：4 种 fmt 分别解析，字段值与 C++ `RtmpHeader` 一致 | 从 `tests/test_flv.cpp` 提取向量 |
| 3.5 | SDP 解析：`tests/test_sdp_parser.cpp` 中全部原始 SDP 字符串，解析出的 `m=` section、codec、SSRC、ice candidate 与 C++ 一致 | 同上 |
| 3.6 | URL encode/decode：`strCoding` 中全部测试向量往返无损 | 单元测试 |
| 3.7 | `cargo test -p zlm-parser`全绿；`cargo clippy -p zlm-parser -- -D warnings` 无 warning | CI |

---

### 阶段 4 · HLS 分片与 MPEG-TS 封装

**目标：** 实现 HLS 分片控制逻辑（切片时间、IDR 对齐、M3U8 生成）和 MPEG-TS 封装（PAT/PMT/PES 写入），以纯文件 I/O 路径替换 `src/Record/HlsMaker`。

**迁移源文件：**

| Rust 子模块 | C++ 对应 | 行数 |
|---|---|---|
| `ts/pes.rs` | TS PES 封包（来自 media-server 纯 C 或 `src/TS/`）| ~400 |
| `ts/pat_pmt.rs` | PAT/PMT table 生成 | ~300 |
| `ts/muxer.rs` | TS muxer，188 字节对齐，PCR 插入 | ~500 |
| `hls/segmenter.rs` | `src/Record/HlsMaker.h/.cpp` 核心分片逻辑（非网络部分） | ~600 |
| `hls/m3u8.rs` | M3U8 playlist 生成（EXT-X-VERSION:3 / EXT-X-PROGRAM-DATE-TIME） | ~300 |
| `hls/dash.rs` | DASH MPD 生成（`HlsMaker::makeDashFile`，可选） | ~300 |

**外部依赖：** 零（std::fs 读写，不引入 tokio/async-std）。

**规模估算：** 约 2,400 有效行 + 600 行测试。

**验收条件：**

| # | 条件 | 验证方法 |
|---|---|---|
| 4.1 | 给定相同帧序列（含 IDR 位置），Rust TS muxer 输出的每个 segment 经 `ffprobe -show_packets` 验证：PTS/DTS 连续、codec 识别正确、无乱序包 | 手工测试 + CI 中运行 ffprobe |
| 4.2 | M3U8 playlist：切片数量、`#EXTINF` 时长、`EXT-X-PROGRAM-DATE-TIME` 格式与 C++ 实现一致（±1 segment 误差）| 对比 C++ 录制产物 |
| 4.3 | 通过 `tests/test_hls_program_date_time.cpp`、`tests/test_hls_master_playlist.cpp` 中全部向量 | 提取写入 Rust 测试 |
| 4.4 | 超长直播流（> 10,000 段）下内存无泄漏（Valgrind / `cargo test` with `address-sanitizer`） | 压测 |
| 4.5 | `cargo test -p zlm-ts`全绿；`cargo clippy -p zlm-ts -- -D warnings` 无 warning | CI |

---

### 阶段 5 · FFI 导出与集成验证（合并门禁）

**目标：** 将阶段 1–4 的 crate 导出为 `staticlib`，通过 `cbindgen` 生成 C 头文件，在 ZLMediaKit 主进程中以 `.a` 链接替换对应的 C++ 解析路径，全量集成测试通过后才允许合并到 ZLMediaKit 主仓库。

**新增 crate：** `zlm-ffi`（workspace 新成员）

**要点：**

```toml
# zlm-ffi/Cargo.toml
[lib]
crate-type = ["staticlib", "cdylib"]

[dependencies]
zlm-rtp    = { path = "../zlm-rtp" }
zlm-codec  = { path = "../zlm-codec" }
zlm-parser = { path = "../zlm-parser" }
zlm-ts     = { path = "../zlm-ts" }
```

- `cbindgen` 生成 `zlm_rtp.h`、`zlm_codec.h`、`zlm_parser.h`；命名约定 `zlm_<module>_<function>`。
- 所有跨 FFI 传入的 `*const u8 / *mut u8` 加 `NonNull` 断言；生命周期以 `Arena` / 显式 `free()` 管理，不用 Rust `Drop`跨 FFI。
- 在 ZLMediaKit CMakeLists.txt 中新增 `ENABLE_RUST_PARSER` 选项，默认 OFF；开启后链接 `.a` 并替换对应 C++ 编译单元。

**验收条件（此阶段为合并门禁，条件必须全部 PASS）：**

| # | 条件 | 验证命令 |
|---|---|---|
| 5.1 | ZLMediaKit 现有 C API 测试套件（`api/tests/*.c`）在 `ENABLE_RUST_PARSER=ON` 下全量通过 | `cmake -DENABLE_RUST_PARSER=ON && make && ctest` |
| 5.2 | Go SDK（若存在）集成测试全量通过 | Go test suite |
| 5.3 | Python `pybind11` 绑定（若存在）集成测试全量通过 | Python test suite |
| 5.4 | 推拉流压测 1,000 路 RTSP + 1,000 路 HTTP-FLV 持续 30 分钟，CPU 与内存相对纯 C++ 基线不得劣化超过 5%（占用下降不设限） | 性能压测脚本 |
| 5.5 | Valgrind / ASan 完整推拉流测试，零 heap-use-after-free / zero invalid-read | `cmake -DENABLE_ASAN=ON && ...` |
| 5.6 | `cbindgen` 生成的头文件与手写 C++ API 语义一致，经 `clang-format` 对比无结构性差异 | `cbindgen --verify` |
| 5.7 | `cargo deny check` 通过（许可证合规：所有依赖为 MIT / Apache-2.0 / BSD） | CI |

---

## 四、crate 结构总览（最终态）

```
ZLMRust/
├── Cargo.toml               # workspace
├── MIGRATION_PLAN.md        # 本文件
├── README.md
└── crates/
    ├── zlm-rtp/             # 阶段 0 ✅ + 阶段 1
    │   └── src/
    │       ├── lib.rs
    │       ├── error.rs
    │       ├── rtp.rs           # RtpHeader, RtpPacket<'a>
    │       ├── rtcp.rs          # RtcpHeader, RtcpPacket, RtcpType
    │       ├── sorter.rs        # PacketSorter<T>
    │       ├── rtcp_context.rs  # 阶段 1: RtcpContextForRecv/Send
    │       ├── rtcp_fci.rs      # 阶段 1: FCI_NACK/PLI/FIR/REMB
    │       └── stamp.rs         # 阶段 1: Stamp, DtsGenerator
    │
    ├── zlm-codec/           # 阶段 2
    │   └── src/
    │       ├── lib.rs
    │       ├── frame.rs         # CodecId, Frame
    │       ├── track.rs         # Track, CodecInfo
    │       ├── h264/
    │       ├── h265/
    │       ├── aac/
    │       ├── opus/
    │       ├── g711/
    │       └── ...              # vp8/vp9/av1/mp3 等
    │
    ├── zlm-parser/          # 阶段 3
    │   └── src/
    │       ├── lib.rs
    │       ├── http.rs          # HttpRequestSplitter
    │       ├── rtmp.rs          # RtmpHeader + AMF0/AMF3
    │       ├── sdp.rs           # SDP 解析
    │       └── url.rs           # URL encode/decode
    │
    ├── zlm-ts/              # 阶段 4
    │   └── src/
    │       ├── lib.rs
    │       ├── ts/              # PAT/PMT/PES/muxer
    │       └── hls/             # HlsSegmenter, M3U8Builder
    │
    └── zlm-ffi/             # 阶段 5
        ├── Cargo.toml
        ├── cbindgen.toml
        └── src/
            └── lib.rs           # #[no_mangle] extern "C" 导出层
```

---

## 五、通用约定与技术规范

### 代码规范
- **错误处理**：所有 `parse` 函数返回 `Result<T, Error>`；`Error` 实现 `std::error::Error` + `Display`，不依赖 `thiserror`（保持零依赖）。
- **lifetime 策略**：借用 API（`RtpPacket<'a>`) 用于热路径；owned API（`RtpPacketOwned`）用于跨线程传递；二者均提供，由调用方选择。
- **unsafe 策略**：`zlm-rtp`、`zlm-codec`、`zlm-parser`、`zlm-ts` 四个 crate 中 **禁止出现 unsafe**；仅 `zlm-ffi` 中允许（FFI 边界必要）。
- **no_std 兼容性**：`zlm-rtp` 和 `zlm-parser` 保持 `no_std` 可用（`alloc` crate 可以，`std` 不强依赖）。

### 测试规范

| 类型 | 要求 |
|---|---|
| 单元测试 | 每个 public `parse` / `encode` 函数覆盖：正常路径、边界值（0 字节、MTU、最大值）、错误路径（截断、版本号错误） |
| 向量测试 | 从 C++ 测试套件（`tests/test_*.cpp`）提取原始字节向量，以 `#[test]` 硬编码，确保行为对齐 |
| 属性测试 | 阶段 2 编解码器：encode → decode roundtrip，不依赖具体实现，使用随机 payload 大小（proptest，仅在 dev-dependencies） |
| 基准测试 | 阶段 2 完成后对 H.264 Encoder 做 criterion bench，对比 C++ `benchmark` 结果，确认 Rust 侧不劣于 C++ |

### 提交规范

- commit 类型遵循约定式提交（`feat:` / `fix:` / `perf:` / `test:` / `refactor:`）。
- 每个阶段在 ZLMRust 仓库打一个 annotated tag：`v0.1.0-phase0`、`v0.2.0-phase1` ……
- 阶段 5 通过后才向 ZLMediaKit 主仓库提 PR。

---

## 六、风险清单

| 风险 | 概率 | 影响 | 缓解措施 |
|---|---|---|---|
| H.264 FU-A 重组边界 bug，与 C++ 行为不一致 | 中 | 高 | 向量测试 + pcap 回放（2.4）|
| AMF3 复杂类型 ZLMediaKit 实际使用情况未充分调研 | 中 | 中 | 在 `src/Rtmp/amf.cpp` 中 grep 实际调用路径，补充 P2 实现 |
| TS PCR 时钟精度偏差导致播放器卡顿 | 低 | 高 | 对比 C++ 实现 PCR 插入间隔；ffprobe 验证（4.1）|
| cbindgen 生成的类型与 ZLMediaKit 编译器（MSVC/Clang）不兼容 | 低 | 高 | 阶段 5 早期在 Linux/macOS/Windows 三平台验证 |
| Rust 侧内存分配器与 C++ 侧混合使用导致 double-free | 中 | 极高 | FFI 边界所有 buffer 由 C++ 分配，Rust 只借用；不允许 Rust 侧 `drop` C++ 分配的内存 |

---

*计划版本：v1.0 · 2026-12-31*

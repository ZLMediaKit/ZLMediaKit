# ZLMRust

[迁移计划](MIGRATION_PLAN.md)按模块划分实现和验收。ZLMediaKit 附带 `rust/` 工作区，默认不编译 Rust。也可以保留同级 `ZLMRust/` 作为开发目录，通过 `ZLMRUST_DIR` 选择工作区。一次构建只使用一份源码，CMake 不会自动同步两个目录。Rust 不接管网络会话、事件循环、WebRTC 传输或 FFmpeg 转码。

## 实际边界

| 模块 | 已实现的能力 |
|---|---|
| `zlm-rtp` | RTP/RTCP 包解析、排序、SR/RR、反馈和时钟修正。`no_std + alloc`。 |
| `zlm-codec` | 帧、轨道、音视频 RTP 打包和重组；通过 workspace 路径复用 `zlm-rtp` 的 DTS 计算。 |
| `zlm-parser` | HTTP 增量拆包、RTMP chunk、AMF0/AMF3 子集、SDP、URL。`no_std + alloc`。 |
| `zlm-ts` | MPEG-TS、HLS 分片与播放列表。`HlsSegmenter::for_zlm` 按上游最后一包的时间结算时长；`new` 保留原 IDR 间隔语义。 |
| `zlm-ffi` | C ABI 静态库和动态库。生成头文件是调用契约，包含指针有效期和错误码。 |

四个逻辑 crate 均禁止 unsafe。C 调用方保留输入内存所有权，Rust 不释放输入。跨调用的缓存由创建它的句柄持有，使用对应的 destroy 函数释放；不能用 C 的 free 释放借出的指针。回调收到的字节只在回调期间可用。

## 构建和验证

从 ZLMRust 目录运行。媒体测试需要带 libx264 与 AAC 的 FFmpeg 及 ffprobe。

```sh
cargo fmt --all -- --check
cargo clippy --workspace --all-targets --locked -- -D warnings
cargo test --workspace --locked
cargo test --workspace --release --locked
cargo build --workspace --release --locked
cargo deny check
```

在已初始化依赖的 ZLMediaKit 工程中，`ENABLE_RUST_PARSER` 默认关闭。开启时，需要本机 Cargo、cbindgen 和 CMake。该选项切换 RTP 校验、序号窗口、RTCP 统计和反馈、时间戳、音视频 RTP 载荷、HTTP/RTSP、URL、SDP、RTMP/AMF、MPEG-TS 和 HLS 的纯计算。C++ 仍负责包与帧的持有、缓存、事件回调、文件 I/O 和跨轨同步；PS、Rust 不支持的 TS 轨道组合以及 DASH 继续走原实现。

以下命令从 ZLMediaKit 仓库根目录执行，要求原生构建。可用 `cargo install --locked cbindgen` 安装头文件生成器。

```sh
cmake -S . -B build/on -DENABLE_RUST_PARSER=ON -DENABLE_TESTS=ON -DCMAKE_BUILD_TYPE=Release -DOUTPUT_DIR="$PWD/build/on/out"
cmake --build build/on --parallel
ctest --test-dir build/on --output-on-failure
(cd rust && cbindgen --config crates/zlm-ffi/cbindgen.toml --crate zlm-ffi --output ../build/on/zlmrust/include/zlm_ffi.h --verify)
```

使用同级开发目录时，配置时增加 `-DZLMRUST_DIR="$PWD/../ZLMRust"`，并在该目录中验证生成的头文件。CMake 会缓存已选路径；切换源码时请显式设置路径或使用新构建目录。对照构建请使用 `build/off`、单独的 `OUTPUT_DIR` 和 `-DENABLE_RUST_PARSER=OFF`。macOS 验证 ASan 时增加 `-DENABLE_ASAN=ON -DCMAKE_DISABLE_FIND_PACKAGE_JEMALLOC=ON`，避免替换分配器与 ASan 冲突。

`test_rust_parser` 在 CTest 中直接调用 C ABI，对照 C++ RTP、H.264 和 HLS 行为；也可传入文件，逐包回放同一个 H.264 流。每条记录为两字节大端包长和对应的完整 RTP 包，不含 RTSP 交错头。该文件不是原始 pcap 容器。

安装 libpcap 后可用 `test_rtp_pcap --h264-frames input.pcap output.frames` 离线回放单路 Ethernet/IPv4/UDP H.264（PT 96）。输出按 4 字节网络序帧长和 Annex B 内容排列，ON、OFF 建议使用不同的输出文件并逐字节比较。

## 性能门禁

`tools/compare-streams.cjs` 接受纯 C++ 与混合版二进制目录、H.264 MP4 文件三个参数。需要 Node.js、FFmpeg、ps，以及基线目录中的 test_bench_pull。仅绑定回环地址，两组各一个 RTSP 发布者，分别拉取 1,000 路 RTSP 与 1,000 路 HTTP-FLV。脚本在满载后采样 30 分钟，报告服务进程的累计 CPU 时间折算占用率和平均 RSS。任一指标相对基线增加超过 5% 即失败，占用下降不设限。读者数下降或采样中断也判失败。

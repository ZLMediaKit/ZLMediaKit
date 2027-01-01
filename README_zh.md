[English](./README.md) | 简体中文

![logo](https://raw.githubusercontent.com/ZLMediaKit/ZLMediaKit/master/www/logo.png)

# 一个基于 C++11 的高性能运营级流媒体服务框架

[![](https://img.shields.io/badge/license-MIT-green.svg)](https://github.com/ZLMediaKit/ZLMediaKit/blob/master/LICENSE)
[![](https://img.shields.io/badge/language-c++-red.svg)](https://en.cppreference.com/)
[![](https://img.shields.io/badge/platform-linux%20|%20macos%20|%20windows-blue.svg)](https://github.com/ZLMediaKit/ZLMediaKit)
[![](https://img.shields.io/badge/PRs-welcome-yellow.svg)](https://github.com/ZLMediaKit/ZLMediaKit/pulls)

[![](https://github.com/ZLMediaKit/ZLMediaKit/actions/workflows/android.yml/badge.svg)](https://github.com/ZLMediaKit/ZLMediaKit)
[![](https://github.com/ZLMediaKit/ZLMediaKit/actions/workflows/linux.yml/badge.svg)](https://github.com/ZLMediaKit/ZLMediaKit)
[![](https://github.com/ZLMediaKit/ZLMediaKit/actions/workflows/macos.yml/badge.svg)](https://github.com/ZLMediaKit/ZLMediaKit)
[![](https://github.com/ZLMediaKit/ZLMediaKit/actions/workflows/windows.yml/badge.svg)](https://github.com/ZLMediaKit/ZLMediaKit)

[![](https://github.com/ZLMediaKit/ZLMediaKit/actions/workflows/docker.yml/badge.svg)](https://hub.docker.com/r/zlmediakit/zlmediakit/tags)
[![](https://img.shields.io/docker/pulls/zlmediakit/zlmediakit)](https://hub.docker.com/r/zlmediakit/zlmediakit/tags)

ZLMediaKit 是通用的流媒体服务器和开发框架，可以用于直播、点播、实时音视频、流媒体分发和转发、物联网、视频监控等场景，不限定行业。你可以这样使用它：

- **商用级流媒体服务器。** 免开发，直接部署 [MediaServer](https://github.com/ZLMediaKit/ZLMediaKit/tree/master/server)，用 [RESTful API](https://docs.zlmediakit.com/zh/guide/media_server/restful_api) 和 [Web Hook](https://docs.zlmediakit.com/zh/guide/media_server/web_hook_api) 接入你的业务，不需要写 C/C++。
- **移动嵌入式跨平台流媒体解决方案。** 通过标准的 [C API](https://github.com/ZLMediaKit/ZLMediaKit/tree/master/api/include) 作为 SDK 嵌入你的程序，也可以供其他语言调用。
- **网络编程二次开发 SDK。** 用 C/C++ 添加业务逻辑、增加功能，可以参考[测试程序](https://github.com/ZLMediaKit/ZLMediaKit/tree/master/tests)和[工作原理](https://docs.zlmediakit.com/zh/reference/architecture)。

**[文档](https://docs.zlmediakit.com/zh/)** | [安装教程](https://docs.zlmediakit.com/zh/tutorial) | [RESTful API](https://docs.zlmediakit.com/zh/guide/media_server/restful_api) | [Web Hook](https://docs.zlmediakit.com/zh/guide/media_server/web_hook_api) | [工作原理](https://docs.zlmediakit.com/zh/reference/architecture)

## 项目特点

- **早已是成熟的商用服务器。** 项目从 2017 年开始持续开发，至今有 4700 多次提交、170 多位贡献者。代码经过长期大量的稳定性、性能测试，全球多家大厂在内部系统和对外业务中使用，已在线上商用验证多年。
- **性能优越。** 基于 C++11 开发，避免使用裸指针，代码稳定可靠。使用多路复用、多线程、异步网络 IO 模式，支持海量客户端连接，单机 10W 级别播放器，100Gb/s 级别 IO 带宽能力，见[性能测试](https://docs.zlmediakit.com/zh/reference/test/performance_testing)。
- **秒开，低延时。** 支持画面秒开、极低延时（[500 毫秒内，最低可达 100 毫秒](https://docs.zlmediakit.com/zh/reference/test/delay_test)）。
- **协议齐全，自动互转。** 打通了直播、实时音视频和 GB28181 的协议栈，对 RTMP 和 RTSP 的支持都很完善。一种协议进来的流，可以转成其他协议播放、录制和转推。支持按需转协议，有人观看时才开启，降低 CPU 占用率。
- **WebRTC 功能完整。** **支持单端口、多线程、客户端网络连接迁移（开源界唯一）**，优秀的 NACK、jitter buffer 算法，抗丢包能力卓越。支持 WHIP、WHEP、simulcast、datachannel 和 P2P。
- **容易接入业务。** 拉流、转推、录制、截图、踢人等操作都有 RESTful API。推流和播放的鉴权、流的上线和下线、流量统计、无人观看等事件，都通过 Web Hook 通知你的业务服务器。
- **适合长期在线运行。** RTSP、RTMP、WebRTC 推流异常断开后，可以在超时时间内重连，播放器无感知。支持按需推拉流：观众可以先打开播放，等流上线，提高及时推流的画面打开率；无人观看时自动关断拉流。支持溯源模式的集群部署。
- **全平台。** 支持 Linux、macOS、iOS、Android、Windows，支持 x86、ARM、RISC-V、MIPS、龙芯、申威等指令集，全面支持 IPv6 网络。

更多和同类项目不同的地方，见[独家特性](https://docs.zlmediakit.com/zh/reference/documents/exclusive_features)。

## 支持的协议

<img width="749" alt="功能一览" src="https://github.com/user-attachments/assets/7072fe1c-e2b3-47e9-bd50-e5266523edf1">

| 协议 | 推流到服务器 | 服务器去拉流 | 播放 | 转推到其他服务器 |
| :-- | :-: | :-: | :-: | :-: |
| RTMP、RTMPS | ✅ | ✅ | ✅ | ✅ |
| RTSP、RTSPS | ✅ | ✅ | ✅ | ✅ |
| WebRTC（WHIP、WHEP） | ✅ | ✅ | ✅ | ✅ |
| SRT | ✅ | ✅ | ✅ | ✅ |
| HTTP-FLV | | ✅ | ✅ | |
| HTTP-TS | | ✅ | ✅ | |
| HLS（TS） | | ✅ | ✅ | |
| HLS（fMP4）、DASH | | | ✅ | |
| HTTP-fMP4 | | | ✅ | |
| WebSocket（FLV、TS、fMP4） | | | ✅ | |
| GB28181、RTP（PS、TS、ES，ehome 只收不发） | ✅ | ✅ TCP 主动模式 | | ✅ |

- **编码：** 支持 H264、H265、AAC、G711、Opus、MP3、VP8、VP9、AV1，部分支持 JPEG、H266、ADPCM、SVAC、G722、G723、G729、MP2。各协议支持的编码不完全相同，见[功能清单](https://docs.zlmediakit.com/zh/guide)。
- **多轨道：** 一个流中可以有多个视频或音频。
- **其他格式：** 表里没有的，可以用 FFmpeg 拉流代理接入。

## 主要功能

- **录制和点播：** 录制为 MP4、HLS 和 FLV（FLV 通过 C API）。MP4 文件可以用 RTSP、RTMP、HTTP-FLV、WebSocket-FLV、HTTP-TS、HTTP-fMP4、WebRTC 点播，支持 seek。
- **RTMP 和 FLV：** 支持 [enhanced-rtmp](https://github.com/veovera/enhanced-rtmp)（H265、VP8、VP9、AV1、Opus），也支持 [RTMP-H265](https://github.com/ksvc/FFmpeg/wiki) 和 [RTMP-OPUS](https://docs.zlmediakit.com/zh/reference/resources/rtmp_support_for_h265_and_opus) 扩展。
- **HLS 和 DASH：** 生成 TS 和 fMP4 两种切片，自带 HTTP 文件服务器。用 cookie 追踪技术把 HLS 播放模拟成长连接，所以 HLS 也能实现按需拉流、播放统计等业务。
- **WebRTC：** 上下行都支持 RTX、NACK 丢包重传，用 TWCC 动态调整码率，用 GOP 缓冲实现秒开，支持 WebRTC over TCP。支持 ice-full，可以[作为客户端拉流、推流，支持 P2P 模式](./webrtc/USAGE.md)。
- **RTSP：** 支持 RTP over UDP、RTP over TCP、RTP over HTTP 和 RTP 组播四种传输方式（推流支持 UDP 和 TCP），服务器和客户端都支持 Basic、Digest 登录鉴权。
- **[SRT](https://docs.zlmediakit.com/zh/guide/protocol/srt)：** 支持推流和播放服务器（TS 封装），也可以作为客户端拉流、推流。
- **GB28181 和 RTP：** 接收 UDP、TCP 的 PS、TS、ES、ehome 推流，也可以把其他协议的流用 PS、TS、ES 转推出去，支持主动和被动方式。支持主动拉流模式和双向语音对讲。
- **集群：** 溯源方式支持 RTSP、RTMP、HLS、HTTP-TS、HTTP-FLV，边沿站支持 HLS。源站支持多个，采用 round robin 方式溯源。
- **HTTP 和 WebSocket：** 自带的 HTTP 服务器支持文件下载、跨域访问、cookie 和文件访问鉴权，可以作为 Web 后台开发框架。另有 WebSocket 服务器和客户端，以及支持断点续传的 HTTP 下载器。
- **运维：** 支持配置文件和 SSL 证书热加载、实时截图、为拉流生成静音音频，以及用虚拟主机隔离不同域名。

完整的清单见[功能清单](https://docs.zlmediakit.com/zh/guide)。

## 快速开始

1. 启动服务器：

   ```bash
   docker run -id -p 1935:1935 -p 8080:80 -p 8443:443 -p 8554:554 -p 10000:10000 -p 10000:10000/udp -p 8000:8000 -p 8000:8000/udp -p 9000:9000/udp zlmediakit/zlmediakit:master
   ```

2. 推送测试画面，需要先安装 [FFmpeg](https://ffmpeg.org/download.html)：

   ```bash
   ffmpeg -re -f lavfi -i testsrc2=size=1280x720:rate=25 -f lavfi -i sine=frequency=440 -c:v libx264 -preset veryfast -pix_fmt yuv420p -g 50 -c:a aac -f flv rtmp://127.0.0.1/live/test
   ```

3. 另开一个终端播放：

   ```bash
   ffplay -rtsp_transport tcp rtsp://127.0.0.1:8554/live/test
   ```

也可以用其他协议播放，例如把下面的地址放进 VLC：

| 协议 | 地址 |
| :-- | :-- |
| RTMP | `rtmp://127.0.0.1/live/test` |
| HTTP-FLV | `http://127.0.0.1:8080/live/test.live.flv` |
| HLS | `http://127.0.0.1:8080/live/test/hls.m3u8` |
| HTTP-TS | `http://127.0.0.1:8080/live/test.live.ts` |

更多地址见[播放地址规则](https://docs.zlmediakit.com/zh/guide/media_server/play_url_rules)。用 WebRTC 播放要先设置 `rtc.externIP`，见 [WebRTC 使用说明](https://docs.zlmediakit.com/zh/guide/protocol/webrtc/webrtc_compilation_and_use)。

## 下载和安装

- **Docker：** 镜像由 GitHub Actions 自动编译推送，跟 master 分支的代码保持最新，支持 x86_64 和 ARM64。发布标签：
  - `master`（以及对应的分支/版本标签）：完整版，含 FFmpeg CLI 与调试工具（`vim`、`curl`、`wget`、`gdb`）。
  - `master-slim`（标签后缀 `-slim`）：精简版运行镜像，不含 FFmpeg CLI 与调试工具，`addFFmpegSource` 等依赖 FFmpeg CLI 的接口不可用。
  - `master_py`（标签后缀 `_py`）：开启了 [PyMKUI](https://github.com/ZLMediaKit/pymkui) 后台管理系统。
  也可以自己编译镜像：`bash build_docker_images.sh -t build -m Release`。
- **编译好的程序：** GitHub Actions 会自动编译、打包和上传，请在 [issue #483](https://github.com/ZLMediaKit/ZLMediaKit/issues/483) 下载最新的 SDK 库文件和可执行文件。
- **vcpkg：** 见[用 vcpkg 安装](https://docs.zlmediakit.com/zh/guide/install/install_zlmediakit_using_vcpkg)。
- **自己编译：** **编译前务必仔细参考[安装教程](https://docs.zlmediakit.com/zh/tutorial)操作。**

## 谁在使用

ZLMediaKit 是通用的流媒体服务器和开发框架，使用者来自各行各业。据作者不完全统计，其中有全球多家大厂、知名的互联网巨头、国内排名前列的云服务公司、多家知名的 AI 独角兽公司，以及很多中小型公司和个人开发者。不少公司用在内部系统里，不便公开。详见[使用案例](https://docs.zlmediakit.com/zh/more/use_cases)。

## 合作项目

已经有很多可以和 ZLMediaKit 搭配使用的项目，例如播放器 [h265web.js](https://github.com/numberwolf/h265web.js) 和 [jessibuca](https://github.com/langhuihui/jessibuca)，官方的 Web 管理网站 [PyMKUI](https://github.com/ZLMediaKit/pymkui)，[Java](https://github.com/lidaofu-hub/j_zlm_sdk)、[C#](https://github.com/malegend/ZLMediaKit.Autogen) 和 [Spring Boot](https://github.com/lunasaw/zlm-spring-boot-starter) 的 SDK，Prometheus 监控工具 [ZLMediaKit_exporter](https://github.com/guohuachan/ZLMediaKit_exporter)，以及 GB28181 平台 [wvp-GB28181-pro](https://github.com/648540858/wvp-GB28181-pro) 和 [AKStream](https://github.com/chatop2020/AKStream)。完整的名单和每个项目的介绍见[合作项目](https://docs.zlmediakit.com/zh/more/collaborative_projects)。

## 闭源专业版

[闭源专业版](https://github.com/xia-chu/zlmediakit-pro)以最新的开源代码为基础，增加了这些功能：音视频转码（软硬件自适应、按需转码、滤镜、全 GPU 编解码）、JT1078 部标、IPTV（组播拉流、TS 透传）、S3 云存储、WebRTC 集群（用于 Kubernetes 部署）、AI 推理（YOLO，支持 TensorRT、ONNX Runtime 和昇腾 CANN）、WebRTC MCU 语音聊天室（支持 100 人连麦）。

详细功能见[专业版介绍](https://docs.zlmediakit.com/zh/more/pro_edition)。

## 使用信息上报

程序启动 5 分钟后会用 HTTP 向 `report.zlmediakit.com` 发送一次使用信息，之后每小时一次，用来统计在线实例的数量。内容包括系统、编译和版本信息、程序名，以及配置文件里 `[protocol]` 一节的全部内容（含录像的保存路径），不包括流名、播放地址、密钥和观众信息。编译时加上 `-DDISABLE_REPORT=ON` 可以关闭。每个字段的说明见[使用信息上报](https://docs.zlmediakit.com/zh/more/usage_report)。

## 提问、贡献和联系

- **提问：** 先看[文档](https://docs.zlmediakit.com/zh)和[常见问题](https://docs.zlmediakit.com/zh/guide/faq)，必要时查一下已有的 issue。还没解决的话，提交 [issue](https://github.com/ZLMediaKit/ZLMediaKit/issues/new/choose)。用法问题也可以到 [Discussions](https://github.com/ZLMediaKit/ZLMediaKit/discussions) 和其他用户交流。
- **安全漏洞：** 请[私下提交](https://github.com/ZLMediaKit/ZLMediaKit/security/advisories/new)，不要公开。
- **提交代码：** 见[参与贡献](https://docs.zlmediakit.com/zh/contributing)。
- **联系：** 需要更及时贴心的技术支持，可以自愿有偿加入[知识星球](https://github.com/ZLMediaKit/ZLMediaKit/issues/2364)。邮箱、微信公众号和知识星球的二维码见[联系我们](https://docs.zlmediakit.com/zh/more/contact)。

## 授权协议

本项目自有代码使用宽松的 [MIT 协议](./LICENSE)，在保留版权信息的情况下可以自由应用于各自商用、非商业的项目。使用时还受 [NOTICE](./NOTICE) 中的补充条款约束：须保留服务中 `title`、`Server`、`User-Agent` 等字段里的 `ZLMediaKit` 字样。

本项目也零碎地使用了一些其他的[开源代码](https://docs.zlmediakit.com/zh/reference/resources/dependency)，在商用的情况下请自行替代或剔除。使用本项目代码时，也应该在授权协议中同时表明本项目依赖的第三方库的协议。

由于使用本项目而产生的商业纠纷或侵权行为一概与本项目及开发者无关，请自行承担法律风险。

## 特别感谢

本项目采用了[老陈](https://github.com/ireader)的 [media-server](https://github.com/ireader/media-server) 库，TS、fMP4、MP4、PS 容器格式的复用和解复用都依赖它。在实现本项目诸多功能时，老陈多次给予了无私、热情、关键的帮助，特此对他表示诚挚的感谢！

感谢[所有贡献者和支持者](https://docs.zlmediakit.com/zh/more/thanks)，包括但不限于代码贡献、问题反馈、资金捐赠等各种方式的支持。

同时感谢 JetBrains 对开源项目的支持，本项目使用 CLion 开发与调试：

[![JetBrains](https://resources.jetbrains.com/storage/products/company/brand/logos/CLion.svg)](https://jb.gg/OpenSourceSupport)

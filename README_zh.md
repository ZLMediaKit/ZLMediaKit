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

**[文档](https://docs.zlmediakit.com/zh/)** | [安装教程](https://docs.zlmediakit.com/zh/tutorial) | [RESTful API](https://docs.zlmediakit.com/zh/guide/media_server/restful_api) | [Web Hook](https://docs.zlmediakit.com/zh/guide/media_server/web_hook_api) | [工作原理](https://docs.zlmediakit.com/zh/reference/architecture)

## 项目定位

ZLMediaKit 是通用的流媒体服务器和开发框架，可以用于直播、点播、实时音视频、流媒体分发和转发、物联网、视频监控等场景，不限定行业。

- 商用级流媒体服务器。
- 移动嵌入式跨平台流媒体解决方案。
- 网络编程二次开发 SDK。

## 项目特点

- **早已是成熟的商用服务器。** 项目从 2017 年开始持续开发，至今有 4700 多次提交、170 多位贡献者。代码经过长期大量的稳定性、性能测试，全球多家大厂在内部系统和对外业务中使用，已在线上商用验证多年。
- 基于 C++11 开发，避免使用裸指针，代码稳定可靠，性能优越。
- 支持多种协议（RTMP、RTSP、HLS、DASH、HTTP-FLV、WebSocket-FLV、HTTP-TS、WebSocket-TS、HTTP-fMP4、WebSocket-fMP4、WebRTC、SRT、MP4、GB28181），支持协议互转。
- 使用多路复用、多线程、异步网络 IO 模式开发，并发性能优越，支持海量客户端连接。
- 极致性能，单机 10W 级别播放器，100Gb/s 级别 IO 带宽能力，见[性能测试](https://docs.zlmediakit.com/zh/reference/test/performance_testing)。
- 支持画面秒开、极低延时（[500 毫秒内，最低可达 100 毫秒](https://docs.zlmediakit.com/zh/reference/test/delay_test)）。
- 打通了直播、实时音视频和 GB28181 的协议栈，对 RTMP 和 RTSP 的支持都很完善。
- 提供完整的 [MediaServer](https://github.com/ZLMediaKit/ZLMediaKit/tree/master/server) 服务器，可以免开发直接部署为商用服务器。
- 提供完善的 [RESTful API](https://docs.zlmediakit.com/zh/guide/media_server/restful_api) 和 [Web Hook](https://docs.zlmediakit.com/zh/guide/media_server/web_hook_api)，支持丰富的业务逻辑。
- 提供完善的标准 [C API](https://github.com/ZLMediaKit/ZLMediaKit/tree/master/api/include)，可以作 SDK 用，或供其他语言调用。
- 功能完善，支持集群、按需转协议、按需推拉流、先播后推、断连续推等功能。
- 支持 Linux、macOS、iOS、Android、Windows 全平台。
- 支持 x86、ARM、RISC-V、MIPS、龙芯、申威等指令集平台。
- 全面支持 IPv6 网络。
- 支持多轨道模式（一个流中有多个视频或音频）。
- 支持 H264、H265、AAC、G711、Opus、MP3、VP8、VP9、AV1，部分支持 JPEG、H266、ADPCM、SVAC、G722、G723、G729、MP2。各协议支持的编码不完全相同，见[功能清单](https://docs.zlmediakit.com/zh/guide)。
- 极致体验，见[独家特性](https://docs.zlmediakit.com/zh/reference/documents/exclusive_features)。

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

表里没有的格式，可以用 FFmpeg 拉流代理接入。

## 主要功能

- **RTMP 和 FLV**
  - 支持 [RTMP-H265](https://github.com/ksvc/FFmpeg/wiki)、[RTMP-OPUS](https://docs.zlmediakit.com/zh/reference/resources/rtmp_support_for_h265_and_opus) 和 [enhanced-rtmp](https://github.com/veovera/enhanced-rtmp)（H265、VP8、VP9、AV1、Opus）
  - 支持 HTTP[S]-FLV、WebSocket-FLV 直播，也能拉取 HTTP[S]-FLV
  - 拉流代理可以生成静音音频
- **HLS 和 DASH**
  - 生成 TS 和 fMP4 两种切片，自带 HTTP 文件服务器
  - 用 cookie 追踪技术把 HLS 播放模拟成长连接，可以实现 HLS 按需拉流、播放统计等业务
  - 可以拉取 HLS，转成 RTSP、RTMP、MP4 等
- **WebRTC**
  - 支持推流和播放，与其他协议互转，支持 WHIP、WHEP 协议
  - **支持单端口、多线程、客户端网络连接迁移（开源界唯一）**
  - 优秀的 NACK、jitter buffer 算法，抗丢包能力卓越，上下行都支持 RTX、NACK 丢包重传
  - 支持 TWCC 动态调整码率，支持 REMB、PLI、SR、RR RTCP，支持 RTP 扩展解析
  - 支持 GOP 缓冲，播放秒开
  - 支持 simulcast 推流、datachannel、WebRTC over TCP 和双向 echo test
  - [支持 ice-full，可以作为 WebRTC 客户端拉流、推流，支持 P2P 模式](./webrtc/USAGE.md)
- **[SRT](https://docs.zlmediakit.com/zh/guide/protocol/srt)**
  - 支持推流和播放服务器（TS 封装），也可以作为客户端拉流、推流
- **RTSP**
  - 支持 RTP over UDP、RTP over TCP、RTP over HTTP 和 RTP 组播四种传输方式，推流支持 UDP 和 TCP
  - 服务器和客户端完整支持 Basic、Digest 登录鉴权，鉴权接口全异步、可配置
  - 拉流代理可以生成静音音频
  - 支持 Amazon Echo Show 这样的设备
- **录制和点播**
  - 支持录制为 MP4、HLS 和 FLV（FLV 通过 C API）
  - RTSP、RTMP、HTTP-FLV、WebSocket-FLV、HTTP-TS、HTTP-fMP4、WebRTC 都可以点播 MP4 文件，支持 seek
- **HTTP 和 WebSocket**
  - 服务器支持目录索引、文件下载、表单提交、跨域访问、cookie 和文件访问鉴权，可以作为 Web 后台开发框架
  - 客户端提供文件下载器（支持断点续传）、接口请求器和文件上传器
  - 支持 WebSocket 服务器和客户端
- **集群**
  - 支持溯源模式的集群部署，溯源方式支持 RTSP、RTMP、HLS、HTTP-TS、HTTP-FLV，边沿站支持 HLS
  - 源站支持多个，采用 round robin 方式溯源
- **业务和运维**
  - 支持流量统计、推拉流鉴权等丰富的 Web Hook 事件
  - 支持按需拉流，无人观看自动关断拉流；支持先播放后推流，提高及时推流的画面打开率
  - 支持按需解复用、转协议，有人观看时才开启，降低 CPU 占用率
  - RTSP、RTMP、WebRTC 推流异常断开后，可以在超时时间内重连推流，播放器无感知
  - 支持用 FFmpeg 拉流代理任意格式的流，支持用 HTTP API 生成并返回实时截图
  - 支持配置文件、SSL 证书热加载
  - 支持虚拟主机，可以隔离不同域名
- **GB28181 和 RTP**
  - 支持 UDP、TCP 的 PS、TS、ES、ehome 推流，转换成 RTSP、RTMP、HLS 等协议
  - 支持把其他协议的流用 ES、PS、TS 转推出去，支持 UDP、TCP，支持主动和被动方式，提供对应的 RESTful API
  - 支持 GB28181 主动拉流模式，支持双向语音对讲

完整的清单和每种协议支持的编码，见[功能清单](https://docs.zlmediakit.com/zh/guide)。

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

## 怎么使用

你有三种方法使用 ZLMediaKit：

1. 作为独立的流媒体服务器使用。不想做 C/C++ 开发的，可以参考 [RESTful API](https://docs.zlmediakit.com/zh/guide/media_server/restful_api) 和 [Web Hook](https://docs.zlmediakit.com/zh/guide/media_server/web_hook_api)。
2. 使用 C API，作为 SDK 使用，请参考[头文件](https://github.com/ZLMediaKit/ZLMediaKit/tree/master/api/include)。
3. 想做 C/C++ 开发，添加业务逻辑、增加功能，可以参考[测试程序](https://github.com/ZLMediaKit/ZLMediaKit/tree/master/tests)和[工作原理](https://docs.zlmediakit.com/zh/reference/architecture)。

## 下载和安装

### Docker 镜像

镜像由 GitHub Actions 自动编译推送，跟 master 分支的代码保持最新，支持 x86_64 和 ARM64。

除了上面的 `master`，还有一个开启了 [PyMKUI](https://github.com/ZLMediaKit/pymkui) 后台管理系统的镜像，支持 Web 管理界面：

```bash
docker run -id -p 1935:1935 -p 8080:80 -p 8443:443 -p 8554:554 -p 10000:10000 -p 10000:10000/udp -p 8000:8000 -p 8000:8000/udp -p 9000:9000/udp zlmediakit/zlmediakit:master_py
```

你也可以根据 Dockerfile 编译镜像：

```bash
bash build_docker_images.sh -t build -m Release
```

### 二进制文件

GitHub Actions 会自动编译、打包和上传，请在 [issue #483](https://github.com/ZLMediaKit/ZLMediaKit/issues/483) 下载最新的 SDK 库文件和可执行文件。

### 自己编译

**编译前务必仔细参考[安装教程](https://docs.zlmediakit.com/zh/tutorial)操作。** 也可以[用 vcpkg 安装](https://docs.zlmediakit.com/zh/guide/install/install_zlmediakit_using_vcpkg)。

## 谁在使用

ZLMediaKit 已经得到很多公司和个人开发者的认可。据作者不完全统计，使用者包括全球多家大厂、知名的互联网巨头、国内排名前列的云服务公司、多家知名的 AI 独角兽公司，以及大量中小型公司。其中不少用在内部系统里，不便公开。

可以公开查到的有：

- 芯片和开发板厂商：[瑞芯微](https://github.com/airockchip/rknn-toolkit2)、[地瓜机器人](https://github.com/D-Robotics/rdk_doc)、[嘉楠](https://github.com/kendryte/k230_rtos_docs)的示例或文档
- 三维引擎：[osgverse](https://github.com/xarray/osgverse)
- 物联网平台：[FastBee](https://github.com/beecue/FastBee)
- GB28181 平台：[wvp-GB28181-pro](https://github.com/648540858/wvp-GB28181-pro)、[AKStream](https://github.com/chatop2020/AKStream)、[srs-sip](https://github.com/ossrs/srs-sip)

出处见[使用案例](https://docs.zlmediakit.com/zh/more/use_cases)。欢迎在 [issue #511](https://github.com/ZLMediaKit/ZLMediaKit/issues/511) 留下公司的名字和相关项目介绍，为本项目背书，感谢支持！

## 合作项目

- 播放器：[h265web.js](https://github.com/numberwolf/h265web.js)、[jessibuca](https://github.com/langhuihui/jessibuca)、[wsPlayer](https://github.com/v354412101/wsPlayer)、[WebRTC-Vue-Demo](https://github.com/Heartbreaker16/ZLMediaKit-WebRTC-Vue-Demo)、[Android RTCPlayer](https://github.com/leo94666/RTCPlayer)
- Web 管理网站：[PyMKUI](https://github.com/ZLMediaKit/pymkui)（官方）、[zlm_webassist](https://github.com/1002victor/zlm_webassist)、[AKStreamNVR](https://github.com/langmansh/AKStreamNVR)、[StreamUI](https://github.com/lmk123568/StreamUI)、[Voglander](https://github.com/lunasaw/voglander)
- SDK：[Spring Boot starter](https://github.com/lunasaw/zlm-spring-boot-starter)、[Java](https://github.com/lidaofu-hub/j_zlm_sdk)、[C#](https://github.com/malegend/ZLMediaKit.Autogen)、[metaRTC](https://github.com/metartc/metaRTC)
- 运维：[ZLMediaKit_exporter](https://github.com/guohuachan/ZLMediaKit_exporter)（Prometheus）
- GB28181 和视频管理平台：[wvp-GB28181-pro](https://github.com/648540858/wvp-GB28181-pro)、[AKStream](https://github.com/chatop2020/AKStream)、[gosip](https://github.com/panjjo/gosip)、[泉视视频监控系统](https://github.com/2929004360/ruoyi-qs-nvr)

每个项目的介绍见[合作项目](https://docs.zlmediakit.com/zh/more/collaborative_projects)。

## 闭源专业版

[闭源专业版](https://github.com/xia-chu/zlmediakit-pro)以最新的开源代码为基础，增加了这些功能：音视频转码（软硬件自适应、按需转码、滤镜、全 GPU 编解码）、JT1078 部标、IPTV（组播拉流、TS 透传）、S3 云存储、WebRTC 集群（用于 Kubernetes 部署）、AI 推理（YOLO，支持 TensorRT、ONNX Runtime 和昇腾 CANN）、WebRTC MCU 语音聊天室（支持 100 人连麦）。

详细功能见[专业版介绍](https://docs.zlmediakit.com/zh/more/pro_edition)。

## 使用信息上报

程序启动 5 分钟后会用 HTTP 向 `report.zlmediakit.com` 发送一次使用信息，之后每小时一次，用来统计在线实例的数量。

- **发送：** 操作系统、CPU 架构、编译器、C++ 标准版本和编译类型、软件版本（含 git 提交、分支名和编译时间）、程序名、启动时间、编译时开启的功能、一个随机字符串，以及配置文件里 `[protocol]` 一节的全部内容，其中包括录像的保存路径。服务器还能看到来源 IP。
- **不发送：** 流名、播放地址、密钥和观众信息。
- **关闭：** 编译时加上 `-DDISABLE_REPORT=ON`。

## 怎么提问

1. 先看[文档](https://docs.zlmediakit.com/zh)和[常见问题](https://docs.zlmediakit.com/zh/guide/faq)，必要时查一下已有的 issue。
2. 还没解决的话，提交 [issue](https://github.com/ZLMediaKit/ZLMediaKit/issues/new/choose)。用法问题也可以到 [Discussions](https://github.com/ZLMediaKit/ZLMediaKit/discussions) 和其他用户交流。
3. 需要更及时贴心的技术支持，可以有偿加入[知识星球](https://github.com/ZLMediaKit/ZLMediaKit/issues/2364)。

报告安全漏洞请[私下提交](https://github.com/ZLMediaKit/ZLMediaKit/security/advisories/new)，不要公开。想提交代码，见[参与贡献](https://docs.zlmediakit.com/zh/contributing)。

## 联系方式

- 邮箱：<1213642868@qq.com>（本项目相关或流媒体相关问题请走 issue 流程，否则恕不邮件答复）
- 关注微信公众号，获取最新消息推送：

  <img width="200" alt="微信公众号" src="https://user-images.githubusercontent.com/11495632/232451702-4c50bc72-84d8-4c94-af2b-57290088ba7a.png">

- 也可以自愿有偿加入知识星球咨询、获取资料以及加入微信技术群：

  <img width="300" alt="知识星球" src="https://user-images.githubusercontent.com/11495632/231946329-aa8517b0-3cf5-49cf-8c75-a93ed58cb9d2.png">

## 授权协议

本项目自有代码使用宽松的 [MIT 协议](./LICENSE)，在保留版权信息的情况下可以自由应用于各自商用、非商业的项目。使用时还受 [NOTICE](./NOTICE) 中的补充条款约束：须保留服务中 `title`、`Server`、`User-Agent` 等字段里的 `ZLMediaKit` 字样。

本项目也零碎地使用了一些其他的[开源代码](https://docs.zlmediakit.com/zh/reference/resources/dependency)，在商用的情况下请自行替代或剔除。使用本项目代码时，也应该在授权协议中同时表明本项目依赖的第三方库的协议。

由于使用本项目而产生的商业纠纷或侵权行为一概与本项目及开发者无关，请自行承担法律风险。

## 特别感谢

本项目采用了[老陈](https://github.com/ireader)的 [media-server](https://github.com/ireader/media-server) 库，TS、fMP4、MP4、PS 容器格式的复用和解复用都依赖它。在实现本项目诸多功能时，老陈多次给予了无私、热情、关键的帮助，特此对他表示诚挚的感谢！

感谢[所有贡献者和支持者](https://docs.zlmediakit.com/zh/more/thanks)，包括但不限于代码贡献、问题反馈、资金捐赠等各种方式的支持。

同时感谢 JetBrains 对开源项目的支持，本项目使用 CLion 开发与调试：

[![JetBrains](https://resources.jetbrains.com/storage/products/company/brand/logos/CLion.svg)](https://jb.gg/OpenSourceSupport)

English | [简体中文](./README_zh.md)

![logo](https://raw.githubusercontent.com/ZLMediaKit/ZLMediaKit/master/www/logo.png)

# A high-performance, carrier-grade streaming media server framework based on C++11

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

**[Documentation](https://docs.zlmediakit.com/)** | [Installation guide](https://docs.zlmediakit.com/tutorial) | [RESTful API](https://docs.zlmediakit.com/guide/media_server/restful_api) | [Web Hook](https://docs.zlmediakit.com/guide/media_server/web_hook_api) | [How it works](https://docs.zlmediakit.com/reference/architecture)

## Project positioning

ZLMediaKit is a general-purpose streaming media server and development framework. It can be used for live streaming, video on demand, real-time audio and video, streaming media distribution and relay, IoT, video surveillance and other scenarios. It is not limited to any industry.

- Commercial-grade streaming media server.
- Cross-platform streaming media solution for mobile and embedded systems.
- SDK for building your own network applications.

## Project features

- **It has long been a mature commercial server.** The project has been in continuous development since 2017, with more than 4,700 commits and more than 170 contributors so far. The code has passed long and extensive stability and performance tests. Several of the world's large technology companies use it in internal systems and external services, and it has been proven in commercial production for years.
- Developed with C++11 and avoids raw pointers. The code is stable and reliable, with high performance.
- Supports multiple protocols (RTMP, RTSP, HLS, DASH, HTTP-FLV, WebSocket-FLV, HTTP-TS, WebSocket-TS, HTTP-fMP4, WebSocket-fMP4, WebRTC, SRT, MP4, GB28181) and conversion between them.
- Developed with multiplexing, multithreading and asynchronous network IO. It has high concurrency performance and supports a massive number of client connections.
- Extreme performance: on the order of 100,000 players and 100 Gb/s of IO bandwidth on a single machine. See [performance testing](https://docs.zlmediakit.com/reference/test/performance_testing).
- Supports instant playback start and very low latency ([within 500 ms, as low as 100 ms](https://docs.zlmediakit.com/reference/test/delay_test)).
- Connects the protocol stacks of live streaming, real-time audio and video, and GB28181, with complete support for both RTMP and RTSP.
- Provides a complete [MediaServer](https://github.com/ZLMediaKit/ZLMediaKit/tree/master/server) server that you can deploy directly as a commercial server without any development.
- Provides a complete [RESTful API](https://docs.zlmediakit.com/guide/media_server/restful_api) and [Web Hook](https://docs.zlmediakit.com/guide/media_server/web_hook_api) that support rich business logic.
- Provides a complete standard [C API](https://github.com/ZLMediaKit/ZLMediaKit/tree/master/api/include) that you can use as an SDK or call from other languages.
- Full-featured, including clustering, on-demand protocol conversion, on-demand push and pull, playing before pushing, and resuming a push after a disconnect.
- Supports all platforms: Linux, macOS, iOS, Android and Windows.
- Supports instruction set platforms such as x86, ARM, RISC-V, MIPS, Loongson and Sunway.
- Fully supports IPv6 networks.
- Supports multi-track mode (multiple video or audio tracks in one stream).
- Supports H264, H265, AAC, G711, Opus, MP3, VP8, VP9 and AV1. JPEG, H266, ADPCM, SVAC, G722, G723, G729 and MP2 are partly supported. Not every protocol supports the same codecs, see the [feature list](https://docs.zlmediakit.com/guide).
- Excellent experience: see [exclusive features](https://docs.zlmediakit.com/reference/documents/exclusive_features).

## Supported protocols

```mermaid
---
title: Features
---
flowchart TD
    A[RTMP] -->|PUSH OR PULL| B(Incoming streaming protocol)
    AA[RTSP] -->|PUSH OR PULL| B
    AAA[HTTP-TS/HTTP-FLV/HLS] -->|PULL| B
    AAAA[MP4 file] -->|LOAD| B
    GB28181[GB28181] -->|PUSH| B
    WEBRTC[WEBRTC] -->|PUSH OR PULL| B
    SRT[SRT] -->|PUSH OR PULL| B
    EHOME[EHOME] -->|PUSH| B
    INPUT_OTHER[Other protocol] -->|PULL VIA FFMPEG| B
    B --> C{ZLMediaKit}
    C -->D[Output streaming protocol]
    D --> PUSHSTREAM[Push streaming]
    D-->MP4RECORD(MP4 recording)
    D-->WEBRTCPLAY(WEBRTC)
    D -->LIVESTREAM[Live stream]
    D-->SRTPLAY(SRT play)
    D-->VOD(VOD)
    LIVESTREAM-->RTSP(RTSP Live)
    LIVESTREAM-->FLV_LIVE(FLV Live)
    LIVESTREAM-->HLS_LIVE(HLS-TS/HLS-FMP4 Live)
    LIVESTREAM-->TS_LIVE(TS Live)
    LIVESTREAM-->FMP4_LIVE(FMP4 Live)
    LIVESTREAM-->DASH_LIVE(DASH Live)
    PUSHSTREAM-->RTSP_PUSH(RTSP)
    PUSHSTREAM-->RTMP_PUSH(RTMP)
    PUSHSTREAM-->GB28181_PUSH(GB28181)
    PUSHSTREAM-->SRT_PUSH(SRT)
    PUSHSTREAM-->WEBRTC_PUSH(WEBRTC)
    FLV_LIVE-->RTMP_P(RTMP)
    FLV_LIVE-->HTTP_FLV_P(HTTP-FLV)
    FLV_LIVE-->WEBSOCKET_FLV_P(WEBSOCKET-FLV)
    TS_LIVE-->HTTP_TS_P(HTTP-TS)
    TS_LIVE-->WEBSOCKET_TS_P(WEBSOCKET-TS)
    FMP4_LIVE-->HTTP_FMP4_P(HTTP-FMP4)
    FMP4_LIVE-->WEBSOCKET_FMP4_P(WEBSOCKET-FMP4)
```

| Protocol | Push to the server | Pull by the server | Playback | Push out to other servers |
| :-- | :-: | :-: | :-: | :-: |
| RTMP, RTMPS | ✅ | ✅ | ✅ | ✅ |
| RTSP, RTSPS | ✅ | ✅ | ✅ | ✅ |
| WebRTC (WHIP, WHEP) | ✅ | ✅ | ✅ | ✅ |
| SRT | ✅ | ✅ | ✅ | ✅ |
| HTTP-FLV | | ✅ | ✅ | |
| HTTP-TS | | ✅ | ✅ | |
| HLS (TS) | | ✅ | ✅ | |
| HLS (fMP4), DASH | | | ✅ | |
| HTTP-fMP4 | | | ✅ | |
| WebSocket (FLV, TS, fMP4) | | | ✅ | |
| GB28181, RTP (PS, TS, ES; ehome is receive only) | ✅ | ✅ TCP active mode | | ✅ |

Formats that are not in the table can be connected through an FFmpeg pull proxy.

## Main functions

- **RTMP and FLV**
  - Supports [RTMP-H265](https://github.com/ksvc/FFmpeg/wiki), [RTMP-OPUS](https://docs.zlmediakit.com/reference/resources/rtmp_support_for_h265_and_opus) and [enhanced-rtmp](https://github.com/veovera/enhanced-rtmp) (H265, VP8, VP9, AV1, Opus)
  - Supports HTTP[S]-FLV and WebSocket-FLV live streaming, and can also pull HTTP[S]-FLV
  - The pull proxy can generate silent audio
- **HLS and DASH**
  - Generates both TS and fMP4 segments, with a built-in HTTP file server
  - Uses cookie tracking to treat HLS playback like a long connection, which makes on-demand HLS pull, playback statistics and similar functions possible
  - Can pull HLS and convert it to RTSP, RTMP, MP4 and others
- **WebRTC**
  - Supports push and playback, conversion to and from other protocols, and the WHIP and WHEP protocols
  - **Supports single port, multithreading and client network connection migration (the only one in open source)**
  - Excellent NACK and jitter buffer algorithms with outstanding resistance to packet loss. Supports RTX and NACK packet loss retransmission in both uplink and downlink
  - Supports TWCC dynamic bitrate adjustment, REMB, PLI, SR and RR RTCP, and RTP extension parsing
  - Supports GOP buffering, so playback starts instantly
  - Supports simulcast push, datachannel, WebRTC over TCP and two-way echo test
  - [Supports ice-full, pulling and pushing as a WebRTC client, and P2P mode](./webrtc/USAGE.md)
- **[SRT](https://docs.zlmediakit.com/guide/protocol/srt)**
  - As a server, supports push and playback (TS container); as a client, can also pull and push
- **RTSP**
  - Supports the four transport modes RTP over UDP, RTP over TCP, RTP over HTTP and RTP multicast. Push supports UDP and TCP
  - Server and client fully support Basic and Digest login authentication, with a fully asynchronous and configurable authentication interface
  - The pull proxy can generate silent audio
  - Supports devices such as Amazon Echo Show
- **Recording and VOD**
  - Supports recording to MP4, HLS and FLV (FLV through the C API)
  - MP4 files can be played on demand over RTSP, RTMP, HTTP-FLV, WebSocket-FLV, HTTP-TS, HTTP-fMP4 and WebRTC, with seek
- **HTTP and WebSocket**
  - The server supports directory indexes, file download, form submission, cross-origin access, cookies and authentication for file access. You can use it as a web backend development framework
  - The client provides a file downloader (with resume support), an API requester and a file uploader
  - Supports WebSocket server and client
- **Cluster**
  - Supports cluster deployment in origin pull mode. Origin pull supports RTSP, RTMP, HLS, HTTP-TS and HTTP-FLV, and edge servers support HLS
  - Supports multiple origin servers, pulled in round robin
- **Business and operations**
  - Supports a rich set of Web Hook events, such as traffic statistics and push and pull authentication
  - Supports on-demand pull, and stops pulling automatically when nobody is watching. Supports playing before pushing, so that playback is more likely to succeed when a stream is pushed only at the moment it is needed
  - Supports demuxing and protocol conversion on demand: they start only when someone is watching, which lowers CPU usage
  - If an RTSP, RTMP or WebRTC push disconnects abnormally, the publisher can reconnect within the timeout and continue pushing, and players do not notice
  - Supports an FFmpeg pull proxy for streams of any format, and an HTTP API that generates and returns real-time snapshots
  - Supports hot reloading of the configuration file and SSL certificates
  - Supports virtual hosts, which can isolate different domain names
- **GB28181 and RTP**
  - Supports PS, TS, ES and ehome push over UDP and TCP, converted to RTSP, RTMP, HLS and other protocols
  - Supports pushing streams of other protocols out as ES, PS or TS, over UDP or TCP, in active and passive modes, and provides the corresponding RESTful API
  - Supports GB28181 active pull mode and two-way voice talk

For the complete list and the codecs supported by each protocol, see the [feature list](https://docs.zlmediakit.com/guide).

## Quick start

1. Start the server:

   ```bash
   docker run -id -p 1935:1935 -p 8080:80 -p 8443:443 -p 8554:554 -p 10000:10000 -p 10000:10000/udp -p 8000:8000 -p 8000:8000/udp -p 9000:9000/udp zlmediakit/zlmediakit:master
   ```

2. Push a test stream. You need to install [FFmpeg](https://ffmpeg.org/download.html) first:

   ```bash
   ffmpeg -re -f lavfi -i testsrc2=size=1280x720:rate=25 -f lavfi -i sine=frequency=440 -c:v libx264 -preset veryfast -pix_fmt yuv420p -g 50 -c:a aac -f flv rtmp://127.0.0.1/live/test
   ```

3. Open another terminal and play it:

   ```bash
   ffplay -rtsp_transport tcp rtsp://127.0.0.1:8554/live/test
   ```

You can also use other protocols for playback. For example, open one of these addresses in VLC:

| Protocol | Address |
| :-- | :-- |
| RTMP | `rtmp://127.0.0.1/live/test` |
| HTTP-FLV | `http://127.0.0.1:8080/live/test.live.flv` |
| HLS | `http://127.0.0.1:8080/live/test/hls.m3u8` |
| HTTP-TS | `http://127.0.0.1:8080/live/test.live.ts` |

For more addresses, see the [playback URL rules](https://docs.zlmediakit.com/guide/media_server/play_url_rules). To play over WebRTC, set `rtc.externIP` first. See [how to use WebRTC](https://docs.zlmediakit.com/guide/protocol/webrtc/webrtc_compilation_and_use).

## How to use

You can use ZLMediaKit in three ways:

1. As a standalone streaming media server. If you do not want to do C/C++ development, see the [RESTful API](https://docs.zlmediakit.com/guide/media_server/restful_api) and [Web Hook](https://docs.zlmediakit.com/guide/media_server/web_hook_api).
2. As an SDK, through the C API. See the [header files](https://github.com/ZLMediaKit/ZLMediaKit/tree/master/api/include).
3. If you want to do C/C++ development to add business logic and functions, see the [test programs](https://github.com/ZLMediaKit/ZLMediaKit/tree/master/tests) and [how it works](https://docs.zlmediakit.com/reference/architecture).

## Download and install

### Docker images

The images are built and pushed automatically by GitHub Actions and stay up to date with the code on the master branch. x86_64 and ARM64 are supported.

Besides the `master` image above, there is an image with the [PyMKUI](https://github.com/ZLMediaKit/pymkui) admin system enabled, which provides a web management interface:

```bash
docker run -id -p 1935:1935 -p 8080:80 -p 8443:443 -p 8554:554 -p 10000:10000 -p 10000:10000/udp -p 8000:8000 -p 8000:8000/udp -p 9000:9000/udp zlmediakit/zlmediakit:master_py
```

You can also build the image from the Dockerfile:

```bash
bash build_docker_images.sh -t build -m Release
```

### Binaries

GitHub Actions builds, packages and uploads the binaries automatically. Download the latest SDK libraries and executables from [issue #483](https://github.com/ZLMediaKit/ZLMediaKit/issues/483).

### Build from source

**Before you build, be sure to read the [installation guide](https://docs.zlmediakit.com/tutorial) carefully and follow it.** You can also [install with vcpkg](https://docs.zlmediakit.com/guide/install/install_zlmediakit_using_vcpkg).

## Who uses it

ZLMediaKit has been recognized by many companies and individual developers. According to the author's incomplete count, its users include several of the world's large technology companies, well-known internet giants, leading cloud service providers in China, several well-known AI unicorns, and a large number of small and medium-sized companies. Many of them use it in internal systems that cannot be made public.

The ones that can be checked in public sources are:

- Chip and development board vendors: examples or documentation from [Rockchip](https://github.com/airockchip/rknn-toolkit2), [D-Robotics](https://github.com/D-Robotics/rdk_doc) and [Canaan](https://github.com/kendryte/k230_rtos_docs)
- 3D engines: [osgverse](https://github.com/xarray/osgverse)
- IoT platforms: [FastBee](https://github.com/beecue/FastBee)
- GB28181 platforms: [wvp-GB28181-pro](https://github.com/648540858/wvp-GB28181-pro), [AKStream](https://github.com/chatop2020/AKStream), [srs-sip](https://github.com/ossrs/srs-sip)

For the sources, see the [use cases](https://docs.zlmediakit.com/more/use_cases). You are welcome to leave your company name and a description of your project in [issue #511](https://github.com/ZLMediaKit/ZLMediaKit/issues/511) to endorse this project. Thank you for your support!

## Related projects

- Players: [h265web.js](https://github.com/numberwolf/h265web.js), [jessibuca](https://github.com/langhuihui/jessibuca), [wsPlayer](https://github.com/v354412101/wsPlayer), [WebRTC-Vue-Demo](https://github.com/Heartbreaker16/ZLMediaKit-WebRTC-Vue-Demo), [Android RTCPlayer](https://github.com/leo94666/RTCPlayer)
- Web management sites: [PyMKUI](https://github.com/ZLMediaKit/pymkui) (official), [zlm_webassist](https://github.com/1002victor/zlm_webassist), [AKStreamNVR](https://github.com/langmansh/AKStreamNVR), [StreamUI](https://github.com/lmk123568/StreamUI), [Voglander](https://github.com/lunasaw/voglander)
- SDKs: [Spring Boot starter](https://github.com/lunasaw/zlm-spring-boot-starter), [Java](https://github.com/lidaofu-hub/j_zlm_sdk), [C#](https://github.com/malegend/ZLMediaKit.Autogen), [metaRTC](https://github.com/metartc/metaRTC)
- Operations: [ZLMediaKit_exporter](https://github.com/guohuachan/ZLMediaKit_exporter) (Prometheus)
- GB28181 and video management platforms: [wvp-GB28181-pro](https://github.com/648540858/wvp-GB28181-pro), [AKStream](https://github.com/chatop2020/AKStream), [gosip](https://github.com/panjjo/gosip), [Quanshi video surveillance system](https://github.com/2929004360/ruoyi-qs-nvr)

For a description of each project, see [related projects](https://docs.zlmediakit.com/more/collaborative_projects).

## Commercial edition (closed source)

The [commercial edition](https://github.com/xia-chu/zlmediakit-pro) (closed source) is based on the latest open source code and adds these features: audio and video transcoding (automatic selection of hardware or software, on-demand transcoding, filters, encoding and decoding fully on the GPU), JT1078 (Chinese vehicle video standard), IPTV (multicast pull, TS pass-through), S3 cloud storage, WebRTC cluster (for Kubernetes deployment), AI inference (YOLO, with TensorRT, ONNX Runtime and Ascend CANN), and a WebRTC MCU voice chat room (supports 100 speakers).

For the detailed features, see the [introduction to the commercial edition](https://docs.zlmediakit.com/more/pro_edition).

## Usage reporting

The program sends usage information over HTTP to `report.zlmediakit.com` 5 minutes after it starts, and once an hour after that. It is used to count running instances.

- **Sent:** operating system, CPU architecture, compiler, C++ standard version and build type, software version (with git commit, branch name and build time), program name, start time, features enabled at build time, a random string, and the entire `[protocol]` section of the configuration file, which includes the path where recordings are saved. The server can also see the source IP address.
- **Not sent:** stream names, playback URLs, secrets and viewer information.
- **To turn it off:** build with `-DDISABLE_REPORT=ON`.

## How to ask questions

1. First read the [documentation](https://docs.zlmediakit.com/) and the [FAQ](https://docs.zlmediakit.com/guide/faq), and search the existing issues if necessary.
2. If the problem is still not solved, open an [issue](https://github.com/ZLMediaKit/ZLMediaKit/issues/new/choose). For questions about usage, you can also talk with other users in [Discussions](https://github.com/ZLMediaKit/ZLMediaKit/discussions).
3. If you need faster and more attentive technical support, you can join the paid [Knowledge Planet](https://github.com/ZLMediaKit/ZLMediaKit/issues/2364), a Chinese community.

Please [report security vulnerabilities privately](https://github.com/ZLMediaKit/ZLMediaKit/security/advisories/new), not in public. If you want to contribute code, see [contributing](https://docs.zlmediakit.com/contributing).

## Contact

- Email: <1213642868@qq.com> (questions about this project or about streaming media belong in issues; we do not answer them by email)
- Follow the WeChat Official Account to get the latest news:

  <img width="200" alt="WeChat Official Account QR code" src="https://user-images.githubusercontent.com/11495632/232451702-4c50bc72-84d8-4c94-af2b-57290088ba7a.png">

- You can also choose to join the paid Knowledge Planet, a Chinese community, to ask questions, get materials and join the WeChat technical group:

  <img width="300" alt="Knowledge Planet QR code" src="https://user-images.githubusercontent.com/11495632/231946329-aa8517b0-3cf5-49cf-8c75-a93ed58cb9d2.png">

## License

The project's own code is licensed under the permissive [MIT license](./LICENSE). You can freely use it in commercial and non-commercial projects as long as you keep the copyright information. Use is also subject to the supplementary terms in [NOTICE](./NOTICE): you must keep the `ZLMediaKit` name in the `title`, `Server`, `User-Agent` and similar fields of the service.

The project also uses some scattered pieces of other [open source code](https://docs.zlmediakit.com/reference/resources/dependency). For commercial use, replace or remove them yourself. When you use the code of this project, your license agreement should also state the licenses of the third-party libraries that this project depends on.

The project and its developers have nothing to do with any commercial dispute or infringement caused by the use of this project. You bear the legal risk yourself.

## Special thanks

This project uses [Lao Chen](https://github.com/ireader)'s [media-server](https://github.com/ireader/media-server) library. Muxing and demuxing of the TS, fMP4, MP4 and PS container formats all depend on it. While many features of this project were being built, Lao Chen gave selfless, enthusiastic and crucial help many times. We express our sincere thanks to him!

Thanks to [all contributors and supporters](https://docs.zlmediakit.com/more/thanks) for every kind of support, including but not limited to code contributions, problem reports and donations.

Thanks also to JetBrains for supporting open source projects. This project is developed and debugged with CLion:

[![JetBrains](https://resources.jetbrains.com/storage/products/company/brand/logos/CLion.svg)](https://jb.gg/OpenSourceSupport)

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

ZLMediaKit is a general-purpose streaming media server and development framework. It can be used for live streaming, video on demand, real-time audio and video, streaming media distribution and relay, IoT, video surveillance and other scenarios. It is not limited to any industry. You can use it in these ways:

- **Commercial-grade streaming media server.** No development needed: deploy [MediaServer](https://github.com/ZLMediaKit/ZLMediaKit/tree/master/server) directly and integrate it with your own application through the [RESTful API](https://docs.zlmediakit.com/guide/media_server/restful_api) and [Web Hook](https://docs.zlmediakit.com/guide/media_server/web_hook_api). You do not need to write C/C++.
- **Cross-platform streaming media solution for mobile and embedded systems.** Embed it in your program as an SDK through the standard [C API](https://github.com/ZLMediaKit/ZLMediaKit/tree/master/api/include), which can also be called from other languages.
- **SDK for building your own network applications.** Use C/C++ to add business logic and functions. See the [test programs](https://github.com/ZLMediaKit/ZLMediaKit/tree/master/tests) and [how it works](https://docs.zlmediakit.com/reference/architecture).

**[Documentation](https://docs.zlmediakit.com/)** | [Installation guide](https://docs.zlmediakit.com/tutorial) | [RESTful API](https://docs.zlmediakit.com/guide/media_server/restful_api) | [Web Hook](https://docs.zlmediakit.com/guide/media_server/web_hook_api) | [How it works](https://docs.zlmediakit.com/reference/architecture)

## Project features

- **It has long been a mature, commercial-grade server.** The project has been in continuous development since 2017, with more than 4,700 commits and more than 170 contributors so far. The code has passed long and extensive stability and performance tests. Several of the world's large technology companies use it in internal systems and external services, and it has been proven in commercial production for years.
- **High performance.** It is developed with C++11 and avoids raw pointers, and the code is stable and reliable. It uses multiplexing, multithreading and asynchronous network IO, supports a massive number of client connections, and reaches on the order of 100,000 players and 100 Gb/s of IO bandwidth on a single machine. See [performance testing](https://docs.zlmediakit.com/reference/test/performance_testing).
- **Instant start, low latency.** Supports instant playback start and very low latency ([within 500 ms, as low as 100 ms](https://docs.zlmediakit.com/reference/test/delay_test)).
- **Comprehensive protocol support with automatic conversion.** Connects the protocol stacks of live streaming, real-time audio and video, and GB28181, with complete support for both RTMP and RTSP. A stream that comes in over one protocol can be converted to other protocols for playback, recording and relay push. Supports protocol conversion on demand: it starts only when someone is watching, which lowers CPU usage.
- **Full-featured WebRTC.** **Supports single port, multithreading and client network connection migration (the only one in open source)**, with excellent NACK and jitter buffer algorithms and outstanding resistance to packet loss. Supports WHIP, WHEP, simulcast, datachannel and P2P.
- **Easy to integrate with your application.** There are RESTful APIs for operations such as pull, relay push, recording, snapshots and kicking clients off. Events such as push and playback authentication, streams going online and offline, traffic statistics and nobody watching are all reported to your application server through Web Hooks.
- **Suited to long-running online services.** If an RTSP, RTMP or WebRTC push disconnects abnormally, the publisher can reconnect within the timeout, and players do not notice. Supports push and pull on demand: viewers can start playback first and wait for the stream to come online, so that playback is more likely to succeed when a stream is pushed only at the moment it is needed; pulling stops automatically when nobody is watching. Supports cluster deployment in origin pull mode.
- **All platforms.** Supports Linux, macOS, iOS, Android and Windows, and instruction sets such as x86, ARM, RISC-V, MIPS, Loongson and Sunway. Fully supports IPv6 networks.

For more of what sets it apart from similar projects, see [exclusive features](https://docs.zlmediakit.com/reference/documents/exclusive_features).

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

- **Codecs:** H264, H265, AAC, G711, Opus, MP3, VP8, VP9 and AV1 are supported. JPEG, H266, ADPCM, SVAC, G722, G723, G729 and MP2 are partly supported. Not every protocol supports the same codecs, see the [feature list](https://docs.zlmediakit.com/guide).
- **Multiple tracks:** one stream can contain multiple video or audio tracks.
- **Other formats:** formats that are not in the table can be connected through an FFmpeg pull proxy.

## Main functions

- **Recording and VOD:** records to MP4, HLS and FLV (FLV through the C API). MP4 files can be played on demand over RTSP, RTMP, HTTP-FLV, WebSocket-FLV, HTTP-TS, HTTP-fMP4 and WebRTC, with seek.
- **RTMP and FLV:** supports [enhanced-rtmp](https://github.com/veovera/enhanced-rtmp) (H265, VP8, VP9, AV1, Opus), and also the [RTMP-H265](https://github.com/ksvc/FFmpeg/wiki) and [RTMP-OPUS](https://docs.zlmediakit.com/reference/resources/rtmp_support_for_h265_and_opus) extensions.
- **HLS and DASH:** generates both TS and fMP4 segments, with a built-in HTTP file server. Uses cookie tracking to treat HLS playback like a long connection, so that on-demand pull, playback statistics and similar functions also work with HLS.
- **WebRTC:** supports RTX and NACK packet loss retransmission in both uplink and downlink, adjusts the bitrate dynamically with TWCC, uses GOP buffering for instant playback start, and supports WebRTC over TCP. Supports ice-full, and can [pull and push as a client, with P2P mode](./webrtc/USAGE.md).
- **RTSP:** supports the four transport modes RTP over UDP, RTP over TCP, RTP over HTTP and RTP multicast (push supports UDP and TCP). Server and client both support Basic and Digest login authentication.
- **[SRT](https://docs.zlmediakit.com/guide/protocol/srt):** as a server, supports push and playback (TS container); as a client, can also pull and push.
- **GB28181 and RTP:** receives PS, TS, ES and ehome push over UDP and TCP, and can also push streams of other protocols out as PS, TS or ES, in active and passive modes. Supports active pull mode and two-way voice talk.
- **Cluster:** origin pull supports RTSP, RTMP, HLS, HTTP-TS and HTTP-FLV, and edge servers support HLS. Multiple origin servers are supported, pulled in round robin.
- **HTTP and WebSocket:** the built-in HTTP server supports file download, cross-origin access, cookies and authentication for file access, and can be used as a web backend development framework. There are also a WebSocket server and client, and an HTTP downloader with resume support.
- **Operations:** supports hot reloading of the configuration file and SSL certificates, real-time snapshots, generating silent audio for pulled streams, and isolating different domain names with virtual hosts.

For the complete list, see the [feature list](https://docs.zlmediakit.com/guide).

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

## Download and install

- **Docker:** the images are built and pushed automatically by GitHub Actions and stay up to date with the code on the master branch. x86_64 and ARM64 are supported. Published tags:
  - `master` (and the matching branch/version tags): full image with FFmpeg CLI and debugging tools (`vim`, `curl`, `wget`, `gdb`).
  - `master-slim` (tag suffix `-slim`): minimal runtime image without FFmpeg CLI or debugging tools; FFmpeg-dependent APIs such as `addFFmpegSource` are unavailable.
  - `master_py` (tag suffix `_py`): has the [PyMKUI](https://github.com/ZLMediaKit/pymkui) admin system enabled.
  You can also build the image yourself: `bash build_docker_images.sh -t build -m Release`.
- **Binaries:** GitHub Actions builds, packages and uploads them automatically. Download the latest SDK libraries and executables from [issue #483](https://github.com/ZLMediaKit/ZLMediaKit/issues/483).
- **vcpkg:** see [install with vcpkg](https://docs.zlmediakit.com/guide/install/install_zlmediakit_using_vcpkg).
- **Build from source:** **Before you build, be sure to read the [installation guide](https://docs.zlmediakit.com/tutorial) carefully and follow it.**

## Who uses it

ZLMediaKit is a general-purpose streaming media server and development framework, and its users come from all kinds of industries. According to the author's incomplete count, they include several of the world's large technology companies, well-known internet giants, leading cloud service providers in China, several well-known AI unicorns, and many small and medium-sized companies and individual developers. Quite a few companies use it in internal systems, which they cannot make public. For details, see the [use cases](https://docs.zlmediakit.com/more/use_cases).

## Related projects

There are already many projects that can be used together with ZLMediaKit, for example the players [h265web.js](https://github.com/numberwolf/h265web.js) and [jessibuca](https://github.com/langhuihui/jessibuca); the official web management site [PyMKUI](https://github.com/ZLMediaKit/pymkui); SDKs for [Java](https://github.com/lidaofu-hub/j_zlm_sdk), [C#](https://github.com/malegend/ZLMediaKit.Autogen) and [Spring Boot](https://github.com/lunasaw/zlm-spring-boot-starter); the Prometheus monitoring tool [ZLMediaKit_exporter](https://github.com/guohuachan/ZLMediaKit_exporter); and the GB28181 platforms [wvp-GB28181-pro](https://github.com/648540858/wvp-GB28181-pro) and [AKStream](https://github.com/chatop2020/AKStream). For the complete list and a description of each project, see [related projects](https://docs.zlmediakit.com/more/collaborative_projects).

## Commercial edition (closed source)

The [commercial edition](https://github.com/xia-chu/zlmediakit-pro) (closed source) is based on the latest open source code and adds these features: audio and video transcoding (automatic selection of hardware or software, on-demand transcoding, filters, encoding and decoding fully on the GPU), JT1078 (Chinese vehicle video standard), IPTV (multicast pull, TS pass-through), S3 cloud storage, WebRTC cluster (for Kubernetes deployment), AI inference (YOLO, with TensorRT, ONNX Runtime and Ascend CANN), and a WebRTC MCU voice chat room (supports 100 speakers).

For the detailed features, see the [introduction to the commercial edition](https://docs.zlmediakit.com/more/pro_edition).

## Usage reporting

The program sends usage information over HTTP to `report.zlmediakit.com` 5 minutes after it starts, and once an hour after that. It is used to count running instances. It includes system, build and version information, the program name, and the entire `[protocol]` section of the configuration file (including the path where recordings are saved). It does not include stream names, playback URLs, secrets or viewer information. Build with `-DDISABLE_REPORT=ON` to turn it off. For a description of each field, see [usage reporting](https://docs.zlmediakit.com/more/usage_report).

## Questions, contributing and contact

- **Questions:** first read the [documentation](https://docs.zlmediakit.com/) and the [FAQ](https://docs.zlmediakit.com/guide/faq), and search the existing issues if necessary. If the problem is still not solved, open an [issue](https://github.com/ZLMediaKit/ZLMediaKit/issues/new/choose). For questions about usage, you can also talk with other users in [Discussions](https://github.com/ZLMediaKit/ZLMediaKit/discussions).
- **Security vulnerabilities:** please [report them privately](https://github.com/ZLMediaKit/ZLMediaKit/security/advisories/new), not in public.
- **Contributing code:** see [contributing](https://docs.zlmediakit.com/contributing).
- **Contact:** if you need faster and more attentive technical support, you can choose to join [Knowledge Planet (a paid Chinese community)](https://github.com/ZLMediaKit/ZLMediaKit/issues/2364). For the email address and the QR codes of the WeChat official account and Knowledge Planet, see [contact us](https://docs.zlmediakit.com/more/contact).

## License

The project's own code is licensed under the permissive [MIT license](./LICENSE). You can freely use it in commercial and non-commercial projects as long as you keep the copyright information. Use is also subject to the supplementary terms in [NOTICE](./NOTICE): you must keep the `ZLMediaKit` name in the `title`, `Server`, `User-Agent` and similar fields of the service.

The project also uses some scattered pieces of other [open source code](https://docs.zlmediakit.com/reference/resources/dependency). For commercial use, replace or remove them yourself. When you use the code of this project, your license agreement should also state the licenses of the third-party libraries that this project depends on.

The project and its developers have nothing to do with any commercial dispute or infringement caused by the use of this project. You bear the legal risk yourself.

## Special thanks

This project uses [Lao Chen](https://github.com/ireader)'s [media-server](https://github.com/ireader/media-server) library. Muxing and demuxing of the TS, fMP4, MP4 and PS container formats all depend on it. While many features of this project were being built, Lao Chen gave selfless, enthusiastic and crucial help many times. We express our sincere thanks to him!

Thanks to [all contributors and supporters](https://docs.zlmediakit.com/more/thanks) for every kind of support, including but not limited to code contributions, problem reports and donations.

Thanks also to JetBrains for supporting open source projects. This project is developed and debugged with CLion:

[![JetBrains](https://resources.jetbrains.com/storage/products/company/brand/logos/CLion.svg)](https://jb.gg/OpenSourceSupport)

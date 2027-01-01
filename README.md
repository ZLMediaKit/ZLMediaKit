English | [简体中文](./README_zh.md)

![logo](https://raw.githubusercontent.com/ZLMediaKit/ZLMediaKit/master/www/logo.png)

# A high-performance, carrier-grade streaming media server framework based on C++11

[![license](https://img.shields.io/badge/license-MIT-green.svg)](https://github.com/ZLMediaKit/ZLMediaKit/blob/master/LICENSE)
[![linux](https://github.com/ZLMediaKit/ZLMediaKit/actions/workflows/linux.yml/badge.svg)](https://github.com/ZLMediaKit/ZLMediaKit/actions/workflows/linux.yml)
[![macos](https://github.com/ZLMediaKit/ZLMediaKit/actions/workflows/macos.yml/badge.svg)](https://github.com/ZLMediaKit/ZLMediaKit/actions/workflows/macos.yml)
[![windows](https://github.com/ZLMediaKit/ZLMediaKit/actions/workflows/windows.yml/badge.svg)](https://github.com/ZLMediaKit/ZLMediaKit/actions/workflows/windows.yml)
[![android](https://github.com/ZLMediaKit/ZLMediaKit/actions/workflows/android.yml/badge.svg)](https://github.com/ZLMediaKit/ZLMediaKit/actions/workflows/android.yml)
[![docker](https://img.shields.io/docker/pulls/zlmediakit/zlmediakit)](https://hub.docker.com/r/zlmediakit/zlmediakit/tags)

Push one stream and play it over RTSP, RTMP, HLS, HTTP-FLV, WebRTC, SRT and other protocols. You can deploy it as a server, or embed it in your program as an SDK.

**[Documentation](https://docs.zlmediakit.com/)** | [Installation guide](https://docs.zlmediakit.com/tutorial) | [RESTful API](https://docs.zlmediakit.com/guide/media_server/restful_api) | [Web Hook](https://docs.zlmediakit.com/guide/media_server/web_hook_api) | [How it works](https://docs.zlmediakit.com/reference/architecture)

## Why ZLMediaKit

- **Many protocols, converted automatically.** It accepts live streaming, video surveillance and real-time call protocols, so you do not need a separate service for each one. To save CPU, you can have it convert only when somebody is watching.
- **Controlled through an API.** There is a [RESTful API](https://docs.zlmediakit.com/guide/media_server/restful_api) for pulling streams, pushing them out to other servers, recording, taking snapshots and disconnecting clients. A [web hook](https://docs.zlmediakit.com/guide/media_server/web_hook_api) notifies your application server about publish and play authentication, streams going online and offline, and other events.
- **High capacity on a single machine.** In a [test](https://docs.zlmediakit.com/reference/test/performance_testing) on a server with 4 cores and 8 threads, 32,200 RTSP players used only 235% CPU (800% is full load) at a bitrate of 200 kbps.
- **Low latency.** Video starts instantly and latency is within 500 milliseconds, [as low as 100 milliseconds](https://docs.zlmediakit.com/reference/test/delay_test).
- **Full WebRTC support.** It supports WHIP, WHEP, simulcast, datachannel and P2P, uses a single port with multiple threads, and keeps clients connected when they change networks.
- **Reconnects and clusters.** When an RTSP, RTMP or WebRTC publisher drops briefly and reconnects, viewers do not notice. Viewers can start playback first and wait for the stream to come online. Multiple servers can form a cluster with origin pull.
- **Cross-platform.** It runs on Linux, macOS, Windows, Android and iOS, and supports x86, ARM, RISC-V, MIPS, Loongson and Sunway.

## Supported protocols

| Protocol | Push to the server | Pull by the server | Playback | Push out to other servers |
| :-- | :-: | :-: | :-: | :-: |
| RTSP, RTSPS | ✅ | ✅ | ✅ | ✅ |
| RTMP, RTMPS | ✅ | ✅ | ✅ | ✅ |
| WebRTC (WHIP, WHEP) | ✅ | ✅ | ✅ | ✅ |
| SRT | ✅ | ✅ | ✅ | ✅ |
| GB28181, RTP (PS, TS, ES; ehome is receive only) | ✅ | ✅ TCP active mode | | ✅ |
| HTTP-FLV | | ✅ | ✅ | |
| HTTP-TS | | ✅ | ✅ | |
| HLS (TS) | | ✅ | ✅ | |
| HLS (fMP4), DASH | | | ✅ | |
| HTTP-fMP4 | | | ✅ | |
| WebSocket (FLV, TS, fMP4) | | | ✅ | |

- Codecs: H264, H265, AAC, G711, Opus, MP3, VP8, VP9, AV1. For other codecs, see the [feature list](https://docs.zlmediakit.com/guide).
- Records to MP4 and HLS. MP4 files can be played on demand, with seeking.
- Formats that are not in the table can be pulled in with FFmpeg.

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

You can also play the same stream over other protocols. For example, open one of these addresses in VLC:

| Protocol | Address |
| :-- | :-- |
| RTMP | `rtmp://127.0.0.1/live/test` |
| HTTP-FLV | `http://127.0.0.1:8080/live/test.live.flv` |
| HLS | `http://127.0.0.1:8080/live/test/hls.m3u8` |
| HTTP-TS | `http://127.0.0.1:8080/live/test.live.ts` |

For more addresses, see the [playback URL rules](https://docs.zlmediakit.com/guide/media_server/play_url_rules). To play over WebRTC, set `rtc.externIP` first. See [how to use WebRTC](https://docs.zlmediakit.com/guide/protocol/webrtc/webrtc_compilation_and_use).

## Download and install

- **Docker:** CI publishes the following tags to `zlmediakit/zlmediakit`:
  - `master` (and the matching branch/version tags): follows the master branch; full image with FFmpeg CLI and debugging tools (`vim`, `curl`, `wget`, `gdb`).
  - `master-slim` (same tag with `-slim` suffix): minimal runtime image without FFmpeg CLI or debugging tools; FFmpeg-dependent APIs such as `addFFmpegSource` are unavailable.
  - `master_py` (same tag with `_py` suffix): also includes the web management UI [PyMKUI](https://github.com/ZLMediaKit/pymkui).
- **Prebuilt binaries:** download the server and SDK from [issue #483](https://github.com/ZLMediaKit/ZLMediaKit/issues/483).
- **vcpkg:** see [installing with vcpkg](https://docs.zlmediakit.com/guide/install/install_zlmediakit_using_vcpkg).
- **Build from source:** see the [installation guide](https://docs.zlmediakit.com/tutorial).

## Use it as an SDK

Other languages and programs can call the [C API](https://github.com/ZLMediaKit/ZLMediaKit/tree/master/api/include). If you develop in C++, see the [test programs](https://github.com/ZLMediaKit/ZLMediaKit/tree/master/tests) and [how it works](https://docs.zlmediakit.com/reference/architecture).

## Who uses it

- Open source projects: [wvp-GB28181-pro](https://github.com/648540858/wvp-GB28181-pro), [AKStream](https://github.com/chatop2020/AKStream), [FastBee](https://github.com/beecue/FastBee), [osgverse](https://github.com/xarray/osgverse), [srs-sip](https://github.com/ossrs/srs-sip)
- Examples or documentation from chip and development board vendors: [Rockchip](https://github.com/airockchip/rknn-toolkit2), [D-Robotics](https://github.com/D-Robotics/rdk_doc), [Canaan](https://github.com/kendryte/k230_rtos_docs)

For sources and more examples, see the [use cases](https://docs.zlmediakit.com/more/use_cases). If you use it too, leave a comment on [issue #511](https://github.com/ZLMediaKit/ZLMediaKit/issues/511).

For companion management platforms, players and SDKs in various languages, see [related projects](https://docs.zlmediakit.com/more/collaborative_projects).

## Commercial edition (closed source)

The [commercial edition](https://github.com/xia-chu/zlmediakit-pro) adds transcoding, JT1078, IPTV, S3 cloud storage, WebRTC clustering, AI inference and other features to the open source edition. See the [introduction to the commercial edition](https://docs.zlmediakit.com/more/pro_edition).

## Usage reporting

The program sends usage information over HTTP to `report.zlmediakit.com` 5 minutes after it starts, and once an hour after that. It is used to count running instances.

- **Sent:** operating system, CPU architecture, compiler, C++ standard version and build type, software version (with git commit, branch name and build time), program name, start time, features enabled at build time, a random string, and the entire `[protocol]` section of the configuration file, which includes the path where recordings are saved. The server can also see the source IP address.
- **Not sent:** stream names, playback URLs, secrets and viewer information.
- **To turn it off:** build with `-DDISABLE_REPORT=ON`.

## Contribute and ask questions

- Questions about usage: check the [documentation](https://docs.zlmediakit.com/) and the [FAQ](https://docs.zlmediakit.com/guide/faq) first, then talk with other users in [Discussions](https://github.com/ZLMediaKit/ZLMediaKit/discussions).
- Bug reports and feature requests: open an [issue](https://github.com/ZLMediaKit/ZLMediaKit/issues/new/choose).
- Security vulnerabilities: [report them privately](https://github.com/ZLMediaKit/ZLMediaKit/security/advisories/new), not in public.
- Code contributions: see [contributing](https://docs.zlmediakit.com/contributing).
- Paid consulting and other ways to reach us: see [contact us](https://docs.zlmediakit.com/more/contact).

## License

The project's own code is licensed under the MIT license, with the added requirement that you keep the `ZLMediaKit` name in the `title`, `Server`, `User-Agent` and similar fields of the service. See [LICENSE](./LICENSE) for details.

A small amount of third-party code in the project uses other licenses. Before commercial use, check the [dependencies and copyright notes](https://docs.zlmediakit.com/reference/resources/dependency), and replace or remove that code yourself.

## Acknowledgments

Thanks to [Lao Chen (ireader)](https://github.com/ireader) for [media-server](https://github.com/ireader/media-server). This project relies on it for TS, fMP4, MP4 and PS packaging, and Lao Chen (ireader) has also given crucial help many times. Thanks to [all contributors and supporters](https://docs.zlmediakit.com/more/thanks), and to [JetBrains](https://jb.gg/OpenSourceSupport) for providing CLion.

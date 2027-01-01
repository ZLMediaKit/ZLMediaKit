/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

/*
 * HTTP/HLS/DASH Cookie 鉴权边界回归用例 (GHSA-cc82-cw86-4c64)
 * 覆盖:
 *   1. 普通 HTTP 文件签发的非 HLS Cookie (attach._hls_data == nullptr) 通过 ?uid= 请求 .m3u8/.mpd 时，
 *      不触发空指针解引用崩溃，且必须重新触发 emitHlsPlayed (kBroadcastMediaPlayed / on_play)；
 *   2. 非 HLS Cookie (同目录、父目录、正向及负向缓存) 通过 Cookie 请求头访问 .m3u8/.mpd 时，
 *      不得跳过 emitHlsPlayed 直接读盘返回播放列表，同时不破坏父目录普通静态文件会话；
 *   3. 正常 HLS/HLS-fMP4/DASH Cookie 播放列表续期、外部 hls_save_path 分片 (.ts/.m4s/init.mp4) 访问、
 *      同前缀兄弟目录隔离 (GHSA-h32v-gggj-px26) 及跨流/跨协议隔离行为正确；
 *   4. attach._hls_data == nullptr 或空/异常附加数据在同步与异步 (MediaSource::findAsync) 路径上的空指针防御。
 */
/*
 * Regression tests for HTTP/HLS/DASH cookie authentication boundaries (GHSA-cc82-cw86-4c64)
 * Covers:
 *   1. Non-HLS cookies (attach._hls_data == nullptr) sent via ?uid= to .m3u8/.mpd requests must not
 *      dereference a null pointer and must trigger emitHlsPlayed (kBroadcastMediaPlayed / on_play);
 *   2. Non-HLS cookies (same-dir, parent-dir, positive, and negative cache entries) sent via the Cookie
 *      header to .m3u8/.mpd requests must not bypass emitHlsPlayed to serve playlists from disk, while
 *      preserving parent-directory HTTP static file sessions;
 *   3. Normal HLS/HLS-fMP4/DASH playlist cookie renewal, segment (.ts/.m4s/init.mp4) retrieval from an
 *      external hls_save_path, sibling-prefix isolation (GHSA-h32v-gggj-px26), and cross-stream/schema isolation;
 *   4. Null-pointer defenses when attach._hls_data == nullptr or cookie attachment data is missing across
 *      both synchronous and asynchronous (MediaSource::findAsync) code paths.
 */

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

#include "Common/MultiMediaSourceMuxer.h"
#include "Common/Parser.h"
#include "Common/config.h"
#include "Http/HttpCookieManager.h"
#include "Http/HttpFileManager.h"
#include "Http/HttpSession.h"
#include "Network/Session.h"
#include "Record/HlsMediaSource.h"
#include "Util/File.h"
#include "Util/NoticeCenter.h"
#include "Util/onceToken.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

namespace {

static const string kZlmCookieName = "ZLM_HTTP_COOKIE";

struct DummyAttach {
    int value;
    explicit DummyAttach(int v)
        : value(v) {}
};

void expect(bool cond, const string &message) {
    if (!cond) {
        throw runtime_error(message);
    }
}

class TestSession : public Session {
public:
    explicit TestSession(const Socket::Ptr &sock)
        : Session(sock) {}

    string get_local_ip() override { return "127.0.0.1"; }
    uint16_t get_local_port() override { return 8080; }
    string get_peer_ip() override { return "127.0.0.1"; }
    uint16_t get_peer_port() override { return 54321; }
    string getIdentifier() const override { return "hls-cookie-auth-bounds-session"; }

    void onRecv(const Buffer::Ptr &) override {}
    void onError(const SockException &) override {}
    void onManager() override {}
};

struct HttpAccessResponse {
    bool called;
    int code;
    string content_type;
    StrCaseMap headers;
    string body;

    HttpAccessResponse()
        : called(false)
        , code(0) {}
};

void writeTextFile(const string &path, const string &content) {
    FILE *fp = File::create_file(path.data(), "wb");
    expect(fp != nullptr, "failed to create test file: " + path);
    if (!content.empty()) {
        size_t written = fwrite(content.data(), 1, content.size(), fp);
        fclose(fp);
        expect(written == content.size(), "failed to write full test file: " + path);
        return;
    }
    fclose(fp);
}

Parser makeGetRequest(const string &target, const string &cookie_header = "", const string &host = "127.0.0.1") {
    string raw = "GET " + target + " HTTP/1.1\r\nHost: " + host + "\r\n";
    if (!cookie_header.empty()) {
        raw += "Cookie: " + cookie_header + "\r\n";
    }
    raw += "\r\n";
    Parser parser;
    parser.parse(raw.data(), raw.size());
    return parser;
}

string readBodyString(const HttpBody::Ptr &body) {
    if (!body || body->remainSize() <= 0) {
        return "";
    }
    auto buf = body->readData(static_cast<size_t>(body->remainSize()));
    return buf ? buf->toString() : "";
}

string extractCookiePair(const StrCaseMap &headers) {
    auto it = headers.find("Set-Cookie");
    if (it == headers.end()) {
        return "";
    }
    auto pos = it->second.find(';');
    return pos == string::npos ? it->second : it->second.substr(0, pos);
}

string extractCookieUuid(const string &cookie_pair) {
    const string prefix = kZlmCookieName + "=";
    if (cookie_pair.compare(0, prefix.size(), prefix) != 0) {
        return "";
    }
    return cookie_pair.substr(prefix.size());
}

class CookieTracker {
public:
    void trackPair(const string &cookie_pair) {
        auto uuid = extractCookieUuid(cookie_pair);
        if (!uuid.empty()) {
            _uuids.emplace_back(uuid);
        }
    }

    void trackUid(const string &uid) {
        if (!uid.empty()) {
            _uids.emplace_back(uid);
        }
    }

    void trackResponse(const HttpAccessResponse &res, const string &uid = "") {
        trackPair(extractCookiePair(res.headers));
        trackUid(uid);
    }

    void cleanup() {
        for (size_t i = 0; i < _uuids.size(); ++i) {
            auto c = HttpCookieManager::Instance().getCookie(kZlmCookieName, _uuids[i]);
            if (c) {
                HttpCookieManager::Instance().delCookie(c);
            }
        }
        for (size_t i = 0; i < _uids.size(); ++i) {
            while (true) {
                auto c = HttpCookieManager::Instance().getCookieByUid(kZlmCookieName, _uids[i]);
                if (!c) {
                    break;
                }
                HttpCookieManager::Instance().delCookie(c);
            }
        }
        _uuids.clear();
        _uids.clear();
    }

private:
    vector<string> _uuids;
    vector<string> _uids;
};

HttpAccessResponse invokeAccessSync(
    const EventPoller::Ptr &poller, const shared_ptr<TestSession> &session, const string &target,
    const string &cookie_header = "", const string &host = "127.0.0.1") {
    HttpAccessResponse result;
    poller->sync([&]() {
        Parser parser = makeGetRequest(target, cookie_header, host);
        HttpFileManager::onAccessPath(
            *session, parser,
            [&](int code, const string &content_type, const StrCaseMap &responseHeader, const HttpBody::Ptr &body) {
                result.called = true;
                result.code = code;
                result.content_type = content_type;
                result.headers = responseHeader;
                result.body = readBodyString(body);
            });
    });
    expect(result.called, "synchronous onAccessPath did not invoke callback for " + target);
    return result;
}

MultiMediaSourceMuxer::Ptr makeHlsOnlyOptionsMuxer(const MediaTuple &tuple, const string &hls_save_path) {
    ProtocolOption option;
    option.enable_rtmp = false;
    option.enable_rtsp = false;
    option.enable_hls = false;
    option.enable_hls_fmp4 = false;
    option.enable_ts = false;
    option.enable_fmp4 = false;
    option.enable_mp4 = false;
    option.enable_audio = false;
    option.add_mute_audio = false;
    option.auto_close = false;
    option.hls_save_path = hls_save_path;
    return make_shared<MultiMediaSourceMuxer>(tuple, 0.0f, option);
}

void runSuite(const string &work_dir) {
    const string http_root = work_dir + "www";
    const string hls_root = work_dir + "hls_root";

    // 在 http.rootPath 下放置静态文件及磁盘上的伪造/遗留 .m3u8/.mpd 文件，
    // 用于验证非 HLS Cookie 绝不会跳过 on_play 直接从磁盘泄漏播放列表
    writeTextFile(http_root + "/live/readme.txt", "PUBLIC_DIR_README");
    writeTextFile(http_root + "/live/stream/info.txt", "STREAM_HTTP_INFO");
    writeTextFile(http_root + "/live/stream/sample.aac", "HTTP_ROOT_SAMPLE_AAC");
    writeTextFile(http_root + "/live/stream/hls.m3u8", "DISK_LEAKED_HLS_M3U8");
    writeTextFile(http_root + "/live/stream/hls.fmp4.m3u8", "DISK_LEAKED_FMP4_M3U8");
    writeTextFile(http_root + "/live/stream/dash.mpd", "DISK_LEAKED_DASH_MPD");
    writeTextFile(http_root + "/live/same_root/sample.aac", "SAME_ROOT_SAMPLE_AAC");
    writeTextFile(http_root + "/live/stream_secret/secret.ts", "SIBLING_SECRET_TS");

    // 在外部 hls_save_path 下放置真实的直播分片文件 (模拟 GHSA-h2rp-qpff-pcrh 默认隔离目录)
    writeTextFile(hls_root + "/live/stream/2026-12-30/seg0.ts", "LIVE_TS_SEGMENT_PAYLOAD");
    writeTextFile(hls_root + "/live/stream/init.mp4", "LIVE_FMP4_INIT_PAYLOAD");
    writeTextFile(hls_root + "/live/stream/2026-12-30/seg0.m4s", "LIVE_DASH_M4S_PAYLOAD");
    writeTextFile(hls_root + "/live/stream_secret/2026-12-30/seg0.ts", "SECRET_STREAM_TS_PAYLOAD");

    mINI::Instance()[Http::kRootPath] = http_root;
    mINI::Instance()[Protocol::kHlsSavePath] = hls_root;
    mINI::Instance()[General::kEnableVhost] = false;
    mINI::Instance()[Http::kDirMenu] = true;
    mINI::Instance()[Http::kVirtualPath] = "";
    NoticeCenter::Instance().emitEvent(Broadcast::kBroadcastReloadConfig);

    auto poller = EventPollerPool::Instance().getPoller();
    auto socket = Socket::createSocket(poller);
    auto session = make_shared<TestSession>(socket);
    CookieTracker tracker;

    int http_access_calls = 0;
    string http_access_err;
    string http_access_scope;
    int http_access_life = 60;

    int media_played_calls = 0;
    string media_played_err;
    string last_played_schema;
    string last_played_stream;

    int listener_tag = 0;
    NoticeCenter::Instance().addListener(
        &listener_tag, Broadcast::kBroadcastHttpAccess, [&](BroadcastHttpAccessArgs) {
            (void)parser;
            (void)path;
            (void)file_path;
            (void)is_dir;
            (void)sender;
            ++http_access_calls;
            invoker(http_access_err, http_access_scope, http_access_life);
        });
    NoticeCenter::Instance().addListener(
        &listener_tag, Broadcast::kBroadcastMediaPlayed, [&](BroadcastMediaPlayedArgs) {
            (void)sender;
            ++media_played_calls;
            last_played_schema = args.schema;
            last_played_stream = args.stream;
            invoker(media_played_err);
        });

    MediaTuple main_tuple(DEFAULT_VHOST, "live", "stream", "");
    MediaTuple sub_tuple(DEFAULT_VHOST, "live", "stream/sub", "");
    MediaTuple same_root_tuple(DEFAULT_VHOST, "live", "same_root", "");
    auto main_muxer = makeHlsOnlyOptionsMuxer(main_tuple, hls_root);
    auto sub_muxer = makeHlsOnlyOptionsMuxer(sub_tuple, hls_root);
    auto same_root_muxer = makeHlsOnlyOptionsMuxer(same_root_tuple, http_root);

    HlsMediaSource::Ptr hls_ts_src;
    HlsMediaSource::Ptr hls_fmp4_src;
    HlsMediaSource::Ptr sub_hls_src;
    HlsMediaSource::Ptr same_root_hls_src;
    poller->sync([&]() {
        hls_ts_src = make_shared<HlsMediaSource>(HLS_SCHEMA, main_tuple);
        hls_ts_src->setListener(main_muxer);
        hls_ts_src->setIndexFile("#EXTM3U\n#EXT-X-TARGETDURATION:2\n2026-12-30/seg0.ts\n");

        hls_fmp4_src = make_shared<HlsMediaSource>(HLS_FMP4_SCHEMA, main_tuple);
        hls_fmp4_src->setListener(main_muxer);
        hls_fmp4_src->setIndexFile("#EXTM3U\n#EXT-X-MAP:URI=\"init.mp4\"\n2026-12-30/seg0.m4s\n");
        hls_fmp4_src->setMpdFile("<MPD type=\"dynamic\">LIVE_MPD_CONTENT</MPD>");

        sub_hls_src = make_shared<HlsMediaSource>(HLS_SCHEMA, sub_tuple);
        sub_hls_src->setListener(sub_muxer);
        sub_hls_src->setIndexFile("#EXTM3U\nSUB_STREAM_PLAYLIST\n");

        same_root_hls_src = make_shared<HlsMediaSource>(HLS_SCHEMA, same_root_tuple);
        same_root_hls_src->setListener(same_root_muxer);
        same_root_hls_src->setIndexFile("#EXTM3U\n#EXT-X-TARGETDURATION:2\nseg0.ts\n");
    });

    onceToken cleanup(nullptr, [&]() {
        NoticeCenter::Instance().delListener(&listener_tag);
        poller->sync([&]() {
            tracker.cleanup();
            same_root_hls_src.reset();
            sub_hls_src.reset();
            hls_fmp4_src.reset();
            hls_ts_src.reset();
            same_root_muxer.reset();
            sub_muxer.reset();
            main_muxer.reset();
            session.reset();
            socket.reset();
        });
    });

    // =========================================================================
    // 1. ?uid= 路径: 普通 HTTP 文件签发的非 HLS Cookie 请求 .m3u8/.fmp4.m3u8/.mpd
    //    不得触发 attach._hls_data 空指针解引用崩溃，且必须触发 emitHlsPlayed
    // =========================================================================
    {
        http_access_calls = 0;
        media_played_calls = 0;
        http_access_err = "";
        http_access_scope = "";
        http_access_life = 60;
        media_played_err = "on_play denied for uid";

        // 先通过普通文件获取非 HLS Cookie (attach._hls_data == nullptr)
        auto info_res = invokeAccessSync(poller, session, "/live/stream/info.txt?uid=uid_case_1");
        tracker.trackResponse(info_res, "uid=uid_case_1");
        expect(info_res.code == 200 && info_res.body == "STREAM_HTTP_INFO", "initial HTTP file access should succeed");
        expect(http_access_calls == 1 && media_played_calls == 0, "HTTP file access should trigger on_http_access once");

        auto cached_http_cookie = HttpCookieManager::Instance().getCookieByUid(kZlmCookieName, "uid=uid_case_1");
        expect(static_cast<bool>(cached_http_cookie), "non-HLS cookie should be cached by uid");
        expect(!HttpFileManager::hasValidHlsData(cached_http_cookie), "non-HLS cookie must have null _hls_data");

        // 再次请求同目录普通文件应命中非 HLS Cookie 缓存
        auto info_cached = invokeAccessSync(poller, session, "/live/stream/info.txt?uid=uid_case_1");
        expect(info_cached.code == 200 && http_access_calls == 1, "subsequent HTTP file request should hit cookie cache");

        // 状态矩阵断言: 非 HLS Cookie 可复用于普通文件，但绝不可复用于 HLS / HLS-fMP4 / DASH 播放列表
        MediaInfo http_mi("http://127.0.0.1/live/stream/info.txt");
        MediaInfo hls_mi("hls://127.0.0.1/live/stream");
        MediaInfo fmp4_mi("hls.fmp4://127.0.0.1/live/stream");
        expect(
            HttpFileManager::canReuseCookie(cached_http_cookie, "/live/stream/info.txt", http_mi),
            "non-HLS cookie should be reusable for regular HTTP files in scope");
        expect(
            !HttpFileManager::canReuseCookie(cached_http_cookie, "/live/stream/hls.m3u8", hls_mi),
            "non-HLS cookie must NOT be reusable for HLS playlist");
        expect(
            !HttpFileManager::canReuseCookie(cached_http_cookie, "/live/stream/dash.mpd", fmp4_mi),
            "non-HLS cookie must NOT be reusable for HLS-fMP4 / DASH playlist");

        // 携带同一 ?uid= 请求 hls.m3u8 (无 Cookie 头): 旧实现此处直接 SIGSEGV；修复后必须触发 on_play 并按拒绝返回 401
        auto m3u8_denied = invokeAccessSync(poller, session, "/live/stream/hls.m3u8?uid=uid_case_1");
        tracker.trackResponse(m3u8_denied, "uid=uid_case_1");
        expect(media_played_calls == 1, "hls.m3u8 with ?uid= must trigger emitHlsPlayed instead of reusing non-HLS cookie");
        expect(last_played_schema == HLS_SCHEMA && last_played_stream == "stream", "hls.m3u8 must report HLS schema and stream");
        expect(m3u8_denied.code == 401, "denied on_play must return 401");
        expect(m3u8_denied.body.find("DISK_LEAKED") == string::npos, "denied hls.m3u8 must never leak disk playlist");

        // 对 hls.fmp4.m3u8 与 dash.mpd 分别验证非 HLS Cookie + ?uid= 同样不崩溃且触发 on_play
        auto info_fmp4 = invokeAccessSync(poller, session, "/live/stream/info.txt?uid=uid_case_fmp4");
        tracker.trackResponse(info_fmp4, "uid=uid_case_fmp4");
        auto fmp4_denied = invokeAccessSync(poller, session, "/live/stream/hls.fmp4.m3u8?uid=uid_case_fmp4");
        tracker.trackResponse(fmp4_denied, "uid=uid_case_fmp4");
        expect(
            fmp4_denied.code == 401 && media_played_calls == 2 && last_played_schema == HLS_FMP4_SCHEMA,
            "hls.fmp4.m3u8 with non-HLS ?uid= cookie must trigger on_play and reject when denied");

        auto info_dash = invokeAccessSync(poller, session, "/live/stream/info.txt?uid=uid_case_dash");
        tracker.trackResponse(info_dash, "uid=uid_case_dash");
        media_played_err = "";
        auto dash_allowed = invokeAccessSync(poller, session, "/live/stream/dash.mpd?uid=uid_case_dash");
        tracker.trackResponse(dash_allowed, "uid=uid_case_dash");
        expect(
            dash_allowed.code == 200 && media_played_calls == 3 && last_played_schema == HLS_FMP4_SCHEMA,
            "dash.mpd with non-HLS ?uid= cookie must re-authenticate via on_play and succeed when allowed");
        expect(
            dash_allowed.body.find("LIVE_MPD_CONTENT") != string::npos,
            "dash.mpd after on_play approval must serve in-memory MPD rather than stale disk file");
    }

    // =========================================================================
    // 2. Cookie 请求头路径: 同目录/父目录正向与负向非 HLS Cookie 访问 .m3u8/.mpd
    //    不得跳过 emitHlsPlayed 直接读盘绕过 on_play，且不破坏父目录静态文件会话
    // =========================================================================
    {
        http_access_calls = 0;
        media_played_calls = 0;
        http_access_err = "";
        http_access_scope = "";
        http_access_life = 120;
        media_played_err = "on_play denied for cookie header";

        // 2a. 同目录非 HLS Cookie (/live/stream/)
        auto same_dir_http = invokeAccessSync(poller, session, "/live/stream/info.txt");
        tracker.trackResponse(same_dir_http);
        string same_dir_cookie = extractCookiePair(same_dir_http.headers);
        expect(!same_dir_cookie.empty() && http_access_calls == 1, "same-dir HTTP request should issue ZLM_HTTP_COOKIE");

        // 旧实现此处 update_cookie 为 false，callback("", nullptr) 进入 !cookie 分支直接读盘返回 200 DISK_LEAKED_*
        auto m3u8_res = invokeAccessSync(poller, session, "/live/stream/hls.m3u8", same_dir_cookie);
        tracker.trackResponse(m3u8_res);
        expect(media_played_calls == 1 && m3u8_res.code == 401, "Cookie-header non-HLS token must not bypass on_play on hls.m3u8");
        expect(m3u8_res.body.find("DISK_LEAKED") == string::npos, "on-disk hls.m3u8 must not be served on auth failure");

        auto fmp4_res = invokeAccessSync(poller, session, "/live/stream/hls.fmp4.m3u8", same_dir_cookie);
        tracker.trackResponse(fmp4_res);
        expect(
            media_played_calls == 2 && fmp4_res.code == 401 && fmp4_res.body.find("DISK_LEAKED") == string::npos,
            "Cookie-header non-HLS token must not bypass on_play on hls.fmp4.m3u8");

        auto mpd_res = invokeAccessSync(poller, session, "/live/stream/dash.mpd", same_dir_cookie);
        tracker.trackResponse(mpd_res);
        expect(
            media_played_calls == 3 && mpd_res.code == 401 && mpd_res.body.find("DISK_LEAKED") == string::npos,
            "Cookie-header non-HLS token must not bypass on_play on dash.mpd");

        // 2b. 父目录非 HLS Cookie (/live/) 不得绕过子目录 HLS on_play，同时父目录静态文件仍可正常复用该 Cookie
        auto parent_http = invokeAccessSync(poller, session, "/live/readme.txt");
        tracker.trackResponse(parent_http);
        string parent_cookie = extractCookiePair(parent_http.headers);
        expect(!parent_cookie.empty() && http_access_calls == 2, "parent-dir HTTP request should issue /live/ cookie");

        auto child_hls_denied = invokeAccessSync(poller, session, "/live/stream/hls.m3u8", parent_cookie);
        tracker.trackResponse(child_hls_denied);
        expect(media_played_calls == 4 && child_hls_denied.code == 401, "parent-dir HTTP cookie must not bypass HLS on_play");

        auto parent_http_cached = invokeAccessSync(poller, session, "/live/readme.txt", parent_cookie);
        expect(
            parent_http_cached.code == 200 && parent_http_cached.body == "PUBLIC_DIR_README" && http_access_calls == 2,
            "parent-dir HTTP cookie should remain valid for static files after HLS check");

        // 2c. 负向非 HLS Cookie (例如禁用 HTTP 静态目录浏览) 不得阻断合法的 HLS on_play 播放
        http_access_err = "static browsing disabled";
        http_access_scope = "/live/";
        auto denied_dir_http = invokeAccessSync(poller, session, "/live/readme.txt?uid=neg_http_user");
        tracker.trackResponse(denied_dir_http, "uid=neg_http_user");
        expect(denied_dir_http.code == 401, "HTTP static access should be denied when on_http_access rejects");
        string denied_http_cookie = extractCookiePair(denied_dir_http.headers);

        media_played_err = "";
        auto allowed_hls = invokeAccessSync(poller, session, "/live/stream/hls.m3u8?uid=neg_http_user", denied_http_cookie);
        tracker.trackResponse(allowed_hls, "uid=neg_http_user");
        expect(
            allowed_hls.code == 200 && media_played_calls == 5 && allowed_hls.body.find("seg0.ts") != string::npos,
            "negative non-HLS HTTP cookie must not block authorized HLS on_play playback");
    }

    // =========================================================================
    // 3. 正常 HLS / DASH 播放列表续期、外部 hls_save_path 分片拉取及边界隔离不变式
    // =========================================================================
    {
        http_access_calls = 0;
        media_played_calls = 0;
        http_access_err = "direct unauthenticated http access denied";
        http_access_scope = "";
        http_access_life = 60;
        media_played_err = "";

        // 3a. HLS (TS) 首次鉴权 + 播放列表续期 (Cookie 头与 ?uid= 两种方式) + 外部 hls_root 分片访问
        auto hls_first = invokeAccessSync(poller, session, "/live/stream/hls.m3u8?token=hls_good");
        tracker.trackResponse(hls_first, "token=hls_good");
        string hls_cookie = extractCookiePair(hls_first.headers);
        expect(
            hls_first.code == 200 && media_played_calls == 1 && !hls_cookie.empty(),
            "authorized HLS request should return 200 and issue HLS cookie");
        expect(hls_first.body.find("2026-12-30/seg0.ts") != string::npos, "HLS response must return in-memory m3u8");

        auto hls_server_cookie = HttpCookieManager::Instance().getCookie(kZlmCookieName, extractCookieUuid(hls_cookie));
        expect(HttpFileManager::hasValidHlsData(hls_server_cookie), "issued HLS cookie must carry valid _hls_data");

        // 更新内存索引后通过 Cookie 头刷新播放列表: 不应重复触发 on_play，且返回最新索引并刷新 Set-Cookie
        hls_ts_src->setIndexFile("#EXTM3U\n#EXT-X-TARGETDURATION:2\n2026-12-30/seg0.ts\n#EXT-X-ENDLIST\n");
        auto hls_renew_header = invokeAccessSync(poller, session, "/live/stream/hls.m3u8", hls_cookie);
        expect(
            hls_renew_header.code == 200 && media_played_calls == 1
                && hls_renew_header.body.find("#EXT-X-ENDLIST") != string::npos
                && !extractCookiePair(hls_renew_header.headers).empty(),
            "HLS playlist refresh via Cookie header should renew cookie without re-triggering on_play");

        // 通过 ?uid= (无 Cookie 头) 刷新播放列表: 同样复用并续期 HLS Cookie
        auto hls_renew_uid = invokeAccessSync(poller, session, "/live/stream/hls.m3u8?token=hls_good");
        expect(
            hls_renew_uid.code == 200 && media_played_calls == 1
                && !extractCookiePair(hls_renew_uid.headers).empty(),
            "HLS playlist refresh via ?uid= should reuse valid HLS cookie without crashing or re-authing");

        // 携带 HLS Cookie 拉取位于外部 hls_save_path 的 .ts 分片: 无需触发 on_http_access，自动映射 _hls_root_path
        auto ts_seg = invokeAccessSync(poller, session, "/live/stream/2026-12-30/seg0.ts", hls_cookie);
        expect(
            ts_seg.code == 200 && ts_seg.body == "LIVE_TS_SEGMENT_PAYLOAD" && http_access_calls == 0,
            "HLS cookie must authorize and locate .ts segments under external hls_save_path");

        // 无 Cookie 头仅携带 ?token=hls_good 拉取外部 .ts 分片同样通过作用域 UID 查找命中 HLS 会话
        auto ts_seg_uid = invokeAccessSync(poller, session, "/live/stream/2026-12-30/seg0.ts?token=hls_good");
        expect(
            ts_seg_uid.code == 200 && ts_seg_uid.body == "LIVE_TS_SEGMENT_PAYLOAD" && http_access_calls == 0,
            "?uid= segment fetch without Cookie header must locate external hls_save_path .ts via scoped HLS UID");

        // 3b. DASH / HLS-fMP4 独立协议隔离 + init.mp4 / .m4s 分片访问
        // 携带 TS 的 HLS_SCHEMA Cookie 访问同一流名下的 dash.mpd (HLS_FMP4_SCHEMA) 必须重新触发 on_play 绑定 fMP4 源
        auto dash_first = invokeAccessSync(poller, session, "/live/stream/dash.mpd?token=dash_good", hls_cookie);
        tracker.trackResponse(dash_first, "token=dash_good");
        string dash_cookie = extractCookiePair(dash_first.headers);
        expect(
            dash_first.code == 200 && media_played_calls == 2 && last_played_schema == HLS_FMP4_SCHEMA && !dash_cookie.empty(),
            "DASH request with TS HLS cookie must authenticate under HLS_FMP4_SCHEMA and issue fMP4/DASH cookie");
        expect(dash_first.body.find("LIVE_MPD_CONTENT") != string::npos, "DASH response must serve MPD content");

        // 同一 HLS_FMP4_SCHEMA 下的 dash.mpd 续期与 init.mp4 / .m4s 分片拉取
        auto dash_renew = invokeAccessSync(poller, session, "/live/stream/dash.mpd", dash_cookie);
        expect(dash_renew.code == 200 && media_played_calls == 2, "DASH cookie renewal must not re-trigger on_play");

        auto init_seg = invokeAccessSync(poller, session, "/live/stream/init.mp4", dash_cookie);
        auto m4s_seg = invokeAccessSync(poller, session, "/live/stream/2026-12-30/seg0.m4s", dash_cookie);
        expect(
            init_seg.code == 200 && init_seg.body == "LIVE_FMP4_INIT_PAYLOAD"
                && m4s_seg.code == 200 && m4s_seg.body == "LIVE_DASH_M4S_PAYLOAD"
                && http_access_calls == 0,
            "DASH/fMP4 cookie must authorize init.mp4 and .m4s segments under external hls_save_path");

        auto init_seg_uid = invokeAccessSync(poller, session, "/live/stream/init.mp4?token=dash_good");
        auto m4s_seg_uid = invokeAccessSync(poller, session, "/live/stream/2026-12-30/seg0.m4s?token=dash_good");
        expect(
            init_seg_uid.code == 200 && init_seg_uid.body == "LIVE_FMP4_INIT_PAYLOAD"
                && m4s_seg_uid.code == 200 && m4s_seg_uid.body == "LIVE_DASH_M4S_PAYLOAD"
                && http_access_calls == 0,
            "?uid= DASH/fMP4 segment fetch without Cookie header must locate init.mp4 and .m4s under external hls_save_path");

        // 3c. 同前缀兄弟目录隔离 (GHSA-h32v-gggj-px26) 与子流播放列表隔离：使用各自独立签发的 Cookie，
        // 避免兄弟分片越界路径删除 Cookie 后令嵌套流用例失效
        auto sibling_hls_first = invokeAccessSync(poller, session, "/live/stream/hls.m3u8?token=hls_sibling_only");
        tracker.trackResponse(sibling_hls_first);
        string sibling_hls_cookie = extractCookiePair(sibling_hls_first.headers);
        expect(
            sibling_hls_first.code == 200 && media_played_calls == 3 && !sibling_hls_cookie.empty(),
            "dedicated HLS cookie for sibling-prefix check should be issued");

        auto sibling_seg = invokeAccessSync(poller, session, "/live/stream_secret/secret.ts", sibling_hls_cookie);
        expect(
            sibling_seg.code == 401 && http_access_calls == 1,
            "HLS cookie for /live/stream/ must not match sibling /live/stream_secret/ (GHSA-h32v-gggj-px26)");

        auto parent_hls_first = invokeAccessSync(poller, session, "/live/stream/hls.m3u8?token=hls_nested_parent");
        tracker.trackResponse(parent_hls_first);
        string parent_hls_cookie = extractCookiePair(parent_hls_first.headers);
        expect(
            parent_hls_first.code == 200 && media_played_calls == 4 && !parent_hls_cookie.empty(),
            "dedicated parent HLS cookie for nested-stream check should be issued");

        // 发起嵌套播放列表请求前一刻，显式断言父 HLS Cookie 仍在 HttpCookieManager 中有效可查
        auto parent_before_nested = HttpCookieManager::Instance().getCookie(kZlmCookieName, extractCookieUuid(parent_hls_cookie));
        expect(
            static_cast<bool>(parent_before_nested) && HttpFileManager::hasValidHlsData(parent_before_nested),
            "parent HLS cookie must remain valid in HttpCookieManager immediately before nested playlist request");
        MediaInfo sub_hls_mi("hls://127.0.0.1/live/stream/sub");
        expect(
            !HttpFileManager::canReuseCookie(parent_before_nested, "/live/stream/sub/hls.m3u8", sub_hls_mi),
            "parent HLS cookie must fail canReuseCookie for nested stream /live/stream/sub");

        media_played_err = "sub stream denied";
        auto nested_stream_res = invokeAccessSync(poller, session, "/live/stream/sub/hls.m3u8", parent_hls_cookie);
        tracker.trackResponse(nested_stream_res);
        expect(
            nested_stream_res.code == 401 && media_played_calls == 5 && last_played_stream == "stream/sub",
            "HLS cookie for /live/stream must not bypass on_play for nested stream /live/stream/sub");

        // 拒绝复用后父 HLS Cookie 不得被误删，仍可正常拉取父流外置 hls_save_path 分片
        auto parent_after_nested = HttpCookieManager::Instance().getCookie(kZlmCookieName, extractCookieUuid(parent_hls_cookie));
        expect(
            static_cast<bool>(parent_after_nested) && HttpFileManager::hasValidHlsData(parent_after_nested),
            "parent HLS cookie must NOT be deleted after nested stream playlist rejection");
        auto parent_seg_after = invokeAccessSync(poller, session, "/live/stream/2026-12-30/seg0.ts", parent_hls_cookie);
        expect(
            parent_seg_after.code == 200 && parent_seg_after.body == "LIVE_TS_SEGMENT_PAYLOAD" && http_access_calls == 1,
            "parent HLS cookie must continue serving external .ts segments after nested stream rejection");
    }

    // =========================================================================
    // 3d. 同 UID 跨作用域隔离：播放列表鉴权(允许与拒绝)不得驱逐同 UID 的父目录静态会话
    //     或其他活跃外部 hls_save_path 分片会话
    // =========================================================================
    {
        http_access_calls = 0;
        media_played_calls = 0;
        http_access_err = "";
        http_access_scope = "/live/";
        http_access_life = 120;
        media_played_err = "";

        const string shared_uid = "uid=shared_multi_scope";

        // 1) 建立父目录静态 HTTP 会话 (/live/)
        auto static_res = invokeAccessSync(poller, session, "/live/readme.txt?" + shared_uid);
        tracker.trackResponse(static_res, shared_uid);
        string static_cookie = extractCookiePair(static_res.headers);
        expect(
            static_res.code == 200 && static_res.body == "PUBLIC_DIR_README" && http_access_calls == 1 && !static_cookie.empty(),
            "shared UID parent static HTTP session should be established");

        // 2) 同 UID 建立活跃外部 hls_save_path 的 HLS(TS) 会话 (/live/stream/)
        auto active_hls_res = invokeAccessSync(poller, session, "/live/stream/hls.m3u8?" + shared_uid);
        tracker.trackResponse(active_hls_res);
        string active_hls_cookie = extractCookiePair(active_hls_res.headers);
        expect(
            active_hls_res.code == 200 && media_played_calls == 1 && !active_hls_cookie.empty(),
            "shared UID active HLS session should be established");

        // 3) 同 UID 发起允许的 DASH 与嵌套子流播放列表鉴权，均不得驱逐静态会话与活跃 HLS(TS) 会话
        auto allowed_dash_res = invokeAccessSync(poller, session, "/live/stream/dash.mpd?" + shared_uid);
        tracker.trackResponse(allowed_dash_res);
        string allowed_dash_cookie = extractCookiePair(allowed_dash_res.headers);
        expect(
            allowed_dash_res.code == 200 && media_played_calls == 2 && !allowed_dash_cookie.empty(),
            "shared UID allowed DASH session should succeed independently");

        auto allowed_sub_res = invokeAccessSync(poller, session, "/live/stream/sub/hls.m3u8?" + shared_uid);
        tracker.trackResponse(allowed_sub_res);
        expect(
            allowed_sub_res.code == 200 && media_played_calls == 3
                && allowed_sub_res.body.find("SUB_STREAM_PLAYLIST") != string::npos,
            "shared UID allowed nested HLS session should succeed independently");

        // 断言父目录静态会话与活跃 HLS(TS) 会话在允许的跨作用域播放列表鉴权后均完整存活
        expect(
            static_cast<bool>(HttpCookieManager::Instance().getCookie(kZlmCookieName, extractCookieUuid(static_cookie))),
            "parent static cookie must survive allowed playlist auths with the same UID");
        expect(
            static_cast<bool>(HttpCookieManager::Instance().getCookie(kZlmCookieName, extractCookieUuid(active_hls_cookie))),
            "active HLS cookie must survive allowed playlist auths with the same UID");

        // 同时验证静态文件与外部 hls_save_path 分片均可用 Cookie 头(含多同名 Cookie)和 ?uid= 正常访问
        auto static_via_header = invokeAccessSync(poller, session, "/live/readme.txt", static_cookie);
        auto static_via_uid = invokeAccessSync(poller, session, "/live/readme.txt?" + shared_uid);
        auto static_child_via_uid = invokeAccessSync(poller, session, "/live/stream/info.txt?" + shared_uid);
        expect(
            static_via_header.code == 200 && static_via_header.body == "PUBLIC_DIR_README"
                && static_via_uid.code == 200 && static_via_uid.body == "PUBLIC_DIR_README"
                && static_child_via_uid.code == 200 && static_child_via_uid.body == "STREAM_HTTP_INFO"
                && http_access_calls == 1,
            "parent static session must remain alive and serve static files without re-authing");

        auto ts_via_header = invokeAccessSync(poller, session, "/live/stream/2026-12-30/seg0.ts", active_hls_cookie);
        auto ts_via_multi_cookie = invokeAccessSync(
            poller, session, "/live/stream/2026-12-30/seg0.ts", static_cookie + "; " + active_hls_cookie);
        auto ts_via_uid = invokeAccessSync(poller, session, "/live/stream/2026-12-30/seg0.ts?" + shared_uid);
        auto m4s_via_uid = invokeAccessSync(poller, session, "/live/stream/2026-12-30/seg0.m4s?" + shared_uid);
        expect(
            ts_via_header.code == 200 && ts_via_header.body == "LIVE_TS_SEGMENT_PAYLOAD"
                && ts_via_multi_cookie.code == 200 && ts_via_multi_cookie.body == "LIVE_TS_SEGMENT_PAYLOAD"
                && ts_via_uid.code == 200 && ts_via_uid.body == "LIVE_TS_SEGMENT_PAYLOAD"
                && m4s_via_uid.code == 200 && m4s_via_uid.body == "LIVE_DASH_M4S_PAYLOAD"
                && http_access_calls == 1,
            "active external hls_save_path HLS/DASH sessions must keep serving segments after allowed playlist auths");

        // 3d-2) 仅携带父目录静态 Cookie 头(不含 HLS Cookie) + 共享 ?uid= 访问外置 hls_save_path 分片时，
        //       静态 Cookie 不得遮蔽作用域 UID 查找导致 404，必须命中对应 HLS/DASH Cookie 并返回外置分片内容；
        //       携带同一静态 Cookie 头 + 共享 ?uid= 访问普通 HTTP 根目录静态文件时，仍由静态 Cookie 授权返回根目录文件
        auto ts_via_static_hdr_and_uid = invokeAccessSync(
            poller, session, "/live/stream/2026-12-30/seg0.ts?" + shared_uid, static_cookie);
        auto m4s_via_static_hdr_and_uid = invokeAccessSync(
            poller, session, "/live/stream/2026-12-30/seg0.m4s?" + shared_uid, static_cookie);
        auto init_via_static_hdr_and_uid = invokeAccessSync(
            poller, session, "/live/stream/init.mp4?" + shared_uid, static_cookie);
        expect(
            ts_via_static_hdr_and_uid.code == 200
                && ts_via_static_hdr_and_uid.body == "LIVE_TS_SEGMENT_PAYLOAD"
                && extractCookiePair(ts_via_static_hdr_and_uid.headers) == active_hls_cookie
                && m4s_via_static_hdr_and_uid.code == 200
                && m4s_via_static_hdr_and_uid.body == "LIVE_DASH_M4S_PAYLOAD"
                && extractCookiePair(m4s_via_static_hdr_and_uid.headers) == allowed_dash_cookie
                && init_via_static_hdr_and_uid.code == 200
                && init_via_static_hdr_and_uid.body == "LIVE_FMP4_INIT_PAYLOAD"
                && extractCookiePair(init_via_static_hdr_and_uid.headers) == allowed_dash_cookie
                && http_access_calls == 1,
            "parent static Cookie header alongside ?uid= must not shadow external hls_save_path segments or return 404");

        auto static_root_via_static_hdr_and_uid = invokeAccessSync(
            poller, session, "/live/readme.txt?" + shared_uid, static_cookie);
        auto static_child_via_static_hdr_and_uid = invokeAccessSync(
            poller, session, "/live/stream/info.txt?" + shared_uid, static_cookie);
        expect(
            static_root_via_static_hdr_and_uid.code == 200
                && static_root_via_static_hdr_and_uid.body == "PUBLIC_DIR_README"
                && extractCookiePair(static_root_via_static_hdr_and_uid.headers).empty()
                && static_child_via_static_hdr_and_uid.code == 200
                && static_child_via_static_hdr_and_uid.body == "STREAM_HTTP_INFO"
                && extractCookiePair(static_child_via_static_hdr_and_uid.headers).empty()
                && http_access_calls == 1,
            "parent static Cookie header alongside ?uid= must still authorize regular HTTP root static files");
        expect(
            static_cast<bool>(HttpCookieManager::Instance().getCookie(kZlmCookieName, extractCookieUuid(static_cookie))),
            "parent static cookie must remain intact after serving external segments and HTTP root files with ?uid=");

        // 4) 同 UID 发起被拒绝的播放列表鉴权(!err_msg.empty())，负向拒绝 Cookie 绝不得驱逐任何其他作用域的合法会话
        media_played_err = "denied on other stream";
        auto denied_hls_res = invokeAccessSync(poller, session, "/live/denied_other/hls.m3u8?" + shared_uid);
        tracker.trackResponse(denied_hls_res);
        expect(denied_hls_res.code == 401 && media_played_calls == 4, "denied playlist auth should return 401");

        // 重复发起同一被拒绝播放列表请求应命中该作用域自身的负向缓存而不重复触发 on_play
        auto denied_hls_repeat = invokeAccessSync(poller, session, "/live/denied_other/hls.m3u8?" + shared_uid);
        expect(
            denied_hls_repeat.code == 401 && media_played_calls == 4,
            "repeated denied playlist request with same UID should hit scoped negative cookie cache");

        auto denied_dash_res = invokeAccessSync(poller, session, "/live/denied_other/dash.mpd?" + shared_uid);
        tracker.trackResponse(denied_dash_res);
        expect(denied_dash_res.code == 401 && media_played_calls == 5, "denied DASH playlist auth should return 401");

        // 再次断言父目录静态会话与活跃 HLS/DASH 外部 hls_save_path 分片会话全部存活且可继续访问
        expect(
            static_cast<bool>(HttpCookieManager::Instance().getCookie(kZlmCookieName, extractCookieUuid(static_cookie))),
            "parent static cookie must NOT be evicted by denied playlist auths with the same UID");
        expect(
            static_cast<bool>(HttpCookieManager::Instance().getCookie(kZlmCookieName, extractCookieUuid(active_hls_cookie))),
            "active HLS cookie must NOT be evicted by denied playlist auths with the same UID");
        expect(
            static_cast<bool>(HttpCookieManager::Instance().getCookie(kZlmCookieName, extractCookieUuid(allowed_dash_cookie))),
            "active DASH cookie must NOT be evicted by denied playlist auths with the same UID");

        auto static_after_deny_hdr = invokeAccessSync(poller, session, "/live/readme.txt", static_cookie);
        auto static_after_deny_uid = invokeAccessSync(poller, session, "/live/readme.txt?" + shared_uid);
        auto ts_after_deny_hdr = invokeAccessSync(poller, session, "/live/stream/2026-12-30/seg0.ts", active_hls_cookie);
        auto ts_after_deny_uid = invokeAccessSync(poller, session, "/live/stream/2026-12-30/seg0.ts?" + shared_uid);
        auto m4s_after_deny_hdr = invokeAccessSync(poller, session, "/live/stream/2026-12-30/seg0.m4s", allowed_dash_cookie);
        auto m4s_after_deny_uid = invokeAccessSync(poller, session, "/live/stream/2026-12-30/seg0.m4s?" + shared_uid);
        expect(
            static_after_deny_hdr.code == 200 && static_after_deny_hdr.body == "PUBLIC_DIR_README"
                && static_after_deny_uid.code == 200 && static_after_deny_uid.body == "PUBLIC_DIR_README"
                && ts_after_deny_hdr.code == 200 && ts_after_deny_hdr.body == "LIVE_TS_SEGMENT_PAYLOAD"
                && ts_after_deny_uid.code == 200 && ts_after_deny_uid.body == "LIVE_TS_SEGMENT_PAYLOAD"
                && m4s_after_deny_hdr.code == 200 && m4s_after_deny_hdr.body == "LIVE_DASH_M4S_PAYLOAD"
                && m4s_after_deny_uid.code == 200 && m4s_after_deny_uid.body == "LIVE_DASH_M4S_PAYLOAD"
                && http_access_calls == 1,
            "parent static and external hls_save_path sessions must stay fully functional after denied playlist auths");
    }

    // =========================================================================
    // 3e. 负向静态 Cookie 头 + 共享 ?uid= 防后缀覆盖回归：
    //     当 HLS 与 HTTP 共享同一根目录，或外置 hls_save_path 下不存在目标文件时，
    //     媒体后缀(.aac)不得触发切换到作用域 HLS Cookie 从而把缓存的 401 静态拒绝覆盖为 200；
    //     而真实存在于独立外置 hls_save_path 的 .ts/.m4s/init.mp4 分片仍可正常返回 200。
    // =========================================================================
    {
        http_access_calls = 0;
        media_played_calls = 0;
        http_access_err = "static media denied";
        http_access_scope = "/live/";
        http_access_life = 120;
        media_played_err = "";

        const string deny_uid = "uid=shared_static_deny_scope";

        // 1) 为 /live/ 签发负向静态 HTTP 拒绝(401) Cookie
        auto denied_static_res = invokeAccessSync(poller, session, "/live/readme.txt?" + deny_uid);
        tracker.trackResponse(denied_static_res, deny_uid);
        string denied_static_cookie = extractCookiePair(denied_static_res.headers);
        expect(
            denied_static_res.code == 401 && http_access_calls == 1 && !denied_static_cookie.empty(),
            "negative static HTTP cookie for /live/ should be issued");

        // 2) 同 UID 分别建立同根(hls_save_path == http_root)与外置(hls_save_path == hls_root)的活跃 HLS/DASH 会话
        auto same_root_hls_res = invokeAccessSync(poller, session, "/live/same_root/hls.m3u8?" + deny_uid);
        tracker.trackResponse(same_root_hls_res);
        string same_root_hls_cookie = extractCookiePair(same_root_hls_res.headers);
        expect(
            same_root_hls_res.code == 200 && media_played_calls == 1 && !same_root_hls_cookie.empty(),
            "same-root active HLS session should be established");

        auto ext_hls_res = invokeAccessSync(poller, session, "/live/stream/hls.m3u8?" + deny_uid);
        tracker.trackResponse(ext_hls_res);
        string ext_hls_cookie = extractCookiePair(ext_hls_res.headers);
        auto ext_dash_res = invokeAccessSync(poller, session, "/live/stream/dash.mpd?" + deny_uid);
        tracker.trackResponse(ext_dash_res);
        string ext_dash_cookie = extractCookiePair(ext_dash_res.headers);
        expect(
            ext_hls_res.code == 200 && ext_dash_res.code == 200 && media_played_calls == 3
                && !ext_hls_cookie.empty() && !ext_dash_cookie.empty(),
            "external hls_save_path active HLS/DASH sessions should be established");

        // 3) 同根路径与外置路径缺失该文件时，携带负向静态 Cookie 头 + 共享 ?uid= 访问 .aac 必须保持 401 拒绝
        auto same_root_aac_res = invokeAccessSync(
            poller, session, "/live/same_root/sample.aac?" + deny_uid, denied_static_cookie);
        expect(
            same_root_aac_res.code == 401 && same_root_aac_res.body.find("SAME_ROOT_SAMPLE_AAC") == string::npos
                && extractCookiePair(same_root_aac_res.headers).empty() && http_access_calls == 1,
            "same-root HLS cookie must not override cached 401 static Cookie header for .aac files");

        auto http_only_aac_res = invokeAccessSync(
            poller, session, "/live/stream/sample.aac?" + deny_uid, denied_static_cookie);
        expect(
            http_only_aac_res.code == 401 && http_only_aac_res.body.find("HTTP_ROOT_SAMPLE_AAC") == string::npos
                && extractCookiePair(http_only_aac_res.headers).empty() && http_access_calls == 1,
            "external HLS cookie must not override cached 401 static Cookie header when .aac only exists in HTTP root");

        // 4) 真实存在于独立外置 hls_save_path 的 .ts/.m4s/init.mp4 分片仍由作用域 HLS/DASH Cookie 正常返回 200
        auto ext_ts_res = invokeAccessSync(
            poller, session, "/live/stream/2026-12-30/seg0.ts?" + deny_uid, denied_static_cookie);
        auto ext_m4s_res = invokeAccessSync(
            poller, session, "/live/stream/2026-12-30/seg0.m4s?" + deny_uid, denied_static_cookie);
        auto ext_init_res = invokeAccessSync(
            poller, session, "/live/stream/init.mp4?" + deny_uid, denied_static_cookie);
        expect(
            ext_ts_res.code == 200 && ext_ts_res.body == "LIVE_TS_SEGMENT_PAYLOAD"
                && extractCookiePair(ext_ts_res.headers) == ext_hls_cookie
                && ext_m4s_res.code == 200 && ext_m4s_res.body == "LIVE_DASH_M4S_PAYLOAD"
                && extractCookiePair(ext_m4s_res.headers) == ext_dash_cookie
                && ext_init_res.code == 200 && ext_init_res.body == "LIVE_FMP4_INIT_PAYLOAD"
                && extractCookiePair(ext_init_res.headers) == ext_dash_cookie
                && http_access_calls == 1,
            "external hls_save_path segments (.ts/.m4s/init.mp4) must still succeed with 200 alongside static Cookie header + ?uid=");
        expect(
            static_cast<bool>(HttpCookieManager::Instance().getCookie(kZlmCookieName, extractCookieUuid(denied_static_cookie))),
            "cached negative static HTTP cookie must remain intact");
    }

    // =========================================================================
    // 4. attach._hls_data == nullptr 及缺失附加数据的纵深防御 (同步入口 + findAsync 异步回调)
    // =========================================================================
    {
        expect(!HttpFileManager::hasValidHlsData(nullptr), "nullptr cookie must report no valid HLS data");
        MediaInfo hls_mi("hls://127.0.0.1/live/stream");
        expect(!HttpFileManager::canReuseCookie(nullptr, "/live/stream/hls.m3u8", hls_mi), "nullptr cookie cannot be reused");

        // 4a. 向 HttpCookieManager 注入无 HttpCookieAttachment 的裸 Cookie，验证同步路径不抛异常、不崩溃并重新鉴权
        auto raw_cookie = HttpCookieManager::Instance().addCookie(kZlmCookieName, "uid=raw_empty_any", 60);
        tracker.trackUid("uid=raw_empty_any");
        tracker.trackPair(kZlmCookieName + "=" + raw_cookie->getCookie());
        expect(!HttpFileManager::hasValidHlsData(raw_cookie), "raw cookie with empty Any must report invalid HLS data");
        expect(!HttpFileManager::canReuseCookie(raw_cookie, "/live/stream/hls.m3u8", hls_mi), "raw cookie cannot be reused");

        media_played_calls = 0;
        media_played_err = "rejected after raw cookie";
        auto raw_hls_res = invokeAccessSync(
            poller, session, "/live/stream/hls.m3u8?uid=raw_empty_any", kZlmCookieName + "=" + raw_cookie->getCookie());
        tracker.trackResponse(raw_hls_res, "uid=raw_empty_any");
        expect(
            raw_hls_res.code == 401 && media_played_calls == 1,
            "raw cookie without HttpCookieAttachment must not crash and must fall back to emitHlsPlayed");

        // 4a-2. moved-from 空 Any (保留类型标签无负载) 与非空类型不匹配 Any:
        //       findAttach<T>() / findAttach<HttpCookieAttachment>() 必须安全返回 nullptr 绝不抛 std::invalid_argument
        {
            auto any_edge_cookie = HttpCookieManager::Instance().addCookie(kZlmCookieName, "uid=moved_or_mismatch_any", 60);
            tracker.trackUid("uid=moved_or_mismatch_any");
            tracker.trackPair(kZlmCookieName + "=" + any_edge_cookie->getCookie());

            toolkit::Any orig_any;
            orig_any.set<DummyAttach>(42);
            toolkit::Any moved_to(std::move(orig_any));
            expect(
                orig_any.is<DummyAttach>() && !static_cast<bool>(orig_any),
                "moved-from toolkit::Any should retain its type tag while clearing payload");

            // a) moved-from 空 Any 传给 setAttach
            any_edge_cookie->setAttach(std::move(orig_any));
            expect(
                any_edge_cookie->findAttach<DummyAttach>() == nullptr,
                "findAttach<T>() must return nullptr without throwing on moved-from Any");
            expect(
                !HttpFileManager::hasValidHlsData(any_edge_cookie)
                    && !HttpFileManager::canReuseCookie(any_edge_cookie, "/live/stream/hls.m3u8", hls_mi),
                "findAttach<HttpCookieAttachment>() helpers must safely return false on moved-from Any");

            // b) 非空且类型匹配应返回有效指针；非空但类型不匹配应安全返回 nullptr 不抛异常
            any_edge_cookie->setAttach(std::move(moved_to));
            auto *attached_dummy = any_edge_cookie->findAttach<DummyAttach>();
            expect(
                attached_dummy != nullptr && attached_dummy->value == 42,
                "findAttach<T>() must return valid pointer for populated matching Any");
            expect(
                any_edge_cookie->findAttach<string>() == nullptr,
                "findAttach<U>() must return nullptr without throwing on populated type-mismatched Any");
            expect(
                !HttpFileManager::hasValidHlsData(any_edge_cookie)
                    && !HttpFileManager::canReuseCookie(any_edge_cookie, "/live/stream/hls.m3u8", hls_mi),
                "findAttach<HttpCookieAttachment>() helpers must safely return false on type-mismatched Any");

            // 携带非空类型不匹配 Any 的 Cookie 访问播放列表，端到端验证不抛异常并回退触发 emitHlsPlayed
            auto mismatch_res = invokeAccessSync(
                poller, session, "/live/stream/hls.m3u8", kZlmCookieName + "=" + any_edge_cookie->getCookie());
            tracker.trackResponse(mismatch_res);
            expect(
                mismatch_res.code == 401 && media_played_calls == 2,
                "cookie carrying type-mismatched Any must not throw and must trigger emitHlsPlayed");
        }

        // 4b. 在 MediaSource::findAsync 异步等待期间清空在途 Cookie 的附加数据，验证 accessFile 回调内的空指针守卫
        MediaTuple delayed_tuple(DEFAULT_VHOST, "live", "delayed_guard", "");
        MediaInfo delayed_mi("hls://127.0.0.1/live/delayed_guard");
        const string scoped_delayed_uid = HttpFileManager::makeScopedCookieUid("uid=delayed_null_guard", delayed_mi);
        auto delayed_muxer = makeHlsOnlyOptionsMuxer(delayed_tuple, hls_root);
        HlsMediaSource::Ptr delayed_src;

        mutex mtx;
        condition_variable cv;
        HttpAccessResponse async_res;
        bool cleared_inflight = false;
        int not_found_tag = 0;

        NoticeCenter::Instance().addListener(
            &not_found_tag, Broadcast::kBroadcastNotFoundStream, [&](BroadcastNotFoundStreamArgs) {
                (void)sender;
                (void)closePlayer;
                if (args.schema != HLS_SCHEMA || args.stream != "delayed_guard") {
                    return;
                }
                // 模拟在途 Cookie 的附加数据丢失 (_hls_data 不可用)，随后立即注册 HlsMediaSource 唤醒 findAsync 回调
                auto inflight = HttpCookieManager::Instance().getCookieByUid(kZlmCookieName, scoped_delayed_uid);
                if (inflight) {
                    cleared_inflight = true;
                    inflight->setAttach(toolkit::Any());
                }
                delayed_src = make_shared<HlsMediaSource>(HLS_SCHEMA, delayed_tuple);
                delayed_src->setListener(delayed_muxer);
                delayed_src->setIndexFile("#EXTM3U\nDELAYED_PLAYLIST\n");
            });

        onceToken cleanup_delayed(nullptr, [&]() {
            NoticeCenter::Instance().delListener(&not_found_tag);
            poller->sync([&]() {
                delayed_src.reset();
                delayed_muxer.reset();
            });
        });

        media_played_err = "";
        tracker.trackUid(scoped_delayed_uid);
        poller->sync([&]() {
            Parser parser = makeGetRequest("/live/delayed_guard/hls.m3u8?uid=delayed_null_guard");
            HttpFileManager::onAccessPath(
                *session, parser,
                [&](int code, const string &content_type, const StrCaseMap &responseHeader, const HttpBody::Ptr &body) {
                    lock_guard<mutex> lck(mtx);
                    async_res.called = true;
                    async_res.code = code;
                    async_res.content_type = content_type;
                    async_res.headers = responseHeader;
                    async_res.body = readBodyString(body);
                    cv.notify_all();
                });
        });

        {
            unique_lock<mutex> lck(mtx);
            bool finished = cv.wait_for(lck, chrono::milliseconds(3000), [&]() { return async_res.called; });
            expect(finished, "async findAsync null-guard test timed out");
        }
        tracker.trackResponse(async_res, scoped_delayed_uid);
        expect(cleared_inflight, "test must locate and clear the in-flight HLS cookie before resuming findAsync");
        expect(
            async_res.code == 401 && async_res.body.find("DELAYED_PLAYLIST") == string::npos,
            "accessFile findAsync callback must fail closed with 401 when _hls_data is missing instead of crashing");
    }
}

} // namespace

int main() {
    EventPollerPool::setPoolSize(1);
    const string work_dir = exeDir() + "test_hls_cookie_auth_bounds_tmp/";
    File::delete_file(work_dir);
    int ret = 0;
    try {
        runSuite(work_dir);
        cout << "test_hls_cookie_auth_bounds passed" << endl;
    } catch (const exception &ex) {
        cerr << "test_hls_cookie_auth_bounds failed: " << ex.what() << endl;
        ret = 1;
    }
    File::delete_file(work_dir);
    return ret;
}

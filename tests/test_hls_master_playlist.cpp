/*
 * Copyright (c) 2026 The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include <chrono>
#include <condition_variable>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "Common/config.h"
#include "Http/HlsPlayer.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

namespace {

size_t g_failed = 0;

void expect(bool ok, const string &what) {
    if (!ok) {
        ++g_failed;
        cout << "[FAIL] " << what << endl;
    } else {
        cout << "[ OK ] " << what << endl;
    }
}

// 拦截 sendRequest，保证测试不访问真实网络；同时可观测主播放列表跟随请求。
// Intercept sendRequest so the test never touches the real network, and to observe
// the follow-up request issued for a master playlist.
class TestHlsPlayer : public HlsPlayer {
public:
    TestHlsPlayer() : HlsPlayer(nullptr) {}

    void sendRequest(const string &url) override {
        lock_guard<mutex> lck(_mtx);
        _requests.emplace_back(url);
        _cv.notify_all();
    }

    bool waitRequest(size_t count, int timeout_ms = 2000) {
        unique_lock<mutex> lck(_mtx);
        return _cv.wait_for(lck, chrono::milliseconds(timeout_ms),
                            [&]() { return _requests.size() >= count; });
    }

    size_t requestCount() {
        lock_guard<mutex> lck(_mtx);
        return _requests.size();
    }

protected:
    void onPacket(const char *, size_t) override {}

    void setMediaSource(const MediaSource::Ptr &) override {}
    void setOnShutdown(const Event &) override {}
    void setOnPlayResult(const Event &) override {}
    void setOnResume(const function<void()> &) override {}
    void onResume() override {}
    void onShutdown(const SockException &) override {}
    void onPlayResult(const SockException &) override {}

private:
    mutex _mtx;
    condition_variable _cv;
    vector<string> _requests;
};

const string kMasterWithChild =
    "#EXTM3U\n"
    "#EXT-X-VERSION:3\n"
    "#EXT-X-STREAM-INF:BANDWIDTH=800000,RESOLUTION=640x360\n"
    "child.m3u8\n";

const string kSelfReferencingMaster =
    "#EXTM3U\n"
    "#EXT-X-STREAM-INF:BANDWIDTH=800000\n"
    "http://127.0.0.1/self.m3u8\n";

const string kEmptyMediaPlaylist =
    "#EXTM3U\n"
    "#EXT-X-TARGETDURATION:10\n"
    "#EXT-X-ENDLIST\n";

} // namespace

int main() {
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
    // 空主播放列表(#EXT-X-STREAM-INF 后无 URI)必须返回 false 且不抛异常。
    // 旧实现 throw invalid_argument，异常会穿透 parse()/onResponseCompleted() 到网络回调。
    {
        auto player = make_shared<TestHlsPlayer>();
        bool threw = false;
        bool result = true;
        try {
            result = player->HlsParser::parse("http://127.0.0.1/master.m3u8",
                                   "#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=800000\n");
        } catch (...) {
            threw = true;
        }
        expect(!threw && !result, "empty master playlist rejected without throwing");
        expect(player->requestCount() == 0, "empty master playlist issues no follow-up request");
    }

    // 第一层主播放列表允许，并排队拉取子列表；第二层嵌套必须被拒绝。
    {
        auto player = make_shared<TestHlsPlayer>();
        const string url = "http://127.0.0.1/master.m3u8";
        bool first = player->HlsParser::parse(url, kMasterWithChild);
        bool nested = player->HlsParser::parse(url, kMasterWithChild);
        expect(first, "first-level master playlist accepted");
        expect(!nested, "nested master playlist rejected at depth 1");
        expect(player->waitRequest(1), "first-level master playlist schedules child fetch");
    }

    // 自引用主播放列表：第二次解析必须被拒绝。
    {
        auto player = make_shared<TestHlsPlayer>();
        const string url = "http://127.0.0.1/self.m3u8";
        bool first = player->HlsParser::parse(url, kSelfReferencingMaster);
        bool second = player->HlsParser::parse(url, kSelfReferencingMaster);
        expect(first && !second, "self-referencing master playlist rejected on second parse");
    }

    // 互引用主播放列表 a -> b：在 b 处必须被拒绝。
    {
        auto player = make_shared<TestHlsPlayer>();
        const string url_a = "http://127.0.0.1/a.m3u8";
        const string url_b = "http://127.0.0.1/b.m3u8";
        bool first = player->HlsParser::parse(url_a, kMasterWithChild);
        bool second = player->HlsParser::parse(url_b, kMasterWithChild);
        expect(first && !second, "mutually referencing master playlist rejected at second hop");
    }

    // 深度守卫不应误伤正常的 master -> media playlist。
    {
        auto player = make_shared<TestHlsPlayer>();
        bool master_ok = player->HlsParser::parse("http://127.0.0.1/master.m3u8", kMasterWithChild);
        bool media_ok = player->HlsParser::parse("http://127.0.0.1/child.m3u8", kEmptyMediaPlaylist);
        expect(master_ok && media_ok, "media playlist after a master playlist is still accepted");
    }

    return g_failed == 0 ? 0 : 1;
}

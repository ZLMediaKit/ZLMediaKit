/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// rtsp over http由GET和POST两个连接组成，一个会话只能是其中一端
// RTSP over HTTP consists of a GET connection and a POST connection, and a session can only be one end of them
#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
#include "Rtsp/RtspSession.h"
#include "Util/base64.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

namespace {

void expect(bool ok, const string &msg) {
    if (!ok) {
        throw runtime_error(msg);
    }
}

// 不经过网络，直接输入收到的数据，并记录回复；对象只在所属poller线程访问
// Inputs the received data directly without the network, and records the replies; only accessed in the thread of its poller
class TestSession : public RtspSession {
public:
    using Ptr = std::shared_ptr<TestSession>;
    using RtspSession::RtspSession;

    static Ptr create(const EventPoller::Ptr &poller) { return std::make_shared<TestSession>(Socket::createSocket(poller, false)); }

    // 返回false表示会话应断开
    // Returns false if the session should be disconnected
    bool receive(const string &data) {
        bool ok = true;
        getPoller()->sync([&]() {
            try {
                onRecv(std::make_shared<BufferString>(data));
            } catch (const std::exception &) {
                ok = false;
            }
        });
        return ok;
    }

    size_t replyCount(const string &str) {
        size_t ret = 0;
        getPoller()->sync([&]() {
            for (size_t pos = 0; (pos = _replies.find(str, pos)) != string::npos; pos += str.size()) {
                ++ret;
            }
        });
        return ret;
    }

protected:
    ssize_t send(Buffer::Ptr pkt) override {
        _replies.append(pkt->data(), pkt->size());
        return pkt->size();
    }

private:
    string _replies;
};

string http(const string &method, const string &cookie) {
    return method + " /live/test HTTP/1.0\r\n" + (cookie.empty() ? "" : "x-sessioncookie: " + cookie + "\r\n") + "\r\n";
}

const string kHttpOk = "HTTP/1.0 200 OK";
const string kRtspOk = "RTSP/1.0 200 OK";

// GET和POST连接分别在两个线程
// The GET and POST connections are in the two threads respectively
class Tester {
public:
    Tester(EventPoller::Ptr getter, EventPoller::Ptr poster) : _getter(std::move(getter)), _poster(std::move(poster)) {}

    void testNormal(const string &cookie) {
        auto getter = createGetter(cookie);
        auto poster = createPoster(cookie);
        for (size_t i = 1; i <= 3; ++i) {
            expect(poster->receive(encodeBase64("OPTIONS rtsp://127.0.0.1/live/test RTSP/1.0\r\nCSeq: 1\r\n\r\n")), "the request is refused");
            expect(getter->replyCount(kRtspOk) == i, "the request is not replied");
        }
    }

    // GET端可以再次发送GET(live555可能如此)，以最后的cookie为准
    // The GET end can send GET again (live555 may do so), and the last cookie is used
    void testGetAgain(const string &cookie) {
        auto getter = createGetter(cookie);
        expect(getter->receive(http("GET", "again")) && getter->replyCount(kHttpOk) == 2, "GET is refused if it is sent again");
        auto poster = createPoster("again");
        expect(poster->receive(encodeBase64("OPTIONS rtsp://127.0.0.1/live/test RTSP/1.0\r\nCSeq: 1\r\n\r\n")), "the request is refused after GET is sent again");
        expect(getter->replyCount(kRtspOk) == 1, "the request is not replied after GET is sent again");
    }

    // GET端不能再作为POST端，从POST端转发过来的也一样
    // The GET end can not be used as the POST end, it is the same when being forwarded by the POST end
    void testGetter(const string &cookie) {
        auto another = createGetter("other");
        auto getter = createGetter(cookie);
        expect(!getter->receive(http("POST", "other")) && getter->replyCount(kHttpOk) == 1, "the GET end is used as the POST end");

        getter = createGetter(cookie);
        auto poster = createPoster(cookie);
        poster->receive(encodeBase64(http("POST", "other")));
        expect(getter->replyCount(kHttpOk) == 1, "the GET end is used as the POST end by a forwarded request");
    }

private:
    TestSession::Ptr createGetter(const string &cookie) {
        auto ret = TestSession::create(_getter);
        expect(ret->receive(http("GET", cookie)) && ret->replyCount(kHttpOk) == 1, "GET is refused");
        return ret;
    }

    TestSession::Ptr createPoster(const string &cookie) {
        auto ret = TestSession::create(_poster);
        expect(ret->receive(http("POST", cookie)) && ret->replyCount(kHttpOk) == 1, "POST is refused");
        return ret;
    }

private:
    EventPoller::Ptr _getter;
    EventPoller::Ptr _poster;
};

} // namespace

int main() {
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
    EventPollerPool::setPoolSize(2);
    vector<EventPoller::Ptr> pollers;
    EventPollerPool::Instance().for_each([&](const TaskExecutor::Ptr &executor) { pollers.emplace_back(static_pointer_cast<EventPoller>(executor)); });

    int failed = 0;
    for (auto &poster : pollers) {
        Tester tester(pollers[0], poster);
        // 没有cookie时也一样
        // It is the same without the cookie
        for (auto &cookie : { string("test"), string() }) {
            for (auto &test : { &Tester::testNormal, &Tester::testGetAgain, &Tester::testGetter, &Tester::testNormal }) {
                try {
                    (tester.*test)(cookie);
                } catch (const exception &ex) {
                    cerr << "test_rtsp_http_tunnel_session failed, " << (poster == pollers[0] ? "same thread" : "different threads") << ", cookie \"" << cookie
                         << "\": " << ex.what() << endl;
                    ++failed;
                }
            }
        }
    }
    if (!failed) {
        cout << "test_rtsp_http_tunnel_session passed" << endl;
    }
    return failed;
}

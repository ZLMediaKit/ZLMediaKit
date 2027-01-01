/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// 播放器等待流上线的回归用例
// 覆盖: 同一会话同时等待多个流，或者会话释放后其地址被新会话重用时，一个等待的结束(注册、超时、关闭)不影响其他等待；每个等待只回复一次，
// 结束后释放所有回调；会话断开后很快结束等待；流在查找的过程中注册也能找到。FFmpeg推流到本机时等待流上线，也是如此。
// Regression tests for players waiting for a stream: if a session waits for several streams, or the address of a released session is
// reused by a new one, the end of a wait (registered, timeout or closed) does not affect the others; each wait is replied exactly once,
// and all of its callbacks are released after that; it ends soon after the session is disconnected; a stream that is registered while it is
// being searched is found. It is the same if FFmpeg publishes to this server and its stream is waited for.

#include <atomic>
#include <chrono>
#include <functional>
#include <iostream>
#include <list>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>

#include "Common/MediaSource.h"
#include "Common/config.h"
#include "Network/Session.h"
#include "Poller/EventPoller.h"
#include "Util/NoticeCenter.h"
#include "Util/logger.h"
#include "../server/FFmpegSource.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

namespace {

void expect(bool cond, const string &message) {
    if (!cond) {
        throw runtime_error(message);
    }
}

bool waitFor(const function<bool()> &cond) {
    for (int i = 0; i < 1000; ++i) {
        if (cond()) {
            return true;
        }
        this_thread::sleep_for(chrono::milliseconds(10));
    }
    return cond();
}

class TestSession : public Session {
public:
    explicit TestSession(const Socket::Ptr &sock) : Session(sock) {}
    void onRecv(const Buffer::Ptr &) override {}
    void onError(const SockException &) override {}
    void onManager() override {}
};

class SourceEvent : public MediaSourceEvent {
public:
    shared_ptr<MultiMediaSourceMuxer> getMuxer(MediaSource &) const override { return nullptr; }
};

class Source : public MediaSource {
public:
    explicit Source(const string &stream) : MediaSource(RTMP_SCHEMA, MediaTuple(DEFAULT_VHOST, "live", stream)) { setListener(_event); }
    using MediaSource::regist;
    int readerCount() override { return 0; }

private:
    shared_ptr<SourceEvent> _event = make_shared<SourceEvent>();
};

shared_ptr<Source> makeSource(const string &stream) {
    auto ret = make_shared<Source>(stream);
    ret->regist();
    return ret;
}

// 媒体注册事件的监听个数；等待流上线的监听会忽略注销事件
// The number of listeners of the registration event; the listeners waiting for a stream ignore the event of unregistration
int listenerCount() {
    static auto source = make_shared<Source>("none");
    return NOTICE_EMIT(BroadcastMediaChangedArgs, Broadcast::kBroadcastMediaChanged, false, *source);
}

// 查找过程中会多次拷贝回调，每次拷贝时执行hook，借此在查找的各个步骤之间插入其他操作；释放hook后不再执行
// The callback is copied several times in the search, and the hook is executed each time, so that other operations can be inserted between
// the steps of the search; it is not executed any more after the hook is released
using Hook = shared_ptr<function<void()> >;

template <typename Arg>
class HookedCallback {
public:
    HookedCallback(function<void(const Arg &)> cb, const Hook &hook) : _cb(std::move(cb)), _hook(hook) {}
    HookedCallback(const HookedCallback &that) : _cb(that._cb), _hook(that._hook) {
        auto hook = _hook.lock();
        if (hook && *hook) {
            (*hook)();
        }
    }
    void operator()(const Arg &arg) const { _cb(arg); }

private:
    function<void(const Arg &)> _cb;
    weak_ptr<function<void()> > _hook;
};

// 会话的内存，先后创建的会话地址相同
// The memory of the session, the sessions created one after another have the same address
aligned_storage<sizeof(TestSession), alignof(TestSession)>::type s_session_buf;

Session::Ptr makeSession(const EventPoller::Ptr &poller) {
    return Session::Ptr(new (&s_session_buf) TestSession(Socket::createSocket(poller, false)), [](TestSession *ptr) { ptr->~TestSession(); });
}

// 等待一个流上线
// Wait for a stream
class Wait {
public:
    Wait(const Session::Ptr &session, const string &stream, int max_wait_ms, bool in_poller = true, const function<void()> &hook = nullptr) {
        mINI::Instance()[General::kMaxStreamWaitTimeMS] = max_wait_ms;
        NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);
        // 关闭播放器的回调由用户持有，可能在等待结束后才调用
        // The callback which closes the player is held by the user, it may be called after the wait is ended
        NoticeCenter::Instance().addListener(this, Broadcast::kBroadcastNotFoundStream, [this](BroadcastNotFoundStreamArgs) { close = closePlayer; });
        _poller = session->getPoller();
        auto result = _result;
        auto poller = _poller;
        bool replied = false;
        auto guard = make_shared<function<void()> >();
        auto find = [&]() {
            function<void(const MediaSource::Ptr &)> cb = [result, poller](const MediaSource::Ptr &src) {
                result->online = src != nullptr;
                result->in_poller = poller->isCurrentThread();
                ++result->count;
            };
            if (hook) {
                cb = HookedCallback<MediaSource::Ptr>(cb, guard);
                *guard = hook;
            }
            MediaSource::findAsync(MediaInfo("rtmp://127.0.0.1/live/" + stream), session, cb);
            replied = result->count;
        };
        if (in_poller) {
            poller->sync(find);
        } else {
            find();
            // 切换到会话所属线程后才开始等待
            // It starts to wait after switching to the thread of the session
            poller->sync([]() {});
        }
        guard = nullptr;
        NoticeCenter::Instance().delListener(this, Broadcast::kBroadcastNotFoundStream);
        expect(hook || (!replied && close), "the stream should not be found: " + stream);
    }

    bool ended() const { return _result->count; }
    bool online() const { return _result->online; }

    // 等待结束后，所有回调都应释放，否则监听或定时器仍然残留
    // All the callbacks should be released after the wait is ended, otherwise the listener or the timer still remains
    void checkReleased() {
        close = nullptr;
        weak_ptr<Result> result = _result;
        expect(waitFor([&]() {
            long count = 0;
            _poller->sync([&]() { count = result.use_count(); });
            return count == 1;
        }), "the callbacks are not released");
    }

    void checkReplied() {
        expect(waitFor([this]() { return ended(); }), "not replied");
        checkReleased();
        expect(_result->count == 1, "replied more than once");
        expect(_result->in_poller, "not replied in the thread of the session");
    }

    void check(bool online) {
        checkReplied();
        expect(_result->online == online, online ? "the stream is online but not found" : "unexpected stream");
    }

public:
    function<void()> close;

private:
    struct Result {
        atomic<int> count { 0 };
        atomic<bool> online { false };
        atomic<bool> in_poller { false };
    };
    shared_ptr<Result> _result = make_shared<Result>();
    EventPoller::Ptr _poller;
};

#ifndef _WIN32
// FFmpegSource的内存，先后创建的对象地址相同
// The memory of FFmpegSource, the objects created one after another have the same address
aligned_storage<sizeof(FFmpegSource), alignof(FFmpegSource)>::type s_ffmpeg_buf;

FFmpegSource::Ptr makeFFmpeg() {
    return FFmpegSource::Ptr(new (&s_ffmpeg_buf) FFmpegSource(), [](FFmpegSource *ptr) { ptr->~FFmpegSource(); });
}

// FFmpeg拉流的结果；定时器与监听释放回调后，引用计数为1
// The result of FFmpegSource; the use count is 1 after the callback is released by the timer and the listener
struct FFmpegResult {
    atomic<int> success { 0 };
    atomic<int> failed { 0 };
};

shared_ptr<FFmpegResult> playFFmpeg(const FFmpegSource::Ptr &ffmpeg, const string &stream, int timeout_ms, const Hook &hook = nullptr) {
    auto ret = make_shared<FFmpegResult>();
    FFmpegSource::onPlay cb = [ret](const SockException &ex) { ++(ex ? ret->failed : ret->success); };
    if (hook) {
        cb = HookedCallback<SockException>(cb, hook);
    }
    ffmpeg->play("", "null", "rtmp://127.0.0.1/live/" + stream, timeout_ms, cb);
    return ret;
}

void checkFFmpeg(const shared_ptr<FFmpegResult> &result, int success, int failed) {
    expect(waitFor([&]() { return result.use_count() == 1; }), "the callbacks are not released");
    expect(result->success == success && result->failed == failed,
           "unexpected result, success: " + to_string(result->success) + ", failed: " + to_string(result->failed));
}

void testFFmpegTwoWaits(const EventPoller::Ptr &poller, FFmpegSource::Ptr &ffmpeg, bool restart) {
    shared_ptr<FFmpegResult> result_a, result_b;
    // 在同一个线程执行，第二次等待开始之前，第一次等待不会超时
    // Executed in the same thread, so the first wait does not time out before the second one starts
    poller->sync([&]() {
        ffmpeg = makeFFmpeg();
        result_a = playFFmpeg(ffmpeg, "a", 200);
        if (!restart) {
            // 等待过程中删除，新对象的地址与其相同
            // Deleted while waiting, and the new object has the same address
            ffmpeg = nullptr;
            ffmpeg = makeFFmpeg();
        }
        result_b = playFFmpeg(ffmpeg, "b", 60 * 1000);
    });
    checkFFmpeg(result_a, 0, restart ? 1 : 0);
    auto src = makeSource("b");
    checkFFmpeg(result_b, 1, 0);
}

// 等待过程中删除，之后有任意流注册时，应释放回调；多个线程同时注册时也一样
// Deleted while waiting, the callbacks should be released when any stream is registered, also if several threads do it at the same time
void testFFmpegDeleted(const EventPoller::Ptr &poller, FFmpegSource::Ptr &ffmpeg) {
    for (int i = 0; i < 10; ++i) {
        shared_ptr<FFmpegResult> result;
        poller->sync([&]() {
            ffmpeg = makeFFmpeg();
            result = playFFmpeg(ffmpeg, "a", 60 * 1000);
            ffmpeg = nullptr;
        });
        list<thread> threads;
        for (int j = 0; j < 4; ++j) {
            threads.emplace_back([j]() { makeSource("other_" + to_string(j)); });
        }
        for (auto &th : threads) {
            th.join();
        }
        checkFFmpeg(result, 0, 0);
    }
}

// 自己的线程繁忙时，流多次注册，或者同时等待超时，也只回复一次
// It is replied only once if the stream is registered several times, or the wait times out at the same time, while its thread is busy
void testFFmpegRepliedOnce(const EventPoller::Ptr &poller, FFmpegSource::Ptr &ffmpeg, bool timeout) {
    shared_ptr<FFmpegResult> result;
    shared_ptr<Source> src;
    poller->sync([&]() {
        ffmpeg = makeFFmpeg();
        result = playFFmpeg(ffmpeg, "a", timeout ? 10 : 60 * 1000);
        thread([&]() {
            makeSource("a");
            src = makeSource("a");
        }).join();
        if (timeout) {
            this_thread::sleep_for(chrono::milliseconds(20));
        }
    });
    if (!timeout) {
        checkFFmpeg(result, 1, 0);
        return;
    }
    // 同时发生时，两种结果都正常
    // Both results are fine if they happen at the same time
    expect(waitFor([&]() { return result.use_count() == 1; }), "the callbacks are not released");
    expect(result->success + result->failed == 1, "replied more than once");
}

// 在其他线程查找，并且等待时间很短，定时器可能在添加监听之前执行
// Find in another thread, and the time to wait is very short, so the timer may be executed before the listener is added
void testFFmpegAnotherThread(const EventPoller::Ptr &poller, FFmpegSource::Ptr &ffmpeg) {
    auto count = listenerCount();
    poller->sync([&]() { ffmpeg = makeFFmpeg(); });
    auto hook = make_shared<function<void()> >([&]() {
        if (!poller->isCurrentThread()) {
            this_thread::sleep_for(chrono::milliseconds(5));
            poller->sync([]() {});
        }
    });
    auto result = playFFmpeg(ffmpeg, "a", 1, hook);
    poller->sync([]() {});
    hook = nullptr;
    checkFFmpeg(result, 0, 1);
    expect(waitFor([&]() { return listenerCount() <= count; }), "the listener remains");
}

// 流在查找过程中的任意时刻注册都能找到
// A stream is found whenever it is registered while it is being searched
void testFFmpegRegistered(const EventPoller::Ptr &poller, FFmpegSource::Ptr &ffmpeg, bool in_poller) {
    for (int step = 1;; ++step) {
        shared_ptr<Source> src;
        shared_ptr<FFmpegResult> result;
        atomic<int> copied { 0 };
        auto hook = make_shared<function<void()> >([&]() {
            if (++copied == step) {
                src = makeSource("a");
            }
        });
        auto play = [&]() { result = playFFmpeg(ffmpeg, "a", 60 * 1000, hook); };
        poller->sync([&]() {
            ffmpeg = makeFFmpeg();
            if (in_poller) {
                play();
            }
        });
        if (!in_poller) {
            play();
            poller->sync([]() {});
        }
        hook = nullptr;
        bool finished = copied < step;
        if (finished) {
            src = makeSource("a");
        }
        checkFFmpeg(result, 1, 0);
        poller->sync([&]() { ffmpeg = nullptr; });
        if (finished) {
            expect(step > 1, "the callback is not copied");
            return;
        }
    }
}
#endif

} // namespace

int main() {
    static constexpr int kLong = 60 * 1000;
    int failed = 0;
    // 始终有一个监听，与MediaServer一致
    // There is always a listener, the same as MediaServer
    NoticeCenter::Instance().addListener(&failed, Broadcast::kBroadcastMediaChanged, [](BroadcastMediaChangedArgs) {});
    // 多个线程写日志，需要异步写入
    // Several threads write logs, so they should be written asynchronously
    Logger::Instance().setWriter(make_shared<AsyncLogWriter>());
    EventPollerPool::setPoolSize(2);
    auto poller = EventPollerPool::Instance().getPoller();
    auto run = [&](const string &name, const function<void(Session::Ptr &)> &func) {
        Session::Ptr session;
        try {
            session = makeSession(poller);
            func(session);
        } catch (exception &ex) {
            cerr << "test failed: " << name << ": " << ex.what() << endl;
            ++failed;
        }
        poller->sync([&]() { session = nullptr; });
    };

    run("registered", [](Session::Ptr &session) {
        Wait a(session, "a", kLong), b(session, "b", kLong);
        auto src_a = makeSource("a");
        a.check(true);
        expect(!b.ended(), "replied before the stream is online");
        auto src_b = makeSource("b");
        b.check(true);
    });

    run("the same stream", [](Session::Ptr &session) {
        Wait a(session, "a", kLong), b(session, "a", kLong);
        auto src = makeSource("a");
        a.check(true);
        b.check(true);
    });

    run("timeout", [](Session::Ptr &session) {
        Wait a(session, "a", 100), b(session, "b", kLong);
        a.check(false);
        auto src = makeSource("b");
        b.check(true);
    });

    run("closed", [](Session::Ptr &session) {
        Wait a(session, "a", kLong), b(session, "b", kLong);
        a.close();
        a.check(false);
        auto src = makeSource("b");
        b.check(true);
    });

    run("closed after registered", [](Session::Ptr &session) {
        Wait a(session, "a", kLong);
        auto src_a = makeSource("a");
        expect(waitFor([&]() { return a.ended(); }), "not replied");
        Wait b(session, "b", kLong);
        a.close();
        a.check(true);
        auto src_b = makeSource("b");
        b.check(true);
    });

    // 按时结束等待，不受检查会话的间隔影响；定时器按时间先后执行，所以与机器快慢无关
    // The wait ends on time, whatever the interval of checking the session is; the timers are executed in the order of their time, so it does
    // not depend on the speed of the machine
    for (int max_wait_ms : { 100, 1500 }) {
        run("timeout on time, " + to_string(max_wait_ms), [&](Session::Ptr &session) {
            auto result = make_shared<atomic<int> >(0);
            Wait a(session, "a", max_wait_ms);
            poller->doDelayTask(max_wait_ms + 300, [&, result]() {
                *result = a.ended() ? 1 : -1;
                return 0;
            });
            expect(waitFor([&]() { return *result != 0; }), "the timer is not executed");
            expect(*result == 1, "the wait does not end on time");
            a.check(false);
        });
    }

    // 会话断开后很快结束等待，不残留监听；其他会话继续等待
    // The wait ends soon after the session is disconnected, and its listener does not remain; other sessions keep waiting
    run("disconnected", [&](Session::Ptr &session) {
        auto count = listenerCount();
        Session::Ptr other(new TestSession(Socket::createSocket(poller, false)));
        Wait b(other, "b", kLong);
        list<Wait> waits;
        for (int i = 0; i < 100; ++i) {
            waits.emplace_back(session, "a", kLong);
            poller->sync([&]() { session = nullptr; });
            session = makeSession(poller);
        }
        expect(waitFor([&]() { return listenerCount() <= count + 1; }), "the listeners of the disconnected sessions remain");
        for (auto &wait : waits) {
            wait.checkReleased();
        }
        expect(!b.ended(), "the wait of a connected session is ended");
        auto src = makeSource("b");
        b.check(true);
    });

    // 在其他线程查找，并且等待时间很短，定时器可能在findAsync返回之前执行
    // Find in another thread, and the time to wait is very short, so the timer may be executed before findAsync returns
    run("another thread, short timeout", [&](Session::Ptr &session) {
        auto count = listenerCount();
        for (int max_wait_ms : { 0, 1 }) {
            Wait a(session, "a", max_wait_ms, false, [&]() {
                if (!poller->isCurrentThread()) {
                    this_thread::sleep_for(chrono::milliseconds(5));
                    poller->sync([]() {});
                }
            });
            a.check(false);
            expect(waitFor([&]() { return listenerCount() <= count; }), "the listener remains");
        }
    });

    // 流在查找过程中的任意时刻注册都能找到
    // A stream is found whenever it is registered while it is being searched
    for (bool in_poller : { true, false }) {
        run(in_poller ? "registered while searching" : "registered while searching in another thread", [&](Session::Ptr &session) {
            auto count = listenerCount();
            bool finished = false;
            for (int step = 1; !finished; ++step) {
                shared_ptr<Source> src;
                atomic<int> copied { 0 };
                Wait a(session, "a", kLong, in_poller, [&]() {
                    if (++copied == step) {
                        src = makeSource("a");
                    }
                });
                finished = copied < step;
                if (finished) {
                    expect(step > 1, "the callback is not copied");
                    src = makeSource("a");
                }
                a.check(true);
                expect(step > 1 || !a.close, "the stream is online but reported as not found");
                expect(waitFor([&]() { return listenerCount() <= count; }), "the listener remains");
            }
        });
    }

    // 等待一段时间后才断开也一样，因为是反复检查；此时至少已经检查过一次
    // It is the same if the session is disconnected later, because it is checked repeatedly; it has been checked at least once at that time
    run("disconnected later", [&](Session::Ptr &session) {
        auto count = listenerCount();
        Wait a(session, "a", kLong);
        auto disconnected = make_shared<atomic<bool> >(false);
        poller->doDelayTask(1300, [&session, disconnected]() {
            session = nullptr;
            *disconnected = true;
            return 0;
        });
        expect(waitFor([&]() { return disconnected->load(); }), "the timer is not executed");
        a.checkReleased();
        expect(listenerCount() <= count, "the listener remains");
    });

    // 前一个会话在等待中断开，新会话的地址与其相同
    // The previous session is disconnected while waiting, and the new session has the same address
    for (string end : { "timeout", "registered", "closed" }) {
        run("another session, " + end, [&](Session::Ptr &session) {
            Wait a(session, "a", end == "timeout" ? 100 : kLong);
            poller->sync([&]() { session = nullptr; });
            session = makeSession(poller);
            Wait b(session, "b", kLong);
            shared_ptr<Source> src_a;
            if (end == "registered") {
                // 会话已经断开，不应再开始播放
                // The session is disconnected, so it should not start to play
                src_a = makeSource("a");
                a.checkReleased();
                expect(!a.online(), "replied to a disconnected session");
            } else {
                if (end == "closed") {
                    a.close();
                }
                a.check(false);
            }
            auto src_b = makeSource("b");
            b.check(true);
        });
    }

    // 注册与超时、关闭同时发生
    // The stream is registered at the same time as the timeout or the close
    run("at the same time", [](Session::Ptr &session) {
        for (int i = 0; i < 200; ++i) {
            Wait a(session, "a", i % 2 ? 1 : kLong), b(session, "b", kLong);
            if (i % 2 == 0) {
                a.close();
            }
            auto src_a = makeSource("a");
            // 两种结果都正常
            // Both results are fine
            a.checkReplied();
            auto src_b = makeSource("b");
            b.check(true);
        }
    });

#ifndef _WIN32
    // 不需要真正的FFmpeg，只需要一个不退出的进程
    // FFmpeg itself is not needed, only a process that keeps running
    mINI::Instance()["ffmpeg.bin"] = "/bin/sleep";
    mINI::Instance()["ffmpeg.cmd"] = "%s 60";
    mINI::Instance()["ffmpeg.log"] = "";
    NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);
    auto run_ffmpeg = [&](const string &name, const function<void(FFmpegSource::Ptr &)> &func) {
        FFmpegSource::Ptr ffmpeg;
        run("ffmpeg, " + name, [&](Session::Ptr &) { func(ffmpeg); });
        poller->sync([&]() { ffmpeg = nullptr; });
    };
    run_ffmpeg("another object", [&](FFmpegSource::Ptr &ffmpeg) { testFFmpegTwoWaits(poller, ffmpeg, false); });
    run_ffmpeg("restarted", [&](FFmpegSource::Ptr &ffmpeg) { testFFmpegTwoWaits(poller, ffmpeg, true); });
    run_ffmpeg("deleted", [&](FFmpegSource::Ptr &ffmpeg) { testFFmpegDeleted(poller, ffmpeg); });
    run_ffmpeg("registered twice", [&](FFmpegSource::Ptr &ffmpeg) { testFFmpegRepliedOnce(poller, ffmpeg, false); });
    run_ffmpeg("registered and timeout", [&](FFmpegSource::Ptr &ffmpeg) { testFFmpegRepliedOnce(poller, ffmpeg, true); });
    run_ffmpeg("another thread, short timeout", [&](FFmpegSource::Ptr &ffmpeg) { testFFmpegAnotherThread(poller, ffmpeg); });
    run_ffmpeg("registered while searching", [&](FFmpegSource::Ptr &ffmpeg) { testFFmpegRegistered(poller, ffmpeg, true); });
    run_ffmpeg("registered while searching in another thread", [&](FFmpegSource::Ptr &ffmpeg) { testFFmpegRegistered(poller, ffmpeg, false); });
#endif

    if (!failed) {
        cout << "all find async tests passed" << endl;
    }
    return failed;
}

/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// 多个播放器同时点播同一个MP4文件的回归用例
// 覆盖: 文件正在创建为流时，其他播放器等待其创建完毕，不会失败，不会重复创建，也不会触发未找到流事件；文件不存在时全部立即失败，之后仍可正常点播。
// Regression tests for several players requesting the same MP4 file at the same time: while the stream is being created from the
// file, other players wait for it instead of failing, creating it again or triggering the stream not found event; if the file does not
// exist, all of them fail immediately and it can still be played later.

#include <atomic>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "Common/MediaSource.h"
#include "Common/config.h"
#include "Extension/Factory.h"
#include "Network/Session.h"
#include "Poller/EventPoller.h"
#include "Record/MP4Muxer.h"
#include "Thread/WorkThreadPool.h"
#include "Thread/semaphore.h"
#include "Util/File.h"
#include "Util/NoticeCenter.h"
#include "Util/TimeTicker.h"
#include "Util/logger.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

#ifdef ENABLE_MP4

namespace {

void expect(bool cond, const string &message) {
    if (!cond) {
        throw runtime_error(message);
    }
}

class TestSession : public Session {
public:
    explicit TestSession(const Socket::Ptr &sock) : Session(sock) {}
    void onRecv(const Buffer::Ptr &) override {}
    void onError(const SockException &) override {}
    void onManager() override {}
};

void makeMP4(const string &path) {
    MP4Muxer muxer;
    muxer.openMP4(path);
    auto track = Factory::getTrackByCodecId(CodecG711A, 8000, 1, 16);
    expect(muxer.addTrack(track), "add track failed: " + path);
    for (int i = 0; i < 250; ++i) {
        auto frame = Factory::getFrameFromBuffer(CodecG711A, std::make_shared<BufferString>(string(160, 'a')), i * 20, i * 20);
        frame->setIndex(track->getIndex());
        muxer.inputFrame(frame);
    }
    muxer.closeMP4();
}

// 一个播放器，在自己的线程点播
// A player that requests the stream in its own thread
class Player {
public:
    explicit Player(const EventPoller::Ptr &poller) : _session(std::make_shared<TestSession>(Socket::createSocket(poller, false))) {}

    // may_sync为true且在播放器自己的线程调用时，立即发起点播
    // The request is made immediately if may_sync is true and it is called in the thread of the player
    void play(const string &schema, const string &stream, const string &vhost = DEFAULT_VHOST, bool may_sync = false) {
        MediaInfo info(schema + "://127.0.0.1/record/" + stream);
        info.vhost = vhost;
        _session->getPoller()->async([this, info]() {
            MediaSource::findAsync(info, _session, [this](const MediaSource::Ptr &src) {
                _in_poller = _session->getPoller()->isCurrentThread();
                _src = src;
                _order = ++s_order;
                _done.post();
            });
        }, may_sync);
    }

    // 等待线程中已有的任务执行完毕
    // Wait for the existing tasks in the thread to finish
    void waitTask() {
        _session->getPoller()->sync([]() {});
    }

    bool wait() {
        _done.wait();
        // 防止回调所在的任务还未返回时对象已销毁
        // Prevent the object from being destroyed before the task of the callback returns
        waitTask();
        expect(_in_poller, "the result should be replied in the thread of the player");
        return _src != nullptr;
    }

    // 第几个得到结果
    // The order of getting the result
    int order() const { return _order; }

private:
    static atomic<int> s_order;
    int _order = 0;
    bool _in_poller = false;
    semaphore _done;
    MediaSource::Ptr _src;
    Session::Ptr _session;
};

atomic<int> Player::s_order { 0 };
atomic<int> s_not_found { 0 };

vector<EventPoller::Ptr> getPollers() {
    vector<EventPoller::Ptr> ret;
    EventPollerPool::Instance().for_each([&](const TaskExecutor::Ptr &executor) {
        ret.emplace_back(static_pointer_cast<EventPoller>(executor));
    });
    return ret;
}

// 播放器或同步查找创建流的过程中，另一个播放器点播同一个文件的其他协议
// While a player or a synchronous finding is creating the stream, another player requests another protocol of the same file
void testCreating(const string &dir, bool sync_find) {
    string stream = sync_find ? "creating_sync.mp4" : "creating.mp4";
    makeMP4(dir + stream);
    auto pollers = getPollers();
    Player first(pollers.at(0)), second(pollers.at(1));
    int tag = 0;
    bool requested = false;
    NoticeCenter::Instance().addListener(&tag, Broadcast::kBroadcastMediaChanged, [&](BroadcastMediaChangedArgs) {
        if (requested || !bRegist || sender.getMediaTuple().stream != stream) {
            return;
        }
        // 此时仅注册了首个协议，创建过程被阻塞，直到第二个播放器发起点播
        // Only the first protocol is registered now, and the creation is blocked until the second player has requested
        requested = true;
        // 未开启虚拟主机时，不同的vhost应视为同一个流
        // Different vhosts should be treated as the same stream when virtual hosts are disabled
        second.play(sender.getSchema() == RTSP_SCHEMA ? RTMP_SCHEMA : RTSP_SCHEMA, stream, "other_vhost");
        second.waitTask();
    });
    s_not_found = 0;
    bool first_ok = false;
    if (sync_find) {
        pollers.at(0)->sync([&]() {
            first_ok = MediaSource::find(RTSP_SCHEMA, DEFAULT_VHOST, "record", stream, true) != nullptr;
        });
    } else {
        first.play(RTSP_SCHEMA, stream);
        first_ok = first.wait();
    }
    expect(requested, "the stream should be registered");
    bool second_ok = second.wait();
    NoticeCenter::Instance().delListener(&tag);
    expect(first_ok, "the first request should succeed");
    expect(second_ok, "the second player should succeed");
    expect(s_not_found == 0, "the stream not found event should not be triggered while creating");
}

// 关闭全部流并等待工作线程中的任务结束，防止程序退出时仍在读取文件
// Close all streams and wait for the tasks in the work threads, so that no file is being read when the program exits
void closeAll() {
    for (Ticker ticker; ticker.elapsedTime() < 10 * 1000; usleep(10 * 1000)) {
        bool empty = true;
        MediaSource::for_each_media([&](const MediaSource::Ptr &src) {
            empty = false;
            try {
                src->getOwnerPoller()->async([src]() { src->close(true); });
            } catch (std::exception &) {
                // 正在关闭
                // Already closing
            }
        });
        if (empty) {
            break;
        }
    }
    WorkThreadPool::Instance().for_each([](const TaskExecutor::Ptr &executor) { executor->sync([]() {}); });
}

// 设置是否开启某协议
// Sets whether to enable a protocol
void enableProtocol(const string &key, bool enable) {
    mINI::Instance()[key] = enable;
    NoticeCenter::Instance().emitEvent(Broadcast::kBroadcastReloadConfig);
}

// 首个协议注册时执行task
// Executes the task when the first protocol is registered
void onFirstRegister(void *tag, const string &stream, const function<void()> &task) {
    auto done = std::make_shared<bool>(false);
    NoticeCenter::Instance().addListener(tag, Broadcast::kBroadcastMediaChanged, [stream, task, done](BroadcastMediaChangedArgs) {
        if (bRegist && !*done && sender.getMediaTuple().stream == stream) {
            *done = true;
            task();
        }
    });
}

// 创建流的线程在创建过程中再次点播同一个文件，应在首次点播得到结果后再回复，不能在创建过程中重入
// The thread creating the stream requests the same file again during the creation, it should be replied after the first request, and it should not
// be reentrant
void testSameThread(const string &dir) {
    string stream = "same_thread.mp4";
    makeMP4(dir + stream);
    auto poller = getPollers().at(0);
    Player first(poller), second(poller);
    int tag = 0;
    onFirstRegister(&tag, stream, [&]() { second.play(RTMP_SCHEMA, stream, DEFAULT_VHOST, true); });
    first.play(RTSP_SCHEMA, stream);
    bool ok = first.wait() && second.wait();
    NoticeCenter::Instance().delListener(&tag);
    expect(ok, "all requests in the same thread should succeed");
    expect(first.order() < second.order(), "the second request should be replied after the first one");
}

// 同步查找创建流的过程中，其他线程刚好注册了要查找的协议，应返回该流
// While a synchronous finding is creating the stream, another thread has just registered the protocol to find, that stream should be returned
void testRegisteredByOther(const string &dir) {
    string stream = "registered_by_other.mp4";
    makeMP4(dir + stream);
    auto pollers = getPollers();
    auto find = [&]() { return MediaSource::find(RTMP_SCHEMA, DEFAULT_VHOST, "record", stream, true); };
    MediaSource::Ptr ret, other;
    int tag = 0;
    onFirstRegister(&tag, stream, [&]() {
        // fmp4最先注册，不能重复注册，因此其他线程不开启
        // The fmp4 is registered first and cannot be registered again, so it is disabled in the other thread
        enableProtocol(Protocol::kEnableFMP4, false);
        pollers.at(1)->sync([&]() { other = find(); });
        enableProtocol(Protocol::kEnableFMP4, true);
    });
    pollers.at(0)->sync([&]() { ret = find(); });
    NoticeCenter::Instance().delListener(&tag);
    expect(other != nullptr, "the other thread should create the stream");
    expect(ret == other, "the stream created by the other thread should be found");
}

// 等待的播放器只使用本次创建的结果，创建后仍没有所需的协议时不会再次创建，防止每个播放器都重复打开文件
// A waiting player only uses the result of this creation, it does not create again if the protocol is still not available, to prevent every player from
// opening the file again
void testNotCreateAgain(const string &dir) {
    string stream = "not_create_again.mp4";
    makeMP4(dir + stream);
    enableProtocol(Protocol::kEnableFMP4, false);
    auto pollers = getPollers();
    Player first(pollers.at(0)), second(pollers.at(1));
    semaphore sem;
    int tag = 0;
    onFirstRegister(&tag, stream, [&]() {
        second.play(FMP4_SCHEMA, stream);
        second.waitTask();
        // 阻塞第二个播放器的线程，直到首次创建的流关闭
        // Block the thread of the second player until the stream created is closed
        pollers.at(1)->async([&]() { sem.wait(); }, false);
    });
    first.play(FMP4_SCHEMA, stream);
    bool first_ok = first.wait();
    NoticeCenter::Instance().delListener(&tag);
    closeAll();
    bool created = false;
    onFirstRegister(&tag, stream, [&]() { created = true; });
    sem.post();
    bool second_ok = second.wait();
    NoticeCenter::Instance().delListener(&tag);
    enableProtocol(Protocol::kEnableFMP4, true);
    expect(!first_ok && !second_ok, "the disabled protocol should not be found");
    expect(!created, "the waiting player should not create the stream again");
}

// 返回成功的播放器个数
// Returns the number of players that succeed
int playAll(const string &stream, int count) {
    auto pollers = getPollers();
    vector<shared_ptr<Player> > players;
    for (int i = 0; i < count; ++i) {
        players.emplace_back(std::make_shared<Player>(pollers[i % pollers.size()]));
    }
    for (int i = 0; i < count; ++i) {
        players[i]->play(i % 2 ? RTMP_SCHEMA : RTSP_SCHEMA, stream);
    }
    int ret = 0;
    for (auto &player : players) {
        ret += player->wait();
    }
    return ret;
}

void testConcurrent(const string &dir) {
    static constexpr int kPlayers = 8;
    s_not_found = 0;
    for (int i = 0; i < 20; ++i) {
        auto stream = "concurrent_" + to_string(i) + ".mp4";
        makeMP4(dir + stream);
        auto ok = playAll(stream, kPlayers);
        expect(ok == kPlayers, "all players should succeed: " + to_string(ok));
    }
    expect(s_not_found == 0, "the stream not found event should not be triggered");

    // 文件不存在时每个播放器各触发一次未找到流事件，创建失败后不影响后续点播
    // If the file does not exist, every player triggers the stream not found event once, and the failure does not affect later requests
    expect(playAll("missing.mp4", kPlayers) == 0, "all players should fail if the file does not exist");
    expect(s_not_found == kPlayers, "unexpected count of the stream not found event: " + to_string(s_not_found.load()));
    makeMP4(dir + "missing.mp4");
    expect(playAll("missing.mp4", kPlayers) == kPlayers, "all players should succeed after the file is created");
}

} // namespace

int main() {
    auto root = exeDir() + "test_mp4_vod_concurrent_tmp/";
    int ret = 0;
    Logger::Instance().add(std::make_shared<ConsoleChannel>());
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
    try {
        File::delete_file(root);
        mINI::Instance()[Protocol::kMP4SavePath] = root;
        mINI::Instance()[General::kEnableVhost] = 0;
        EventPollerPool::setPoolSize(4);
        NoticeCenter::Instance().emitEvent(Broadcast::kBroadcastReloadConfig);
        NoticeCenter::Instance().addListener(&s_not_found, Broadcast::kBroadcastNotFoundStream, [](BroadcastNotFoundStreamArgs) {
            ++s_not_found;
            closePlayer();
        });
        testCreating(root + "record/", false);
        testCreating(root + "record/", true);
        testSameThread(root + "record/");
        testRegisteredByOther(root + "record/");
        testNotCreateAgain(root + "record/");
        testConcurrent(root + "record/");
        cout << "test_mp4_vod_concurrent passed" << endl;
    } catch (exception &ex) {
        cerr << "test_mp4_vod_concurrent failed: " << ex.what() << endl;
        ret = -1;
    }
    closeAll();
    NoticeCenter::Instance().delListener(&s_not_found);
    File::delete_file(root);
    return ret;
}

#else

int main() {
    return 0;
}

#endif // ENABLE_MP4

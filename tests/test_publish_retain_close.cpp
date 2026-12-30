/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// 推流异常断开后，媒体源会保留continue_push_ms以便断连续推；期间关流后，之后的推流是全新的流
// The media source is kept for continue_push_ms after the publisher is disconnected abnormally, so that it can continue publishing;
// after the stream is closed in the meantime, the next publishing creates a new stream
#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "Common/Device.h"
#include "Common/config.h"
#include "Extension/Factory.h"
#include "Network/TcpServer.h"
#include "Pusher/PusherBase.h"
#include "Rtmp/RtmpSession.h"
#include "Rtsp/RtspSession.h"
#include "Util/NoticeCenter.h"
#include "Util/logger.h"
#include "Util/onceToken.h"
#ifdef ENABLE_WEBRTC
#include "../webrtc/WebRtcTransport.h"
#endif // ENABLE_WEBRTC

using namespace std;
using namespace toolkit;
using namespace mediakit;

namespace {

// 远大于用例的等待时间，确保媒体源不是因为保留到期而注销
// Much longer than the waiting time of the cases, so that the sources are not unregistered because of the expiration
constexpr uint32_t kLongRetainMS = 600 * 1000;
constexpr uint32_t kShortRetainMS = 500;

atomic<uint32_t> s_retain_ms { kLongRetainMS };
atomic<uint32_t> s_paced_sender_ms { 0 };
EventPoller::Ptr s_poller;
EventPoller::Ptr s_other_poller;
DevChannel::Ptr s_device;
// 第一组服务器在s_poller运行，第二组在另一个线程运行
// The first group of servers runs in s_poller, and the second one runs in another thread
map<string, TcpServer::Ptr> s_servers[2];

void expect(bool ok, const string &msg) {
    if (!ok) {
        throw runtime_error(msg);
    }
}

void waitFor(const function<bool()> &cond, const string &msg) {
    for (int i = 0; i < 2000 && !cond(); ++i) {
        this_thread::sleep_for(chrono::milliseconds(10));
    }
    expect(cond(), msg);
}

const vector<string> &schemas() {
    static vector<string> ret { RTMP_SCHEMA, RTSP_SCHEMA, TS_SCHEMA, FMP4_SCHEMA };
    return ret;
}

MediaSource::Ptr findSource(const string &schema, const string &stream) {
    return MediaSource::find(schema, DEFAULT_VHOST, "live", stream);
}

size_t sourceCount(const string &stream) {
    size_t ret = 0;
    for (auto &schema : schemas()) {
        ret += findSource(schema, stream) ? 1 : 0;
    }
    return ret;
}

// 解除监听，并等待其他线程正在执行的回调结束，因为回调会访问用例的局部变量
// Remove the listener, and wait for the callbacks that are being executed in other threads, because they access the local variables of the cases
void delListener(void *tag) {
    NoticeCenter::Instance().delListener(tag);
    for (auto &poller : { s_poller, s_other_poller }) {
        poller->sync([]() {});
    }
}

// 统计注册、注销和无人观看事件
// Counts the registration, unregistration and none reader events
class RegistEvents {
public:
    RegistEvents() {
        NoticeCenter::Instance().addListener(this, Broadcast::kBroadcastMediaChanged, [this](BroadcastMediaChangedArgs) {
            lock_guard<mutex> lck(_mtx);
            ++_count[sender.getMediaTuple().stream + sender.getSchema()][bRegist];
        });
        NoticeCenter::Instance().addListener(this, Broadcast::kBroadcastStreamNoneReader, [this](BroadcastStreamNoneReaderArgs) {
            lock_guard<mutex> lck(_mtx);
            ++_none_reader[sender.getMediaTuple().stream];
        });
    }
    ~RegistEvents() { delListener(this); }

    bool equal(const string &stream, int regist, int unregist) {
        lock_guard<mutex> lck(_mtx);
        for (auto &schema : schemas()) {
            auto &count = _count[stream + schema];
            if (count[true] != regist || count[false] != unregist) {
                return false;
            }
        }
        return true;
    }

    int noneReader(const string &stream) {
        lock_guard<mutex> lck(_mtx);
        return _none_reader[stream];
    }

private:
    mutex _mtx;
    map<string, map<bool, int>> _count;
    map<string, int> _none_reader;
};

class Publisher {
public:
    Publisher() = default;
    Publisher(const string &schema, const string &stream, int server = 0) {
        publish(schema, stream, server);
        waitFor([&]() { return sourceCount(stream) == schemas().size(); }, "not all protocols are registered after publishing");
    }

    void publish(const string &schema, const string &stream, int server = 0) {
        auto port = s_servers[server][schema]->getPort();
        s_poller->sync([&]() {
            auto url = schema + "://127.0.0.1:" + to_string(port) + "/live/" + stream;
            _pusher = PusherBase::createPusher(s_poller, findSource(schema, "device"), url);
            _pusher->setOnPublished([this](const SockException &ex) {
                _refused = (bool)ex;
                _replied = true;
            });
            _pusher->setOnShutdown([this](const SockException &) { _closed = true; });
            _pusher->publish(url);
        });
    }

    ~Publisher() {
        s_poller->sync([&]() { _pusher = nullptr; });
    }

    // 直接断开tcp连接，不通知服务器停止推流
    // Disconnect the tcp connection without telling the server to stop publishing
    void disconnect() {
        s_poller->sync([&]() {
            // 先标记连接已断开，这样析构时不会发送TEARDOWN
            // Mark the connection as closed first, so that TEARDOWN is not sent when being destroyed
            dynamic_pointer_cast<SocketHelper>(_pusher)->shutdown(SockException(Err_eof, "disconnect"));
            _pusher = nullptr;
        });
    }

    void drop(const string &stream) {
        auto src = findSource(TS_SCHEMA, stream);
        disconnect();
        waitFor([&]() { return !src->getOriginSock(); }, "the publisher is not disconnected");
        expect(sourceCount(stream) == schemas().size(), "the stream should be kept after the publisher is disconnected");
    }

    bool replied() const { return _replied; }
    bool refused() const { return _refused; }
    bool closed() const { return _closed; }

private:
    atomic<bool> _replied { false };
    atomic<bool> _refused { false };
    atomic<bool> _closed { false };
    PusherBase::Ptr _pusher;
};

// 直接观看推流产生的原始媒体源
// Watches the original source created by the publisher
class Viewer {
public:
    Viewer(const string &schema, const string &stream) {
        auto src = findSource(schema, stream);
        if (auto rtmp = dynamic_pointer_cast<RtmpMediaSource>(src)) {
            attach<RtmpMediaSource>(rtmp);
        } else {
            attach<RtspMediaSource>(dynamic_pointer_cast<RtspMediaSource>(src));
        }
        waitFor([&]() { return src->readerCount() == 1; }, "the viewer is not attached");
    }

    ~Viewer() {
        s_poller->sync([&]() { _reader = nullptr; });
    }

    bool detached() const { return _detached; }
    int packets() const { return _packets; }

private:
    template <typename Source>
    void attach(const shared_ptr<Source> &src) {
        s_poller->sync([&]() {
            auto reader = src->getRing()->attach(s_poller, false);
            reader->setReadCB([this](const typename Source::RingDataType &) { ++_packets; });
            reader->setDetachCB([this]() { _detached = true; });
            _reader = reader;
        });
    }

private:
    atomic<bool> _detached { false };
    atomic<int> _packets { 0 };
    shared_ptr<void> _reader;
};

bool closeStream(const string &schema, const string &stream, bool force = true) {
    auto src = findSource(schema, stream);
    expect(src != nullptr, "the stream to close is not found");
    bool ret = false;
    src->getOwnerPoller()->sync([&]() { ret = src->close(force); });
    return ret;
}

void waitUnregistered(const string &stream) {
    waitFor([&]() { return sourceCount(stream) == 0; }, "the stream is still registered after being closed");
}

// 保留期间关流后重新推流，关流可以从任意协议发起
// Publish again after closing the kept stream, which can be closed by any protocol
void testCloseRetained(const string &schema) {
    for (auto &close_schema : schemas()) {
        auto stream = "close_retained_" + schema + "_" + close_schema;
        RegistEvents events;
        unique_ptr<Viewer> viewer;
        {
            Publisher first(schema, stream);
            viewer.reset(new Viewer(schema, stream));
            first.drop(stream);
            auto old = findSource(schema, stream);
            expect(!closeStream(close_schema, stream, false) && sourceCount(stream) == schemas().size(), "the stream with a viewer is closed");
            expect(closeStream(close_schema, stream), "close failed");
            // 重复关流没有影响；已经找到旧流的推流端不能再接管它，也不能重新注册它
            // Closing it again has no effect; a publisher that has already found it can neither take it over nor register it again
            expect(old->close(true) && !old->getOwnership(), "the closed stream can still be taken over");
            if (auto rtmp = dynamic_pointer_cast<RtmpMediaSource>(old)) {
                rtmp->setMetaData(AMFValue(AMF_OBJECT));
            }
            waitFor([&]() { return events.equal(stream, 1, 1); }, "the stream is still registered after being closed");
        }
        // 观众随关流断开，不会等到保留到期
        // The viewer is disconnected by closing, not after the time to keep it is up
        waitFor([&]() { return viewer->detached(); }, "the viewer of the closed stream is not disconnected");
        {
            // 关流后可以改用其他协议推流
            // Another protocol can be used to publish after closing
            string new_schema = close_schema == RTSP_SCHEMA ? RTSP_SCHEMA : RTMP_SCHEMA;
            Publisher second(new_schema, stream);
            waitFor([&]() { return events.equal(stream, 2, 1); }, "unexpected events after publishing again");
            // 旧流的观众离开时，不能误报同名的新流无人观看
            // The new stream with the same name should not be reported as having no viewers when the viewer of the old one leaves
            unique_ptr<Viewer> new_viewer(new Viewer(new_schema, stream));
            auto none_reader = events.noneReader(stream);
            viewer = nullptr;
            this_thread::sleep_for(chrono::milliseconds(100));
            expect(events.noneReader(stream) == none_reader, "unexpected none reader event");
            new_viewer = nullptr;
            waitFor([&]() { return events.noneReader(stream) > none_reader; }, "the none reader event of the new stream is missing");
            closeStream(schema, stream);
            waitFor([&]() { return second.closed(); }, "the publisher is not disconnected after closing");
        }
        waitFor([&]() { return events.equal(stream, 2, 2); }, "unexpected events in the end");
    }
}

// 保留期间没有关流，重新推流后继续使用原来的媒体源；之后关流不受之前的保留影响，再次断开后也一样
// The source is used again if it is not closed, and closing it later is not affected by the previous disconnections, neither if the publisher
// is disconnected again
void testContinue(const string &schema, bool drop) {
    auto stream = "continue_" + schema + (drop ? "_drop" : "");
    RegistEvents events;
    {
        Publisher first(schema, stream);
        Viewer viewer(schema, stream);
        first.drop(stream);
        Publisher second(schema, stream);
        auto packets = viewer.packets();
        waitFor([&]() { return viewer.packets() > packets + 5; }, "the viewer does not receive data after publishing again");
        expect(!viewer.detached() && events.equal(stream, 1, 0), "the stream is interrupted");
        if (drop) {
            second.drop(stream);
        }
        expect(closeStream(schema, stream), "close failed");
        waitUnregistered(stream);
        waitFor([&]() { return viewer.detached(); }, "the viewer of the closed stream is not disconnected");
    }
    Publisher third(schema, stream);
    waitFor([&]() { return events.equal(stream, 2, 1); }, "unexpected events after publishing again");
}

// 在线关流，推流端已断开但关流尚未完成时，在另一个线程重新推流
// Publish again in another thread when the publisher has been disconnected by closing the stream, but the closing is not finished yet
void testCloseAndPublish(const string &schema) {
    auto stream = "close_publish_" + schema;
    Publisher first(schema, stream, 1);
    Publisher second;
    bool started = false;
    int tag;
    NoticeCenter::Instance().addListener(&tag, Broadcast::kBroadcastMediaChanged, [&](BroadcastMediaChangedArgs) {
        if (bRegist || sender.getMediaTuple().stream != stream || started) {
            return;
        }
        if (sender.getSchema() == schema) {
            // 用户回调抛异常不影响关流
            // The closing is not affected by the exception of the user callback
            throw runtime_error("test exception");
        }
        if (sender.getSchema() == TS_SCHEMA) {
            // TS最后注销，不会与新的推流端冲突
            // TS is unregistered at last, so there is no conflict with the new publisher
            started = true;
            second.publish(schema, stream);
            waitFor([&]() { return second.replied(); }, "no reply of publishing again");
        }
    });
    onceToken token(nullptr, [&]() { delListener(&tag); });
    expect(closeStream(schema, stream) && started, "close failed");
    waitFor([&]() { return sourceCount(stream) == schemas().size(); }, "not all protocols are registered after publishing again");
}

// 新的推流端接管时只替换复用器的监听者，不能访问各协议的输出，因为之前的归属线程可能正在关流并清空它们
// Only the listener of the muxer is replaced when a new publisher takes over. The outputs of the protocols must not be accessed, because the
// previous owner thread may be closing the stream and clearing them
void testTakeOverListener(const string &schema) {
    auto stream = "take_over_listener_" + schema;
    Publisher first(schema, stream);
    first.drop(stream);
    vector<pair<MediaSource::Ptr, shared_ptr<MediaSourceEventInterceptor>>> outputs;
    for (auto &output_schema : schemas()) {
        if (output_schema != schema) {
            auto src = findSource(output_schema, stream);
            auto listener = make_shared<MediaSourceEventInterceptor>();
            listener->setDelegate(src->getListener());
            src->setListener(listener);
            outputs.emplace_back(src, listener);
        }
    }
    Publisher second;
    second.publish(schema, stream, 1);
    waitFor([&]() { return second.replied(); }, "no reply of publishing again");
    auto src = findSource(schema, stream);
    expect(!second.refused() && src->getOwnerPoller() == s_other_poller, "the stream is not taken over");
    for (auto &pr : outputs) {
        expect(pr.first->getListener().lock() == pr.second, "the listener of an output is replaced: " + pr.first->getSchema());
    }
    // 不持有它们，关流后才能注销
    // Do not hold them, so that they are unregistered after closing
    outputs.clear();
    src = nullptr;
    expect(closeStream(schema, stream), "close failed");
    waitUnregistered(stream);
}

// 记录输出数据的线程
// Records the thread in which the data is output
struct Output : public MediaSinkInterface {
    bool addTrack(const Track::Ptr &) override { return true; }
    bool inputFrame(const Frame::Ptr &) override {
        _poller = EventPoller::getCurrentPoller().get();
        return true;
    }

    atomic<EventPoller *> _poller { nullptr };
};

// 新的推流端在另一个线程接管后，即使没有人查询归属线程，平滑发送也必须切换到该线程
// After a new publisher takes over in another thread, the paced sender must switch to this thread even if nobody queries the owner thread
void testTakeOverPacedSender(const string &schema) {
    auto stream = "take_over_paced_sender_" + schema;
    auto output = make_shared<Output>();
    NoticeCenter::Instance().addListener(output.get(), Broadcast::kBroadcastCreateMuxer, [&](BroadcastCreateMuxerArgs) { delegate = output; });
    s_paced_sender_ms = 10;
    onceToken token(nullptr, [&]() {
        s_paced_sender_ms = 0;
        delListener(output.get());
    });
    Publisher first(schema, stream);
    waitFor([&]() { return output->_poller == s_poller.get(); }, "the data is not output in the thread of the first publisher");
    first.drop(stream);
    Publisher second;
    second.publish(schema, stream, 1);
    waitFor([&]() { return output->_poller == s_other_poller.get(); }, "the data is not output in the thread of the new publisher");
    expect(closeStream(schema, stream), "close failed");
    waitUnregistered(stream);
}

// 新的推流端已取得所有权，但尚未设置事件监听器时，也必须能关流，不能只清空协议输出
// The stream must be closed even if a new publisher has got the ownership but not set the listener yet, not only the outputs
void testCloseWhenTakingOver(const string &schema) {
    auto stream = "taking_over_" + schema;
    Publisher first(schema, stream);
    first.drop(stream);
    auto src = findSource(schema, stream);
    auto ownership = src->getOwnership();
    expect(ownership != nullptr, "can not get the ownership of the kept source");
    expect(closeStream(schema, stream) && sourceCount(stream) == 0, "the stream is not closed");
    ownership = nullptr;
    expect(!src->getOwnership(), "the closed stream can still be taken over");
    Publisher second(schema, stream);
}

// 推流端收到断开通知时就可能重新推流，因此通知之前必须已经标记关流并注销，否则它会接管这个正在关闭的源
// The publisher may publish again as soon as it is told to disconnect, so the stream must be marked as closed and unregistered before that,
// otherwise the publisher takes over the source that is being closed
void testCloseBeforeTelling(const string &schema) {
    struct CloseListener : public MediaSourceEventInterceptor {
        bool close(MediaSource &sender) override {
            _told = true;
            _closed = sender.getMuxer()->isClosed();
            return MediaSourceEventInterceptor::close(sender);
        }

        bool _told = false;
        bool _closed = false;
    };
    auto stream = "close_before_telling_" + schema;
    Publisher first(schema, stream);
    auto src = findSource(schema, stream);
    auto muxer = src->getMuxer();
    auto listener = make_shared<CloseListener>();
    listener->setDelegate(muxer->getDelegate());
    bool registered = true;
    NoticeCenter::Instance().addListener(listener.get(), Broadcast::kBroadcastMediaChanged, [&](BroadcastMediaChangedArgs) {
        if (!bRegist && &sender == src.get()) {
            registered = listener->_told;
        }
    });
    onceToken token(nullptr, [&]() { delListener(listener.get()); });
    s_poller->sync([&]() {
        muxer->setDelegate(listener);
        src->close(true);
    });
    expect(listener->_told && listener->_closed, "the publisher is told to disconnect before the stream is marked as closed");
    expect(!registered, "the publisher is told to disconnect before the stream is unregistered");
    waitFor([&]() { return first.closed(); }, "the publisher is not disconnected");
}

// 新的推流端接管后，不再需要之前断开时的保留，因此它停止推流后立即注销
// After a new publisher takes over, the source does not need to be kept for the previous one, so it is unregistered as soon as the new one stops
void testStopAfterContinue(const string &schema) {
    auto stream = "stop_after_continue_" + schema;
    Publisher first(schema, stream);
    first.drop(stream);
    s_retain_ms = 0;
    onceToken token(nullptr, []() { s_retain_ms = kLongRetainMS; });
    Publisher second;
    second.publish(schema, stream, 1);
    waitFor([&]() { return second.replied(); }, "no reply of publishing again");
    expect(!second.refused() && sourceCount(stream) == schemas().size(), "it can not continue publishing");
    second.disconnect();
    waitFor([&]() { return sourceCount(stream) == 0; }, "the stream is still kept after the new publisher stops");
}

// 新推流端的线程在取得所有权时、设置监听者后各查询一次是否已关流，在第几次查询刚结束时关流
// Whether the stream is closed is queried in the thread of the new publisher when getting the ownership, and after setting the listener. It is closed
// right after the specified query
struct CloseAfterQuery : public MediaSourceEventInterceptor {
    shared_ptr<MultiMediaSourceMuxer> getMuxer(MediaSource &sender) const override {
        auto muxer = MediaSourceEventInterceptor::getMuxer(sender);
        auto src = sender.shared_from_this();
        return shared_ptr<MultiMediaSourceMuxer>(muxer.get(), [this, muxer, src](MultiMediaSourceMuxer *) {
            if (s_other_poller->isCurrentThread() && ++_count == _times) {
                _ok = src->close(true);
                // 等待之前的推流端的线程执行完关流
                // Wait for the closing to be finished in the thread of the previous publisher
                s_poller->sync([]() {});
            }
        });
    }
    int _times = 0;
    mutable atomic<int> _count { 0 };
    mutable atomic<bool> _ok { false };
};

shared_ptr<CloseAfterQuery> closeAfterQuery(const MediaSource::Ptr &src, int times) {
    auto listener = make_shared<CloseAfterQuery>();
    listener->_times = times;
    listener->setDelegate(src->getMuxer());
    src->MediaSource::setListener(listener);
    return listener;
}

// 新的推流端取得所有权后、设置监听者前刚好关流，且之前的推流端还没有释放：关流通知的是之前的推流端，因此新的推流端不能继续推到已关闭的源
// The stream is closed right after a new publisher gets the ownership and right before it sets the listener, and the previous publisher is
// not released yet: the previous publisher is the one told to close, so the new one must not go on publishing to the closed source
// times为2时，在设置监听者后的检查刚结束时关流，此时关流通知的是新的推流端，它也不能继续推流
// If times is 2, it is closed right after the check that follows setting the listener. The new publisher is told to disconnect then, so it does not
// continue publishing either
void testCloseBeforeListening(const string &schema, int times) {
    auto stream = "before_listening_" + schema + to_string(times);
    Publisher first(schema, stream);
    auto src = findSource(schema, stream);
    // 不让之前的推流端释放
    // Keep the previous publisher from being released
    auto session = src->getOriginSock();
    first.disconnect();
    waitFor([&]() { return src->getOwnership() != nullptr; }, "the publisher is not disconnected");

    auto listener = closeAfterQuery(src, times);
    Publisher second;
    second.publish(schema, stream, 1);
    waitFor([&]() { return second.replied(); }, "no reply of publishing again");
    expect(listener->_ok, "close failed");
    waitFor([&]() { return second.refused() || (times == 2 && second.closed()); }, "the publisher keeps publishing to the closed source");
    waitUnregistered(stream);
    Publisher third(schema, stream);
}

#ifdef ENABLE_WEBRTC
// 在s_other_poller通过WebRTC推流，返回它的标识；被拒绝时返回空
// Publish with WebRTC in s_other_poller, and return its identifier, which is empty if it is refused
string publishRtc(const string &stream) {
    struct Args : public WebRtcArgs {
        toolkit::variant operator[](const string &key) const override { return key == "url" ? _url : string(); }
        string _url;
    };
    auto args = make_shared<Args>();
    args->_url = "rtc://127.0.0.1/live/" + stream;
    bool replied = false;
    string id;
    s_other_poller->sync([&]() {
        auto sender = make_shared<RtspSession>(Socket::createSocket(s_other_poller));
        WebRtcPluginManager::Instance().negotiateSdp(*sender, "push", *args, [&](const WebRtcInterface &rtc) {
            replied = true;
            if (!dynamic_cast<const WebRtcException *>(&rtc)) {
                id = rtc.getIdentifier();
            }
        });
    });
    expect(replied, "no reply of publishing with WebRTC");
    return id;
}

// WebRTC推流端可以接管RTSP推流端断开后保留的源；接管后不再需要之前的保留，因此它停止推流后立即注销
// A WebRTC publisher can take over the source that is kept after a RTSP publisher is disconnected. The source does not need to be kept for the
// previous one any more, so it is unregistered as soon as the new one stops
void testRtcContinue() {
    string stream = "rtc_continue";
    Publisher first(RTSP_SCHEMA, stream);
    first.drop(stream);
    auto id = publishRtc(stream);
    expect(!id.empty() && sourceCount(stream) == schemas().size(), "it can not continue publishing");
    expect(findSource(RTSP_SCHEMA, stream)->getOwnerPoller() == s_other_poller, "the stream is not taken over");
    s_other_poller->sync([&]() { WebRtcTransportManager::Instance().getItem(id)->safeShutdown(SockException(Err_shutdown, "stop")); });
    waitFor([&]() { return sourceCount(stream) == 0; }, "the stream is still kept after the new publisher stops");
}

// 与testCloseBeforeListening相同，新的推流端是WebRTC；无论是否回复拒绝，它都必须立即释放
// The same as testCloseBeforeListening, but the new publisher uses WebRTC. It must be released at once, no matter whether it is refused
void testRtcCloseBeforeListening(int times) {
    auto stream = "rtc_before_listening" + to_string(times);
    Publisher first(RTSP_SCHEMA, stream);
    first.drop(stream);
    auto src = findSource(RTSP_SCHEMA, stream);
    auto muxer = src->getMuxer();
    auto listener = closeAfterQuery(src, times);
    auto id = publishRtc(stream);
    expect(listener->_ok, "close failed");
    expect(id.empty() == (times == 1), "unexpected reply of publishing with WebRTC");
    waitFor([&]() { return !muxer->getDelegate(); }, "the publisher of the closed source is not released");
    waitUnregistered(stream);
    Publisher third(RTSP_SCHEMA, stream);
}
#endif // ENABLE_WEBRTC

// 推流端断开时，必须先登记保留再释放所有权。否则新的推流端可能在两者之间接管，此时还没有保留可以取消，它停止推流后源仍会保留
// When a publisher is disconnected, the source must be kept before its ownership is released. Otherwise a new publisher may take it over in between,
// when there is nothing to cancel yet, and the source is still kept after the new one stops
void testRetainBeforeRelease(const string &schema) {
    // 在推流端的线程查询复用器时，一旦可以取得所有权就立即接管，相当于最早接管的新推流端
    // Takes over the source as soon as its ownership is available when the muxer is queried in the thread of the publisher, like the earliest possible
    // new publisher
    struct TakeOverListener : public MediaSourceEventInterceptor {
        shared_ptr<MultiMediaSourceMuxer> getMuxer(MediaSource &sender) const override {
            auto muxer = MediaSourceEventInterceptor::getMuxer(sender);
            if (s_poller->isCurrentThread() && !_ownership) {
                _ownership = sender.getOwnership();
                _continued = _ownership && muxer->continuePublish();
            }
            return muxer;
        }
        mutable shared_ptr<void> _ownership;
        mutable bool _continued = false;
    };
    auto stream = "retain_before_release_" + schema;
    Publisher first(schema, stream);
    auto src = findSource(schema, stream);
    auto listener = make_shared<TakeOverListener>();
    listener->setDelegate(src->getMuxer());
    s_poller->sync([&]() { src->MediaSource::setListener(listener); });
    first.drop(stream);
    // 断开时没有接管的，在此接管
    // Take it over here if it was not while disconnecting
    s_poller->sync([&]() { src->getMuxer(); });
    expect(listener->_continued, "it can not continue publishing");
    src = nullptr;
    waitFor([&]() { return sourceCount(stream) == 0; }, "the stream is still kept after the new publisher stops");
}

// 推流端异常断开的过程中关流(例如在流量统计事件中)，也不能再断连续推
// It can not continue publishing either if the stream is closed while the publisher is being disconnected (e.g. in the flow report event)
void testCloseWhenDisconnecting(const string &schema) {
    auto stream = "disconnecting_" + schema;
    Publisher first(schema, stream);
    Viewer viewer(schema, stream);
    int tag;
    NoticeCenter::Instance().addListener(&tag, Broadcast::kBroadcastFlowReport, [schema, stream](BroadcastFlowReportArgs) {
        if (auto src = findSource(schema, stream)) {
            src->close(true);
        }
    });
    onceToken token(nullptr, [&]() { delListener(&tag); });
    first.disconnect();
    waitUnregistered(stream);
    waitFor([&]() { return viewer.detached(); }, "the viewer of the closed stream is not disconnected");
}

// 保留到期后释放媒体源；如果期间已经关流并重新推流，不影响同名的新流
// The source is released when the time is up; it does not affect the new stream with the same name if it was closed and published again
void testExpire(const string &schema, bool close) {
    auto stream = "expire_" + schema + (close ? "_close" : "");
    RegistEvents events;
    s_retain_ms = kShortRetainMS;
    Publisher first(schema, stream);
    s_retain_ms = kLongRetainMS;
    Viewer viewer(schema, stream);
    weak_ptr<MediaSource> old = findSource(schema, stream);
    first.disconnect();
    if (close) {
        // 机器很慢时可能已经到期
        // The time may already be up on a slow machine
        waitFor([&]() { auto src = findSource(TS_SCHEMA, stream); return !src || !src->getOriginSock(); }, "the publisher is not disconnected");
        if (auto src = findSource(TS_SCHEMA, stream)) {
            src->getOwnerPoller()->sync([&]() { src->close(true); });
        }
    }
    waitFor([&]() { return events.equal(stream, 1, 1); }, "the stream is not unregistered");
    Publisher second(schema, stream);
    waitFor([&]() { return old.expired() && viewer.detached(); }, "the source is not released after the expiration");
    waitFor([&]() { return events.equal(stream, 2, 1); }, "unexpected events after publishing again");
}

// 关流后重新推流时，旧的源析构时查到的是同名的新源。此时另一个线程可能正好释放新源的最后一个引用，它不能在查表期间析构，
// 否则会重入并修改正在使用的表；注册时查到同名的源也一样
// When a stream is published again after being closed, the previous source finds the new one with the same name while it is being destroyed.
// Another thread may release the last reference of the new one right now. It must not be destroyed while the table is being searched, otherwise
// the table that is being used is changed. The same applies if a source with the same name is found when registering
void testDestroySameName(bool regist) {
    struct Source : public MediaSource {
        Source(const MediaTuple &tuple) : MediaSource(RTMP_SCHEMA, tuple) {}
        int readerCount() override { return 0; }
        using MediaSource::regist;
    };
    // 该app只有这一路流，注销后表的各层都会删除
    // It is the only stream of this app, so all levels of the table are deleted after it is unregistered
    MediaTuple tuple(DEFAULT_VHOST, "destroy_same_name", "stream");
    auto thread_id = this_thread::get_id();
    shared_ptr<Source> added;
    atomic<MediaSource *> added_ptr { nullptr };
    int hit = 0;
    int locked = 0;
    vector<future<void>> finds;
    NoticeCenter::Instance().addListener(&tuple, Broadcast::kBroadcastMediaChanged, [&](BroadcastMediaChangedArgs) {
        if (bRegist || &sender != added_ptr || this_thread::get_id() != thread_id) {
            return;
        }
        // 新源在当前线程析构，此时其他线程必须能查找媒体源
        // The new source is destroyed in the current thread, and other threads must be able to find sources now
        ++hit;
        finds.emplace_back(async(launch::async, []() { MediaSource::find(RTMP_SCHEMA, DEFAULT_VHOST, "destroy_same_name", string("none")); }));
        locked += finds.back().wait_for(chrono::seconds(1)) != future_status::ready;
    });
    onceToken token(nullptr, [&]() { delListener(&tuple); });

    atomic<int> round { 0 }, released { 0 };
    thread release([&]() {
        for (int i = 1;; ++i) {
            while (round != i && round >= 0) {}
            if (round < 0) {
                break;
            }
            // 错开释放的时机
            // Release it at different time
            for (volatile int delay = i % 200; delay > 0; --delay) {}
            added = nullptr;
            released = i;
        }
    });
    auto end = chrono::steady_clock::now() + chrono::seconds(5);
    for (int i = 1; hit < 3 && chrono::steady_clock::now() < end; ++i) {
        added = make_shared<Source>(tuple);
        added->regist();
        added_ptr = added.get();
        auto previous = make_shared<Source>(tuple);
        round = i;
        if (regist) {
            try {
                previous->regist();
            } catch (exception &) {
                // 新源还没有释放
                // The new source is not released yet
            }
        } else {
            previous = nullptr;
        }
        while (released != i) {}
    }
    round = -1;
    release.join();
    cout << "the new source is destroyed by the previous one when " << (regist ? "registering: " : "unregistering: ") << hit << endl;
    expect(!locked, "the source is destroyed while the table is locked");
}

// 注册时会通过监听者查询复用器，监听者可能执行任何操作，此时其他线程必须能查找媒体源
// The muxer is got from the listener when registering. The listener may do anything, so other threads must be able to find sources at that time
void testRegistQuery() {
    struct Source : public MediaSource {
        Source(const MediaTuple &tuple) : MediaSource(RTMP_SCHEMA, tuple) {}
        int readerCount() override { return 0; }
        using MediaSource::regist;
    };
    struct Listener : public MediaSourceEvent {
        shared_ptr<MultiMediaSourceMuxer> getMuxer(MediaSource &sender) const override {
            _finds.emplace_back(async(launch::async, []() { MediaSource::find(RTMP_SCHEMA, DEFAULT_VHOST, "regist_query", string("none")); }));
            _locked = _locked || _finds.back().wait_for(chrono::seconds(20)) != future_status::ready;
            return MediaSourceEvent::getMuxer(sender);
        }
        mutable vector<future<void>> _finds;
        mutable bool _locked = false;
    };
    auto listener = make_shared<Listener>();
    auto src = make_shared<Source>(MediaTuple(DEFAULT_VHOST, "regist_query", "stream"));
    src->setListener(listener);
    src->regist();
    expect(!listener->_finds.empty() && !listener->_locked, "the listener is called while the table is locked");
    expect(MediaSource::find(RTMP_SCHEMA, DEFAULT_VHOST, "regist_query", string("stream")) == src, "a source without a muxer is not registered");
}

void startServer() {
    NoticeCenter::Instance().addListener(&s_retain_ms, Broadcast::kBroadcastMediaPublish, [](BroadcastMediaPublishArgs) {
        ProtocolOption option;
        option.continue_push_ms = s_retain_ms;
        option.paced_sender_ms = s_paced_sender_ms;
        option.enable_hls = option.enable_hls_fmp4 = option.enable_mp4 = false;
        option.enable_rtmp = option.enable_rtsp = option.enable_ts = option.enable_fmp4 = true;
        option.rtmp_demand = option.rtsp_demand = option.ts_demand = option.fmp4_demand = false;
        option.max_track = 1;
        invoker("", option);
    });

    EventPollerPool::Instance().for_each([](const TaskExecutor::Ptr &executor) {
        auto poller = static_pointer_cast<EventPoller>(executor);
        if (poller != s_poller) {
            s_other_poller = poller;
        }
        auto &servers = s_servers[poller == s_poller ? 0 : 1];
        servers[RTMP_SCHEMA] = make_shared<TcpServer>(poller);
        servers[RTMP_SCHEMA]->start<RtmpSession>(0, "127.0.0.1");
        servers[RTSP_SCHEMA] = make_shared<TcpServer>(poller);
        servers[RTSP_SCHEMA]->start<RtspSession>(0, "127.0.0.1");
    });
}

} // namespace

int main() {
#if !defined(ENABLE_MP4) || (!defined(ENABLE_HLS) && !defined(ENABLE_RTPPROXY))
    // 用例需要ts和fmp4协议
    // The cases need the ts and fmp4 protocols
    cout << "ts or fmp4 is off, skipped" << endl;
    return 0;
#endif
    // 有的用例会频繁注册和注销，不打印它们的日志
    // Some cases register and unregister frequently, so do not log it
    Logger::Instance().add(make_shared<ConsoleChannel>("ConsoleChannel", LError));
    Logger::Instance().setWriter(make_shared<AsyncLogWriter>());
    mINI::Instance()[General::kFlowThreshold] = 0;
    mINI::Instance()[General::kStreamNoneReaderDelayMS] = 10;
#ifdef ENABLE_WEBRTC
    // 远大于用例的等待时间，确保WebRTC推流端不是因为超时而释放
    // Much longer than the waiting time of the cases, so that the WebRTC publisher is not released because of the timeout
    mINI::Instance()[Rtc::kTimeOutSec] = 3600;
#endif // ENABLE_WEBRTC
    EventPollerPool::setPoolSize(2);
    s_poller = EventPollerPool::Instance().getPoller();
    startServer();

    ProtocolOption option;
    option.enable_hls = option.enable_hls_fmp4 = option.enable_mp4 = option.enable_ts = option.enable_fmp4 = false;
    shared_ptr<Timer> timer;
    s_poller->sync([&]() {
        s_device = make_shared<DevChannel>(MediaTuple(DEFAULT_VHOST, "live", "device"), 0.0f, option);
        AudioInfo info;
        info.codecId = CodecG711A;
        info.iSampleRate = 8000;
        info.iChannel = 1;
        info.iSampleBit = 16;
        s_device->initAudio(info);
        s_device->addTrackCompleted();
        auto stamp = make_shared<uint64_t>(0);
        timer = make_shared<Timer>(0.02f, [stamp]() {
            string data(160, '\0');
            *stamp += 20;
            s_device->inputFrame(Factory::getFrameFromPtr(CodecG711A, data.data(), data.size(), *stamp, *stamp));
            return true;
        }, s_poller);
    });

    int failed = 0;
    auto run = [&](const string &name, const function<void()> &test) {
        try {
            waitFor([]() { return findSource(RTMP_SCHEMA, "device") && findSource(RTSP_SCHEMA, "device"); }, "the device is not registered");
            test();
            cout << "[ OK ] " << name << endl;
        } catch (exception &ex) {
            cerr << "[FAIL] " << name << ": " << ex.what() << endl;
            ++failed;
        }
    };
    run("destroy sources with the same name", []() { testDestroySameName(false); });
    run("register sources with the same name", []() { testDestroySameName(true); });
    run("query the muxer when registering", testRegistQuery);
    for (string schema : { RTMP_SCHEMA, RTSP_SCHEMA }) {
        run(schema + " close retained", [&]() { testCloseRetained(schema); });
        run(schema + " continue and close", [&]() { testContinue(schema, false); });
        run(schema + " continue, disconnect and close", [&]() { testContinue(schema, true); });
        run(schema + " close and publish", [&]() { testCloseAndPublish(schema); });
        run(schema + " listener when taking over", [&]() { testTakeOverListener(schema); });
        run(schema + " paced sender when taking over", [&]() { testTakeOverPacedSender(schema); });
        run(schema + " close when taking over", [&]() { testCloseWhenTakingOver(schema); });
        run(schema + " close before telling", [&]() { testCloseBeforeTelling(schema); });
        run(schema + " stop after continuing", [&]() { testStopAfterContinue(schema); });
        run(schema + " close before listening", [&]() { testCloseBeforeListening(schema, 1); });
        run(schema + " close after listening", [&]() { testCloseBeforeListening(schema, 2); });
        run(schema + " retain before release", [&]() { testRetainBeforeRelease(schema); });
        run(schema + " close when disconnecting", [&]() { testCloseWhenDisconnecting(schema); });
        run(schema + " expire", [&]() { testExpire(schema, false); });
        run(schema + " close and expire", [&]() { testExpire(schema, true); });
    }
#ifdef ENABLE_WEBRTC
    run("rtc stop after continuing", []() { testRtcContinue(); });
    run("rtc close before listening", []() { testRtcCloseBeforeListening(1); });
    run("rtc close after listening", []() { testRtcCloseBeforeListening(2); });
#endif // ENABLE_WEBRTC

    s_poller->sync([&]() {
        timer = nullptr;
        s_device = nullptr;
    });
    s_servers[0].clear();
    s_servers[1].clear();
    NoticeCenter::Instance().delListener(&s_retain_ms);
    // 析构时会打印日志，因此不能晚于日志单例
    // They are logged when they are destroyed, so this must not be later than the logger
    s_poller = s_other_poller = nullptr;
    return failed;
}

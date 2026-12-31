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
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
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
#include "Rtmp/RtmpPusher.h"
#include "Rtmp/RtmpSession.h"
#include "Rtsp/RtspSession.h"
#include "Thread/semaphore.h"
#include "Util/File.h"
#include "Util/NoticeCenter.h"
#include "Util/SSLBox.h"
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
// 是否在另一个线程返回推流鉴权结果，相当于使用webhook
// Whether the result of the publishing authentication is returned in another thread, like when webhook is used
atomic<bool> s_async_reply { false };
// 推流鉴权时替换的流名字
// The stream name which is replaced by the publishing authentication
string s_stream_replace;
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

string hlsPath() {
    return exeDir() + "test_publish_retain_close_hls";
}

struct Device : public DevChannel {
    using DevChannel::DevChannel;
    using MultiMediaSourceMuxer::lastOwnerPoller;
};

shared_ptr<Device> createDevice(const string &stream, bool all_schemas = false, uint32_t paced_sender_ms = 0) {
    ProtocolOption option;
    option.paced_sender_ms = paced_sender_ms;
    option.enable_hls = option.enable_hls_fmp4 = option.enable_mp4 = false;
    option.enable_ts = option.enable_fmp4 = all_schemas;
    // enableVhost默认关闭，因此媒体源的vhost仍是DEFAULT_VHOST
    // enableVhost is off by default, so the vhost of the sources is still DEFAULT_VHOST
    auto ret = make_shared<Device>(MediaTuple("test_vhost", "live", stream), 0.0f, option);
    AudioInfo info;
    info.codecId = CodecG711A;
    info.iSampleRate = 8000;
    info.iChannel = 1;
    info.iSampleBit = 16;
    ret->initAudio(info);
    ret->addTrackCompleted();
    return ret;
}

void inputAudio(const DevChannel::Ptr &device, uint64_t stamp) {
    string data(160, '\0');
    device->inputFrame(Factory::getFrameFromPtr(CodecG711A, data.data(), data.size(), stamp, stamp));
}

// 协议在有输出后才会注册，fmp4会先缓存一段数据
// A protocol is registered when it has output, and fmp4 caches some data first
void inputAudios(const DevChannel::Ptr &device, int start = 0, int count = 100) {
    for (int i = start; i < start + count; ++i) {
        inputAudio(device, i * 20);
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

// 修改开关类的配置并重新加载
// Change the configs which are switches, and load them again
void setConfig(const vector<string> &keys, bool enable) {
    // 重新加载时，所有线程都不能读取
    // No thread can read the config while it is being loaded again
    s_poller->sync([&]() {
        s_other_poller->sync([&]() {
            for (auto &key : keys) {
                mINI::Instance()[key] = enable;
            }
            NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);
        });
    });
}

// 推流端的源是否直接作为该协议的输出，默认开启；关闭后它不注册，由复用器输出所有协议
// Whether the source of the publisher is used as the output of its protocol directly, which is on by default. If it is off, that source is not registered,
// and all protocols are output by the muxer
void setDirectProxy(bool enable) {
    setConfig({ Rtmp::kDirectProxy, Rtsp::kDirectProxy }, enable);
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

// 不等待回复，在同一次发送中重复一次publish命令
// Repeats the publish command in the same sending, without waiting for the reply
class RepeatPusher : public RtmpPusherImp {
public:
    using RtmpPusherImp::RtmpPusherImp;

protected:
    void onSendRawData(Buffer::Ptr buffer) override {
        string data(buffer->data(), buffer->size());
        // 命令的头和内容分两次发送
        // The header and the content of a command are sent separately
        if (data.find(string("\x02\x00\x07publish", 10)) == 0) {
            data += _header + data;
        }
        _header = data;
        RtmpPusherImp::onSendRawData(make_shared<BufferString>(std::move(data)));
    }

private:
    string _header;
};

class Publisher {
public:
    Publisher() = default;
    Publisher(const string &schema, const string &stream, int server = 0) {
        publish(schema, stream, server);
        waitFor([&]() { return sourceCount(stream) == schemas().size(); }, "not all protocols are registered after publishing");
    }

    void publish(const string &schema, const string &stream, int server = 0, bool repeat = false) {
        auto port = s_servers[server][schema]->getPort();
        s_poller->sync([&]() {
            auto url = schema + "://127.0.0.1:" + to_string(port) + "/live/" + stream;
            auto src = findSource(schema, "device");
            _pusher = repeat ? make_shared<RepeatPusher>(s_poller, dynamic_pointer_cast<RtmpMediaSource>(src)) : PusherBase::createPusher(s_poller, src, url);
            // 远大于用例的等待时间，确保推流端不会自行超时断开
            // Much longer than the waiting time of the cases, so that the publisher does not disconnect by itself because of the timeout
            (*_pusher)[Client::kTimeoutMS] = 3600 * 1000;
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

// 在写入完所有协议输出、但还没有返回时暂停归属线程，直到resume被调用
// Pauses the owner thread when it has written to all outputs but not returned yet, until resume is called
class PauseWriting : public MediaSinkInterface {
public:
    bool addTrack(const Track::Ptr &) override { return true; }

    bool inputFrame(const Frame::Ptr &) override {
        unique_lock<mutex> lck(_mtx);
        if (_pause) {
            _poller = EventPoller::getCurrentPoller();
            _cond.notify_all();
            _cond.wait_for(lck, chrono::seconds(20), [this]() { return !_pause; });
        }
        return true;
    }

    // 返回正在写入的线程
    // Returns the thread that is writing
    EventPoller::Ptr pause() {
        unique_lock<mutex> lck(_mtx);
        _pause = true;
        _cond.wait_for(lck, chrono::seconds(20), [this]() { return _poller != nullptr; });
        return _poller;
    }

    void resume() {
        lock_guard<mutex> lck(_mtx);
        _pause = false;
        _cond.notify_all();
    }

private:
    bool _pause = false;
    EventPoller::Ptr _poller;
    mutex _mtx;
    condition_variable _cond;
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

// 发送ANNOUNCE请求的RTSP客户端，成功后可以再发送一个请求；失败后不会主动断开
// A RTSP client that sends the ANNOUNCE request, and can send another request after it succeeds. It does not disconnect by itself after a failure
class Announcer {
public:
    // repeat为true时，在同一次发送中重复一次请求，不等待回复
    // If repeat is true, the request is repeated in the same sending, without waiting for the reply
    Announcer(const string &stream, const string &sdp, const string &next_method = "", bool repeat = false) {
        auto port = s_servers[0][RTSP_SCHEMA]->getPort();
        auto url = " rtsp://127.0.0.1:" + to_string(port) + "/live/" + stream + " RTSP/1.0\r\n";
        auto request = "ANNOUNCE" + url + "CSeq: 1\r\nContent-Type: application/sdp\r\nContent-Length: " + to_string(sdp.size()) + "\r\n\r\n" + sdp;
        if (repeat) {
            request += request;
        }
        auto next_request = next_method.empty() ? "" : next_method + url + "CSeq: 2\r\n\r\n";
        s_poller->sync([&]() {
            _sock = Socket::createSocket(s_poller);
            _sock->setOnRead([this, next_request](const Buffer::Ptr &buf, struct sockaddr *, int) {
                lock_guard<mutex> lck(_mtx);
                _reply.append(buf->data(), buf->size());
                if (!next_request.empty() && !_sent_next && _reply.find("RTSP/1.0 200") == 0) {
                    _sent_next = true;
                    _sock->send(next_request);
                }
            });
            _sock->setOnErr([this](const SockException &) { _closed = true; });
            _sock->connect("127.0.0.1", port, [this, request](const SockException &ex) {
                if (!ex) {
                    _sock->send(request);
                }
            });
        });
    }

    ~Announcer() {
        s_poller->sync([&]() { _sock = nullptr; });
    }

    // 等待服务器回复失败，为空则没有回复，并等待它断开。握手超时远大于等待时间，因此不会是超时才断开的
    // Wait for the failure replied by the server, there is no reply if it is empty, and wait for being disconnected. The handshake timeout is much longer
    // than the waiting time, so it is not disconnected because of the timeout
    void waitFailed(const string &code) {
        waitFor([&]() { return _closed.load(); }, "the failed publisher is not disconnected");
        s_poller->sync([]() {});
        lock_guard<mutex> lck(_mtx);
        expect(code.empty() ? _reply.empty() : _reply.find("RTSP/1.0 " + code) != string::npos, "unexpected reply of the failed publisher");
    }

private:
    bool _sent_next = false;
    atomic<bool> _closed { false };
    mutex _mtx;
    string _reply;
    Socket::Ptr _sock;
};

string deviceSdp() {
    return dynamic_pointer_cast<RtspMediaSource>(findSource(RTSP_SCHEMA, "device"))->getSdp();
}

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

// 关流过程中，在注销事件里再次关流
// The stream is closed again in the unregistration event while it is being closed
enum class CloseAgain { kNo, kSameThread, kOtherThread };

// 关流过程中，在每个注销事件里重新推流。推流协议最后注销，在此之前新的推流端被拒绝，不会先接受后断开，也不会接管正在关闭的源；之后则是完整的新流
// 不能推流的协议先注销，在此期间换另一个协议推流也同样被拒绝
// Publish again in each unregistration event while the stream is being closed. The protocol of the publisher is unregistered last. A new publisher is
// refused before that, instead of being accepted and then disconnected, or taking over the source that is being closed. After that, it is a complete new
// stream. The protocols that can not be published with are unregistered first, and publishing with another protocol is also refused during this time
void testPublishWhenClosing(const string &schema, bool owner_thread, CloseAgain again, bool direct_proxy = true) {
    auto stream = "publish_when_closing_" + schema + to_string(owner_thread) + to_string((int)again) + to_string(direct_proxy);
    setDirectProxy(direct_proxy);
    onceToken token2(nullptr, []() { setDirectProxy(true); });
    Publisher first(schema, stream, 1);
    auto src = findSource(schema, stream);
    Publisher others[4], another;
    vector<string> order;
    size_t left = 0, refused = 0;
    bool alive = true, closed_again = again == CloseAgain::kNo;
    atomic<bool> finished { false };
    atomic<int> unexpected { 0 };
    int tag;
    NoticeCenter::Instance().addListener(&tag, Broadcast::kBroadcastMediaChanged, [&](BroadcastMediaChangedArgs) {
        if (bRegist || sender.getMediaTuple().stream != stream) {
            return;
        }
        if (finished) {
            ++unexpected;
            return;
        }
        order.emplace_back(sender.getSchema());
        finished = order.size() == schemas().size();
        left = sourceCount(stream);
        try {
            sender.shared_from_this();
        } catch (bad_weak_ptr &) {
            alive = false;
        }
        auto &publisher = others[order.size() - 1];
        publisher.publish(schema, stream);
        waitFor([&]() { return publisher.replied(); }, "no reply of publishing again");
        refused += publisher.refused() ? 1 : 0;
        if (order.size() == 2) {
            another.publish(schema == RTMP_SCHEMA ? RTSP_SCHEMA : RTMP_SCHEMA, stream);
            waitFor([&]() { return another.replied(); }, "no reply of publishing with another protocol");
        }
        if (order.size() == 1 && again == CloseAgain::kSameThread) {
            closed_again = src->close(true) && finished;
        } else if (order.size() == 1 && again == CloseAgain::kOtherThread) {
            closed_again = async(launch::async, [&]() { return src->close(true); }).get() && finished;
        }
        // 用户回调抛异常不影响关流
        // The closing is not affected by the exception of the user callback
        throw runtime_error("test exception");
    });
    onceToken token(nullptr, [&]() { delListener(&tag); });
    bool closed = false;
    auto close = [&]() { closed = src->close(true); };
    if (owner_thread) {
        s_other_poller->sync(close);
    } else {
        close();
    }
    expect(closed && closed_again, "close failed");
    vector<string> expected { FMP4_SCHEMA, TS_SCHEMA, RTMP_SCHEMA, RTSP_SCHEMA };
    expected.erase(find(expected.begin(), expected.end(), schema));
    expected.emplace_back(schema);
    expect(order == expected && left == 0, "unexpected order of the unregistration events");
    // 注销时源已不再被引用的话，如果同名的新流刚好注册，会漏发事件
    // If a source is not referenced any more when it is unregistered, the event is lost in case a new stream with the same name is registered at that moment
    expect(alive, "a source is destroyed before it is unregistered");
    expect(refused == 3 && !others[3].refused(), "a new publisher is accepted while the stream is still being closed");
    expect(another.refused(), "a new publisher of another protocol is accepted while the stream is still being closed");
    waitFor([&]() { return first.closed(); }, "the publisher is not disconnected");
    waitFor([&]() { return sourceCount(stream) == schemas().size(); }, "not all protocols are registered after publishing again");
    expect(!others[3].closed() && !unexpected, "the new stream is interrupted");
}

// 推流鉴权时替换了流名字，推流端的源仍使用原来的名字。在其他线程关流，返回前同样要注销它，且最后注销
// The stream name is replaced by the publishing authentication, and the source of the publisher still uses the original name. It must also be unregistered
// before closing in another thread returns, and be the last one
void testCloseReplaced(const string &schema) {
    auto stream = "close_replaced_" + schema;
    auto replaced = stream + "_new";
    s_stream_replace = replaced;
    onceToken token(nullptr, []() { s_stream_replace = ""; });
    Publisher first;
    first.publish(schema, stream, 1);
    waitFor([&]() { return sourceCount(stream) == 1 && sourceCount(replaced) == schemas().size() - 1; }, "not all protocols are registered");
    vector<string> order;
    int tag;
    NoticeCenter::Instance().addListener(&tag, Broadcast::kBroadcastMediaChanged, [&](BroadcastMediaChangedArgs) {
        if (!bRegist && (sender.getMediaTuple().stream == stream || sender.getMediaTuple().stream == replaced)) {
            order.emplace_back(sender.getSchema());
        }
    });
    onceToken token2(nullptr, [&]() { delListener(&tag); });
    // 归属线程在关流返回后才能执行
    // The owner thread can only continue after the closing returns
    semaphore busy, resume;
    s_other_poller->async([&]() {
        busy.post();
        resume.wait();
    });
    busy.wait();
    auto closed = findSource(TS_SCHEMA, replaced)->close(true);
    auto left = sourceCount(stream) + sourceCount(replaced);
    resume.post();
    // 归属线程不再使用这些信号量后才能释放它们
    // The semaphores can only be released after the owner thread does not use them any more
    s_other_poller->sync([]() {});
    expect(closed && !left, "the stream is still registered after closing");
    expect(order.size() == schemas().size() && order.back() == schema, "the source of the publisher is not unregistered last");
    waitFor([&]() { return first.closed(); }, "the publisher is not disconnected");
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
        function<void()> on_input;
        {
            lock_guard<mutex> lck(_mtx);
            on_input.swap(_on_input);
        }
        if (on_input) {
            on_input();
        }
        return true;
    }

    // 下一次输出时执行一次
    // Executed once during the next output
    void onNext(function<void()> cb) {
        lock_guard<mutex> lck(_mtx);
        _on_input = std::move(cb);
    }

    atomic<EventPoller *> _poller { nullptr };

private:
    mutex _mtx;
    function<void()> _on_input;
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

// 推流端收到断开通知时就可能重新推流，因此通知之前必须已经标记关流，否则它会接管这个正在关闭的源
// The publisher may publish again as soon as it is told to disconnect, so the stream must be marked as closed before that, otherwise the publisher takes
// over the source that is being closed
void testCloseBeforeTelling(const string &schema) {
    struct CloseListener : public MediaSourceEventInterceptor {
        bool close(MediaSource &sender) override {
            _closed = sender.getMuxer()->isClosed();
            return MediaSourceEventInterceptor::close(sender);
        }

        bool _closed = false;
    };
    auto stream = "close_before_telling_" + schema;
    Publisher first(schema, stream);
    auto src = findSource(schema, stream);
    auto muxer = src->getMuxer();
    auto listener = make_shared<CloseListener>();
    listener->setDelegate(muxer->getDelegate());
    s_poller->sync([&]() {
        muxer->setDelegate(listener);
        src->close(true);
    });
    expect(listener->_closed, "the publisher is told to disconnect before the stream is marked as closed");
    waitFor([&]() { return first.closed(); }, "the publisher is not disconnected");
}

// 新的推流端接管后，之前断开时的保留仍然有效，因此它停止推流后可以再次继续推流；关流则立即注销
// After a new publisher takes over, the source is still kept for the previous disconnection, so it can be published again after the new one stops. Closing
// it unregisters it at once
void testStopAfterContinue(const string &schema) {
    auto stream = "stop_after_continue_" + schema;
    RegistEvents events;
    Publisher first(schema, stream);
    Viewer viewer(schema, stream);
    first.drop(stream);
    onceToken token(nullptr, []() { s_retain_ms = kLongRetainMS; });
    // 后面的保留时间更短，或者不保留
    // The later ones are kept for a shorter time, or not kept
    for (auto ms : { 1, 0 }) {
        s_retain_ms = ms;
        Publisher publisher;
        publisher.publish(schema, stream, 1);
        waitFor([&]() { return publisher.replied(); }, "no reply of publishing again");
        expect(!publisher.refused(), "it can not continue publishing");
        publisher.drop(stream);
    }
    this_thread::sleep_for(chrono::milliseconds(100));
    expect(events.equal(stream, 1, 0) && !viewer.detached(), "the source is not kept after the new publisher stops");
    expect(closeStream(schema, stream), "close failed");
    waitFor([&]() { return events.equal(stream, 1, 1) && viewer.detached(); }, "the stream is still kept after being closed");
}

// 后一次保留的时间更长时，也是全部到期后才注销
// It is not unregistered until the time of all of them is up either if it is kept for a longer time later
void testRetainLonger(const string &schema) {
    auto stream = "retain_longer_" + schema;
    s_retain_ms = 0;
    onceToken token(nullptr, []() { s_retain_ms = kLongRetainMS; });
    Publisher first(schema, stream);
    s_poller->sync([&]() {
        auto muxer = findSource(schema, stream)->getMuxer();
        muxer->retainSource(s_poller, 1);
        muxer->retainSource(s_poller, kShortRetainMS);
    });
    auto src = findSource(TS_SCHEMA, stream);
    first.disconnect();
    waitFor([&]() { return !src->getOriginSock(); }, "the publisher is not disconnected");
    src = nullptr;
    // 机器很慢时可能已经全部到期，因此不检查此时是否还保留；用下一次的保留检查
    // The time of all of them may already be up on a slow machine, so it is checked with a longer one
    waitFor([&]() { return sourceCount(stream) == 0; }, "the source is still kept after the time is up");
    Publisher second(schema, stream);
    s_poller->sync([&]() {
        auto muxer = findSource(schema, stream)->getMuxer();
        muxer->retainSource(s_poller, 1);
        muxer->retainSource(s_poller, kLongRetainMS);
    });
    second.drop(stream);
    this_thread::sleep_for(chrono::milliseconds(100));
    expect(sourceCount(stream) == schemas().size(), "the source is not kept until the last one of the time is up");
    expect(closeStream(schema, stream), "close failed");
    waitUnregistered(stream);
}

// 新的推流端接管时，关流的时机
// When the stream is closed while a new publisher is taking over
enum class CloseTime {
    // 取得所有权后、设置监听者前，之前的推流端的线程已经清空
    // After getting the ownership and before setting the listener, and the objects have been cleared in the thread of the previous publisher
    kBeforeListening,
    // 同上，但新的推流端处理完后，之前的推流端的线程才清空
    // The same as above, but they are not cleared until the new publisher has finished handling it
    kClearLater,
    // 设置监听者后、检查是否已关流前
    // After setting the listener and before checking whether the stream is closed
    kBeforeCheck,
    // 检查之后
    // After the check
    kAfterCheck
};

// 新推流端的线程在取得所有权时、设置监听者后各查询一次是否已关流，以此确定关流的时机
// Whether the stream is closed is queried in the thread of the new publisher when getting the ownership, and after setting the listener, which tells
// when to close it
struct CloseWhenQueried : public MediaSourceEventInterceptor {
    shared_ptr<MultiMediaSourceMuxer> getMuxer(MediaSource &sender) const override {
        auto muxer = MediaSourceEventInterceptor::getMuxer(sender);
        auto times = _time == CloseTime::kBeforeCheck || _time == CloseTime::kAfterCheck ? 2 : 1;
        if (!s_other_poller->isCurrentThread() || ++_count != times) {
            return muxer;
        }
        auto src = sender.shared_from_this();
        if (_time == CloseTime::kBeforeCheck) {
            _ok = src->close(true);
            return muxer;
        }
        auto token = make_shared<onceToken>(nullptr, [this, muxer, src]() {
            if (_time == CloseTime::kClearLater) {
                auto resume = make_shared<semaphore>();
                s_poller->async([resume]() { resume->wait(); });
                _ok = src->close(true);
                s_other_poller->async([resume]() { resume->post(); }, false);
                return;
            }
            _ok = src->close(true);
            // 等待之前的推流端的线程执行完关流
            // Wait for the closing to be finished in the thread of the previous publisher
            s_poller->sync([]() {});
        });
        // 不能直接用裸指针创建，否则在gcc 4.8等旧版本上会改写复用器的弱引用，之后shared_from_this会抛异常
        // It must not be created from the raw pointer, which replaces the weak reference of the muxer with old versions like gcc 4.8, so
        // shared_from_this throws an exception after that
        return shared_ptr<MultiMediaSourceMuxer>(token, muxer.get());
    }
    CloseTime _time = CloseTime::kBeforeListening;
    mutable atomic<int> _count { 0 };
    mutable atomic<bool> _ok { false };
};

shared_ptr<CloseWhenQueried> closeWhenQueried(const MediaSource::Ptr &src, CloseTime time) {
    auto listener = make_shared<CloseWhenQueried>();
    listener->_time = time;
    listener->setDelegate(src->getMuxer());
    src->MediaSource::setListener(listener);
    return listener;
}

// 推流端必须断开并释放，之后也没有对象再持有已关闭的源
// The publisher must be disconnected and released, and nothing holds the closed source after that
void waitReleased(MediaSource::Ptr &src) {
    waitFor([&]() { return !src->getMuxer()->getDelegate(); }, "the publisher of the closed source is not released");
    weak_ptr<MediaSource> weak_src = src;
    src = nullptr;
    waitFor([&]() { return weak_src.expired(); }, "the closed source is not released");
}

// 新的推流端接管期间刚好关流，且之前的推流端还没有释放。设置监听者前关流时，通知的是之前的推流端，因此新的推流端不能继续推到已关闭的源；设置监听者后
// 关流时，通知的是新的推流端，它也不能继续推流。无论哪种情况，新的推流端都必须释放
// The stream is closed while a new publisher is taking over, and the previous publisher is not released yet. If it is closed before the listener is
// set, the previous publisher is the one told to close, so the new one must not go on publishing to the closed source. If it is closed after that, the
// new publisher is told to disconnect, so it does not continue publishing either. The new publisher must be released in any case
void testCloseBeforeListening(const string &schema, CloseTime time) {
    auto stream = "before_listening_" + schema + to_string((int)time);
    Publisher first(schema, stream);
    auto src = findSource(schema, stream);
    // 不让之前的推流端释放
    // Keep the previous publisher from being released
    auto session = src->getOriginSock();
    first.disconnect();
    waitFor([&]() { return src->getOwnership() != nullptr; }, "the publisher is not disconnected");

    auto listener = closeWhenQueried(src, time);
    Publisher second;
    second.publish(schema, stream, 1);
    waitFor([&]() { return second.replied(); }, "no reply of publishing again");
    expect(listener->_ok, "close failed");
    waitFor([&]() { return second.refused() || (time == CloseTime::kAfterCheck && second.closed()); }, "the publisher keeps publishing to the closed source");
    waitUnregistered(stream);
    session = nullptr;
    waitReleased(src);
    Publisher third(schema, stream);
}

// 流正在推送时，另一个推流端被拒绝后必须立即断开，无论鉴权结果是同步还是异步返回
// When a stream is being published, another publisher is refused and must be disconnected at once, no matter whether the authentication result is returned
// synchronously or asynchronously
void testRefuse() {
    auto stream = string("refuse_") + (s_async_reply ? "async" : "sync");
    Publisher first(RTSP_SCHEMA, stream);
    Announcer(stream, deviceSdp()).waitFailed("406");
    expect(!first.closed() && sourceCount(stream) == schemas().size(), "the first publisher is affected");
}

// 创建流时抛异常(例如用户回调)，推流端也必须立即断开并释放，之后可以重新推流。鉴权结果同步返回时，不再处理同时收到的后续请求
// If an exception is thrown while the stream is being created, e.g. by a user callback, the publisher must also be disconnected and released at once. The
// stream can be published again after that. If the authentication result is returned synchronously, the following request that is received together is not
// handled any more
void testExceptionWhenPublishing(const string &schema) {
    auto stream = schema + "_exception_when_publishing_" + (s_async_reply ? "async" : "sync");
    atomic<int> handled { 0 };
    int tag;
    NoticeCenter::Instance().addListener(&tag, Broadcast::kBroadcastMediaPublish, [&](BroadcastMediaPublishArgs) {
        handled += args.stream == stream ? 1 : 0;
    });
    NoticeCenter::Instance().addListener(&tag, Broadcast::kBroadcastCreateMuxer, [stream](BroadcastCreateMuxerArgs) {
        if (sender.getMediaTuple().stream == stream) {
            throw runtime_error("test exception");
        }
    });
    {
        onceToken token(nullptr, [&]() { delListener(&tag); });
        if (schema == RTSP_SCHEMA) {
            Announcer(stream, deviceSdp(), "", !s_async_reply).waitFailed("");
        } else {
            Publisher first;
            first.publish(schema, stream, 0, !s_async_reply);
            waitFor([&]() { return first.refused(); }, "the failed publisher is not disconnected");
        }
    }
    // 各监听者的执行顺序不固定，另一个监听者先执行并抛异常时，此处不会计数
    // The order of the listeners is not specified. It is not counted here if the other one is executed first and throws the exception
    expect(handled <= 1, "the following request is handled after the exception");
    Publisher second(schema, stream);
}

// 接管保留的源后协商失败的推流端必须立即断开，但不能影响保留，观众不会断开，之后仍可以继续推流
// If the negotiation fails after a publisher has taken over the kept source, the publisher must be disconnected at once. The source is still kept, its
// viewers are not disconnected, and it can be published again after that
void testFailWhenRetained() {
    auto stream = string("fail_when_retained_") + (s_async_reply ? "async" : "sync");
    RegistEvents events;
    Publisher first(RTSP_SCHEMA, stream);
    Viewer viewer(RTSP_SCHEMA, stream);
    first.drop(stream);
    // 没有有效的track
    // There is no valid track
    Announcer(stream, "v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=test\r\nt=0 0\r\n").waitFailed("403");
    // 会话无效
    // The session is invalid
    Announcer(stream, deviceSdp(), "RECORD").waitFailed("454");
    Publisher second;
    second.publish(RTSP_SCHEMA, stream);
    waitFor([&]() { return second.replied(); }, "no reply of publishing again");
    expect(!second.refused() && events.equal(stream, 1, 0) && !viewer.detached(), "the source is not kept after the failure of another publisher");
}

#ifdef ENABLE_WEBRTC
// 在s_other_poller通过WebRTC推流，返回它的标识；被拒绝或协商失败时返回空。每次推流必须刚好回复一次
// Publish with WebRTC in s_other_poller, and return its identifier, which is empty if it is refused or the negotiation fails. It must be replied exactly
// once
string publishRtc(const string &stream, bool invalid_offer = false) {
    struct Args : public WebRtcArgs {
        toolkit::variant operator[](const string &key) const override { return key == "url" ? _url : string(); }
        string _url;
    };
    auto args = make_shared<Args>();
    args->_url = "rtc://127.0.0.1/live/" + stream;
    auto replied = make_shared<atomic<int>>(0);
    auto id = make_shared<string>();
    s_other_poller->sync([&]() {
        auto sender = make_shared<RtspSession>(Socket::createSocket(s_other_poller));
        WebRtcPluginManager::Instance().negotiateSdp(*sender, "push", *args, [replied, id, invalid_offer](const WebRtcInterface &rtc) {
            if (!dynamic_cast<const WebRtcException *>(&rtc)) {
                *id = rtc.getIdentifier();
            }
            if (invalid_offer) {
                try {
                    const_cast<WebRtcInterface &>(rtc).getAnswerSdp("invalid");
                } catch (exception &) {
                    id->clear();
                }
            }
            ++*replied;
        });
    });
    waitFor([&]() { return *replied > 0; }, "no reply of publishing with WebRTC");
    s_other_poller->sync([]() {});
    expect(*replied == 1, "publishing with WebRTC is replied more than once");
    return *id;
}

// 创建流时抛异常，也必须回复WebRTC推流端，之后可以重新推流
// If an exception is thrown while the stream is being created, a WebRTC publisher must also be replied, and the stream can be published again after that
void testRtcException() {
    auto stream = string("rtc_exception_") + (s_async_reply ? "async" : "sync");
    int tag;
    NoticeCenter::Instance().addListener(&tag, Broadcast::kBroadcastCreateMuxer, [stream](BroadcastCreateMuxerArgs) {
        if (sender.getMediaTuple().stream == stream) {
            throw runtime_error("test exception");
        }
    });
    {
        onceToken token(nullptr, [&]() { delListener(&tag); });
        expect(publishRtc(stream).empty(), "it is not refused after the exception");
    }
    Publisher second(RTSP_SCHEMA, stream);
}

// WebRTC推流端可以接管RTSP推流端断开后保留的源；它协商失败或停止推流后，之前的保留仍然有效，关流则立即注销
// A WebRTC publisher can take over the source that is kept after a RTSP publisher is disconnected. The source is still kept for the previous one after the
// negotiation fails or the new one stops, and closing it unregisters it at once
void testRtcContinue() {
    string stream = "rtc_continue";
    RegistEvents events;
    Publisher first(RTSP_SCHEMA, stream);
    Viewer viewer(RTSP_SCHEMA, stream);
    first.drop(stream);
    auto src = findSource(TS_SCHEMA, stream);
    auto released = [&]() { return !src->getMuxer()->getDelegate(); };
    expect(publishRtc(stream, true).empty(), "the invalid offer is accepted");
    waitFor(released, "the publisher with the invalid offer is not released");
    auto id = publishRtc(stream);
    expect(!id.empty(), "it can not continue publishing");
    expect(findSource(RTSP_SCHEMA, stream)->getOwnerPoller() == s_other_poller, "the stream is not taken over");
    s_other_poller->sync([&]() { WebRtcTransportManager::Instance().getItem(id)->safeShutdown(SockException(Err_shutdown, "stop")); });
    waitFor(released, "the publisher is not released after it stops");
    expect(events.equal(stream, 1, 0) && !viewer.detached(), "the source is not kept after the new publisher stops");
    src = nullptr;
    expect(closeStream(RTSP_SCHEMA, stream), "close failed");
    waitFor([&]() { return events.equal(stream, 1, 1) && viewer.detached(); }, "the stream is still kept after being closed");
}

// WebRTC推流端被通知断开时会立即释放它的源，这个源仍必须最后注销
// A WebRTC publisher releases its source as soon as it is told to disconnect. This source must still be unregistered last
void testRtcClose() {
    string stream = "rtc_close";
    s_retain_ms = 0;
    onceToken token(nullptr, []() { s_retain_ms = kLongRetainMS; });
    Publisher first(RTSP_SCHEMA, stream);
    // 不使用断连续推的保留，否则关流时它也会持有
    // It is not kept for being published again, otherwise it is also held by that when closing
    auto src = findSource(RTSP_SCHEMA, stream);
    first.disconnect();
    waitFor([&]() { return src->getOwnership() != nullptr; }, "the publisher is not disconnected");
    expect(!publishRtc(stream).empty(), "it can not continue publishing");
    src = nullptr;
    vector<string> order;
    int tag;
    NoticeCenter::Instance().addListener(&tag, Broadcast::kBroadcastMediaChanged, [&](BroadcastMediaChangedArgs) {
        if (!bRegist && sender.getMediaTuple().stream == stream) {
            order.emplace_back(sender.getSchema());
        }
    });
    onceToken token2(nullptr, [&]() { delListener(&tag); });
    expect(closeStream(TS_SCHEMA, stream), "close failed");
    expect(order.size() == schemas().size() && order.back() == RTSP_SCHEMA, "the source of the publisher is not unregistered last");
}

// 与testCloseBeforeListening相同，新的推流端是WebRTC；无论是否回复拒绝，它都必须立即释放
// The same as testCloseBeforeListening, but the new publisher uses WebRTC. It must be released at once, no matter whether it is refused
void testRtcCloseBeforeListening(CloseTime time) {
    auto stream = "rtc_before_listening" + to_string((int)time);
    Publisher first(RTSP_SCHEMA, stream);
    first.drop(stream);
    auto src = findSource(RTSP_SCHEMA, stream);
    auto listener = closeWhenQueried(src, time);
    auto id = publishRtc(stream);
    expect(listener->_ok, "close failed");
    expect(id.empty() == (time != CloseTime::kAfterCheck), "unexpected reply of publishing with WebRTC");
    waitUnregistered(stream);
    waitReleased(src);
    Publisher third(RTSP_SCHEMA, stream);
}
#endif // ENABLE_WEBRTC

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

// 取得归属线程之后、在该线程关流之前，另一个线程的推流端已经接管；不能在新的归属线程写入期间清空输出
// A publisher in another thread takes over the source after its owner thread is got and before it is closed in that thread; the outputs
// should not be cleared while the new owner thread is writing
void testCloseInOldThread(const string &schema) {
    auto stream = "close_in_old_thread_" + schema;
    auto writer = make_shared<PauseWriting>();
    NoticeCenter::Instance().addListener(writer.get(), Broadcast::kBroadcastCreateMuxer, [&](BroadcastCreateMuxerArgs) {
        if (sender.getMediaTuple().stream == stream) {
            delegate = writer;
        }
    });
    onceToken token(nullptr, [&]() {
        writer->resume();
        delListener(writer.get());
    });
    RegistEvents events;
    Publisher first(schema, stream);
    auto old_poller = findSource(schema, stream)->getOwnerPoller();
    first.drop(stream);
    Publisher second(schema, stream, 1);
    auto poller = writer->pause();
    expect(poller && poller != old_poller, "the stream is not taken over by another thread");
    weak_ptr<MediaSource> output = findSource(TS_SCHEMA, stream);
    bool closed = false;
    old_poller->sync([&]() { closed = findSource(schema, stream)->close(true); });
    expect(closed && sourceCount(stream) == 0, "the stream is still registered after being closed");
    expect(!output.expired(), "the outputs are cleared while they are being written");
    writer->resume();
    waitFor([&]() { return second.closed() && output.expired(); }, "the stream is not closed");
    expect(events.equal(stream, 1, 1), "unexpected events after closing");

    // 在归属线程关流时，返回前就已经清空
    // The outputs are cleared before returning if the stream is closed in the owner thread
    Publisher third(schema, stream);
    size_t left = 0;
    findSource(schema, stream)->getOwnerPoller()->sync([&]() {
        findSource(schema, stream)->close(true);
        left = sourceCount(stream);
    });
    expect(left == 0, "the outputs are not cleared immediately in the owner thread");
    waitFor([&]() { return events.equal(stream, 2, 2); }, "unexpected events in the end");
}

// 记录被通知关流的线程，以及当时还注册着的协议个数
// Records the thread in which it is told to close, and the number of the protocols that are still registered at that time
class CloseListener : public MediaSourceEvent {
public:
    // 之后被通知关流或查询归属线程时抛异常
    // Throw an exception when it is told to close or asked for the owner thread from now on
    void throwException() { _throw_exception = true; }

    EventPoller::Ptr getOwnerPoller(MediaSource &sender) override {
        if (_throw_exception) {
            throw runtime_error("test exception");
        }
        if (_on_query) {
            _on_query();
        }
        lock_guard<mutex> lck(_mtx);
        return _owner ? _owner : MediaSourceEvent::getOwnerPoller(sender);
    }

    void setOwnerPoller(EventPoller::Ptr poller) {
        lock_guard<mutex> lck(_mtx);
        _owner = std::move(poller);
    }

    bool close(MediaSource &sender) override {
        lock_guard<mutex> lck(_mtx);
        _pollers.emplace_back(EventPoller::getCurrentPoller());
        _source_count = sourceCount(sender.getMediaTuple().stream);
        if (_throw_exception) {
            throw runtime_error("test exception");
        }
        return true;
    }

    vector<EventPoller::Ptr> pollers() {
        lock_guard<mutex> lck(_mtx);
        return _pollers;
    }

    size_t sourceCountOnClose() {
        lock_guard<mutex> lck(_mtx);
        return _source_count;
    }

    // 查询归属线程时执行，在使用前设置
    // Executed when it is asked for the owner thread. It is set before being used
    function<void()> _on_query;

private:
    atomic<bool> _throw_exception { false };
    size_t _source_count = 0;
    mutex _mtx;
    EventPoller::Ptr _owner;
    vector<EventPoller::Ptr> _pollers;
};

// 被通知关流时立即释放源的监听者，例如拉流代理和WebRTC推流端
// A listener that releases the source as soon as it is told to close, like a proxied stream and a WebRTC publisher
struct HoldListener : public CloseListener {
    bool close(MediaSource &sender) override {
        _src = nullptr;
        return CloseListener::close(sender);
    }
    MediaSource::Ptr _src;
};

struct HeldSource : public MediaSource, public MultiMediaSourceMuxer::Listener {
    using MediaSource::MediaSource;
    using MediaSource::regist;
    int readerCount() override { return 0; }
    void onAllTrackReady() override {}
};

// 监听者持有直接代理的源，被通知关流时释放它；这个源仍要在析构前注销，否则可能漏发事件。流名字被替换时，它使用原来的名字，在其他线程关流同样要在返回前注销
// The listener holds the source that is proxied directly, and releases it when it is told to close. This source must still be unregistered before being
// destroyed, otherwise the event may be lost. It uses the original name if the stream name is replaced, and must also be unregistered before closing in
// another thread returns
void testCloseHeldSource(bool owner_thread, bool replace, bool enable_vhost) {
    auto stream = "close_held_source" + to_string(owner_thread) + to_string(replace) + to_string(enable_vhost);
    MediaTuple tuple("test_vhost", "live", stream);
    setConfig({ General::kEnableVhost }, enable_vhost);
    onceToken token2(nullptr, []() { setConfig({ General::kEnableVhost }, false); });
    ProtocolOption option;
    option.enable_rtmp = option.enable_hls = option.enable_hls_fmp4 = option.enable_mp4 = option.enable_ts = option.enable_fmp4 = false;
    option.stream_replace = replace ? stream + "_replaced" : "";
    auto listener = make_shared<HoldListener>();
    MultiMediaSourceMuxer::Ptr muxer;
    s_poller->sync([&]() {
        muxer = make_shared<MultiMediaSourceMuxer>(tuple, 0.0f, option);
        muxer->setMediaListener(listener);
        auto src = make_shared<HeldSource>(RTMP_SCHEMA, tuple);
        src->setListener(muxer);
        src->regist();
        listener->setOwnerPoller(s_poller);
        listener->_src = src;
    });
    int unregisted = 0;
    bool alive = false;
    NoticeCenter::Instance().addListener(&tuple, Broadcast::kBroadcastMediaChanged, [&](BroadcastMediaChangedArgs) {
        if (!bRegist && sender.getMediaTuple().stream == stream) {
            ++unregisted;
            try {
                sender.shared_from_this();
                alive = true;
            } catch (bad_weak_ptr &) {
            }
        }
    });
    onceToken token(nullptr, [&]() { delListener(&tuple); });
    bool found = false;
    auto close = [&]() {
        muxer->close(MediaSource::NullMediaSource());
        found = MediaSource::find(RTMP_SCHEMA, tuple.vhost, tuple.app, stream) != nullptr;
    };
    if (owner_thread) {
        s_poller->sync(close);
    } else {
        // 归属线程在关流返回后才能执行
        // The owner thread can only continue after the closing returns
        semaphore busy, resume;
        s_poller->async([&]() {
            busy.post();
            resume.wait();
        });
        busy.wait();
        close();
        resume.post();
        // 归属线程不再使用这些信号量后才能释放它们
        // The semaphores can only be released after the owner thread does not use them any more
        s_poller->sync([]() {});
    }
    s_poller->sync([&]() { muxer = nullptr; });
    expect(!found, "the source is still registered after closing");
    expect(unregisted == 1 && alive, "the source is destroyed before it is unregistered");
}

// 关闭直接代理时，推流端的源没有注册，且可能在被通知关流时就已释放；此时又关流，推流协议仍要最后注销
// If the direct proxy is off, the source of the publisher is not registered, and it may be released as soon as the publisher is told to close. If the
// stream is closed again at this moment, the protocol of the publisher is still unregistered last
void testCloseReleasedOrigin() {
    string stream = "close_released_origin";
    auto listener = make_shared<HoldListener>();
    shared_ptr<Device> device;
    vector<string> order;
    NoticeCenter::Instance().addListener(&order, Broadcast::kBroadcastMediaChanged, [&](BroadcastMediaChangedArgs) {
        if (!bRegist && sender.getMediaTuple().stream == stream) {
            order.emplace_back(sender.getSchema());
            if (order.size() == 1) {
                device->close(MediaSource::NullMediaSource());
            }
        }
    });
    onceToken token(nullptr, [&]() { delListener(&order); });
    s_poller->sync([&]() {
        device = createDevice(stream, true);
        device->setMediaListener(listener);
        auto origin = make_shared<HeldSource>(RTMP_SCHEMA, device->getMediaTuple());
        device->setTrackListener(origin);
        listener->setOwnerPoller(s_poller);
        listener->_src = std::move(origin);
        inputAudios(device);
        device->close(MediaSource::NullMediaSource());
        device = nullptr;
    });
    expect(order == vector<string>({ FMP4_SCHEMA, TS_SCHEMA, RTSP_SCHEMA, RTMP_SCHEMA }), "the protocol of the publisher is not unregistered last");
}

// 监听者的归属线程可能自行变更，例如国标推流的连接换到另一个线程，关流时必须查询最新的
// The owner thread of a listener may change by itself, e.g. the connection of a GB28181 stream moves to another thread, so the latest one must be
// queried when closing
void testCloseAfterOwnerChanged() {
    string stream = "close_after_owner_changed";
    auto listener = make_shared<CloseListener>();
    listener->setOwnerPoller(s_poller);
    DevChannel::Ptr device;
    onceToken token(nullptr, [&]() { s_other_poller->sync([&]() { device = nullptr; }); });
    s_poller->sync([&]() {
        device = createDevice(stream);
        device->setMediaListener(listener);
        inputAudios(device);
        auto src = findSource(RTMP_SCHEMA, stream);
        expect(src->getOwnerPoller() == s_poller, "unexpected owner thread");
        listener->setOwnerPoller(s_other_poller);
        src->close(true);
    });
    waitFor([&]() { return !listener->pollers().empty(); }, "the listener is not told to close");
    auto pollers = listener->pollers();
    expect(pollers.size() == 1 && pollers[0] == s_other_poller, "the listener is not told to close once in the latest owner thread");
}

// 创建启用平滑发送的媒体，每次输出都会通知output
// Create a media with the paced sender enabled, and output is told about each output
shared_ptr<Device> createPacedDevice(const string &stream, const shared_ptr<MediaSourceEvent> &listener, const MediaSinkInterface::Ptr &output) {
    NoticeCenter::Instance().addListener(output.get(), Broadcast::kBroadcastCreateMuxer, [&](BroadcastCreateMuxerArgs) { delegate = output; });
    onceToken token(nullptr, [&]() { delListener(output.get()); });
    shared_ptr<Device> ret;
    s_poller->sync([&]() {
        ret = createDevice(stream, false, 10);
        ret->setMediaListener(listener);
        inputAudios(ret, 0, 10);
    });
    waitFor([&]() { return sourceCount(stream) == 2; }, "the stream is not registered");
    return ret;
}

shared_ptr<CloseListener> createListener(const EventPoller::Ptr &owner) {
    auto ret = make_shared<CloseListener>();
    ret->setOwnerPoller(owner);
    return ret;
}

// 监听者只在指定的线程被通知关流一次
// The listener is only told to close once, in the specified thread
void waitTold(const shared_ptr<CloseListener> &listener, const EventPoller::Ptr &poller) {
    waitFor([&]() { return !listener->pollers().empty(); }, "the listener is not told to close");
    s_poller->sync([]() {});
    s_other_poller->sync([]() {});
    auto pollers = listener->pollers();
    expect(pollers.size() == 1 && pollers[0] == poller, "the listener is not told to close once in the owner thread");
}

// 关流时就固定归属线程。清空期间才设置的监听者不能再变更它，否则平滑发送会切换到新的线程使用正在清空的对象；该监听者也不会被通知，由
// isClosed告知它不能继续推流
// The owner thread is fixed when the stream is closed. A listener that is set while the objects are being cleared can not change it any more, otherwise
// the paced sender switches to the new thread and uses the objects that are being cleared. This listener is not told to close either, and
// isClosed tells it not to continue publishing
void testCloseFixesOwner(bool owner_thread) {
    string stream = string("close_fixes_owner_") + (owner_thread ? "owner" : "other");
    auto first = createListener(s_poller);
    auto second = createListener(s_other_poller);
    auto output = make_shared<Output>();
    auto device = createPacedDevice(stream, first, output);
    bool replaced = false, refused = false, fixed = false;
    int tag;
    onceToken token(nullptr, [&]() {
        delListener(&tag);
        s_poller->sync([&]() { device = nullptr; });
    });
    NoticeCenter::Instance().addListener(&tag, Broadcast::kBroadcastMediaChanged, [&](BroadcastMediaChangedArgs) {
        if (bRegist || replaced || sender.getMediaTuple().stream != stream) {
            return;
        }
        replaced = true;
        s_other_poller->sync([&]() {
            device->setMediaListener(second);
            refused = device->isClosed();
        });
        fixed = device->getOwnerPoller(MediaSource::NullMediaSource()) == s_poller;
        // 平滑发送还缓存着数据，如果切换了线程，很快就会在新的线程输出
        // The paced sender still caches some data, so it soon outputs in the new thread if it is switched
        for (int i = 0; i < 20 && output->_poller != s_other_poller.get(); ++i) {
            this_thread::sleep_for(chrono::milliseconds(10));
        }
    });
    bool closed = false;
    auto close = [&]() { closed = device->close(MediaSource::NullMediaSource()); };
    s_poller->sync([&]() {
        inputAudios(device, 10, 40);
        if (owner_thread) {
            close();
        }
    });
    if (!owner_thread) {
        close();
    }
    expect(closed && replaced && refused, "the new publisher is not refused after closing");
    expect(fixed && output->_poller != s_other_poller.get(), "the owner thread is changed after closing");
    waitTold(first, s_poller);
    expect(second->pollers().empty(), "the listener that is set after closing is told to close");
    expect(sourceCount(stream) == 0, "the stream is still registered after being closed");
}

// 查询归属线程期间已经关流，也不能再变更归属线程
// The owner thread is not changed either if the stream is closed while the owner thread is being queried
void testCloseWhileQuerying() {
    string stream = "close_while_querying";
    auto listener = createListener(s_poller);
    shared_ptr<Device> device;
    onceToken token(nullptr, [&]() { s_poller->sync([&]() { device = nullptr; }); });
    s_poller->sync([&]() {
        device = createDevice(stream);
        device->setMediaListener(listener);
        inputAudios(device);
    });
    bool queried = false, closed = false;
    listener->_on_query = [&]() {
        if (!queried) {
            queried = true;
            s_poller->sync([&]() { closed = device->close(MediaSource::NullMediaSource()); });
            listener->setOwnerPoller(s_other_poller);
        }
    };
    auto poller = device->getOwnerPoller(MediaSource::NullMediaSource());
    expect(closed && poller == s_poller && device->lastOwnerPoller() == s_poller, "the owner thread is changed after closing");
    waitTold(listener, s_poller);
}

// 关流查询归属线程期间，监听者被替换，或者变更了归属线程，此时必须重新查询：在最新的归属线程清空，并且只通知最新的监听者
// The listener is replaced, or its owner thread is changed, while the closing is querying the owner thread. It must be queried again: the objects are
// cleared in the latest owner thread, and only the latest listener is told
void testCloseWhenChanging(bool replace, const EventPoller::Ptr &owner) {
    auto stream = string("close_when_changing_") + (replace ? "listener_" : "owner_") + (owner == s_poller ? "same" : "other");
    auto first = createListener(s_other_poller);
    auto second = createListener(owner);
    auto output = make_shared<Output>();
    auto device = createPacedDevice(stream, first, output);
    semaphore outputting, resume;
    atomic<bool> closed { false };
    future<void> change;
    string error;
    onceToken token(nullptr, [&]() { s_poller->sync([&]() { device = nullptr; }); });
    output->onNext([&]() {
        outputting.post();
        resume.wait();
    });
    s_poller->sync([&]() { inputAudios(device, 10, 10); });
    outputting.wait();
    try {
        expect(output->_poller == s_other_poller.get(), "unexpected thread of the output");
        // 关流时归属线程变更为s_poller，需要等待之前的线程输出结束，因此停留在查询中
        // The owner thread is changed to s_poller by the closing, which has to wait for the output in the previous thread, so it stays in the query
        first->setOwnerPoller(s_poller);
        s_poller->async([&]() { closed = device->close(MediaSource::NullMediaSource()); });
        waitFor([&]() { return device->lastOwnerPoller() == s_poller; }, "the owner thread is not changed by the closing");
        change = async(launch::async, [&]() {
            if (replace) {
                device->setMediaListener(second);
            } else {
                first->setOwnerPoller(owner);
                device->getOwnerPoller(MediaSource::NullMediaSource());
            }
        });
        waitFor([&]() { return (!replace || device->getDelegate() == second) && device->lastOwnerPoller() == owner; }, "it is not changed again");
        expect(!closed && !device->isClosed(), "it is closed without waiting for the output in the previous owner thread");
    } catch (exception &ex) {
        error = ex.what();
    }
    resume.post();
    if (change.valid()) {
        change.get();
    }
    s_poller->sync([]() {});
    expect(error.empty(), error);
    expect(closed, "close failed");
    waitTold(replace ? second : first, owner);
    expect(!replace || first->pollers().empty(), "the replaced listener is told to close");
    expect(sourceCount(stream) == 0, "the stream is still registered after being closed");
}

// 关流查询归属线程期间，监听者被替换，关流持有它最后的弱引用。释放弱引用时可能执行外部代码(例如析构自定义的删除器)，此时其他线程也必须可以查询归属线程
// The listener is replaced while the closing is querying the owner thread, and the closing holds the last weak reference of it. External code may be
// executed when the weak reference is released, e.g. to destroy a custom deleter, and other threads must be able to query the owner thread now
void testCloseReleasesListener() {
    struct Guard {
        ~Guard() { _on_destroy(); }
        function<void()> _on_destroy;
    };
    string stream = "close_releases_listener";
    auto second = createListener(s_poller);
    shared_ptr<Device> device;
    onceToken token(nullptr, [&]() { s_poller->sync([&]() { device = nullptr; }); });
    s_poller->sync([&]() {
        device = createDevice(stream);
        device->setMediaListener(second);
        inputAudios(device);
    });
    thread query;
    atomic<bool> queried { false };
    bool blocked = true;
    auto guard = make_shared<Guard>();
    guard->_on_destroy = [&]() {
        query = thread([&]() {
            device->getOwnerPoller(MediaSource::NullMediaSource());
            queried = true;
        });
        for (int i = 0; i < 2000 && !queried; ++i) {
            this_thread::sleep_for(chrono::milliseconds(10));
        }
        blocked = !queried;
    };
    auto first = shared_ptr<CloseListener>(new CloseListener, [guard](CloseListener *ptr) { delete ptr; });
    guard = nullptr;
    first->setOwnerPoller(s_poller);
    device->setDelegate(first);
    first->_on_query = [&]() {
        device->setDelegate(second);
        first = nullptr;
    };
    bool closed = device->close(MediaSource::NullMediaSource());
    if (query.joinable()) {
        query.join();
    }
    expect(closed && !first, "close failed");
    expect(!blocked, "the owner thread can not be queried when the replaced listener is released");
    waitTold(second, s_poller);
}

// 两个线程同时关流，在注销事件里又关流，都只执行一次
// The stream is closed by two threads at the same time, and closed again in the unregistration events. The closing is only executed once
void testCloseTogether() {
    string stream = "close_together";
    auto listener = createListener(s_poller);
    shared_ptr<Device> device;
    atomic<bool> closed_again { true };
    int tag;
    onceToken token(nullptr, [&]() {
        delListener(&tag);
        s_poller->sync([&]() { device = nullptr; });
    });
    NoticeCenter::Instance().addListener(&tag, Broadcast::kBroadcastMediaChanged, [&](BroadcastMediaChangedArgs) {
        if (!bRegist && sender.getMediaTuple().stream == stream && !device->close(sender)) {
            closed_again = false;
        }
    });
    RegistEvents events;
    s_poller->sync([&]() {
        device = createDevice(stream, true);
        device->setMediaListener(listener);
        inputAudios(device);
    });
    // 两个线程都在查询归属线程时才继续，此时都还没有关流
    // Do not continue until both threads are querying the owner thread, when the stream is not closed by either of them
    atomic<int> queries { 0 };
    listener->_on_query = [&]() {
        ++queries;
        waitFor([&]() { return queries >= 2; }, "the other thread does not query the owner thread");
    };
    auto close = [&]() { return device->close(MediaSource::NullMediaSource()); };
    auto first = async(launch::async, close);
    auto second = async(launch::async, close);
    bool closed = first.get();
    closed = second.get() && closed;
    expect(closed && closed_again, "close failed");
    waitTold(listener, s_poller);
    expect(events.equal(stream, 1, 1), "unexpected events after closing");
}

// 一个线程关流时还没有注销完所有协议，另一个线程也关流，它返回后也可以立即创建同名的流
// The stream is closed by another thread while the first one has not unregistered all protocols yet. A stream with the same name can also be created as soon
// as the second closing has returned
void testCloseAgain(bool owner_thread) {
    string stream = string("close_again_") + (owner_thread ? "owner" : "other");
    auto listener = createListener(s_poller);
    shared_ptr<Device> device;
    bool again = false, closed = false;
    size_t left = 0;
    int tag;
    onceToken token(nullptr, [&]() {
        delListener(&tag);
        s_poller->sync([&]() { device = nullptr; });
    });
    NoticeCenter::Instance().addListener(&tag, Broadcast::kBroadcastMediaChanged, [&](BroadcastMediaChangedArgs) {
        if (bRegist || again || sender.getMediaTuple().stream != stream) {
            return;
        }
        again = true;
        async(launch::async, [&]() {
            closed = device->close(MediaSource::NullMediaSource());
            left = sourceCount(stream);
        }).get();
    });
    RegistEvents events;
    s_poller->sync([&]() {
        device = createDevice(stream, true);
        device->setMediaListener(listener);
        inputAudios(device);
    });
    expect(sourceCount(stream) == schemas().size(), "not all protocols are registered");
    auto close = [&]() { device->close(MediaSource::NullMediaSource()); };
    if (owner_thread) {
        s_poller->sync(close);
    } else {
        close();
    }
    expect(again && closed, "close failed");
    expect(left == 0, "the stream is still registered after being closed by the second thread");
    waitTold(listener, s_poller);
    expect(events.equal(stream, 1, 1), "unexpected events after closing");
}

// 归属线程变更后，之前的线程可能还在输出。在新的归属线程查询，返回后即可使用复用器，因此必须等输出结束才能返回，即使查询时已经关流，或者监听者无法确定
// 归属线程
// The previous owner thread may still be outputting after the owner thread is changed. The muxer can be used after the query returns in the new owner
// thread, so it must not return until the output has finished, even if the stream has been closed, or the listener can not tell its owner thread
void testQueryWaitsOutput(const string &name, const function<void(Device &, CloseListener &)> &before_query) {
    auto stream = "query_waits_output_" + name;
    auto listener = createListener(s_other_poller);
    auto output = make_shared<Output>();
    auto device = createPacedDevice(stream, listener, output);
    onceToken token(nullptr, [&]() { s_poller->sync([&]() { device = nullptr; }); });
    semaphore outputting, resume, query;
    atomic<bool> finished { false }, queried { false }, waited { false };
    output->onNext([&]() {
        outputting.post();
        resume.wait();
        finished = true;
    });
    s_poller->sync([&]() { inputAudios(device, 10, 10); });
    outputting.wait();
    bool in_other_thread = output->_poller == s_other_poller.get();
    // 归属线程已变更为s_poller，变更它的线程在重置定时器时等待输出结束
    // The owner thread has been changed to s_poller, and the thread that changed it waits for the output to finish when resetting the timer
    listener->setOwnerPoller(s_poller);
    auto change = async(launch::async, [&]() { device->getOwnerPoller(MediaSource::NullMediaSource()); });
    for (int i = 0; i < 2000 && device->lastOwnerPoller() != s_poller; ++i) {
        this_thread::sleep_for(chrono::milliseconds(10));
    }
    bool changed = device->lastOwnerPoller() == s_poller;
    // 查询早于关流的清空任务
    // The query is earlier than the task that clears the objects after closing
    s_poller->async([&]() {
        query.wait();
        device->getOwnerPoller(MediaSource::NullMediaSource());
        waited = finished.load();
        queried = true;
    });
    before_query(*device, *listener);
    query.post();
    // 如果没有等待，会在恢复输出之前返回
    // It returns before the output is resumed if it does not wait
    for (int i = 0; i < 30 && !queried; ++i) {
        this_thread::sleep_for(chrono::milliseconds(10));
    }
    resume.post();
    change.get();
    s_poller->sync([]() {});
    expect(in_other_thread && changed && queried, "the owner thread is not changed during the output");
    expect(waited, "the query returns before the output in the previous owner thread has finished");
}

// 在平滑发送的输出回调里关流。如果归属线程已变更，必须等本次输出结束才能在新的归属线程清空，而关流本身不能等待清空
// The stream is closed in the callback of an output of the paced sender. If the owner thread has been changed, the objects can not be cleared in the new
// owner thread until this output has finished, and the closing itself can not wait for the clearing
void testCloseInOutput(bool changed) {
    string stream = string("close_in_output_") + (changed ? "changed" : "unchanged");
    auto listener = createListener(s_poller);
    auto output = make_shared<Output>();
    auto device = createPacedDevice(stream, listener, output);
    onceToken token(nullptr, [&]() { s_poller->sync([&]() { device = nullptr; }); });
    bool closed = false, cleared = false;
    semaphore done;
    output->onNext([&]() {
        if (changed) {
            listener->setOwnerPoller(s_other_poller);
        }
        closed = device->close(MediaSource::NullMediaSource());
        for (int i = 0; changed && i < 50 && !cleared; ++i) {
            this_thread::sleep_for(chrono::milliseconds(10));
            cleared = !listener->pollers().empty();
        }
        done.post();
    });
    s_poller->sync([&]() { inputAudios(device, 10, 10); });
    done.wait();
    expect(closed, "close failed");
    expect(!cleared, "the objects are cleared before the output in the previous owner thread has finished");
    waitTold(listener, changed ? s_other_poller : s_poller);
    expect(sourceCount(stream) == 0, "the stream is still registered after being closed");
}

#if defined(ENABLE_RTPPROXY)
// 开始发送rtp后，登记发送者之前关流，就不能再登记，否则它会一直保留到媒体销毁。与关流时已登记的一样，不触发停止发送的事件
// If the stream is closed after starting to send rtp and before the sender is recorded, it is not recorded any more, otherwise it is kept until the media
// is destroyed. No event that the sending is stopped is triggered, the same as the one that is recorded when closing
void testCloseBeforeSending() {
    string stream = "close_before_sending";
    auto listener = createListener(s_poller);
    shared_ptr<Device> device;
    Socket::Ptr receiver;
    atomic<int> started { 0 }, stopped { 0 };
    int tag;
    onceToken token(nullptr, [&]() {
        delListener(&tag);
        s_poller->sync([&]() {
            device = nullptr;
            receiver = nullptr;
        });
    });
    NoticeCenter::Instance().addListener(&tag, Broadcast::kBroadcastSendRtpStopped, [&](BroadcastSendRtpStoppedArgs) { ++stopped; });
    // 目标地址解析后才回到归属线程登记，因此总是晚于当前任务
    // It is recorded in the owner thread after the address is resolved, which is always later than the current task
    auto send = [&](const string &ssrc) {
        MediaSourceEvent::SendRtpArgs args;
        args.con_type = MediaSourceEvent::SendRtpArgs::kUdpActive;
        args.dst_url = "127.0.0.1";
        args.dst_port = receiver->get_local_port();
        args.ssrc = ssrc;
        device->startSendRtp(args, [&](uint16_t, const SockException &ex) { started += ex ? 0 : 1; });
    };
    auto count = [&]() {
        pair<int, int> ret;
        s_poller->sync([&]() {
            device->forEachRtpSender([&](const string &, const RtpSender &) { ++ret.first; });
            ret.second = device->totalReaderCount();
        });
        return ret;
    };
    s_poller->sync([&]() {
        receiver = Socket::createSocket(s_poller, false);
        receiver->bindUdpSock(0, "127.0.0.1");
        device = createDevice(stream);
        device->setMediaListener(listener);
        inputAudios(device);
        send("1");
    });
    waitFor([&]() { return started == 1; }, "the first sender is not started");
    expect(count() == make_pair(1, 1), "the first sender is not recorded");
    bool closed = false;
    s_poller->sync([&]() {
        send("2");
        closed = device->close(MediaSource::NullMediaSource());
    });
    expect(closed, "close failed");
    waitFor([&]() { return started == 2; }, "the second sender is not started");
    expect(count() == make_pair(0, 0), "the sender is still recorded after closing");
    expect(!stopped, "unexpected event that the sending is stopped");
}
#endif // ENABLE_RTPPROXY

// 关流时变更归属线程会打印日志，监听者的其他接口抛异常不能使关流中断
// It is logged that the owner thread is changed by the closing. The closing should not be interrupted if another interface of the listener throws an
// exception
void testCloseWithUrlException() {
    struct Listener : public CloseListener {
        string getOriginUrl(MediaSource &sender) const override {
            if (_throw_on_url) {
                throw runtime_error("test exception");
            }
            return CloseListener::getOriginUrl(sender);
        }
        atomic<bool> _throw_on_url { false };
    };
    string stream = "close_with_url_exception";
    auto listener = make_shared<Listener>();
    listener->setOwnerPoller(s_poller);
    shared_ptr<Device> device;
    onceToken token(nullptr, [&]() { s_poller->sync([&]() { device = nullptr; }); });
    s_poller->sync([&]() {
        device = createDevice(stream);
        device->setMediaListener(listener);
        inputAudios(device);
    });
    expect(sourceCount(stream) == 2, "the stream is not registered");
    listener->_throw_on_url = true;
    listener->setOwnerPoller(s_other_poller);
    bool closed = false;
    try {
        closed = device->close(MediaSource::NullMediaSource());
    } catch (exception &) {
    }
    expect(closed && sourceCount(stream) == 0, "the closing is interrupted by the exception");
    waitTold(listener, s_other_poller);
}

// 归属线程繁忙时在其他线程关流：返回前注销所有协议，可以立即创建同名的流；监听者(例如拉流代理会在此时停止播放器)只在归属线程通知一次
// Close a stream from another thread while its owner thread is busy: all protocols are unregistered before returning, so a stream with the
// same name can be created immediately; the listener, e.g. a pull proxy stops its player then, is only told once, in the owner thread
void testCloseFromOtherThread() {
    string stream = "close_from_other_thread";
    auto listener = make_shared<CloseListener>();
    DevChannel::Ptr first, second;
    onceToken token(nullptr, [&]() {
        s_poller->sync([&]() { first = nullptr; });
        s_other_poller->sync([&]() { second = nullptr; });
    });
    RegistEvents events;
    s_poller->sync([&]() {
        first = createDevice(stream, true);
        first->setMediaListener(listener);
        inputAudios(first);
    });
    waitFor([&]() { return sourceCount(stream) == schemas().size(); }, "not all protocols are registered");
    vector<MediaSource::Ptr> sources;
    for (auto &schema : schemas()) {
        sources.emplace_back(findSource(schema, stream));
    }
    expect(sources[0]->getOwnerPoller() == s_poller, "unexpected owner thread");

    semaphore busy, resume;
    auto src = sources[0];
    s_poller->async([&busy, &resume, src]() {
        busy.post();
        resume.wait();
        // 归属线程执行关流通知前又关闭同一个流，不会重复通知监听者
        // The stream is closed again in the owner thread before the listener is told, which does not tell it twice
        src->close(true);
    });
    src = nullptr;
    busy.wait();
    string error;
    try {
        for (auto &src : sources) {
            expect(src->close(true), "the stream is not closed");
        }
        expect(events.equal(stream, 1, 1), "the stream is still registered after being closed");
        // 归属线程收到关流通知前写入的数据，不能让旧流重新注册
        // The data written before the owner thread is told to close the stream should not register the old one again
        dynamic_pointer_cast<RtmpMediaSource>(sources[0])->setMetaData(AMFValue(AMF_OBJECT));
        expect(sourceCount(stream) == 0, "the closed stream is registered again");
        s_other_poller->sync([&]() {
            second = createDevice(stream, true);
            inputAudios(second);
        });
        expect(listener->pollers().empty(), "the listener is told to close in another thread");
        // 归属线程收到关流通知前流已被替换，仍要通知监听者
        // The listener is still told if the stream is replaced before the owner thread is told to close it
        first = nullptr;
    } catch (exception &ex) {
        error = ex.what();
    }
    resume.post();
    // 归属线程不再使用这些信号量后才能释放它们
    // The semaphores can only be released after the owner thread does not use them any more
    s_poller->sync([]() {});
    expect(error.empty(), error);

    weak_ptr<MediaSource> old = sources[0];
    sources.clear();
    waitFor([&]() { return old.expired(); }, "the outputs are not cleared");
    auto pollers = listener->pollers();
    expect(pollers.size() == 1 && pollers[0] == s_poller, "the listener is not told to close once in the owner thread");
    expect(sourceCount(stream) == schemas().size() && events.equal(stream, 2, 1), "the new stream is incomplete");
}

// 监听者和注销事件的回调都抛异常时，仍要完整关流，因为不会再执行一次
// The stream is still closed completely if both the listener and the callbacks of the unregistration events throw exceptions, because the
// closing is not executed again
void testCloseWithException(bool owner_thread) {
    string stream = string("close_with_exception_") + (owner_thread ? "owner" : "other");
    auto listener = make_shared<CloseListener>();
    DevChannel::Ptr device;
    int tag;
    onceToken token(nullptr, [&]() {
        delListener(&tag);
        s_poller->sync([&]() { device = nullptr; });
    });
    NoticeCenter::Instance().addListener(&tag, Broadcast::kBroadcastMediaChanged, [stream](BroadcastMediaChangedArgs) {
        if (!bRegist && sender.getMediaTuple().stream == stream) {
            throw runtime_error("test exception");
        }
    });
    s_poller->sync([&]() {
        device = createDevice(stream, true);
        device->setMediaListener(listener);
        inputAudios(device);
    });
    expect(sourceCount(stream) == schemas().size(), "not all protocols are registered");
    vector<weak_ptr<MediaSource>> outputs;
    for (auto &schema : schemas()) {
        outputs.emplace_back(findSource(schema, stream));
    }

    listener->throwException();
    bool closed = false;
    auto close = [&]() {
        try {
            closed = findSource(TS_SCHEMA, stream)->close(true);
        } catch (exception &) {
        }
    };
    if (owner_thread) {
        s_poller->sync(close);
    } else {
        close();
    }
    expect(closed && sourceCount(stream) == 0, "the closing is interrupted by the exception");
    for (auto &output : outputs) {
        waitFor([&]() { return output.expired(); }, "the outputs are not cleared");
    }
    auto pollers = listener->pollers();
    expect(pollers.size() == 1 && pollers[0] == s_poller, "the listener is not told to close once in the owner thread");
    // 在归属线程关流时，先通知监听者再注销
    // The listener is told before the protocols are unregistered if the stream is closed in the owner thread
    expect(listener->sourceCountOnClose() == (owner_thread ? schemas().size() : 0), "unexpected order of closing");
}

// 已有同名的流而注册失败时，关流不影响已注册的那个
// Closing a stream that failed to be registered, because there is already one with the same name, does not affect the registered one
void testCloseUnregistered() {
    string stream = "close_unregistered";
    RegistEvents events;
    DevChannel::Ptr first, second;
    onceToken token(nullptr, [&]() { s_poller->sync([&]() { first = second = nullptr; }); });
    bool failed = false;
    s_poller->sync([&]() {
        first = createDevice(stream, true);
        inputAudios(first);
        second = createDevice(stream, true);
        try {
            inputAudios(second);
        } catch (exception &) {
            failed = true;
        }
    });
    expect(failed && events.equal(stream, 1, 0), "the second stream should fail to be registered");
    expect(second->close(MediaSource::NullMediaSource()), "close failed");
    s_poller->sync([]() {});
    expect(events.equal(stream, 1, 0) && sourceCount(stream) == schemas().size(), "the other stream with the same name is closed");
}

// 协议在关流时可能尚未注册，例如只收到一帧，或者hls的首个切片还没有完成，那么关流返回后也不能再注册
// A protocol may not be registered yet when the stream is closed, e.g. only one frame is received, or the first segment of hls is not finished.
// Then it must not be registered after close has returned
void testCloseBeforeRegist(int frames) {
    static const string sps("\x67\x42\xC0\x1F\xDA\x01\x40\x16\xE8\x40\x00\x00\x03\x00\x40\x00\x00\x0F\x23\xC6\x0C\xA8", 22);
    static const string pps("\x68\xCE\x3C\x80", 4);
    static const string idr("\x65\x88\x84\x00\x10", 5);
    auto stream = "close_before_regist_" + to_string(frames);
    mutex mtx;
    string registered;
    int tag;
    NoticeCenter::Instance().addListener(&tag, Broadcast::kBroadcastMediaChanged, [&](BroadcastMediaChangedArgs) {
        if (bRegist && sender.getMediaTuple().stream == stream) {
            lock_guard<mutex> lck(mtx);
            registered += sender.getSchema() + " ";
        }
    });
    onceToken token(nullptr, [&]() { delListener(&tag); });
    DevChannel::Ptr device;
    s_poller->sync([&]() {
        ProtocolOption option;
        option.enable_mp4 = false;
#if !defined(ENABLE_HLS)
        // 编译时关闭了hls，ts切片的hls不可用，fmp4切片的不受影响
        // hls is disabled at compile time, so the one with ts segments is not available, the one with fmp4 segments is not affected
        option.enable_hls = false;
#endif // !ENABLE_HLS
        option.enable_hls_fmp4 = true;
        option.hls_save_path = hlsPath();
        device = make_shared<DevChannel>(MediaTuple(DEFAULT_VHOST, "live", stream), 0.0f, option);
        VideoInfo info;
        info.codecId = CodecH264;
        device->initVideo(info);
        device->addTrackCompleted();
        for (int i = 0; i < frames; ++i) {
            for (auto &nalu : { sps, pps, idr }) {
                auto data = string("\x00\x00\x00\x01", 4) + nalu;
                device->inputFrame(Factory::getFrameFromPtr(CodecH264, data.data(), data.size(), i * 40, i * 40));
            }
        }
    });
    s_poller->sync([]() {});
    {
        lock_guard<mutex> lck(mtx);
        registered.clear();
    }
    expect(device->close(MediaSource::NullMediaSource()), "close failed");
    device = nullptr;
    s_poller->sync([]() {});
    lock_guard<mutex> lck(mtx);
    expect(registered.empty(), registered + "registered after closing");
}
// 原始源(例如拉流代理直接代理的源)析构时，在其注销事件里关流
// Close the stream in the unregistration event of the original source, e.g. the one of a pull proxy, while it is being destroyed
void testCloseInUnregistEvent(bool owner_thread) {
    string stream = string("close_in_unregist_event_") + (owner_thread ? "owner" : "other");
    auto origin_stream = stream + "_origin";
    auto listener = make_shared<CloseListener>();
    DevChannel::Ptr device;
    MediaSource::Ptr origin;
    atomic<bool> closed { false };
    int tag = 0;
    onceToken token(nullptr, [&]() {
        delListener(&tag);
        s_poller->sync([&]() { device = nullptr; });
    });
    NoticeCenter::Instance().addListener(&tag, Broadcast::kBroadcastMediaChanged, [&](BroadcastMediaChangedArgs) {
        if (!bRegist && sender.getMediaTuple().stream == origin_stream) {
            closed = sender.close(true);
        }
    });
    s_poller->sync([&]() {
        device = createDevice(stream);
        device->setMediaListener(listener);
        for (int i = 0; i < 10; ++i) {
            inputAudio(device, i * 20);
        }
        auto src = make_shared<RtmpMediaSource>(MediaTuple(DEFAULT_VHOST, "live", origin_stream));
        src->setListener(device);
        src->setMetaData(AMFValue(AMF_OBJECT));
        // 收到第一个包时才注册
        // It is registered when the first packet is received
        auto packet = RtmpPacket::create();
        packet->type_id = MSG_AUDIO;
        packet->buffer.assign("\x72\x55", 2);
        packet->body_size = packet->buffer.size();
        src->onWrite(std::move(packet));
        origin = std::move(src);
    });
    expect(findSource(RTMP_SCHEMA, origin_stream) != nullptr && sourceCount(stream) != 0, "the stream is not registered");
    if (owner_thread) {
        s_poller->sync([&]() { origin = nullptr; });
    } else {
        origin = nullptr;
    }
    expect(closed, "the stream is not closed");
    waitFor([&]() { return !listener->pollers().empty(); }, "the listener is not told to close");
    s_poller->sync([]() {});
    auto pollers = listener->pollers();
    expect(pollers.size() == 1 && pollers[0] == s_poller && sourceCount(stream) == 0, "the stream is not closed completely");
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
        locked += finds.back().wait_for(chrono::seconds(20)) != future_status::ready;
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
        option.stream_replace = s_stream_replace;
        if (s_async_reply) {
            s_other_poller->async([invoker, option]() { invoker("", option); }, false);
            return;
        }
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
    mINI::Instance()[Hls::kDeleteDelaySec] = 0;
    mINI::Instance()[General::kStreamNoneReaderDelayMS] = 10;
    // 远大于用例的等待时间，确保失败的推流端不是因为超时而断开
    // Much longer than the waiting time of the cases, so that a failed publisher is not disconnected because of the timeout
    mINI::Instance()[Rtsp::kHandshakeSecond] = mINI::Instance()[Rtsp::kKeepAliveSecond] = 3600;
    mINI::Instance()[Rtmp::kHandshakeSecond] = mINI::Instance()[Rtmp::kKeepAliveSecond] = 3600;
#ifdef ENABLE_WEBRTC
    // 远大于用例的等待时间，确保WebRTC推流端不是因为超时而释放
    // Much longer than the waiting time of the cases, so that the WebRTC publisher is not released because of the timeout
    mINI::Instance()[Rtc::kTimeOutSec] = 3600;
    // 必须先于事件线程初始化，这样程序结束时OpenSSL在事件线程退出后才清理，否则这些线程的OpenSSL数据不会释放
    // It must be initialized before the event threads, so that OpenSSL is cleaned up after they exit when the program ends, otherwise the OpenSSL data
    // of these threads is not released
    SSL_Initor::Instance();
#endif // ENABLE_WEBRTC
    EventPollerPool::setPoolSize(2);
    s_poller = EventPollerPool::Instance().getPoller();
    startServer();

    shared_ptr<Timer> timer;
    s_poller->sync([&]() {
        s_device = createDevice("device");
        auto stamp = make_shared<uint64_t>(0);
        timer = make_shared<Timer>(0.02f, [stamp]() {
            *stamp += 20;
            inputAudio(s_device, *stamp);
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
        for (auto again : { CloseAgain::kNo, CloseAgain::kSameThread, CloseAgain::kOtherThread }) {
            auto suffix = again == CloseAgain::kNo ? "" : again == CloseAgain::kSameThread ? " and close again" : " and close again in another thread";
            run(schema + " publish when closing" + suffix, [&]() { testPublishWhenClosing(schema, true, again); });
            run(schema + " publish when closing from other thread" + suffix, [&]() { testPublishWhenClosing(schema, false, again); });
        }
        run(schema + " publish when closing without direct proxy", [&]() { testPublishWhenClosing(schema, true, CloseAgain::kNo, false); });
        run(schema + " publish when closing from other thread without direct proxy", [&]() {
            testPublishWhenClosing(schema, false, CloseAgain::kNo, false);
        });
        run(schema + " close when the stream name is replaced", [&]() { testCloseReplaced(schema); });
        run(schema + " listener when taking over", [&]() { testTakeOverListener(schema); });
        run(schema + " paced sender when taking over", [&]() { testTakeOverPacedSender(schema); });
        run(schema + " close when taking over", [&]() { testCloseWhenTakingOver(schema); });
        run(schema + " close before telling", [&]() { testCloseBeforeTelling(schema); });
        run(schema + " stop after continuing", [&]() { testStopAfterContinue(schema); });
        run(schema + " retain longer", [&]() { testRetainLonger(schema); });
        run(schema + " close before listening", [&]() { testCloseBeforeListening(schema, CloseTime::kBeforeListening); });
        run(schema + " close before listening and clear later", [&]() { testCloseBeforeListening(schema, CloseTime::kClearLater); });
        run(schema + " close before checking", [&]() { testCloseBeforeListening(schema, CloseTime::kBeforeCheck); });
        run(schema + " close after checking", [&]() { testCloseBeforeListening(schema, CloseTime::kAfterCheck); });
        run(schema + " close when disconnecting", [&]() { testCloseWhenDisconnecting(schema); });
        run(schema + " close in old thread", [&]() { testCloseInOldThread(schema); });
        run(schema + " expire", [&]() { testExpire(schema, false); });
        run(schema + " close and expire", [&]() { testExpire(schema, true); });
    }
    for (auto async_reply : { false, true }) {
        s_async_reply = async_reply;
        string suffix = async_reply ? " asynchronously" : "";
        run("refuse" + suffix, testRefuse);
        for (string schema : { RTMP_SCHEMA, RTSP_SCHEMA }) {
            run(schema + " exception when publishing" + suffix, [&]() { testExceptionWhenPublishing(schema); });
        }
        run("fail when retained" + suffix, testFailWhenRetained);
#ifdef ENABLE_WEBRTC
        run("rtc exception" + suffix, testRtcException);
#endif // ENABLE_WEBRTC
    }
    s_async_reply = false;
#ifdef ENABLE_WEBRTC
    run("rtc continue", testRtcContinue);
    run("rtc close", testRtcClose);
    run("rtc close before listening", []() { testRtcCloseBeforeListening(CloseTime::kBeforeListening); });
    run("rtc close before listening and clear later", []() { testRtcCloseBeforeListening(CloseTime::kClearLater); });
    run("rtc close before checking", []() { testRtcCloseBeforeListening(CloseTime::kBeforeCheck); });
    run("rtc close after checking", []() { testRtcCloseBeforeListening(CloseTime::kAfterCheck); });
#endif // ENABLE_WEBRTC

    run("close after the owner thread is changed", testCloseAfterOwnerChanged);
    run("close from other thread", testCloseFromOtherThread);
    for (auto enable_vhost : { false, true }) {
        for (auto replace : { false, true }) {
            auto suffix = string(replace ? " with another name" : "") + (enable_vhost ? " and vhost" : "");
            run("close when the listener holds the source" + suffix, [&]() { testCloseHeldSource(true, replace, enable_vhost); });
            run("close from other thread when the listener holds the source" + suffix, [&]() { testCloseHeldSource(false, replace, enable_vhost); });
        }
    }
    run("close again when the source of the publisher is released", testCloseReleasedOrigin);
    run("closing fixes the owner thread", []() { testCloseFixesOwner(true); });
    run("closing from other thread fixes the owner thread", []() { testCloseFixesOwner(false); });
    run("close while the owner thread is queried", testCloseWhileQuerying);
    run("close when the listener is replaced by one in the same thread", []() { testCloseWhenChanging(true, s_poller); });
    run("close when the listener is replaced by one in another thread", []() { testCloseWhenChanging(true, s_other_poller); });
    run("close when the owner thread is changed again", []() { testCloseWhenChanging(false, s_other_poller); });
    run("close when the replaced listener is released", testCloseReleasesListener);
    run("close by two threads", testCloseTogether);
    run("close again from other thread", []() { testCloseAgain(false); });
    run("close again while closing in the owner thread", []() { testCloseAgain(true); });
    run("query during the output", []() { testQueryWaitsOutput("unchanged", [](Device &, CloseListener &) {}); });
    run("query during the output after closing", []() {
        testQueryWaitsOutput("closed", [](Device &device, CloseListener &) { device.close(MediaSource::NullMediaSource()); });
    });
    run("query during the output without a listener", []() {
        testQueryWaitsOutput("no_listener", [](Device &device, CloseListener &) { device.setDelegate(weak_ptr<MediaSourceEvent>()); });
    });
    run("query during the output without the owner thread of the listener", []() {
        testQueryWaitsOutput("no_owner", [](Device &, CloseListener &listener) { listener.setOwnerPoller(nullptr); });
    });
    run("query during the output with exception of the listener", []() {
        testQueryWaitsOutput("exception", [](Device &, CloseListener &listener) { listener.throwException(); });
    });
    run("close in the output", []() { testCloseInOutput(false); });
    run("close in the output of the previous owner thread", []() { testCloseInOutput(true); });
    run("close with exception of the url", testCloseWithUrlException);
#if defined(ENABLE_RTPPROXY)
    run("close before the rtp sender is recorded", testCloseBeforeSending);
#endif // ENABLE_RTPPROXY
    run("close with exception", []() { testCloseWithException(true); });
    run("close with exception from other thread", []() { testCloseWithException(false); });
    run("close unregistered", testCloseUnregistered);
    run("close after one frame", []() { testCloseBeforeRegist(1); });
    run("close before the first segment", []() { testCloseBeforeRegist(10); });
    run("close in unregistration event", []() { testCloseInUnregistEvent(true); });
    run("close in unregistration event from other thread", []() { testCloseInUnregistEvent(false); });

    s_poller->sync([&]() {
        timer = nullptr;
        s_device = nullptr;
    });
    s_servers[0].clear();
    s_servers[1].clear();
    NoticeCenter::Instance().delListener(&s_retain_ms);
    File::delete_file(hlsPath(), true);
    // 析构时会打印日志，因此不能晚于日志单例
    // They are logged when they are destroyed, so this must not be later than the logger
    s_poller = s_other_poller = nullptr;
    return failed;
}

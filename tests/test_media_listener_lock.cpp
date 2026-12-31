/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// 媒体源的监听者与归属线程可能在一个线程变更，同时在其他线程读取或变更
// The listener and the owner thread of a media source may be changed in one thread while they are read or changed in other threads
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "Common/Device.h"
#include "Common/config.h"
#include "Extension/Factory.h"
#include "Rtmp/RtmpMediaSource.h"
#include "Thread/WorkThreadPool.h"
#include "Util/NoticeCenter.h"
#include "Util/TimeTicker.h"
#include "Util/logger.h"
#include "Util/onceToken.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

namespace {

// 三个不同的线程
// Three different threads
vector<EventPoller::Ptr> s_pollers;

void expect(bool ok, const string &msg) {
    if (!ok) {
        throw runtime_error(msg);
    }
}

class Device : public DevChannel {
public:
    using Ptr = std::shared_ptr<Device>;
    using DevChannel::DevChannel;
    ~Device() override {
        if (_on_destroy) {
            _on_destroy();
        }
    }
    // 输入每一帧时调用
    // Called for each input frame
    using MultiMediaSourceMuxer::lastOwnerPoller;
    // 开始析构时调用
    // Called when it starts to be destroyed
    function<void()> _on_destroy;
};

// 等待条件成立，最多10秒
// Wait for the condition, 10 seconds at most
bool waitFor(const function<bool()> &condition) {
    for (int i = 0; i < 10000 && !condition(); ++i) {
        this_thread::sleep_for(chrono::milliseconds(1));
    }
    return condition();
}

// 反复执行到指定次数，最多3秒，以免在很慢的机器上超时
// Repeat it for the specified times, 3 seconds at most, so that it does not time out on a very slow machine
void repeat(int times, const function<void(int)> &action) {
    Ticker ticker;
    for (int i = 0; i < times && ticker.elapsedTime() < 3000; ++i) {
        action(i);
    }
}

Device::Ptr createDevice(const string &stream, uint32_t paced_sender_ms = 0, bool enable_protocol = true) {
    ProtocolOption option;
    option.paced_sender_ms = paced_sender_ms;
    // 保留原始时间戳
    // Keep the original timestamps
    option.modify_stamp = ProtocolOption::kModifyStampOff;
    option.enable_hls = option.enable_hls_fmp4 = option.enable_mp4 = false;
    option.enable_ts = option.enable_fmp4 = false;
    option.enable_rtmp = option.enable_rtsp = enable_protocol;
    auto ret = make_shared<Device>(MediaTuple(DEFAULT_VHOST, "live", stream), 0.0f, option);
    AudioInfo info;
    info.codecId = CodecG711A;
    info.iSampleRate = 8000;
    info.iChannel = 1;
    info.iSampleBit = 16;
    ret->initAudio(info);
    ret->addTrackCompleted();
    return ret;
}

Frame::Ptr createAudio(uint64_t stamp) {
    static string s_data(160, '\0');
    return Factory::getFrameFromPtr(CodecG711A, s_data.data(), s_data.size(), stamp, stamp);
}

// 释放的内存先填充垃圾数据并保留一段时间，这样读取已释放的对象必定出错
// The released memory is filled with garbage and kept for a while, so that reading a released object always fails
template <typename T>
struct PoisonAllocator {
    using value_type = T;

    PoisonAllocator() = default;
    template <typename U>
    PoisonAllocator(const PoisonAllocator<U> &) {}

    T *allocate(size_t n) { return reinterpret_cast<T *>(new char[n * sizeof(T)]); }

    void deallocate(T *ptr, size_t n) {
        static mutex s_mtx;
        static deque<unique_ptr<char[]>> s_released;
        memset((void *)ptr, 0x5a, n * sizeof(T));
        lock_guard<mutex> lck(s_mtx);
        s_released.emplace_back(reinterpret_cast<char *>(ptr));
        if (s_released.size() > 1000) {
            s_released.pop_front();
        }
    }
};
template <typename T, typename U>
bool operator==(const PoisonAllocator<T> &, const PoisonAllocator<U> &) { return true; }
template <typename T, typename U>
bool operator!=(const PoisonAllocator<T> &, const PoisonAllocator<U> &) { return false; }

// 新的推流端在自己的线程替换监听者，同时在其他线程查询归属线程(例如关流)
// The listener is replaced in the thread of the new publisher, while the owner thread is being queried in other threads, e.g. to close it
void testReplaceListener() {
    struct Listener : public MediaSourceEvent {
        Listener(const vector<EventPoller::Ptr> &pollers) : _pollers(pollers) {}
        ~Listener() override { _alive = 0; }
        // 每次都改变归属线程；sender为空时抛出NotImplemented，即沿用之前的归属线程
        // The owner thread is changed every time; NotImplemented is thrown if the sender is null, which means to use the previous one
        EventPoller::Ptr getOwnerPoller(MediaSource &sender) override {
            // 调用者必须持有自己的强引用，否则此时可能已被替换并释放
            // The caller must hold a strong reference of this object, otherwise it may have been replaced and released now
            this_thread::yield();
            if (_alive != 1) {
                abort();
            }
            return &sender == &MediaSource::NullMediaSource() ? MediaSourceEvent::getOwnerPoller(sender) : _pollers[_count++ % 2];
        }
        MediaOriginType getOriginType(MediaSource &) const override { return _alive == 1 ? MediaOriginType::device_chn : MediaOriginType::unknown; }
        atomic<int> _alive { 1 };
        atomic<uint32_t> _count { 0 };
        weak_ptr<Listener> _self;
        const vector<EventPoller::Ptr> &_pollers;
    };
    // 使用独立的引用计数，以便检查是否出错
    // Use separate reference counts, so that they can be checked
    atomic<int> released { 0 };
    auto on_release = [&](EventPoller *) { ++released; };
    vector<EventPoller::Ptr> pollers { EventPoller::Ptr(s_pollers[0].get(), on_release), EventPoller::Ptr(s_pollers[1].get(), on_release) };

    auto device = createDevice("replace_listener");
    auto src = make_shared<RtmpMediaSource>(MediaTuple(DEFAULT_VHOST, "live", "replace_listener"));
    auto listener = make_shared<Listener>(pollers);
    listener->_self = listener;
    device->setDelegate(listener);
    src->setListener(listener);
    // 查询两次，确保不再使用创建时的归属线程，它不是独立的引用计数
    // Query it twice, so that the owner thread at the time of creation is not used any more, whose reference count is not separate
    device->getOwnerPoller(*src);
    device->getOwnerPoller(*src);
    atomic<bool> stop { false };
    atomic<int> failed { 0 };
    // 读到的指针与引用计数必须属于同一个对象
    // The pointer and the reference count that are read must belong to the same object
    auto check_poller = [&](const EventPoller::Ptr &poller) {
        auto &same = pollers[poller == pollers[0] ? 0 : 1];
        failed += poller.owner_before(same) || same.owner_before(poller);
    };
    auto check_listener = [&](const shared_ptr<MediaSourceEvent> &event) {
        auto listener = static_pointer_cast<Listener>(event);
        failed += listener && (listener->_alive != 1 || listener.owner_before(listener->_self) || listener->_self.owner_before(listener));
    };
    vector<function<void()>> reads {
        [&]() { check_poller(device->getOwnerPoller(*src)); },
        [&]() { check_poller(device->getOwnerPoller(*src)); check_listener(device->getDelegate()); },
        [&]() { check_poller(device->getOwnerPoller(MediaSource::NullMediaSource())); check_poller(device->lastOwnerPoller()); },
        [&]() { check_listener(src->getListener().lock()); },
        // 多个线程读取，未加锁时才容易出错
        // Read it in several threads, otherwise a missing lock is hardly detected
        [&]() { src->getOriginType(); },
        [&]() { src->getOriginType(); },
        [&]() { src->getOriginType(); },
    };
    vector<thread> threads;
    for (auto &read : reads) {
        threads.emplace_back([&]() {
            while (!stop) {
                read();
            }
        });
    }
    repeat(300000, [&](int i) {
        auto next = allocate_shared<Listener>(PoisonAllocator<Listener>(), pollers);
        next->_self = next;
        if (i % 4 < 2) {
            // 替换时旧的已经释放，如同之前的推流端已经断开
            // The old one has been released when it is replaced, as if the previous publisher has been disconnected
            listener = nullptr;
        }
        device->setDelegate(next);
        src->setListener(next);
        listener = next;
        this_thread::yield();
    });
    stop = true;
    for (auto &thread : threads) {
        thread.join();
    }
    listener = nullptr;
    device = nullptr;
    expect(!failed, "a released listener or a wrong owner thread is read");
    expect(!released && pollers[0].use_count() == 1 && pollers[1].use_count() == 1, "the owner thread is changed without synchronization");
}

// 归属线程由用例指定的监听者
// The owner thread of the listener is specified by the cases
class OwnerListener : public MediaSourceEvent {
public:
    OwnerListener(EventPoller::Ptr poller) : _poller(std::move(poller)) {}

    EventPoller::Ptr getOwnerPoller(MediaSource &) override {
        EventPoller::Ptr ret;
        {
            lock_guard<mutex> lck(_mtx);
            ret = _poller;
        }
        if (_on_answered) {
            _on_answered();
        }
        if (!ret) {
            throw runtime_error("no owner thread for now");
        }
        return ret;
    }

    // 变更归属线程后会打印日志，其中包含此处返回的地址
    // It is logged with the url returned here after the owner thread is changed
    string getOriginUrl(MediaSource &) const override {
        ++_changed;
        if (_no_url) {
            throw runtime_error("no url for now");
        }
        return "owner_listener";
    }

    void setPoller(EventPoller::Ptr poller) {
        lock_guard<mutex> lck(_mtx);
        _poller = std::move(poller);
    }

    // 已得到结果，但还没有返回
    // It has got the answer, but not returned yet
    function<void()> _on_answered;
    mutable atomic<int> _changed { 0 };
    atomic<bool> _no_url { false };

private:
    mutex _mtx;
    EventPoller::Ptr _poller;
};

// 询问旧的监听者期间它被替换，它的结果不能覆盖新监听者的归属线程
// The previous listener is replaced while it is being asked. Its answer must not overwrite the owner thread of the new one
void testReplacedWhileAsking() {
    auto device = createDevice("replaced_while_asking");
    auto first = make_shared<OwnerListener>(s_pollers[0]);
    auto second = make_shared<OwnerListener>(s_pollers[2]);
    for (auto &listener : { second, first }) {
        device->setMediaListener(listener);
        auto poller = listener->getOwnerPoller(MediaSource::NullMediaSource());
        expect(device->lastOwnerPoller() == poller, "it is not switched to the owner thread of the new listener");
    }
    int changed = first->_changed;
    device->getOwnerPoller(MediaSource::NullMediaSource());
    expect(first->_changed == changed, "the owner thread is changed unexpectedly");

    atomic<bool> answered { false }, replaced { false };
    first->setPoller(s_pollers[1]);
    first->_on_answered = [&]() {
        answered = true;
        waitFor([&]() { return replaced.load(); });
    };
    EventPoller::Ptr poller;
    thread query([&]() { poller = device->getOwnerPoller(MediaSource::NullMediaSource()); });
    waitFor([&]() { return answered.load(); });
    device->setMediaListener(second);
    replaced = true;
    query.join();
    expect(poller == s_pollers[2] && device->lastOwnerPoller() == s_pollers[2], "the answer of the previous listener is used");
}

// 收到数据的线程
// The thread that receives the data
struct Writer : public MediaSinkInterface {
    using Ptr = std::shared_ptr<Writer>;

    bool addTrack(const Track::Ptr &) override { return true; }
    void addTrackCompleted() override {
        if (_on_completed) {
            _on_completed();
        }
    }
    bool inputFrame(const Frame::Ptr &frame) override {
        if (frame->dts() == _bad_stamp) {
            throw runtime_error("test exception");
        }
        _previous += frame->dts() < _first_stamp ? 1 : 0;
        function<void()> on_input;
        on_input.swap(_on_input);
        if (on_input) {
            on_input();
        }
        _poller = EventPoller::getCurrentPoller().get();
        ++_count;
        return true;
    }

    // 输入一帧，返回收到它的线程
    // Input a frame, and return the thread that receives it
    EventPoller *input(const Device::Ptr &device) {
        int count = _count;
        device->inputFrame(createAudio(count * 20));
        expect(waitFor([&]() { return _count > count; }), "the frame is not received");
        return _poller;
    }

    // 轨道就绪时调用
    // Called when the tracks are ready
    function<void()> _on_completed;
    // 收到下一帧时调用一次
    // Called once when the next frame is received
    function<void()> _on_input;
    atomic<EventPoller *> _poller { nullptr };
    atomic<int> _count { 0 };
    // 重置轨道后首帧的时间戳，以及重置后仍收到的之前的帧数
    // The timestamp of the first frame after the tracks are reset, and the number of the previous frames that are still received after that
    atomic<uint64_t> _first_stamp { 0 };
    atomic<int> _previous { 0 };
    // 收到此时间戳的帧时抛异常
    // An exception is thrown when the frame with this timestamp is received
    atomic<uint64_t> _bad_stamp { UINT64_MAX };
};

void inputAudios(const Device::Ptr &device, uint64_t stamp, int count) {
    for (int i = 0; i < count; ++i) {
        device->MultiMediaSourceMuxer::inputFrame(createAudio(stamp + i * 20));
    }
}

// 重置轨道，然后输入新的帧。need_video为true时还需要视频，因此不会全部就绪
// Reset the tracks and input new frames. If need_video is true, a video track is also needed, so not all of them become ready
void resetTracks(const Device::Ptr &device, const Writer::Ptr &writer, uint64_t stamp, int count, bool need_video = false) {
    device->resetTracks();
    writer->_first_stamp = stamp;
    device->setMaxTrackCount(2);
    device->MultiMediaSourceMuxer::addTrack(Factory::getTrackByCodecId(CodecG711A, 8000, 1, 16));
    if (need_video) {
        device->MultiMediaSourceMuxer::addTrack(Factory::getTrackByCodecId(CodecH264));
    }
    device->MultiMediaSourceMuxer::addTrackCompleted();
    inputAudios(device, stamp, count);
}

// 两个线程先后变更归属线程，先变更的后重置定时器时，平滑发送也必须在最后的归属线程输出
// The owner thread is changed by two threads one after the other. If the first one resets the timer last, the paced sender must also output in
// the last owner thread
void testPacedSenderTimer(const Writer::Ptr &writer) {
    auto device = createDevice("paced_sender_timer", 10);
    auto listener = make_shared<OwnerListener>(s_pollers[0]);
    device->setMediaListener(listener);
    // 输入首帧后才创建平滑发送
    // The paced sender is created after the first frame is input
    writer->input(device);

    thread query;
    bool changed = false;
    writer->_on_input = [&]() {
        // 平滑发送在持锁时输出，此时其他线程不能重置定时器
        // The paced sender outputs with its lock held, so other threads can not reset the timer now
        listener->setPoller(s_pollers[1]);
        query = thread([&]() { device->getOwnerPoller(MediaSource::NullMediaSource()); });
        changed = waitFor([&]() { return device->lastOwnerPoller() == s_pollers[1]; });
        listener->setPoller(s_pollers[2]);
        device->getOwnerPoller(MediaSource::NullMediaSource());
    };
    auto poller = writer->input(device);
    query.join();
    expect(poller == s_pollers[0].get() && changed, "the owner thread is not changed");
    expect(writer->input(device) == s_pollers[2].get(), "the frame is not output in the last owner thread");

    // 获取日志中的地址时出现异常，也必须已经重置定时器
    // The timer must have been reset even if an exception is thrown when getting the url for the log
    listener->setPoller(s_pollers[1]);
    listener->_no_url = true;
    try {
        device->getOwnerPoller(MediaSource::NullMediaSource());
    } catch (exception &) {
    }
    expect(writer->input(device) == s_pollers[1].get(), "the frame is not output in the changed owner thread");
}

// 归属线程在首帧之前切换，且时间戳不从0开始时，首帧也必须立即输出
// If the owner thread is switched before the first frame, and the timestamps do not start at 0, the first frame must also be output at once
void testPacedSenderFirstFrame(const Writer::Ptr &writer) {
    auto device = createDevice("paced_sender_first_frame", 10);
    auto listener = make_shared<OwnerListener>(s_pollers[0]);
    device->setMediaListener(listener);
    // 此时已创建平滑发送，还没有输入首帧
    // The paced sender is created now, and the first frame is not input yet
    writer->_on_completed = [&]() {
        listener->setPoller(s_pollers[1]);
        device->getOwnerPoller(MediaSource::NullMediaSource());
    };
    device->inputFrame(createAudio(100000));
    expect(waitFor([&]() { return writer->_count > 0; }), "the first frame is not output");
    expect(writer->_poller == s_pollers[1].get(), "the first frame is not output in the last owner thread");
}

// 首帧已投递到旧的归属线程、还没有处理时替换监听者，平滑发送必须在新的归属线程输出
// The listener is replaced after the first frame is posted to the previous owner thread, and before it is handled. The paced sender must output in
// the new owner thread
void testPacedSenderPendingFrame(const Writer::Ptr &writer) {
    auto device = createDevice("paced_sender_pending_frame", 10);
    auto first = make_shared<OwnerListener>(s_pollers[0]);
    auto second = make_shared<OwnerListener>(s_pollers[1]);
    device->setMediaListener(first);
    atomic<bool> replaced { false };
    s_pollers[0]->async([&]() { waitFor([&]() { return replaced.load(); }); });
    device->inputFrame(createAudio(0));
    device->setMediaListener(second);
    replaced = true;
    expect(waitFor([&]() { return writer->_count > 0; }), "the frame is not output");
    expect(writer->_poller == s_pollers[1].get(), "the frame is output in the previous owner thread");
}

// 平滑发送在之前的归属线程输出期间，其他线程查询并变更了归属线程，新的归属线程设置监听者后就会使用复用器，因此必须等待输出结束才返回
// While the paced sender outputs in the previous owner thread, another thread queries the owner thread and changes it. The new owner thread uses the
// muxer after setting the listener, so it must not return until the output has finished
void testPacedSenderOutputting(const Writer::Ptr &writer) {
    auto device = createDevice("paced_sender_outputting", 10);
    auto first = make_shared<OwnerListener>(s_pollers[0]);
    auto second = make_shared<OwnerListener>(s_pollers[1]);
    device->setMediaListener(first);
    writer->input(device);

    thread unchanged_query, query;
    atomic<bool> queried { false }, returned { false };
    bool blocked = true, changed = false, returned_early = true;
    writer->_on_input = [&]() {
        // 归属线程没有变更时，其他线程查询不需要等待输出结束
        // The other threads do not need to wait for the output if the owner thread is not changed
        unchanged_query = thread([&]() {
            device->getOwnerPoller(MediaSource::NullMediaSource());
            queried = true;
        });
        blocked = !waitFor([&]() { return queried.load(); });

        device->setDelegate(second);
        query = thread([&]() { device->getOwnerPoller(MediaSource::NullMediaSource()); });
        changed = waitFor([&]() { return device->lastOwnerPoller() == s_pollers[1]; });
        s_pollers[1]->async([&]() {
            device->setMediaListener(second);
            returned = true;
        });
        this_thread::sleep_for(chrono::milliseconds(100));
        returned_early = returned;
    };
    auto poller = writer->input(device);
    unchanged_query.join();
    query.join();
    expect(waitFor([&]() { return returned.load(); }), "setting the listener does not return");
    expect(poller == s_pollers[0].get() && changed, "the owner thread is not changed");
    expect(!blocked, "the query is blocked by the output");
    expect(!returned_early, "setting the listener returns before the output in the previous owner thread has finished");
}

// 之前的归属线程的定时器已触发，正在等待其他线程输出结束，此时在输出的回调里设置监听者，之后不能再在之前的归属线程输出
// The timer in the previous owner thread has been triggered and is waiting for the output in another thread to finish. If the listener is set in the
// callback of this output, nothing can be output in the previous owner thread any more
void testPacedSenderWaitingTimer(const Writer::Ptr &writer) {
    auto device = createDevice("paced_sender_waiting_timer", 10);
    auto first = make_shared<OwnerListener>(s_pollers[0]);
    auto second = make_shared<OwnerListener>(s_pollers[1]);
    device->setMediaListener(first);
    writer->input(device);

    // 时间戳回退时，立即在当前线程输出已缓存的帧，之后的帧由定时器输出
    // If the timestamp goes back, the cached frame is output in the current thread at once, and the next one is output by the timer
    device->MultiMediaSourceMuxer::inputFrame(createAudio(100000));
    writer->_on_input = [&]() {
        this_thread::sleep_for(chrono::milliseconds(100));
        device->setMediaListener(second);
    };
    device->MultiMediaSourceMuxer::inputFrame(createAudio(40));
    expect(waitFor([&]() { return writer->_count == 3; }), "the frame is not output");
    expect(writer->_poller == s_pollers[1].get(), "the frame is output in the previous owner thread");
}

// 归属线程可以来自WorkThreadPool，例如点播，这些线程没有登记为当前线程的EventPoller
// The owner thread may come from WorkThreadPool, e.g. for VOD. These threads are not registered as the current EventPoller
void testPacedSenderWorkThread(const Writer::Ptr &writer) {
    auto device = createDevice("paced_sender_work_thread", 10);
    auto poller = WorkThreadPool::Instance().getPoller();
    auto listener = make_shared<OwnerListener>(poller);
    device->setMediaListener(listener);
    bool in_owner = false;
    writer->_on_input = [&]() { in_owner = poller->isCurrentThread(); };
    writer->input(device);
    expect(in_owner, "the frame is not output in the owner thread");
}

// 复用器析构期间，平滑发送的定时器仍可能触发
// The timer of the paced sender may still be triggered while the muxer is being destroyed
void testPacedSenderDestroyed(const Writer::Ptr &writer) {
    auto device = createDevice("paced_sender_destroyed", 10);
    auto listener = make_shared<OwnerListener>(s_pollers[0]);
    device->setMediaListener(listener);
    writer->input(device);
    device->_on_destroy = []() { this_thread::sleep_for(chrono::milliseconds(100)); };
    device = nullptr;
}

// 反复重置轨道和平滑发送，同时另一个线程替换监听者并重置它的定时器
// The tracks and the paced sender are reset again and again, while another thread replaces the listener and resets its timer
void testPacedSenderResetAgain() {
    // 间隔足够长，用例期间定时器不会输出；不开启协议，以便更频繁地重置
    // The interval is long enough, so nothing is output by the timer during the case; no protocol is enabled, so that it is reset more frequently
    auto device = createDevice("reset_again", 100000, false);
    vector<shared_ptr<OwnerListener>> listeners { make_shared<OwnerListener>(s_pollers[0]), make_shared<OwnerListener>(s_pollers[1]) };
    atomic<bool> stop { false };
    int overwritten = 0;
    thread replace([&]() {
        for (size_t i = 0; !stop; ++i) {
            auto &listener = listeners[i % 2];
            device->setDelegate(listener);
            device->getOwnerPoller(MediaSource::NullMediaSource());
            overwritten += device->getDelegate() != listener;
        }
    });
    thread query([&]() {
        for (size_t i = 0; !stop; ++i) {
            // 归属线程频繁变化，以便频繁重置定时器
            // The owner thread changes frequently, so that the timer is reset frequently
            listeners[i % 2]->setPoller(s_pollers[i % 3]);
            device->getOwnerPoller(MediaSource::NullMediaSource());
        }
    });
    // 只查询，多数时候归属线程没有变化，因此更频繁地读取平滑发送，未加锁时才容易出错
    // They only query, and the owner thread is not changed most of the time, so the paced sender is read more frequently, otherwise a missing lock is
    // hardly detected
    vector<thread> reads;
    for (int i = 0; i < 3; ++i) {
        reads.emplace_back([&]() {
            while (!stop) {
                device->getOwnerPoller(MediaSource::NullMediaSource());
            }
        });
    }
    repeat(100000, [&](int i) {
        device->resetTracks();
        device->MultiMediaSourceMuxer::addTrack(Factory::getTrackByCodecId(CodecG711A, 8000, 1, 16));
        device->MultiMediaSourceMuxer::addTrackCompleted();
        device->MultiMediaSourceMuxer::inputFrame(createAudio(i * 20));
    });
    stop = true;
    replace.join();
    query.join();
    for (auto &read : reads) {
        read.join();
    }
    expect(!overwritten, "the new listener is overwritten by the previous one");
}

// 重置轨道时输出并释放平滑发送缓存的帧。释放时其他线程同时变更归属线程，两者都要完成
// The frames cached by the paced sender are output and released when the tracks are reset. Another thread changes the owner thread while they are
// released, and both must finish
void testPacedSenderReleasedWhenResetting(const Writer::Ptr &writer) {
    // 间隔足够长，用例期间定时器不会输出
    // The interval is long enough, so nothing is output by the timer during the case
    auto device = createDevice("released_when_resetting", 100000, false);
    auto listener = make_shared<OwnerListener>(s_pollers[0]);
    device->setMediaListener(listener);

    thread query;
    // 如果没有在重置时释放，可能在用例结束后才释放
    // If the frame is not released when resetting, it may be released after the case is finished
    auto resetting = make_shared<atomic<bool>>(false);
    auto frame = Frame::getCacheAbleFrame(createAudio(0));
    device->MultiMediaSourceMuxer::inputFrame(Frame::Ptr(frame.get(), [&, frame, resetting](Frame *) {
        if (*resetting) {
            listener->setPoller(s_pollers[1]);
            query = thread([&]() { device->getOwnerPoller(MediaSource::NullMediaSource()); });
        }
    }));
    inputAudios(device, 20, 1);
    *resetting = true;
    device->resetTracks();
    *resetting = false;
    bool released = query.joinable();
    if (released) {
        query.join();
    }
    expect(released && writer->_count == 2, "the cached frames are not output and released when the tracks are reset");
    expect(device->lastOwnerPoller() == s_pollers[1], "the owner thread is not changed");
}

// 其他线程正在询问归属线程、持有平滑发送时重置轨道。之前的帧只能在重置前输出；新的时间戳大很多时，也必须立即输出
// The tracks are reset while another thread is asking for the owner thread and holds the paced sender. The previous frames can only be output before
// that. The new frame must be output at once, also if its timestamp is much larger
void testPacedSenderResetWhileAsking(const Writer::Ptr &writer) {
    auto device = createDevice("reset_while_asking", 10);
    auto listener = make_shared<OwnerListener>(s_pollers[0]);
    device->setMediaListener(listener);
    s_pollers[0]->sync([&]() { inputAudios(device, 0, 5); });

    atomic<bool> asking { false }, reset { false };
    thread::id id;
    listener->_on_answered = [&]() {
        if (this_thread::get_id() == id) {
            asking = true;
            waitFor([&]() { return reset.load(); });
        }
    };
    thread query([&]() {
        id = this_thread::get_id();
        device->getOwnerPoller(MediaSource::NullMediaSource());
    });
    waitFor([&]() { return asking.load(); });
    s_pollers[0]->sync([&]() { resetTracks(device, writer, 1000000, 1); });
    bool finished = waitFor([&]() { return writer->_count == 6; });
    reset = true;
    query.join();
    expect(!writer->_previous, "a previous frame is output after the tracks are reset");
    expect(finished, "the frames are not output");
}

// 重置后，部分轨道就绪、还在等待其他轨道时，封装器已经是新的，之前的帧必须已经输出，包括播放者和转发的读取者也不能漏收
// After resetting, some tracks are ready while the others are still being waited for. The muxers are the new ones now, so the previous frames must have
// been output, and neither the players nor the readers for forwarding may miss them
void testPacedSenderResetNotReady(const Writer::Ptr &writer) {
    auto device = createDevice("reset_not_ready", 10);
    device->setMediaListener(make_shared<OwnerListener>(s_pollers[0]));
    // 输出首帧后才能播放
    // It can only be played after the first frame is output
    writer->input(device);
    MultiMediaSourceMuxer::RingType::RingReader::Ptr reader;
    RtmpMediaSource::RingType::RingReader::Ptr player;
    int count = 0, forwarded = 0, played = 0;
    s_pollers[0]->sync([&]() {
        auto src = dynamic_pointer_cast<RtmpMediaSource>(MediaSource::find(RTMP_SCHEMA, DEFAULT_VHOST, "live", "reset_not_ready", false));
        if (!src) {
            return;
        }
        player = src->getRing()->attach(s_pollers[0], false);
        player->setReadCB([&](const RtmpMediaSource::RingDataType &packets) {
            packets->for_each([&](const RtmpPacket::Ptr &packet) { played += packet->time_stamp >= 100 && packet->time_stamp < 1000000; });
        });
        reader = device->getFrameReader();
        reader->setReadCB([&](const Frame::Ptr &frame) { forwarded += frame->dts() >= 100; });
        inputAudios(device, 100, 5);
        resetTracks(device, writer, 1000000, 1, true);
        count = writer->_count;
    });
    this_thread::sleep_for(chrono::milliseconds(300));
    s_pollers[0]->sync([&]() {
        reader = nullptr;
        player = nullptr;
    });
    expect(count == 6 && forwarded == 5 && played == 5, "the previous frames are not output before the tracks are reset");
    expect(!writer->_previous, "a previous frame is output after the tracks are reset");
}

// 在平滑发送输出的回调里重置轨道，分别由定时器、时间戳回退引起，不能访问已释放的帧和时间戳，新的帧都要输出
// The tracks are reset in the callback of an output of the paced sender, which is caused by the timer, or by a timestamp that goes back. The released
// frames and timestamps must not be accessed, and all new frames must be output
void testPacedSenderResetWhileOutputting(const Writer::Ptr &writer, bool by_timer) {
    auto device = createDevice(string("reset_while_outputting") + (by_timer ? "_timer" : ""), 10);
    device->setMediaListener(make_shared<OwnerListener>(s_pollers[0]));
    vector<Track::Ptr> tracks;
    int flushed = 0;
    s_pollers[0]->sync([&]() {
        inputAudios(device, 100000, 5);
        // 重置时轨道可能正在输入，因此先持有它
        // A track may be inputting when it is reset, so hold it first
        tracks = device->MultiMediaSourceMuxer::getTracks(false);
        writer->_on_input = [&]() { resetTracks(device, writer, 1000000, 5); };
        if (!by_timer) {
            inputAudios(device, 20, 2);
        }
        flushed = writer->_count;
    });
    // 时间戳回退的那一帧在重置后才缓存，它和之后的帧仍由定时器输出
    // The frame whose timestamp goes back is cached after the reset. This frame and the next one are still output by the timer
    expect(flushed == (by_timer ? 0 : 10), "the frames after the reset are not paced any more");
    int count = by_timer ? 10 : 12;
    expect(waitFor([&]() { return writer->_count == count; }), "the frames are not output");
    expect(!by_timer || !writer->_previous, "a previous frame is output after the tracks are reset");
}

// 平滑发送由什么引起输出
// What causes the output of the paced sender
enum class OutputBy { timer, rollback, reset };

// 输出某一帧时抛异常，只丢弃这一帧，不影响正在输入的帧，也不能中断重置轨道
// An exception is thrown when a frame is output. Only this frame is dropped, and neither the frame that is being input nor resetting the tracks is
// affected
void testPacedSenderException(const Writer::Ptr &writer, OutputBy by) {
    auto device = createDevice("paced_sender_exception" + to_string((int)by), 10);
    device->setMediaListener(make_shared<OwnerListener>(s_pollers[0]));
    writer->_bad_stamp = 120;
    bool thrown = false;
    s_pollers[0]->sync([&]() {
        try {
            inputAudios(device, 100, 3);
            if (by == OutputBy::rollback) {
                inputAudios(device, 20, 1);
            } else if (by == OutputBy::reset) {
                resetTracks(device, writer, 1000000, 1);
            }
        } catch (std::exception &) {
            thrown = true;
        }
    });
    expect(!thrown, "the exception of an output is thrown to the input or to the reset of the tracks");
    int count = by == OutputBy::timer ? 2 : 3;
    expect(waitFor([&]() { return writer->_count == count; }), "the frames after the failed one are not output");
}

// 询问归属线程期间首次创建平滑发送，它的定时器也必须切换到变更后的归属线程
// The paced sender is created for the first time while the owner thread is being asked. Its timer must also be switched to the changed owner thread
void testPacedSenderCreatedWhileAsking(const Writer::Ptr &writer) {
    auto device = createDevice("created_while_asking", 10);
    auto listener = make_shared<OwnerListener>(s_pollers[0]);
    device->setMediaListener(listener);
    listener->setPoller(s_pollers[1]);
    bool created = false;
    listener->_on_answered = [&]() {
        if (!created) {
            created = true;
            // 创建时归属线程还没有变更
            // The owner thread is not changed yet when it is created
            listener->setPoller(s_pollers[0]);
            inputAudios(device, 0, 1);
            listener->setPoller(s_pollers[1]);
        }
    };
    device->getOwnerPoller(MediaSource::NullMediaSource());
    expect(waitFor([&]() { return writer->_count == 1; }), "the frame is not output");
    expect(writer->_poller == s_pollers[1].get(), "the frame is not output in the changed owner thread");
}

// 设置监听者后，立即在它的归属线程输入数据；之后监听者变更归属线程，有人查询后也要跟随；监听者没有归属线程时，沿用之前的
// The data is input in the owner thread of the listener as soon as it is set. If the listener changes its owner thread later, follow it after
// anyone has queried it. If the listener has no owner thread, keep using the previous one
void testDeviceOwnerPoller(const Writer::Ptr &writer) {
    auto device = createDevice("device_owner_poller");
    MultiMediaSourceMuxer::Ptr muxer = device;
    auto listener = make_shared<OwnerListener>(s_pollers[1]);
    muxer->setMediaListener(listener);
    expect(writer->input(device) == s_pollers[1].get(), "the data is not input in the owner thread of the listener");
    listener->setPoller(s_pollers[2]);
    muxer->getOwnerPoller(MediaSource::NullMediaSource());
    expect(writer->input(device) == s_pollers[2].get(), "the data is not input in the changed owner thread of the listener");

    struct NullOwnerListener : public MediaSourceEvent {
        EventPoller::Ptr getOwnerPoller(MediaSource &) override { return nullptr; }
    };
    // 依次为抛出异常、返回空、未实现、没有监听者
    // Throws an exception, returns null, is not implemented, and no listener
    vector<shared_ptr<MediaSourceEvent>> events { make_shared<OwnerListener>(nullptr), make_shared<NullOwnerListener>(),
                                                  make_shared<MediaSourceEvent>(), nullptr };
    for (auto &event : events) {
        muxer->setMediaListener(event);
        expect(writer->input(device) == s_pollers[2].get(), "the previous owner thread is not used any more");
    }
}

} // namespace

int main() {
    // 归属线程改变时会打印日志，用例会频繁改变它
    // It is logged when the owner thread is changed, and the cases change it frequently
    Logger::Instance().add(make_shared<ConsoleChannel>("ConsoleChannel", LError));
    Logger::Instance().setWriter(make_shared<AsyncLogWriter>());
    EventPollerPool::setPoolSize(3);
    WorkThreadPool::setPoolSize(1);
    EventPollerPool::Instance().for_each([](const TaskExecutor::Ptr &executor) { s_pollers.emplace_back(static_pointer_cast<EventPoller>(executor)); });

    int failed = 0;
    auto run = [&](const string &name, const function<void()> &test) {
        try {
            test();
            cout << "[ OK ] " << name << endl;
        } catch (exception &ex) {
            cerr << "[FAIL] " << name << ": " << ex.what() << endl;
            ++failed;
        }
    };
    auto runWithWriter = [&](const string &name, void (*test)(const Writer::Ptr &)) {
        run(name, [&]() {
            auto writer = make_shared<Writer>();
            NoticeCenter::Instance().addListener(writer.get(), Broadcast::kBroadcastCreateMuxer, [&](BroadcastCreateMuxerArgs) { delegate = writer; });
            onceToken token(nullptr, [&]() { NoticeCenter::Instance().delListener(writer.get(), Broadcast::kBroadcastCreateMuxer); });
            test(writer);
        });
    };
    run("replace listener", testReplaceListener);
    run("replaced while asking", testReplacedWhileAsking);
    runWithWriter("paced sender timer", testPacedSenderTimer);
    runWithWriter("paced sender first frame", testPacedSenderFirstFrame);
    runWithWriter("paced sender pending frame", testPacedSenderPendingFrame);
    runWithWriter("paced sender outputting", testPacedSenderOutputting);
    runWithWriter("paced sender waiting timer", testPacedSenderWaitingTimer);
    runWithWriter("paced sender work thread", testPacedSenderWorkThread);
    runWithWriter("paced sender destroyed", testPacedSenderDestroyed);
    run("paced sender reset again", testPacedSenderResetAgain);
    runWithWriter("paced sender released when resetting", testPacedSenderReleasedWhenResetting);
    runWithWriter("paced sender reset while asking", testPacedSenderResetWhileAsking);
    runWithWriter("paced sender reset, not all tracks are ready", testPacedSenderResetNotReady);
    runWithWriter("paced sender reset in the output of the timer", [](const Writer::Ptr &writer) { testPacedSenderResetWhileOutputting(writer, true); });
    runWithWriter("paced sender reset in the output of an input", [](const Writer::Ptr &writer) { testPacedSenderResetWhileOutputting(writer, false); });
    runWithWriter("paced sender exception", [](const Writer::Ptr &writer) { testPacedSenderException(writer, OutputBy::timer); });
    runWithWriter("paced sender exception, the timestamp goes back", [](const Writer::Ptr &writer) { testPacedSenderException(writer, OutputBy::rollback); });
    runWithWriter("paced sender exception when resetting", [](const Writer::Ptr &writer) { testPacedSenderException(writer, OutputBy::reset); });
    runWithWriter("paced sender created while asking", testPacedSenderCreatedWhileAsking);
    runWithWriter("device owner poller", testDeviceOwnerPoller);
    // 析构时会打印日志，因此不能晚于日志单例
    // They are logged when they are destroyed, so this must not be later than the logger
    s_pollers.clear();
    return failed;
}

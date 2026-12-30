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
#include "Thread/semaphore.h"
#include "Util/NoticeCenter.h"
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
    // 输入每一帧时调用
    // Called for each input frame
    using MultiMediaSourceMuxer::lastOwnerPoller;
};

Device::Ptr createDevice(const string &stream) {
    ProtocolOption option;
    option.enable_hls = option.enable_hls_fmp4 = option.enable_mp4 = false;
    option.enable_ts = option.enable_fmp4 = false;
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

void inputAudio(const DevChannel::Ptr &device, uint64_t stamp) {
    string data(160, '\0');
    device->inputFrame(Factory::getFrameFromPtr(CodecG711A, data.data(), data.size(), stamp, stamp));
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
    // 归属线程改变时会打印日志
    // It is logged when the owner thread is changed
    Logger::Instance().setLevel(LError);
    onceToken token(nullptr, []() { Logger::Instance().setLevel(LTrace); });

    auto device = createDevice("replace_listener");
    auto listener = make_shared<Listener>(pollers);
    listener->_self = listener;
    device->setDelegate(listener);
    auto src = make_shared<RtmpMediaSource>(MediaTuple(DEFAULT_VHOST, "live", "replace_listener"));
    src->setListener(listener);
    // 查询两次，确保不再使用创建时的归属线程，它不是独立的引用计数
    // Query it twice, so that the owner thread at the time of creation is not used any more, whose reference count is not separate
    device->getOwnerPoller(*src);
    device->getOwnerPoller(*src);
    atomic<bool> stop { false };
    atomic<int> failed { 0 };
    auto read = [&](MediaSource *sender) {
        while (!stop) {
            // 读到的指针与引用计数必须属于同一个对象
            // The pointer and the reference count that are read must belong to the same object
            auto poller = sender ? device->getOwnerPoller(*sender) : device->lastOwnerPoller();
            auto &same = pollers[poller == pollers[0] ? 0 : 1];
            failed += poller.owner_before(same) || same.owner_before(poller);
            auto listener = static_pointer_cast<Listener>(device->getDelegate());
            failed += listener && (listener->_alive != 1 || listener.owner_before(listener->_self) || listener->_self.owner_before(listener));
        }
    };
    vector<thread> threads;
    for (MediaSource *sender : { (MediaSource *)src.get(), (MediaSource *)src.get(), &MediaSource::NullMediaSource(), (MediaSource *)nullptr }) {
        threads.emplace_back(read, sender);
    }
    threads.emplace_back([&]() {
        while (!stop) {
            auto listener = static_pointer_cast<Listener>(src->getListener().lock());
            failed += listener && (listener->_alive != 1 || listener.owner_before(listener->_self) || listener->_self.owner_before(listener));
            src->getOriginType();
        }
    });
    for (int i = 0; i < 500000; ++i) {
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
    }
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
        lock_guard<mutex> lck(_mtx);
        return _poller;
    }

    // 变更归属线程后、重置定时器之前会打印日志，其中包含此处返回的地址
    // After the owner thread is changed and before the timer is reset, it is logged with the url returned here
    string getOriginUrl(MediaSource &) const override {
        if (_on_changed) {
            _on_changed();
        }
        return "owner_listener";
    }

    void setPoller(EventPoller::Ptr poller) {
        lock_guard<mutex> lck(_mtx);
        _poller = std::move(poller);
    }

    function<void()> _on_changed;

private:
    mutex _mtx;
    EventPoller::Ptr _poller;
};

// 两个线程先后变更归属线程，先变更的后重置定时器时，平滑发送也必须在最后的归属线程输出
// The owner thread is changed by two threads one after the other. If the first one resets the timer last, the paced sender must also output in
// the last owner thread
void testPacedSenderTimer() {
    struct Writer : public MediaSinkInterface {
        bool addTrack(const Track::Ptr &) override { return true; }
        bool inputFrame(const Frame::Ptr &) override {
            in_last_thread = s_pollers[2]->isCurrentThread();
            output.post();
            return true;
        }
        atomic<bool> in_last_thread { false };
        semaphore output;
    };
    auto writer = make_shared<Writer>();
    NoticeCenter::Instance().addListener(writer.get(), Broadcast::kBroadcastCreateMuxer, [&](BroadcastCreateMuxerArgs) { delegate = writer; });
    onceToken token(nullptr, [&]() { NoticeCenter::Instance().delListener(writer.get(), Broadcast::kBroadcastCreateMuxer); });

    ProtocolOption option;
    option.paced_sender_ms = 10;
    auto muxer = make_shared<MultiMediaSourceMuxer>(MediaTuple(DEFAULT_VHOST, "live", "paced_sender_timer"), 0.0f, option);
    auto listener = make_shared<OwnerListener>(s_pollers[0]);
    muxer->setMediaListener(listener);
    expect(muxer->getOwnerPoller(MediaSource::NullMediaSource()) == s_pollers[0], "wrong owner thread");
    string data(160, '\0');
    auto input = [&](const EventPoller::Ptr &poller, uint64_t stamp) {
        poller->sync([&]() { muxer->inputFrame(Factory::getFrameFromPtr(CodecG711A, data.data(), data.size(), stamp, stamp)); });
        writer->output.wait();
    };
    s_pollers[0]->sync([&]() {
        muxer->addTrack(Factory::getTrackByCodecId(CodecG711A, 8000, 1, 16));
        muxer->addTrackCompleted();
    });
    // 输入首帧后才创建平滑发送及其定时器
    // The paced sender and its timer are created after the first frame is input
    input(s_pollers[0], 0);

    // 第一个线程变更后暂停，等第二个线程变更并重置定时器后才继续
    // Pause the first thread after its change, until the second one has changed it and reset the timer
    atomic<bool> pause { true };
    atomic<int> changed { 0 };
    semaphore paused, resume;
    listener->_on_changed = [&]() {
        ++changed;
        if (pause.exchange(false)) {
            paused.post();
            resume.wait();
        }
    };

    listener->setPoller(s_pollers[1]);
    thread query([&]() { muxer->getOwnerPoller(MediaSource::NullMediaSource()); });
    paused.wait();
    listener->setPoller(s_pollers[2]);
    muxer->getOwnerPoller(MediaSource::NullMediaSource());
    resume.post();
    query.join();
    // 归属线程没有改变时，查询不会重置定时器
    // The timer is not reset by a query if the owner thread is not changed
    muxer->getOwnerPoller(MediaSource::NullMediaSource());
    int count = changed;

    input(s_pollers[2], 20);
    // 没有监听者时，返回最近一次的归属线程
    // The last owner thread is returned if there is no listener
    muxer->setMediaListener(weak_ptr<MediaSourceEvent>());
    expect(muxer->getOwnerPoller(MediaSource::NullMediaSource()) == s_pollers[2], "wrong owner thread without a listener");
    s_pollers[2]->sync([&]() { muxer = nullptr; });
    expect(count == 2, "the owner thread is changed unexpectedly");
    expect(writer->in_last_thread, "the frame is not output in the last owner thread");
}

// 设置监听者后，立即在它的归属线程输入数据；之后监听者变更归属线程，有人查询后也要跟随
// The data is input in the owner thread of the listener as soon as it is set. If the listener changes its owner thread later, follow it after
// anyone has queried it
void testDeviceOwnerPoller() {
    struct Writer : public MediaSinkInterface {
        bool addTrack(const Track::Ptr &) override { return true; }
        bool inputFrame(const Frame::Ptr &) override {
            poller = EventPoller::getCurrentPoller();
            return true;
        }
        EventPoller::Ptr poller;
    };
    auto writer = make_shared<Writer>();
    NoticeCenter::Instance().addListener(writer.get(), Broadcast::kBroadcastCreateMuxer, [&](BroadcastCreateMuxerArgs) { delegate = writer; });
    onceToken token(nullptr, [&]() { NoticeCenter::Instance().delListener(writer.get(), Broadcast::kBroadcastCreateMuxer); });
    Device::Ptr device;
    s_pollers[0]->sync([&]() { device = createDevice("device_owner_poller"); });
    auto listener = make_shared<OwnerListener>(s_pollers[1]);
    for (int i : { 0, 1, 2 }) {
        if (i == 1) {
            device->setMediaListener(listener);
        } else if (i == 2) {
            listener->setPoller(s_pollers[2]);
            device->getOwnerPoller(MediaSource::NullMediaSource());
        }
        inputAudio(device, i * 20);
        // 等待之前的线程执行完，它们可能输入了数据
        // Wait for the previous threads, which may have input the data
        for (auto &poller : s_pollers) {
            poller->sync([]() {});
        }
        expect(writer->poller == s_pollers[i], "the data is not input in the owner thread");
    }
    s_pollers[2]->sync([&]() { device = nullptr; });
}

} // namespace

int main() {
    Logger::Instance().add(make_shared<ConsoleChannel>());
    Logger::Instance().setWriter(make_shared<AsyncLogWriter>());
    EventPollerPool::setPoolSize(3);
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
    run("replace listener", testReplaceListener);
    run("paced sender timer", testPacedSenderTimer);
    run("device owner poller", testDeviceOwnerPoller);
    return failed;
}

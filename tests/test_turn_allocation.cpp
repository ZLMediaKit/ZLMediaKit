/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>
#endif
#include "Common/config.h"
#include "Network/Socket.h"
#include "Poller/EventPoller.h"
#include "Util/NoticeCenter.h"
#include "Util/TimeTicker.h"
#include "../webrtc/IceTransport.hpp"

using namespace std;
using namespace toolkit;
using namespace RTC;
using namespace mediakit;

namespace {
void expect(bool cond, const string &message) {
    if (!cond) {
        throw runtime_error(message);
    }
}

// allocation 存活计时改用 Ticker 后，无法回写绝对时间戳；
// 通过“先等待 elapsedTime() 超过阈值，再看它是否被 reset”来判定保活行为。
constexpr uint64_t kRefreshThresholdMs = 20;

// 端口池至少需要35个端口，多出的3个用于测试修改端口范围
// The port pool requires at least 35 ports, and the other 3 are used to test the change of the range
constexpr uint16_t kPortCount = 38;
uint16_t s_first_port = 0;

// 左闭右开
// The end is exclusive
void setPortRange(uint16_t first, uint16_t end) {
    mINI::Instance()["rtc.port_range"] = to_string(first) + "-" + to_string(end);
    NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);
}

// socket在其所属的poller线程关闭，等待之前释放的socket全部关闭
// A socket is closed in its poller thread, so wait for all the sockets released before to be closed
void waitSocketClosed() {
    EventPollerPool::Instance().for_each([](const TaskExecutor::Ptr &executor) { executor->sync([]() {}); });
}

// 在15000-20000内查找一段空闲的端口作为中继端口，可避开各系统的随机端口范围，以及ZLMediaKit默认的rtp端口范围(30000-35000)。
// 这段端口之后的一个端口由返回的socket独占，同时运行的其他测试进程会因此跳过这一段
// Find a range of free ports within 15000-20000 as the relay ports, to avoid the random ports of all the systems and the default rtp
// ports of ZLMediaKit (30000-35000). The port following the range is exclusively used by the returned socket, so that this range is
// skipped by another process of this test
Socket::Ptr reservePorts() {
    auto poller = EventPollerPool::Instance().getPoller();
    for (uint16_t first = 15000; first + kPortCount < 20000; first += kPortCount + 1) {
        vector<Socket::Ptr> sockets;
        for (int port = first + kPortCount; port >= first; --port) {
            auto socket = Socket::createSocket(poller);
            if (!socket->bindUdpSock(static_cast<uint16_t>(port), SockUtil::get_local_ip(), false)) {
                break;
            }
            sockets.emplace_back(std::move(socket));
        }
        if (sockets.size() == kPortCount + 1u) {
            s_first_port = first;
            auto guard = sockets.front();
            sockets.clear();
            waitSocketClosed();
            return guard;
        }
    }
    throw runtime_error("no free ports for the test");
}

class TestSocketHelper : public SocketHelper {
public:
    explicit TestSocketHelper(const Socket::Ptr &socket) : SocketHelper(socket) {}

    void onRecv(const Buffer::Ptr &) override {}
    void onError(const SockException &) override {}
    void onManager() override {}
};

class TestIceServer : public IceServer {
public:
    explicit TestIceServer(const EventPoller::Ptr &poller)
        : IceServer(nullptr, "testUfrag", "testPassword", poller) {}

    using IceServer::handleAllocateRequest;
    using IceServer::handleRefreshRequest;

    void sendSocketData(const Buffer::Ptr &buf, const Pair::Ptr &, bool = true) override {
        auto packet = StunPacket::parse(reinterpret_cast<const uint8_t *>(buf->data()), buf->size());
        expect(packet != nullptr, "handler must send a serialized STUN response");
        _responses.emplace_back(std::move(packet));
    }

    void seedAllocation(const Pair::Ptr &pair, const string &transaction_id) {
        sockaddr_storage peer_addr;
        pair->get_peer_addr(peer_addr);
        auto socket = Socket::createSocket(getPoller());
        expect(socket->bindUdpSock(0, "127.0.0.1"), "test relay socket should bind locally");
        auto relay_socket = make_shared<TestSocketHelper>(std::move(socket));
        auto relay_pair = make_shared<Pair>(relay_socket);
        _relayed_pairs.emplace(peer_addr, make_pair(shared_ptr<uint16_t>(), relay_pair));
        _allocation_transaction_id = transaction_id;
        // 标记为“刚刚活动”，后续若未被 reset 则 elapsedTime() 会持续增长
        _allocation_ticker.resetTime();
    }

    const StunPacket::Ptr &response() const {
        expect(_responses.size() == 1, "handler must send exactly one response");
        return _responses.front();
    }
    const string &allocationTransactionId() const { return _allocation_transaction_id; }
    uint64_t allocationElapsedTime() const { return _allocation_ticker.elapsedTime(); }
    // 等待存活计时超过阈值，之后只要没有被 reset 就一直超过
    // Wait for the elapsed time to exceed the threshold. It stays so unless it is reset
    void waitIdle() const {
        while (allocationElapsedTime() <= kRefreshThresholdMs) {
            this_thread::sleep_for(chrono::milliseconds(1));
        }
    }
    size_t allocationCount() const { return _relayed_pairs.size(); }
    SocketHelper::Ptr relaySocket(const Pair::Ptr &pair) const {
        auto peer_addr = SockUtil::make_sockaddr(pair->get_peer_ip().data(), pair->get_peer_port());
        auto it = _relayed_pairs.find(peer_addr);
        return it == _relayed_pairs.end() ? nullptr : it->second.second->_socket;
    }

private:
    vector<StunPacket::Ptr> _responses;
};

IceTransport::Pair::Ptr makePair(const EventPoller::Ptr &poller, const string &ip, uint16_t port) {
    auto socket = make_shared<TestSocketHelper>(Socket::createSocket(poller));
    return make_shared<IceTransport::Pair>(socket, ip, port);
}

StunPacket::Ptr makeRequest(StunPacket::Method method, const char *transaction_id, int lifetime = -1) {
    auto packet = make_shared<StunPacket>(StunPacket::Class::REQUEST, method, transaction_id);
    if (lifetime >= 0) {
        auto attr = make_shared<StunAttrLifeTime>();
        attr->setLifetime(static_cast<uint32_t>(lifetime));
        packet->addAttribute(std::move(attr));
    }
    return packet;
}

void expectResponse(const StunPacket::Ptr &response, StunPacket::Class klass,
                    StunPacket::Method method, StunAttrErrorCode::Code error = StunAttrErrorCode::Code::Invalid) {
    expect(response->getClass() == klass, "unexpected STUN response class");
    expect(response->getMethod() == method, "unexpected STUN response method");
    expect(response->getErrorCode() == error, "unexpected STUN error code");
}

void testAllocateHandlers() {
    waitSocketClosed();
    auto poller = EventPollerPool::Instance().getPoller();
    auto server = make_shared<TestIceServer>(poller);
    auto owner = makePair(poller, "127.0.0.1", 40000);
    const string original_id = "allocate0001";

    server->handleAllocateRequest(makeRequest(StunPacket::Method::ALLOCATE, original_id.c_str()), owner);
    expectResponse(server->response(), StunPacket::Class::SUCCESS_RESPONSE, StunPacket::Method::ALLOCATE);
    expect(server->allocationCount() == 1, "first Allocate should create one relay allocation");
    expect(server->allocationTransactionId() == original_id,
           "successful first Allocate should record its transaction ID");
    auto original_socket = server->relaySocket(owner);

    auto retransmission = make_shared<TestIceServer>(poller);
    retransmission->seedAllocation(owner, original_id);
    auto seeded_socket = retransmission->relaySocket(owner);
    retransmission->waitIdle();
    retransmission->handleAllocateRequest(makeRequest(StunPacket::Method::ALLOCATE, original_id.c_str()), owner);
    expectResponse(retransmission->response(), StunPacket::Class::SUCCESS_RESPONSE, StunPacket::Method::ALLOCATE);
    expect(retransmission->relaySocket(owner) == seeded_socket,
           "Allocate retransmission should reuse the existing relay socket");
    expect(retransmission->allocationElapsedTime() > kRefreshThresholdMs,
           "Allocate retransmission must not refresh allocation lifetime");

    auto mismatch = make_shared<TestIceServer>(poller);
    mismatch->seedAllocation(owner, original_id);
    mismatch->waitIdle();
    mismatch->handleAllocateRequest(makeRequest(StunPacket::Method::ALLOCATE, "allocate0002"), owner);
    expectResponse(mismatch->response(), StunPacket::Class::ERROR_RESPONSE, StunPacket::Method::ALLOCATE,
                   StunAttrErrorCode::Code::AllocationMismatch);
    expect(mismatch->allocationCount() == 1 && mismatch->relaySocket(owner) != nullptr,
           "mismatched Allocate must preserve the allocation");
    expect(mismatch->allocationElapsedTime() > kRefreshThresholdMs && mismatch->allocationTransactionId() == original_id,
           "mismatched Allocate must preserve lifetime and transaction ID");
    expect(original_socket != nullptr, "first Allocate should expose a live relay socket");
}

void testRefreshHandlers() {
    auto poller = EventPollerPool::Instance().getPoller();
    auto owner = makePair(poller, "127.0.0.1", 40001);
    auto other = makePair(poller, "127.0.0.1", 40002);
    const string allocation_id = "allocate0003";

    for (int lifetime : {600, 0}) {
        auto server = make_shared<TestIceServer>(poller);
        server->seedAllocation(owner, allocation_id);
        server->waitIdle();
        server->handleRefreshRequest(makeRequest(StunPacket::Method::REFRESH,
                                                 lifetime ? "refresh00001" : "refresh00002", lifetime), other);
        expectResponse(server->response(), StunPacket::Class::ERROR_RESPONSE, StunPacket::Method::REFRESH,
                       StunAttrErrorCode::Code::AllocationMismatch);
        expect(server->allocationCount() == 1, "non-owner Refresh must not release the allocation");
        expect(server->allocationElapsedTime() > kRefreshThresholdMs,
               "non-owner Refresh must not refresh allocation lifetime");
    }

    auto refresh = make_shared<TestIceServer>(poller);
    refresh->seedAllocation(owner, allocation_id);
    refresh->waitIdle();
    Ticker since_refresh;
    refresh->handleRefreshRequest(makeRequest(StunPacket::Method::REFRESH, "refresh00003", 600), owner);
    expectResponse(refresh->response(), StunPacket::Class::SUCCESS_RESPONSE, StunPacket::Method::REFRESH);
    // 存活计时在since_refresh之后被reset，所以不会比它大，与机器快慢无关
    // The elapsed time is reset after since_refresh starts, so it can not be greater, no matter how slow the machine is
    auto elapsed = refresh->allocationElapsedTime();
    expect(elapsed <= since_refresh.elapsedTime(), "owner Refresh should update allocation lifetime");
    expect(refresh->allocationCount() == 1, "owner Refresh should preserve the allocation");

    auto remove = make_shared<TestIceServer>(poller);
    remove->seedAllocation(owner, allocation_id);
    remove->handleRefreshRequest(makeRequest(StunPacket::Method::REFRESH, "refresh00004", 0), owner);
    expectResponse(remove->response(), StunPacket::Class::SUCCESS_RESPONSE, StunPacket::Method::REFRESH);
    expect(remove->allocationCount() == 0, "owner zero-lifetime Refresh should release the allocation");
    expect(remove->allocationTransactionId().empty(),
           "owner zero-lifetime Refresh should clear the Allocate transaction ID");
}

void testAllocateCapacityFailure() {
    // 之前释放的端口已归还，但socket关闭后才能再次绑定
    // The ports released before have been returned, but they can not be bound again until the sockets are closed
    waitSocketClosed();
    auto poller = EventPollerPool::Instance().getPoller();
    vector<TestIceServer::Ptr> allocations;
    for (uint16_t index = 0; index < kPortCount; ++index) {
        auto server = make_shared<TestIceServer>(poller);
        auto pair = makePair(poller, "127.0.0.1", static_cast<uint16_t>(41000 + index));
        server->handleAllocateRequest(makeRequest(StunPacket::Method::ALLOCATE, "fillport0001"), pair);
        expect(server->hasAllocation(), "test setup should consume every configured relay port");
        allocations.emplace_back(std::move(server));
    }

    auto server = make_shared<TestIceServer>(poller);
    auto pair = makePair(poller, "127.0.0.1", 42000);
    server->handleAllocateRequest(makeRequest(StunPacket::Method::ALLOCATE, "allocate0004"), pair);
    expectResponse(server->response(), StunPacket::Class::ERROR_RESPONSE, StunPacket::Method::ALLOCATE,
                   StunAttrErrorCode::Code::InsuficientCapacity);
    expect(!server->hasAllocation(), "capacity failure must not create an allocation");
    expect(server->allocationTransactionId().empty(), "capacity failure must not record a transaction ID");
}

// 中继端口绑定失败时不能登记，应回复508
// A relay port that can not be bound must not be registered, and 508 is replied
void expectBindFailure(const EventPoller::Ptr &poller, uint16_t peer_port) {
    auto server = make_shared<TestIceServer>(poller);
    auto pair = makePair(poller, "127.0.0.1", peer_port);
    server->handleAllocateRequest(makeRequest(StunPacket::Method::ALLOCATE, "allocate0005"), pair);
    expectResponse(server->response(), StunPacket::Class::ERROR_RESPONSE, StunPacket::Method::ALLOCATE,
                   StunAttrErrorCode::Code::InsuficientCapacity);
    expect(!server->hasAllocation(), "bind failure must not create an allocation");
    expect(server->allocationTransactionId().empty(), "bind failure must not record a transaction ID");
}

#if !defined(_WIN32)
// 文件描述符耗尽时应回复508。必须是第一次分配，此时才初始化端口池，linux取随机数需要打开文件，失败时不能抛异常，否则不会回复客户端
// The response must be 508 if the file descriptors are used up. It must be the first allocation, because the pool of ports is initialized
// then. A file has to be opened there to get a random number on linux. It must not throw on failure, otherwise the client gets no response
void testAllocateWithoutFreeFd() {
    auto poller = EventPollerPool::Instance().getPoller();
    auto server = make_shared<TestIceServer>(poller);
    auto pair = makePair(poller, "127.0.0.1", 39999);
    auto request = makeRequest(StunPacket::Method::ALLOCATE, "allocate0000");

    // 将上限设为最小的可用文件描述符，已打开的不受影响
    // Set the limit to the lowest available file descriptor, those already open are not affected
    int fd = ::open("/dev/null", O_RDONLY);
    ::close(fd);
    struct rlimit limit;
    getrlimit(RLIMIT_NOFILE, &limit);
    auto old_limit = limit;
    limit.rlim_cur = fd;
    setrlimit(RLIMIT_NOFILE, &limit);
    string error;
    try {
        server->handleAllocateRequest(request, pair);
    } catch (const exception &ex) {
        error = ex.what();
    }
    setrlimit(RLIMIT_NOFILE, &old_limit);

    expect(error.empty(), "Allocate must not throw without a free file descriptor: " + error);
    expectResponse(server->response(), StunPacket::Class::ERROR_RESPONSE, StunPacket::Method::ALLOCATE,
                   StunAttrErrorCode::Code::InsuficientCapacity);
    expect(!server->hasAllocation(), "Allocate without a free file descriptor must not create an allocation");
}
#endif

void testAllocateInvalidLocalIp() {
    // 192.0.2.1为文档专用地址，不会是本机地址
    // 192.0.2.1 is reserved for documentation, so it is never a local address
    mINI::Instance()["rtc.externIP"] = "192.0.2.1";
    NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);
    expectBindFailure(EventPollerPool::Instance().getPoller(), 43000);
    mINI::Instance()["rtc.externIP"] = "";
    NOTICE_EMIT(BroadcastReloadConfigArgs, Broadcast::kBroadcastReloadConfig);
}

// 占用者与中继绑定的地址相同，且没有开启端口复用，所以各系统都会绑定失败；windows的依据是微软文档中同一用户的绑定结果表
// The occupied ports are bound to the same address as the relay without port reuse, so binding fails on all the systems. For windows, it
// is specified by the table of the bind calls made under the same user account in
// https://learn.microsoft.com/en-us/windows/win32/winsock/using-so-reuseaddr-and-so-exclusiveaddruse
void testAllocateOccupiedPort() {
    waitSocketClosed();
    auto poller = EventPollerPool::Instance().getPoller();
    set<uint16_t> free_ports;
    for (uint16_t index = 0; index < kPortCount; ++index) {
        free_ports.emplace(static_cast<uint16_t>(s_first_port + index));
    }
    // 只留下3个空闲端口
    // Leave only 3 free ports
    vector<TestIceServer::Ptr> allocations;
    while (free_ports.size() > 3) {
        auto server = make_shared<TestIceServer>(poller);
        auto pair = makePair(poller, "127.0.0.1", static_cast<uint16_t>(44000 + free_ports.size()));
        server->handleAllocateRequest(makeRequest(StunPacket::Method::ALLOCATE, "fillport0002"), pair);
        expect(server->hasAllocation() && free_ports.erase(server->relaySocket(pair)->get_local_port()) == 1,
               "test setup should allocate a free relay port");
        allocations.emplace_back(std::move(server));
    }

    // 占用其中2个，应更换端口重试，使用剩下的1个
    // Occupy two of them, and it should try the other ones until it takes the last one
    vector<Socket::Ptr> occupied;
    auto occupy = [&](uint16_t port) {
        auto socket = Socket::createSocket(poller);
        waitSocketClosed();
        expect(socket->bindUdpSock(port, SockUtil::get_local_ip(), false), "test socket should bind the free relay port");
        occupied.emplace_back(std::move(socket));
    };
    auto last_port = *free_ports.rbegin();
    for (auto port : free_ports) {
        if (port != last_port) {
            occupy(port);
        }
    }
    auto pair = makePair(poller, "127.0.0.1", 45000);
    // 端口的顺序是随机的，多次分配才能保证先遇到被占用的端口。重试时不会又取到试过的端口，所以每次都应成功
    // The order of the ports is random, so allocate many times to meet the occupied ones first. The ports tried are not taken again, so it
    // must always succeed
    for (int i = 0; i < 50; ++i) {
        waitSocketClosed();
        auto server = make_shared<TestIceServer>(poller);
        server->handleAllocateRequest(makeRequest(StunPacket::Method::ALLOCATE, "allocate0006"), pair);
        expectResponse(server->response(), StunPacket::Class::SUCCESS_RESPONSE, StunPacket::Method::ALLOCATE);
        expect(server->relaySocket(pair) && server->relaySocket(pair)->get_local_port() == last_port,
               "Allocate should skip the occupied relay ports");
    }

    // 全部被占用
    // All of them are occupied
    occupy(last_port);
    expectBindFailure(poller, 45001);

    // 尝试过的端口必须归还，不再被占用后可以继续分配
    // The ports tried must be returned, and they can be allocated once they are no longer occupied
    occupied.clear();
    waitSocketClosed();
    for (uint16_t index = 0; index < 3; ++index) {
        auto server = make_shared<TestIceServer>(poller);
        auto new_pair = makePair(poller, "127.0.0.1", static_cast<uint16_t>(45002 + index));
        server->handleAllocateRequest(makeRequest(StunPacket::Method::ALLOCATE, "allocate0007"), new_pair);
        expect(server->hasAllocation(), "the ports tried should be returned to the pool");
        allocations.emplace_back(std::move(server));
    }
}

// 修改端口范围后，应能分配新范围内的所有端口，且不会重复分配，也不会分配范围外的端口
// After the range is changed, all the ports of the new range must be available. None of them may be allocated twice, nor any port outside
// of it
void testChangePortRange() {
    auto poller = EventPollerPool::Instance().getPoller();
    vector<TestIceServer::Ptr> allocations;
    uint16_t peer_port = 45100;
    // 分配count个端口后，不再有空闲端口，此时同样回复508
    // No port is free any more after count ports are allocated, and 508 is replied then as well
    auto allocateAll = [&](uint16_t count) {
        waitSocketClosed();
        set<uint16_t> ports;
        for (uint16_t index = 0; index < count; ++index) {
            auto server = make_shared<TestIceServer>(poller);
            auto pair = makePair(poller, "127.0.0.1", ++peer_port);
            server->handleAllocateRequest(makeRequest(StunPacket::Method::ALLOCATE, "allocate0008"), pair);
            expect(server->hasAllocation(), "every port of the range should be allocated");
            ports.emplace(server->relaySocket(pair)->get_local_port());
            allocations.emplace_back(std::move(server));
        }
        expect(ports.size() == count, "a port should not be allocated twice");
        expectBindFailure(poller, ++peer_port);
    };
    auto first = s_first_port;
    auto end = static_cast<uint16_t>(s_first_port + kPortCount);

    // 端口都空闲时，先向后扩大，再向两边扩大；第一次分配时才会初始化端口池
    // Extend the range at its end, and then on both sides, while all the ports are free. The pool is not initialized until the first
    // allocation
    make_shared<TestIceServer>(poller)->handleAllocateRequest(makeRequest(StunPacket::Method::ALLOCATE, "allocate0009"),
                                                              makePair(poller, "127.0.0.1", ++peer_port));
    setPortRange(static_cast<uint16_t>(first + 1), static_cast<uint16_t>(end - 1));
    setPortRange(first, end);
    allocateAll(kPortCount);

    // 端口都被占用时，缩小范围，释放后只能分配新范围内的端口
    // Reduce the range while all the ports are in use. Only those of the new range can be allocated after they are released
    setPortRange(first, static_cast<uint16_t>(end - 2));
    allocations.clear();
    allocateAll(kPortCount - 2);

    // 再次扩大时，只增加未被占用的端口，包括之前移出范围的端口
    // Only the ports which are not in use are added if it is extended again, including those which were removed from it before
    setPortRange(first, end);
    allocateAll(2);

    // 端口都被占用时，缩小再扩大范围，释放后每个端口只能归还一次
    // Reduce and extend the range while all the ports are in use. Each of them must be returned only once after they are released
    setPortRange(first, static_cast<uint16_t>(end - 2));
    setPortRange(first, end);
    expectBindFailure(poller, ++peer_port);
    allocations.clear();
    allocateAll(kPortCount);

    // 端口都空闲时，两端各缩小1个端口，移出范围的端口虽然空闲，也不能再分配
    // Reduce the range by one port on both sides while all the ports are free. The ports removed from it are free, but they must not be
    // allocated any more
    allocations.clear();
    setPortRange(static_cast<uint16_t>(first + 1), static_cast<uint16_t>(end - 1));
    allocateAll(kPortCount - 2);
    setPortRange(first, end);
}

// 刚归还的端口不能马上再使用，至少要先使用其他四分之三的端口。UdpServer关闭会话后的3秒内会丢弃来自同一地址的数据，包括经该端口转发的数据
// A port which was just returned must not be used again until three quarters of the other ones are used. UdpServer drops the data from the
// address of a session for 3 seconds after it is closed, including the data relayed by that port
void testReusePort() {
    auto poller = EventPollerPool::Instance().getPoller();
    auto pair = makePair(poller, "127.0.0.1", 45300);
    deque<uint16_t> last_ports;
    for (int i = 0; i < 100; ++i) {
        waitSocketClosed();
        auto server = make_shared<TestIceServer>(poller);
        server->handleAllocateRequest(makeRequest(StunPacket::Method::ALLOCATE, "allocate0011"), pair);
        expect(server->hasAllocation(), "a free relay port should be allocated");
        auto port = server->relaySocket(pair)->get_local_port();
        expect(find(last_ports.begin(), last_ports.end(), port) == last_ports.end(), "a relay port should not be used again soon");
        last_ports.emplace_back(port);
        if (last_ports.size() > kPortCount * 3 / 4) {
            last_ports.pop_front();
        }
    }

    // 端口池初始化后，第一个端口也是随机的
    // The first port is random as well after the pool is initialized
    bool random = false;
    for (int i = 0; i < 20; ++i) {
        setPortRange(s_first_port, static_cast<uint16_t>(s_first_port + kPortCount - 1));
        setPortRange(s_first_port, static_cast<uint16_t>(s_first_port + kPortCount));
        waitSocketClosed();
        auto server = make_shared<TestIceServer>(poller);
        server->handleAllocateRequest(makeRequest(StunPacket::Method::ALLOCATE, "allocate0012"), pair);
        expect(server->hasAllocation(), "a free relay port should be allocated");
        random = random || server->relaySocket(pair)->get_local_port() > s_first_port + kPortCount / 4;
    }
    expect(random, "the order of the relay ports should be random");
}

// 部分端口被占用时，多轮分配与释放之后，失败的比例不能上升。绑定失败的端口马上归还，如果严格按归还的顺序分配，它们会聚集在一起
// If some of the ports are occupied, the rate of failure must not rise after rounds of allocating and releasing. A port is returned at once
// if binding it fails, so the occupied ones would gather if the ports were allocated strictly in the order in which they are returned
void testFailureRateWithOccupiedPorts() {
    waitSocketClosed();
    auto poller = EventPollerPool::Instance().getPoller();
    vector<Socket::Ptr> occupied;
    for (uint16_t index = 0; index < 14; ++index) {
        occupied.emplace_back(Socket::createSocket(poller));
        expect(occupied.back()->bindUdpSock(static_cast<uint16_t>(s_first_port + index), SockUtil::get_local_ip(), false),
               "test socket should bind the free relay port");
    }
    int failed = 0;
    for (int round = 0; round < 60; ++round) {
        vector<TestIceServer::Ptr> allocations;
        for (uint16_t index = 0; index < 10; ++index) {
            auto server = make_shared<TestIceServer>(poller);
            auto pair = makePair(poller, "127.0.0.1", static_cast<uint16_t>(45200 + index));
            server->handleAllocateRequest(makeRequest(StunPacket::Method::ALLOCATE, "allocate0010"), pair);
            // 前10轮不统计，此时被占用的端口可能还没有聚集
            // The first 10 rounds do not count, because the occupied ports may not have gathered yet
            failed += round >= 10 && !server->hasAllocation();
            allocations.emplace_back(std::move(server));
        }
        allocations.clear();
        waitSocketClosed();
    }
    // 平均为7%(模拟100万次，最高10.6%)，与完全随机分配时相同；严格按归还的顺序分配时为20%
    // It is 7% on average (10.6% at most in 1000000 simulations), the same as if the ports are allocated at random, and 20% strictly in the
    // order of returning
    expect(failed < 500 * 15 / 100, "too many failures with some ports occupied: " + to_string(failed) + "/500");
}
} // namespace

int main() {
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
    // 只用一个poller线程，否则每次等待socket关闭都要等待所有线程，机器繁忙时很慢
    // Use only one poller thread, otherwise waiting for the sockets to be closed waits for all the threads each time, which is slow on a busy
    // machine
    EventPollerPool::setPoolSize(1);
    try {
        auto guard = reservePorts();
        setPortRange(static_cast<uint16_t>(s_first_port + 1), static_cast<uint16_t>(s_first_port + kPortCount - 2));

#if !defined(_WIN32)
        testAllocateWithoutFreeFd();
#endif
        testChangePortRange();
        testAllocateHandlers();
        testRefreshHandlers();
        testAllocateCapacityFailure();
        testAllocateInvalidLocalIp();
        testAllocateOccupiedPort();
        testReusePort();
        testFailureRateWithOccupiedPorts();
        cout << "test_turn_allocation passed" << endl;
        return 0;
    } catch (const exception &ex) {
        cerr << "test_turn_allocation failed: " << ex.what() << endl;
        return EXIT_FAILURE;
    }
}

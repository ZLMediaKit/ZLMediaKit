/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// mk_rtp_server_create系列接口回归用例，只使用C API
// 覆盖: 启动失败时返回NULL，不能把C++异常抛给C调用者；multiplex为1时一个端口按ssrc接收多个流，为0时一个端口一个流且端口不与其他服务器共用。
// Regression test for mk_rtp_server_create and its variants, only the C API is used.
// If the start fails, NULL is returned and no C++ exception is thrown to the C caller. If multiplex is 1, a port receives multiple streams by ssrc;
// if it is 0, a port receives one stream and is not shared with another server.

#include <chrono>
#include <functional>
#include <iostream>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>

#include "mk_mediakit.h"

// windows下设置了SO_REUSEADDR的socket可以绑定被占用的端口，无法用占用端口的方式让启动失败
// On windows a socket with SO_REUSEADDR can be bound to an occupied port, so the start can not be made to fail by occupying the port
#if defined(ENABLE_RTPPROXY) && !defined(_WIN32)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace std;

namespace {

static constexpr auto kLocalIP = "127.0.0.1";
static constexpr auto kVhost = "__defaultVhost__";
static constexpr auto kApp = "rtp";

mutex s_mtx;
// 收到首个rtp包的流
// The streams whose first rtp packet is received
set<string> s_streams;

void API_CALL onPublish(const mk_media_info url_info, const mk_publish_auth_invoker, const mk_sock_info) {
    lock_guard<mutex> lck(s_mtx);
    s_streams.emplace(string(mk_media_info_get_vhost(url_info)) + "/" + mk_media_info_get_app(url_info) + "/" + mk_media_info_get_stream(url_info));
}

struct sockaddr_in makeAddr(uint16_t port) {
    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = inet_addr(kLocalIP);
    return addr;
}

// 绑定了随机端口的udp客户端，未设置端口复用
// A udp client bound to a random port, the port is not reused
class UdpClient {
public:
    UdpClient() {
        auto addr = makeAddr(0);
        socklen_t len = sizeof(addr);
        _fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (::bind(_fd, (struct sockaddr *)&addr, len) || getsockname(_fd, (struct sockaddr *)&addr, &len)) {
            throw runtime_error("create the udp client failed");
        }
        _port = ntohs(addr.sin_port);
    }
    ~UdpClient() { close(_fd); }

    uint16_t port() const { return _port; }

    void sendRtp(uint16_t port, uint8_t ssrc) const {
        // G711A，160字节
        // G711A, 160 bytes
        string rtp("\x80\x08\x00\x01\x00\x00\x00\x01\x00\x00\x00", 11);
        rtp += (char)ssrc + string(160, '\x55');
        auto addr = makeAddr(port);
        sendto(_fd, rtp.data(), rtp.size(), 0, (struct sockaddr *)&addr, sizeof(addr));
    }

private:
    int _fd;
    uint16_t _port;
};

void expect(bool cond, const string &message) {
    if (!cond) {
        throw runtime_error(message);
    }
}

void testStartFailure() {
    UdpClient busy;
    expect(!mk_rtp_server_create(busy.port(), 0, "failed"), "mk_rtp_server_create should return NULL");
    expect(!mk_rtp_server_create2(busy.port(), 0, kVhost, kApp, "failed"), "mk_rtp_server_create2 should return NULL");
    expect(!mk_rtp_server_create3(busy.port(), 0, kVhost, kApp, "failed", 0), "mk_rtp_server_create3 should return NULL");
    expect(!mk_rtp_server_create3(busy.port(), 0, kVhost, kApp, "failed", 1), "mk_rtp_server_create3(multiplex) should return NULL");
}

// 随机端口可能正被其他程序占用，此时换一个
// The random port may be in use by another program, try another one in this case
mk_rtp_server createServer(const function<mk_rtp_server()> &create) {
    for (int i = 0; i < 100; ++i) {
        if (auto server = create()) {
            return server;
        }
    }
    throw runtime_error("start the rtp server failed");
}

void testPortNotShared() {
    auto server = createServer([]() { return mk_rtp_server_create3(0, 0, kVhost, kApp, "single", 0); });
    auto other = mk_rtp_server_create3(mk_rtp_server_port(server), 0, kVhost, kApp, "other", 0);
    expect(!other, "the port of a server without multiplexing should not be shared");
    mk_rtp_server_release(server);
}

// 启动服务器后用两个客户端各发一个ssrc，返回产生的流
// Start a server, send two ssrc by two clients and return the streams created
set<string> receiveStreams(const function<mk_rtp_server()> &create, size_t expected) {
    {
        lock_guard<mutex> lck(s_mtx);
        s_streams.clear();
    }
    auto server = createServer(create);
    auto port = mk_rtp_server_port(server);

    UdpClient client0, client1;
    set<string> streams;
    for (int i = 0; i < 1000 && streams.size() < expected; ++i) {
        client0.sendRtp(port, 1);
        client1.sendRtp(port, 2);
        this_thread::sleep_for(chrono::milliseconds(10));
        lock_guard<mutex> lck(s_mtx);
        streams = s_streams;
    }
    mk_rtp_server_release(server);
    return streams;
}

void test() {
    // 异步写日志，多个线程会同时写日志，默认的同步写入不是线程安全的
    // It writes the logs asynchronously. They are written by several threads at the same time, which is not thread safe by default
    mk_env_init2(0, 0, 0, nullptr, 0, 0, nullptr, 0, nullptr, nullptr);
    // 避开系统为对外连接分配的随机端口
    // Avoid the random ports that the system allocates for outgoing connections
    mk_set_option("rtp_proxy.port_range", "20000-20200");
    mk_set_option("general.listen_ip", kLocalIP);
    mk_events events = {};
    events.on_mk_media_publish = onPublish;
    mk_events_listen(&events);

    testStartFailure();
    testPortNotShared();

    const set<string> single = { "__defaultVhost__/rtp/single" };
    expect(receiveStreams([]() { return mk_rtp_server_create(0, 0, "single"); }, 1) == single, "mk_rtp_server_create should create the specified stream");
    expect(receiveStreams([]() { return mk_rtp_server_create2(0, 0, kVhost, kApp, "single"); }, 1) == single, "mk_rtp_server_create2 should create the specified stream");
    expect(receiveStreams([]() { return mk_rtp_server_create3(0, 0, kVhost, kApp, "single", 0); }, 1) == single, "mk_rtp_server_create3 should create the specified stream");
    expect(receiveStreams([]() { return mk_rtp_server_create3(0, 0, kVhost, kApp, "single", 1); }, 2)
               == set<string>({ "__defaultVhost__/rtp/00000001", "__defaultVhost__/rtp/00000002" }),
           "mk_rtp_server_create3(multiplex) should create a stream for each ssrc");

    mk_events_listen(nullptr);
}

} // namespace
#endif // defined(ENABLE_RTPPROXY) && !defined(_WIN32)

int main() {
#if defined(ENABLE_RTPPROXY) && !defined(_WIN32)
    try {
        test();
    } catch (const std::exception &ex) {
        std::cerr << "test_rtp_server_c_api failed: " << ex.what() << std::endl;
        return 1;
    }
#endif // defined(ENABLE_RTPPROXY) && !defined(_WIN32)
    std::cout << "test_rtp_server_c_api passed" << std::endl;
    return 0;
}

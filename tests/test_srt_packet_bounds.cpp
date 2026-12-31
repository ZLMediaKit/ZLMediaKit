/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// SRT 短包路由与包头静态访问器边界回归测试
// Regression tests for SRT short-packet routing (querySrtTransport) and static header accessors.

#include <cstdint>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "Poller/EventPoller.h"
#include "../srt/Common.hpp"
#include "../srt/Packet.hpp"
#include "../srt/SrtTransport.hpp"

namespace SRT {
extern SrtTransport::Ptr querySrtTransport(uint8_t *data, size_t size, const toolkit::EventPoller::Ptr &poller);
}

using namespace std;
using namespace toolkit;
using namespace SRT;

namespace {

void expect(bool cond, const string &message) {
    if (!cond) {
        throw runtime_error(message);
    }
}

vector<uint8_t> makeHandshakePacket(uint32_t handshake_type, uint32_t syn_cookie, uint32_t dst_socket_id) {
    vector<uint8_t> buf(ControlPacket::HEADER_SIZE + HandshakePacket::HS_CONTENT_MIN_SIZE, 0);
    // Control packet (F=1), control_type = HANDSHAKE (0x0000)
    buf[0] = 0x80;
    buf[1] = 0x00;
    storeUint32(buf.data() + 12, dst_socket_id);
    storeUint32(buf.data() + ControlPacket::HEADER_SIZE + 5 * 4, handshake_type);
    storeUint32(buf.data() + ControlPacket::HEADER_SIZE + 7 * 4, syn_cookie);
    return buf;
}

void testShortPacketHeaderAccessors() {
    // Null pointer must be rejected by every static accessor
    expect(!DataPacket::isDataPacket(nullptr, 16), "null buffer must not be a data packet");
    expect(DataPacket::getSocketID(nullptr, 16) == 0, "null buffer data socket id must be 0");
    expect(!ControlPacket::isControlPacket(nullptr, 16), "null buffer must not be a control packet");
    expect(ControlPacket::getControlType(nullptr, 16) == 0, "null buffer control type must be 0");
    expect(ControlPacket::getSubType(nullptr, 16) == 0, "null buffer control subtype must be 0");
    expect(ControlPacket::getSocketID(nullptr, 16) == 0, "null buffer control socket id must be 0");
    expect(!HandshakePacket::isHandshakePacket(nullptr, 64), "null buffer must not be a handshake packet");
    expect(HandshakePacket::getHandshakeType(nullptr, 64) == 0, "null buffer handshake type must be 0");
    expect(HandshakePacket::getSynCookie(nullptr, 64) == 0, "null buffer syn cookie must be 0");

    // Truncated packet lengths (< 16 bytes) must never read out of bounds
    for (size_t len = 0; len < ControlPacket::HEADER_SIZE; ++len) {
        vector<uint8_t> data_buf(len, 0x00);
        vector<uint8_t> ctrl_buf(len, 0x80);
        uint8_t *dp = len ? data_buf.data() : nullptr;
        uint8_t *cp = len ? ctrl_buf.data() : nullptr;

        expect(!DataPacket::isDataPacket(dp, len), "short data buffer must fail isDataPacket");
        expect(DataPacket::getSocketID(dp, len) == 0, "short data buffer must return 0 socket id");
        expect(!ControlPacket::isControlPacket(cp, len), "short control buffer must fail isControlPacket");
        expect(ControlPacket::getSocketID(cp, len) == 0, "short control buffer must return 0 socket id");
        if (len < 2) {
            expect(ControlPacket::getControlType(cp, len) == 0, "short control buffer (<2) must return 0 type");
        }
        if (len < 4) {
            expect(ControlPacket::getSubType(cp, len) == 0, "short control buffer (<4) must return 0 subtype");
        }
    }

    // Truncated handshake buffers (< 64 bytes) must never read out of bounds
    for (size_t len = 0; len < ControlPacket::HEADER_SIZE + HandshakePacket::HS_CONTENT_MIN_SIZE; ++len) {
        vector<uint8_t> hs_buf(len, 0x00);
        if (len > 0) {
            hs_buf[0] = 0x80;
        }
        uint8_t *hp = len ? hs_buf.data() : nullptr;
        expect(!HandshakePacket::isHandshakePacket(hp, len), "short handshake buffer must fail isHandshakePacket");
        expect(HandshakePacket::getHandshakeType(hp, len) == 0, "short handshake buffer must return 0 type");
        expect(HandshakePacket::getSynCookie(hp, len) == 0, "short handshake buffer must return 0 syn_cookie");
    }

    // Positive boundary: exact minimum-size packets parse expected fields
    {
        vector<uint8_t> data_pkt(DataPacket::HEADER_SIZE, 0);
        storeUint32(data_pkt.data() + 12, 0x12345678u);
        expect(DataPacket::isDataPacket(data_pkt.data(), data_pkt.size()), "16-byte data packet must be accepted");
        expect(DataPacket::getSocketID(data_pkt.data(), data_pkt.size()) == 0x12345678u,
               "data packet socket id must match");

        vector<uint8_t> ctrl_pkt(ControlPacket::HEADER_SIZE, 0);
        ctrl_pkt[0] = 0x80;
        ctrl_pkt[1] = ControlPacket::KEEPALIVE;
        ctrl_pkt[2] = 0x00;
        ctrl_pkt[3] = 0x03;
        storeUint32(ctrl_pkt.data() + 12, 0x89abcdefu);
        expect(ControlPacket::isControlPacket(ctrl_pkt.data(), ctrl_pkt.size()),
               "16-byte control packet must be accepted");
        expect(ControlPacket::getControlType(ctrl_pkt.data(), ctrl_pkt.size()) == ControlPacket::KEEPALIVE,
               "control type must match");
        expect(ControlPacket::getSubType(ctrl_pkt.data(), ctrl_pkt.size()) == 3, "control subtype must match");
        expect(ControlPacket::getSocketID(ctrl_pkt.data(), ctrl_pkt.size()) == 0x89abcdefu,
               "control socket id must match");

        auto hs_pkt = makeHandshakePacket(HandshakePacket::HS_TYPE_CONCLUSION, 0xdeadbeefu, 0x11223344u);
        expect(HandshakePacket::isHandshakePacket(hs_pkt.data(), hs_pkt.size()),
               "64-byte handshake packet must be accepted");
        expect(HandshakePacket::getHandshakeType(hs_pkt.data(), hs_pkt.size()) == HandshakePacket::HS_TYPE_CONCLUSION,
               "handshake type must match");
        expect(HandshakePacket::getSynCookie(hs_pkt.data(), hs_pkt.size()) == 0xdeadbeefu,
               "handshake syn_cookie must match");
    }
}

void testQuerySrtTransportShortPackets() {
    // Exact-size heap allocations for every length 1..15 catch any 1-byte over-read under ASan
    for (size_t len = 1; len < ControlPacket::HEADER_SIZE; ++len) {
        vector<uint8_t> data_buf(len, 0x00);
        vector<uint8_t> ctrl_buf(len, 0x80);

        expect(querySrtTransport(data_buf.data(), len, nullptr) == nullptr,
               "short data-like UDP packet must not read out of bounds");
        expect(querySrtTransport(ctrl_buf.data(), len, nullptr) == nullptr,
               "short control-like UDP packet must not read out of bounds");
    }

    expect(querySrtTransport(nullptr, 0, nullptr) == nullptr, "null 0-byte packet must return nullptr");
    expect(querySrtTransport(nullptr, 16, nullptr) == nullptr, "null 16-byte packet must return nullptr");
    expect(querySrtTransport(nullptr, 64, nullptr) == nullptr, "null 64-byte packet must return nullptr");
}

void testQuerySrtTransportZeroKeyAndValidPackets() {
    // 16-byte data & control packets with zero and unknown non-zero socket_id must not assert or crash
    for (uint32_t sid : { 0u, 0x0000cafeu }) {
        vector<uint8_t> data_pkt(DataPacket::HEADER_SIZE, 0);
        storeUint32(data_pkt.data() + 12, sid);
        expect(querySrtTransport(data_pkt.data(), data_pkt.size(), nullptr) == nullptr,
               "unregistered data socket_id must return nullptr");

        vector<uint8_t> ctrl_pkt(ControlPacket::HEADER_SIZE, 0);
        ctrl_pkt[0] = 0x80;
        ctrl_pkt[1] = ControlPacket::KEEPALIVE;
        storeUint32(ctrl_pkt.data() + 12, sid);
        expect(querySrtTransport(ctrl_pkt.data(), ctrl_pkt.size(), nullptr) == nullptr,
               "unregistered control socket_id must return nullptr");
    }

    // 64-byte CONCLUSION packet with zero and unknown syn_cookie must not assert
    for (uint32_t cookie : { 0u, 0x12345678u }) {
        auto conclusion = makeHandshakePacket(HandshakePacket::HS_TYPE_CONCLUSION, cookie, 0);
        expect(querySrtTransport(conclusion.data(), conclusion.size(), nullptr) == nullptr,
               "unregistered handshake syn_cookie must return nullptr");
    }

    // 64-byte handshake packet with non-induction/non-conclusion type and zero socket_id must not assert
    auto wavehand = makeHandshakePacket(HandshakePacket::HS_TYPE_WAVEHAND, 0, 0);
    expect(querySrtTransport(wavehand.data(), wavehand.size(), nullptr) == nullptr,
           "wavehand packet with zero socket_id must return nullptr");

    // Direct manager lookups with key == 0 must return nullptr cleanly
    expect(SrtTransportManager::Instance().getItem(0) == nullptr, "getItem(0) must return nullptr");
    expect(SrtTransportManager::Instance().getHandshakeItem(0) == nullptr, "getHandshakeItem(0) must return nullptr");

    // Positive boundary: valid HS_TYPE_INDUCTION creates a transport only when poller is provided
    auto induction = makeHandshakePacket(HandshakePacket::HS_TYPE_INDUCTION, 0, 0);
    expect(querySrtTransport(induction.data(), induction.size(), nullptr) == nullptr,
           "induction without poller must return nullptr");
    auto poller = EventPollerPool::Instance().getPoller();
    auto transport = querySrtTransport(induction.data(), induction.size(), poller);
    expect(transport != nullptr, "induction with poller must create SrtTransportImp");
}

} // namespace

int main() {
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
    try {
        testQuerySrtTransportShortPackets();
        testShortPacketHeaderAccessors();
        testQuerySrtTransportZeroKeyAndValidPackets();
        cout << "test_srt_packet_bounds passed" << endl;
    } catch (const exception &ex) {
        cerr << "test_srt_packet_bounds failed: " << ex.what() << endl;
        return -1;
    }
    return 0;
}

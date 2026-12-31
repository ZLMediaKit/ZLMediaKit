/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in
 * the LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// SRT 加密回归用例：KK=0 认证绕过、明文注入以及 SLen/KLen 越界读
// SRT crypto regression tests: KK=0 authentication bypass, plaintext injection,
// and out-of-bounds reads caused by unchecked SLen/KLen.

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "../srt/Crypto.hpp"
#include "../srt/HSExt.hpp"
#include "../srt/Packet.hpp"

using namespace std;
using namespace toolkit;
using namespace SRT;

namespace {

void expect(bool cond, const string &message) {
    if (!cond) {
        throw runtime_error(message);
    }
}

// 构造 Keying Material 正文：16 字节固定头 + Salt + Wrapped Key
vector<uint8_t> makeKeyMaterial(uint8_t kk, uint8_t slen4, uint8_t klen4, size_t km_size) {
    vector<uint8_t> buf(km_size, 0);
    buf[0] = 0x12;  // KM version 1, PT=2 (KM message)
    buf[1] = 0x20;  // Sign 0x2029
    buf[2] = 0x29;
    buf[3] = kk;
    buf[8] = KeyMaterial::CIPHER_AES_CTR;
    buf[14] = slen4;
    buf[15] = klen4;
    return buf;
}

void testKeyMaterialLengthValidation() {
    {
        // SLen/4 = 0, KLen/4 = 0：修复前解析成功，generateKEK() 会向前越界读
        auto buf = makeKeyMaterial(KeyMaterial::KEY_BASED_ENCRYPTION_EVEN_SEK, 0, 0, 16);
        KeyMaterial km;
        expect(!km.loadFromData(buf.data(), buf.size()),
               "zero SLen/KLen must be rejected");
    }
    {
        // KLen/4 = 5 不是合法 AES 密钥长度
        auto buf = makeKeyMaterial(KeyMaterial::KEY_BASED_ENCRYPTION_EVEN_SEK, 4, 5, 16);
        KeyMaterial km;
        expect(!km.loadFromData(buf.data(), buf.size()),
               "invalid KLen must be rejected");
    }
    {
        // SLen=16, KLen=16 但截断报文
        auto buf = makeKeyMaterial(KeyMaterial::KEY_BASED_ENCRYPTION_EVEN_SEK, 4, 4, 16);
        KeyMaterial km;
        expect(!km.loadFromData(buf.data(), buf.size()),
               "truncated key material must be rejected");
    }
    {
        auto buf = makeKeyMaterial(KeyMaterial::KEY_BASED_ENCRYPTION_EVEN_SEK, 4, 4, 56);
        KeyMaterial km;
        expect(km.loadFromData(buf.data(), buf.size()),
               "valid AES-128 key material must be accepted");
        expect(km._slen == 16 && km._klen == 16, "valid lengths must be parsed");
        expect(km._salt.size() == 16 && km._warpped_key.size() == 24,
               "valid salt and wrapped key must be parsed");
    }
    {
        auto buf = makeKeyMaterial(KeyMaterial::KEY_BASED_ENCRYPTION_BOTH_SEK, 4, 6, 88);
        KeyMaterial km;
        expect(km.loadFromData(buf.data(), buf.size()),
               "valid AES-192 BOTH_SEK material must be accepted");
        expect(km._warpped_key.size() == 8 + 2 * 24,
               "BOTH_SEK wrapped key must contain two SEKs");
    }
}

void testControlPacketValidation() {
    {
        uint8_t short_buf[2] = {0, 0};
        expect(ControlPacket::getSubType(short_buf, sizeof(short_buf)) == 0,
               "short control packet must not be read out of bounds");
    }
    {
        auto body = makeKeyMaterial(KeyMaterial::KEY_BASED_ENCRYPTION_EVEN_SEK, 4, 4, 56);
        vector<uint8_t> packet(ControlPacket::HEADER_SIZE + body.size(), 0);
        packet[0] = 0xff;  // control type USERDEFINEDTYPE
        packet[1] = 0xff;
        packet[2] = 0;     // invalid sub_type, previously hit assert()
        packet[3] = 0;
        copy(body.begin(), body.end(), packet.begin() + ControlPacket::HEADER_SIZE);

        KeyMaterialPacket km_pkt;
        expect(!km_pkt.loadFromData(packet.data(), packet.size()),
               "non-KM subtype must be rejected without aborting");
    }
}

#ifdef ENABLE_OPENSSL
void testCryptoEnforcement() {
    const string passphrase = "SuperSecretPassphrase!";
    Crypto origin(passphrase);

    auto valid_km = origin.generateKeyMaterialExt(HSExt::SRT_CMD_KMREQ);
    Crypto peer(passphrase);
    expect(peer.loadFromKeyMaterial(valid_km), "valid key material must load");

    Crypto wrong_passphrase("WrongPassphrase!");
    expect(!wrong_passphrase.loadFromKeyMaterial(valid_km),
           "wrong passphrase must be rejected");

    auto no_sek_km = origin.generateKeyMaterialExt(HSExt::SRT_CMD_KMREQ);
    no_sek_km->_kk = KeyMaterial::KEY_BASED_ENCRYPTION_NO_SEK;
    expect(!origin.loadFromKeyMaterial(no_sek_km),
           "KK=0 key material must never pass the passphrase gate");

    auto plaintext_pkt = make_shared<DataPacket>();
    plaintext_pkt->KK = KeyMaterial::KEY_BASED_ENCRYPTION_NO_SEK;
    plaintext_pkt->packet_seq_number = 0;
    const char plaintext[] = "PLAINTEXT_TS_PAYLOAD";
    expect(origin.decrypt(plaintext_pkt, plaintext, sizeof(plaintext) - 1) == nullptr,
           "KK=0 data packets must be rejected on an encrypted session");

    const char payload[] = "0123456789abcdef";
    auto encrypt_pkt = make_shared<DataPacket>();
    auto ciphertext = peer.encrypt(encrypt_pkt, payload, sizeof(payload) - 1);
    expect(ciphertext != nullptr, "legitimate encryption must succeed");

    auto decrypt_pkt = make_shared<DataPacket>();
    decrypt_pkt->KK = encrypt_pkt->KK;
    decrypt_pkt->packet_seq_number = encrypt_pkt->packet_seq_number;
    auto recovered = origin.decrypt(decrypt_pkt, ciphertext->data(), ciphertext->size());
    expect(recovered && recovered->size() == sizeof(payload) - 1 &&
                   memcmp(recovered->data(), payload, sizeof(payload) - 1) == 0,
           "legitimate AES-CTR round trip must still work");
}
#endif

} // namespace

int main() {
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
    try {
        testKeyMaterialLengthValidation();
        testControlPacketValidation();
#ifdef ENABLE_OPENSSL
        testCryptoEnforcement();
#endif
        cout << "test_srt_crypto_bounds passed" << endl;
    } catch (const exception &ex) {
        cerr << "test_srt_crypto_bounds failed: " << ex.what() << endl;
        return -1;
    }
    return 0;
}

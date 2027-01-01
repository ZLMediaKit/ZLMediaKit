/**
ISC License

Copyright © 2015, Iñaki Baz Castillo <ibc@aliax.net>

Permission to use, copy, modify, and/or distribute this software for any
purpose with or without fee is hereby granted, provided that the above
copyright notice and this permission notice appear in all copies.

THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*
 * 本文件修改自 mediasoup(https://github.com/versatica/mediasoup)，原有代码适用上面的 mediasoup 许可证，
 * 修改的部分适用以下声明。
 *
 * This file is modified from mediasoup (https://github.com/versatica/mediasoup). The original code is
 * covered by the mediasoup license above, and the modifications are covered by the following notice.
 *
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#ifndef MS_RTC_SRTP_SESSION_HPP
#define MS_RTC_SRTP_SESSION_HPP

#include "Util/Byte.hpp"

#include <memory>

typedef struct srtp_ctx_t_ *srtp_t;

namespace RTC {

class DepLibSRTP;

class SrtpSession {
public:
    using Ptr = std::shared_ptr<SrtpSession>;
    enum class CryptoSuite {
        NONE = 0,
        AES_CM_128_HMAC_SHA1_80 = 1,
        AES_CM_128_HMAC_SHA1_32,
        AEAD_AES_256_GCM,
        AEAD_AES_128_GCM
    };

public:
    enum class Type { INBOUND = 1, OUTBOUND };

public:
    SrtpSession(Type type, CryptoSuite cryptoSuite, uint8_t *key, size_t keyLen);
    ~SrtpSession();

public:
    bool EncryptRtp(uint8_t *data, int *len);
    bool DecryptSrtp(uint8_t *data, int *len);
    bool EncryptRtcp(uint8_t *data, int *len);
    bool DecryptSrtcp(uint8_t *data, int *len);
    void RemoveStream(uint32_t ssrc);

private:
    // Allocated by this.
    srtp_t session { nullptr };
    std::shared_ptr<DepLibSRTP> _env;
};

} // namespace RTC

#endif

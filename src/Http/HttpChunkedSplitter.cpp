/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include <limits>
#include <string.h>
#include "Common/macros.h"
#include "HttpChunkedSplitter.h"
#ifdef ENABLE_RUST_PARSER
#include <zlm_ffi.h>
#endif

using namespace std;

//[chunk size][\r\n][chunk data][\r\n][chunk size][\r\n][chunk data][\r\n][chunk size = 0][\r\n][\r\n]

namespace mediakit{

const char *HttpChunkedSplitter::onSearchPacketTail(const char *data, size_t len) {
    auto pos = strstr(data, "\r\n");
    if (!pos) {
        return nullptr;
    }
    return pos + 2;
}

void HttpChunkedSplitter::onRecvContent(const char *data, size_t len) {
    CHECK(len >= 2, "chunk data length must be at least 2");
    onRecvChunk(data, len - 2);
}

size_t HttpChunkedSplitter::parseChunkSize(const char *data, size_t len, size_t max_size) {
#ifdef ENABLE_RUST_PARSER
    size_t size;
    auto rc = zlm_http_chunk_size(data, len, max_size, &size);
    CHECK(rc != ZLM_ERR_BUF_SMALL, "chunk size too large");
    CHECK(rc == 0, "invalid chunk size");
    return size;
#else
    // 严格按 RFC 7230 解析 chunk-size: 1*HEXDIG，可选以 ';' 引导的 chunk-ext
    // 边解析边做上限检查，避免整数溢出
    size_t size = 0;
    size_t i = 0;
    for (; i < len && data[i] != '\r' && data[i] != ';'; ++i) {
        char c = data[i];
        int digit;
        if (c >= '0' && c <= '9') {
            digit = c - '0';
        } else if (c >= 'a' && c <= 'f') {
            digit = c - 'a' + 10;
        } else if (c >= 'A' && c <= 'F') {
            digit = c - 'A' + 10;
        } else {
            digit = -1;
        }
        CHECK(digit >= 0, "invalid chunk size");
        size = size * 16 + digit;
        CHECK(size <= max_size, "chunk size too large");
    }
    CHECK(i > 0, "empty chunk size");
    return size;
#endif
}

ssize_t HttpChunkedSplitter::onRecvHeader(const char *data, size_t len) {
    auto max_cache = maxCacheSize();
    CHECK(max_cache > 2, "invalid max cache size");
    size_t max_chunk_size = max_cache - 2;
    auto ssize_max = static_cast<size_t>((std::numeric_limits<ssize_t>::max)());
    if (max_chunk_size > ssize_max - 2) {
        max_chunk_size = ssize_max - 2;
    }

    // 包括后面\r\n两个字节  [AUTO-TRANSLATED:f5567007]
    // Including the following two bytes \r\n
    return static_cast<ssize_t>(parseChunkSize(data, len, max_chunk_size) + 2);
}

}//namespace mediakit

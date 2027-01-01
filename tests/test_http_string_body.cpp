/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// 分多次读取字符串类型的http body时，内容必须完整，且不能每次都复制整个字符串
// When a string http body is read in several times, the content must be complete and the whole string must not be copied each time
#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
#include "Http/HttpBody.h"

using namespace std;
using namespace toolkit;
using namespace mediakit;

static void expect(bool cond, const string &message) {
    if (!cond) {
        throw runtime_error(message);
    }
}

static void testRead(size_t total, size_t read_size) {
    auto name = to_string(total) + " bytes, " + to_string(read_size) + " bytes each time: ";
    string content(total, '\0');
    for (size_t i = 0; i < total; ++i) {
        content[i] = (char)(i * 31 + i / 256);
    }
    auto body = std::make_shared<HttpStringBody>(content);
    vector<Buffer::Ptr> buffers;
    size_t size = 0;
    while (true) {
        expect(body->remainSize() == (int64_t)(total - size), name + "unexpected remain size");
        auto buffer = body->readData(read_size);
        if (!buffer) {
            break;
        }
        expect(buffer->size() == (std::min)(read_size, total - size), name + "unexpected buffer size");
        // 之前的分片仍被持有时，地址连续说明没有复制
        // Continuous addresses while the previous buffers are still held mean that nothing is copied
        expect(buffers.empty() || buffer->data() == buffers.back()->data() + buffers.back()->size(), name + "the content is copied");
        size += buffer->size();
        buffers.emplace_back(std::move(buffer));
    }
    // 数据可能在body释放后才发送
    // The data may be sent after the body is released
    body = nullptr;
    string result;
    for (auto &buffer : buffers) {
        result += buffer->toString();
    }
    expect(result == content, name + "unexpected content");
}

int main() {
    Logger::Instance().setWriter(std::make_shared<AsyncLogWriter>());
    try {
        testRead(0, 1024);
        testRead(1, 1024);
        testRead(1024, 1024);
        testRead(1025, 1024);
        testRead(1024 * 1024 + 1, 64 * 1024);
    } catch (const exception &ex) {
        cerr << ex.what() << endl;
        return 1;
    }
    cout << "all http string body tests passed" << endl;
    return 0;
}

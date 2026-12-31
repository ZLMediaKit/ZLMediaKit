/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

// HTTP文件鉴权cookie目录边界回归用例
// 覆盖: 授权"/pub"后，"/pub_secret"等同前缀兄弟目录不得命中缓存绕过on_http_access。
// Regression tests for HTTP file access cookie directory boundaries: authorizing
// "/pub" must not grant access to sibling directories such as "/pub_secret".

#include <iostream>
#include <stdexcept>
#include <string>

#include "Http/HttpFileManager.h"

using namespace std;
using namespace mediakit;

namespace {

void expect(bool cond, const string &message) {
    if (!cond) {
        throw runtime_error(message);
    }
}

} // namespace

int main() {
    toolkit::Logger::Instance().setWriter(std::make_shared<toolkit::AsyncLogWriter>());
    try {
        // 写入时统一补齐目录分隔符
        expect(HttpFileManager::normalizeCookiePath("/pub") == "/pub/", "directory path should end with '/'");
        expect(HttpFileManager::normalizeCookiePath("/pub/") == "/pub/", "directory path should stay unchanged");
        expect(HttpFileManager::normalizeCookiePath("/") == "/", "root path should stay unchanged");
        expect(HttpFileManager::normalizeCookiePath("").empty(), "empty path should stay unchanged");

        // 规范化后的授权目录不能命中同前缀兄弟目录
        const string auth = HttpFileManager::normalizeCookiePath("/pub");
        expect(HttpFileManager::isCookiePathMatch("/pub/file.mp4", auth), "files under authorized directory should match");
        expect(HttpFileManager::isCookiePathMatch("/pub/sub/file.mp4", auth), "nested files should match");
        expect(HttpFileManager::isCookiePathMatch("/pub/", auth), "authorized directory itself should match");
        expect(!HttpFileManager::isCookiePathMatch("/pub_secret/file.mp4", auth), "sibling directory with same prefix must not match");
        expect(!HttpFileManager::isCookiePathMatch("/public/file.mp4", auth), "longer sibling name must not match");
        expect(!HttpFileManager::isCookiePathMatch("/pub", auth), "parent path should not be covered by its child directory");

        // 兼容历史cookie中未补齐'/'的授权路径，仍需做分量边界校验
        expect(!HttpFileManager::isCookiePathMatch("/pub_secret/file.mp4", "/pub"),
               "legacy path without trailing slash must not match sibling directory");
        expect(HttpFileManager::isCookiePathMatch("/pub/file.mp4", "/pub"),
               "legacy path without trailing slash should still match its own files");

        // 根目录及空路径语义
        expect(HttpFileManager::isCookiePathMatch("/any/path", "/"), "root scope should match all paths");
        expect(HttpFileManager::isCookiePathMatch("/any/path", ""), "empty scope keeps legacy global behavior");

        cout << "test_http_cookie_path_bounds passed" << endl;
    } catch (const exception &ex) {
        cerr << "test_http_cookie_path_bounds failed: " << ex.what() << endl;
        return -1;
    }
    return 0;
}

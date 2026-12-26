/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#pragma once

#include <cstdlib>
#include <cstring>
#include <string>

namespace API {

constexpr char kDefaultSecret[] = "035c73f7-bb6b-4889-a715-d9eb2d1925cc";

inline std::string resolveSecret(const std::string &configured) {
    const char *env = std::getenv("ZLM_API_SECRET");
    if (env && *env && std::strcmp(env, kDefaultSecret) != 0) {
        return env;
    }
    return configured;
}

} // namespace API

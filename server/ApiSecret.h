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

inline std::string readEnvSecret() {
    const char *env = std::getenv("ZLM_API_SECRET");
    return env && std::strcmp(env, kDefaultSecret) != 0 ? env : "";
}

inline const std::string &resolveSecret(const std::string &configured) {
    static const std::string env_secret = readEnvSecret();
    return env_secret.empty() ? configured : env_secret;
}

} // namespace API

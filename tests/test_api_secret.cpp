/*
 * Copyright (c) 2016-present The ZLMediaKit project authors. All Rights Reserved.
 *
 * This file is part of ZLMediaKit(https://github.com/ZLMediaKit/ZLMediaKit).
 *
 * Use of this source code is governed by MIT-like license that can be found in the
 * LICENSE file in the root of the source tree. All contributing project authors
 * may be found in the AUTHORS file in the root of the source tree.
 */

#include "../server/ApiSecret.h"

static bool setSecret(const char *value) {
#ifdef _WIN32
    return _putenv_s("ZLM_API_SECRET", value ? value : "") == 0;
#else
    return (value ? setenv("ZLM_API_SECRET", value, 1) : unsetenv("ZLM_API_SECRET")) == 0;
#endif
}

int main() {
    const std::string configured = "from-file";
    if (!setSecret(nullptr) || API::resolveSecret(configured) != configured) {
        return 1;
    }
    if (!setSecret("from-env") || API::resolveSecret(configured) != "from-env"
        || API::resolveSecret("reloaded") != "from-env") {
        return 2;
    }
    if (!setSecret("") || API::resolveSecret("reloaded") != "reloaded") {
        return 3;
    }
    if (!setSecret(API::kDefaultSecret) || API::resolveSecret(configured) != configured) {
        return 4;
    }
    return 0;
}

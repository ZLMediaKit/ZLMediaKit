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
    if (!setSecret(nullptr) || !API::readEnvSecret().empty()) {
        return 1;
    }
    if (!setSecret("") || !API::readEnvSecret().empty()) {
        return 2;
    }
    if (!setSecret(API::kDefaultSecret) || !API::readEnvSecret().empty()) {
        return 3;
    }
    const std::string configured = "from-file";
    if (!setSecret("from-env") || API::resolveSecret(configured) != "from-env") {
        return 4;
    }
    // The environment is read once, so later changes are ignored.
    if (!setSecret("changed") || API::resolveSecret(configured) != "from-env") {
        return 5;
    }
    return 0;
}

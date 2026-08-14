/*
 * Copyright (C) 2025 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * This executes vdc to release a userdata device aliasing file.
 */

#include <errno.h>
#include <error.h>
#include <string>
#include <unistd.h>

#include <android-base/logging.h>
#include <android-base/properties.h>

static constexpr const char* ALIAS_REMOVE_PROP_NAME = "userdata.alias.remove";

int main(void) {
    std::string target = android::base::GetProperty(ALIAS_REMOVE_PROP_NAME, "");
    if (target.empty()) {
        error(1, 0, "Property %s is empty", ALIAS_REMOVE_PROP_NAME);
    }

    LOG(INFO) << "userdata_alias_remove executing vdc to remove: " << target;

    const char* args[] = {
            "/system/bin/vdc",
            "volume",
            "controlAliasingSpace",
            target.c_str(),
            "false",
            nullptr,
    };

    execv(args[0], const_cast<char* const*>(args));
    error(1, errno, "Failed to exec %s", args[0]);
    return 1;
}

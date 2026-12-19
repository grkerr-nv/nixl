/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef NIXL_FAULT_CONFIG_WATCHER_H
#define NIXL_FAULT_CONFIG_WATCHER_H

#include "fault_runtime.h"
#include "common/scoped_fd.h"

#include <string_view>
#include <thread>

namespace nixl::fault {

class configWatcher {
public:
    // Install the directory watch before the initial config read so updates queue during init.
    explicit configWatcher(std::filesystem::path path);
    ~configWatcher();

    void
    start(std::shared_ptr<faultRuntime> initial);

    [[nodiscard]] std::shared_ptr<liveRuntime>
    getUpdates() const {
        return updates_;
    }

private:
    void
    run();

    [[nodiscard]] bool
    waitForEvents() const;

    [[nodiscard]] bool
    readConfigChange(std::string_view filename) const;

    void
    tryReload();

    const std::filesystem::path path_;
    std::shared_ptr<liveRuntime> updates_;
    nixl::scopedFd events_;
    nixl::scopedFd stop_;
    std::thread thread_;
};

} // namespace nixl::fault

#endif

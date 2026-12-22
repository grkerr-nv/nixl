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

#include "config_watcher.h"
#include "common/nixl_log.h"

#include <array>
#include <cerrno>
#include <climits>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <system_error>

namespace nixl::fault {

configWatcher::configWatcher(std::filesystem::path path)
    : path_(std::move(path)),
      events_(inotify_init1(IN_CLOEXEC)) {
    if (!events_.valid()) {
        throw std::system_error(errno, std::generic_category(), "inotify_init1");
    }
    constexpr auto watch_mask =
        IN_CREATE | IN_MOVED_TO | IN_MOVE_SELF | IN_DELETE_SELF | IN_ONLYDIR;
    if (inotify_add_watch(events_.get(), path_.parent_path().c_str(), watch_mask) < 0) {
        throw std::system_error(errno,
                                std::generic_category(),
                                "Cannot watch fault config directory " +
                                    path_.parent_path().string());
    }
    stop_ = nixl::scopedFd(eventfd(0, EFD_CLOEXEC));
    if (!stop_.valid()) {
        throw std::system_error(errno, std::generic_category(), "eventfd");
    }
}

void
configWatcher::start(std::shared_ptr<faultRuntime> initial) {
    updates_ = std::make_shared<liveRuntime>(std::move(initial));
    thread_ = std::thread([this] {
        try {
            run();
        }
        catch (const std::exception &error) {
            NIXL_ERROR << "Fault config watcher stopped for " << path_ << ": " << error.what();
        }
    });
}

configWatcher::~configWatcher() {
    if (thread_.joinable()) {
        while (eventfd_write(stop_.get(), 1) < 0 && errno == EINTR) {}
        thread_.join();
    }
}

void
configWatcher::run() {
    const auto filename = path_.filename().string();
    while (waitForEvents()) {
        if (readConfigChange(filename)) {
            tryReload();
        }
    }
}

bool
configWatcher::waitForEvents() const {
    constexpr size_t shutdown_index = 0;
    constexpr size_t inotify_index = 1;
    std::array<pollfd, 2> fds{};
    fds[shutdown_index] = {stop_.get(), POLLIN, 0};
    fds[inotify_index] = {events_.get(), POLLIN, 0};

    while (poll(fds.data(), fds.size(), -1) < 0) {
        if (errno != EINTR) {
            throw std::system_error(errno, std::generic_category(), "poll");
        }
    }
    if (fds[shutdown_index].revents) {
        return false;
    }
    if (!(fds[inotify_index].revents & POLLIN)) {
        throw std::runtime_error("inotify descriptor unavailable");
    }
    return true;
}

bool
configWatcher::readConfigChange(std::string_view filename) const {
    // Batch several events per read and always fit one with a maximum-length filename.
    constexpr size_t event_buffer_bytes = 4096;
    static_assert(event_buffer_bytes >= sizeof(inotify_event) + NAME_MAX + 1);
    alignas(inotify_event) char event_buffer[event_buffer_bytes];

    const auto count = read(events_.get(), event_buffer, sizeof(event_buffer));
    if (count < 0 && errno == EINTR) {
        return false;
    }
    if (count < 0) {
        throw std::system_error(errno, std::generic_category(), "read inotify events");
    }

    bool changed = false;
    for (ssize_t offset = 0; offset < count;) {
        const auto &event = *reinterpret_cast<const inotify_event *>(event_buffer + offset);
        if (event.mask & (IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF | IN_UNMOUNT)) {
            throw std::runtime_error("watched directory moved or disappeared");
        }
        const std::string_view name = event.len ? event.name : "";
        const bool data_swap = (event.mask & IN_MOVED_TO) && name == "..data";
        if ((event.mask & IN_Q_OVERFLOW) || ((event.mask & IN_MOVED_TO) && name == filename)) {
            changed = true;
        } else if (data_swap || ((event.mask & IN_CREATE) && name == filename)) {
            // Kubelet replaces ..data to publish all files in a ConfigMap together.
            // Let tryReload report a missing key until kubelet recreates its symlink.
            // Ignore regular files here because the writer may still have them open.
            std::error_code error;
            if (std::filesystem::is_symlink(path_, error) || (data_swap && error)) {
                changed = true;
            }
        }
        offset += sizeof(event) + event.len;
    }
    return changed;
}

void
configWatcher::tryReload() {
    try {
        updates_->reload(faultConfig::load(path_));
    }
    catch (const std::exception &error) {
        NIXL_WARN << "Rejected fault config reload for " << path_ << ": " << error.what();
    }
}

} // namespace nixl::fault

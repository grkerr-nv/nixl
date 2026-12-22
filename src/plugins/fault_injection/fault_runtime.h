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

#ifndef NIXL_SRC_PLUGINS_FAULT_INJECTION_FAULT_RUNTIME_H
#define NIXL_SRC_PLUGINS_FAULT_INJECTION_FAULT_RUNTIME_H

#include "rule_evaluator.h"

#include <atomic>
#include <cstddef>
#include <memory>
#include <string_view>
#include <vector>

namespace nixl::fault {

/** What the proxy must do with one evaluated call. */
struct faultOutcome {
    /** Status to return in place of the backend call; nullopt forwards the call. */
    std::optional<nixl_status_t> status;
    /** The delay rule that slept before forwarding, if any. */
    const faultRule *delayRule = nullptr;
    uint64_t occurrence = 0;
};

/** A configuration and its evaluator, retained until calls using its rules finish. */
class faultRuntime {
public:
    explicit faultRuntime(faultConfig config, size_t generation = 0);

    [[nodiscard]] const faultConfig &
    getConfig() const {
        return config_;
    }

    /** If a rule fires, log it, then sleep for a delay or return the status to inject. */
    [[nodiscard]] faultOutcome
    evaluate(backend_method_t method,
             std::optional<nixl_xfer_op_t> operation,
             std::string_view peer);

    /** Record that a delayed call reached the backend and what the backend returned. */
    void
    logDelayEnd(const faultRule &rule,
                uint64_t occurrence,
                std::optional<nixl_xfer_op_t> operation,
                std::string_view peer,
                nixl_status_t backend_status) const;

    /** Log the nixl_fault_config record and one nixl_fault_rule record per rule. */
    void
    logConfiguration() const;

private:
    const faultConfig config_;
    const size_t generation_;
    ruleEvaluator evaluator_;
};

/** Shared by the watcher and every engine with live reload enabled. */
class liveRuntime {
public:
    explicit liveRuntime(std::shared_ptr<faultRuntime> initial);

    /** Borrow the active runtime for this owner's lifetime, or nullptr for empty rules. */
    [[nodiscard]] faultRuntime *
    get() const {
        return current_.load(std::memory_order_acquire);
    }

    // Call from one thread only.
    void
    reload(faultConfig config);

private:
    void
    publish(std::shared_ptr<faultRuntime> runtime);

    // Only the writer touches the vector. Retain each runtime so readers need no reference count.
    std::vector<std::shared_ptr<faultRuntime>> runtimes_;
    std::atomic<faultRuntime *> current_;
};

} // namespace nixl::fault

#endif

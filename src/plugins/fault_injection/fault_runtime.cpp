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

#include "fault_runtime.h"
#include "common/nixl_log.h"

#include <absl/strings/escaping.h>

#include <array>
#include <charconv>
#include <iomanip>
#include <ostream>
#include <string>
#include <thread>
#include <utility>

namespace nixl::fault {
namespace {

    // Every rule record names its repetition, including count=1 for a rule that fires once.
    std::string
    repetitionField(const faultRule &rule) {
        if (!rule.probability) {
            return "count=" + std::to_string(rule.count);
        }
        // The shortest round-trip form logs 0.1 as configured, not 0.10000000000000001.
        std::array<char, 32> value{};
        const auto written =
            std::to_chars(value.data(), value.data() + value.size(), *rule.probability);
        return "probability=" + std::string(value.data(), written.ptr);
    }

    struct ruleFields {
        const faultConfig &config;
        size_t generation;
        const faultRule &rule;
        std::optional<nixl_xfer_op_t> operation;
        std::string_view peer;
        std::optional<uint64_t> occurrence = std::nullopt; // Empty for rule records.
    };

    std::ostream &
    operator<<(std::ostream &out, const ruleFields &fields) {
        const auto &rule = fields.rule;
        out << "experiment_id=" << std::quoted(fields.config.getExperimentId())
            << " config_digest=" << fields.config.getDigest()
            << " config_generation=" << fields.generation << " rule_id=" << std::quoted(rule.id);
        if (!fields.peer.empty()) {
            // Runtime agent names can contain control characters, unlike validated TOML strings.
            out << " peer=\"" << absl::Utf8SafeCEscape(fields.peer) << '"';
        }
        out << " method=" << methodName(rule.method) << " operation="
            << (fields.operation ? operationName(*fields.operation) :
                                   (carriesOperation(rule.method) ? "any" : "none"));
        if (fields.occurrence) {
            out << " occurrence=" << *fields.occurrence;
        } else {
            out << " inject_on_occurrence=" << rule.injectOnOccurrence << ' '
                << repetitionField(rule);
        }
        if (const auto *delay = std::get_if<std::chrono::milliseconds>(&rule.action)) {
            return out << " delay_ms=" << delay->count();
        }
        return out << " status=" << statusName(std::get<nixl_status_t>(rule.action));
    }

} // namespace

faultRuntime::faultRuntime(faultConfig config, size_t generation)
    : config_(std::move(config)),
      generation_(generation),
      evaluator_(config_) {}

void
faultRuntime::logConfiguration() const {
    // A drawn seed appears only here, and configuring it replays the sampled occurrences.
    const auto seed = evaluator_.getSeed();
    NIXL_INFO << "event=nixl_fault_config"
              << " experiment_id=" << std::quoted(config_.getExperimentId())
              << " config_digest=" << config_.getDigest() << " config_generation=" << generation_
              << " real_plugin_path=" << std::quoted(config_.getRealPluginPath().string())
              << " rule_count=" << config_.getRules().size()
              << (seed ? " seed=" + std::to_string(*seed) : std::string());
    for (const auto &rule : config_.getRules()) {
        const std::string_view peer = rule.peer ? *rule.peer : std::string_view{};
        NIXL_INFO << "event=nixl_fault_rule "
                  << ruleFields{config_, generation_, rule, rule.operation, peer};
    }
}

faultOutcome
faultRuntime::evaluate(backend_method_t method,
                       std::optional<nixl_xfer_op_t> operation,
                       std::string_view peer) {
    uint64_t occurrence = 0;
    const auto *rule = evaluator_.evaluate(method, operation, &occurrence, peer);
    if (!rule) {
        return {};
    }
    NIXL_INFO << "event=nixl_fault_injection "
              << ruleFields{config_, generation_, *rule, operation, peer, occurrence};
    if (const auto *delay = std::get_if<std::chrono::milliseconds>(&rule->action)) {
        std::this_thread::sleep_for(*delay);
        return {std::nullopt, rule, occurrence};
    }
    return {std::get<nixl_status_t>(rule->action), nullptr, occurrence};
}

void
faultRuntime::logDelayEnd(const faultRule &rule,
                          uint64_t occurrence,
                          std::optional<nixl_xfer_op_t> operation,
                          std::string_view peer,
                          nixl_status_t backend_status) const {
    NIXL_INFO << "event=nixl_fault_delay_end "
              << ruleFields{config_, generation_, rule, operation, peer, occurrence}
              << " backend_status=" << statusName(backend_status);
}

liveRuntime::liveRuntime(std::shared_ptr<faultRuntime> initial) {
    publish(std::move(initial));
}

void
liveRuntime::publish(std::shared_ptr<faultRuntime> runtime) {
    auto *active = runtime->getConfig().getRules().empty() ? nullptr : runtime.get();
    runtimes_.push_back(std::move(runtime));
    current_.store(active, std::memory_order_release);
}

void
liveRuntime::reload(faultConfig config) {
    const auto &current = runtimes_.back()->getConfig();
    if (config == current) {
        return;
    }
    if (config.getRealPluginPath() != current.getRealPluginPath()) {
        throw std::invalid_argument("Changing real_plugin_path requires a process restart");
    }
    publish(std::make_shared<faultRuntime>(std::move(config), runtimes_.size()));
    runtimes_.back()->logConfiguration();
}

} // namespace nixl::fault

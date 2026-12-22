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

#include "rule_evaluator.h"
#include "common/nixl_log.h"
#include "lib/splitmix64.h"

#include <absl/crc/crc32c.h>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <random>

namespace nixl::fault {
namespace {

    // std::random_device gives 32 bits per call. Join two calls into 64 bits, then clear the
    // sign bit so a logged seed is a valid TOML integer and can be configured to replay a run.
    uint64_t
    drawSeed() {
        std::random_device device;
        // Widen before shifting: shifting a 32-bit value by 32 is undefined.
        const uint64_t upper_bits = device();
        return ((upper_bits << 32) | device()) &
            static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    }

    // Seed each rule's SplitMix64 sequence from its ID, so a rule's samples stay the same
    // when other rules are added, removed, or reordered.
    uint64_t
    sampleStream(uint64_t seed, const faultRule &rule) {
        return splitmix64::mix(seed ^ static_cast<uint32_t>(absl::ComputeCrc32c(rule.id)));
    }

    // Decide occurrence n from output n of the rule's sequence alone, so thread timing and
    // calls to other rules cannot change which occurrences a seed selects.
    bool
    sampleOccurrence(uint64_t stream, uint64_t occurrence, double probability) {
        return splitmix64::toUnitInterval(splitmix64::output(stream, occurrence)) < probability;
    }

    // Decrement unless the counter already reached zero, and report the value it held
    // beforehand. Only the caller that sees 1 takes the final eligible occurrence.
    uint64_t
    claimOccurrence(std::atomic<uint64_t> &remaining) {
        uint64_t current = remaining.load(std::memory_order_relaxed);
        while (current != 0) {
            const bool claimed =
                remaining.compare_exchange_weak(current, current - 1, std::memory_order_relaxed);
            if (claimed) {
                break;
            }
            // The failed exchange refreshed current with the live counter; try again.
        }
        return current;
    }

    // Does this rule select the call being evaluated? Asked twice below, once to decide
    // whether ordering is still needed and once to claim the occurrence, so a selector added
    // to one spelling and not the other would quietly change which calls fire.
    bool
    matchesCall(const faultRule &rule,
                backend_method_t method,
                std::optional<nixl_xfer_op_t> operation,
                std::string_view peer) {
        return rule.method == method && (!rule.operation || rule.operation == operation) &&
            (!rule.peer || *rule.peer == peer);
    }

} // namespace

ruleEvaluator::ruleEvaluator(const faultConfig &config) {
    const auto &rules = config.getRules();
    if (std::any_of(rules.begin(), rules.end(), [](const auto &rule) { return rule.samples(); })) {
        seed_ = config.getSeed() ? *config.getSeed() : drawSeed();
    }
    rules_.reserve(rules.size());
    for (const auto &rule : rules) {
        // Different firing occurrences can still count the same backend calls.
        bool shares_matching_calls = false;
        for (auto &existing_state : rules_) {
            if (existing_state.rule.sharesCallsWith(rule)) {
                existing_state.sharesCalls = true;
                shares_matching_calls = true;
            }
        }
        // Record each affected method once; its counters must agree on concurrent call order.
        if (shares_matching_calls &&
            std::find(serializedMethods_.begin(), serializedMethods_.end(), rule.method) ==
                serializedMethods_.end()) {
            serializedMethods_.push_back(rule.method);
        }
        rules_.emplace_back(rule,
                            rule.lastOccurrence(),
                            rule.samples() ? sampleStream(*seed_, rule) : 0,
                            shares_matching_calls);
    }
}

const faultRule *
ruleEvaluator::evaluate(backend_method_t method,
                        std::optional<nixl_xfer_op_t> operation,
                        std::string_view peer,
                        uint64_t *occurrence) {
    // A method and operation that disagree match no directional rule, so those rules never
    // fire and the run still looks clean. The parser holds rule definitions to the same
    // pairing, so only a forwarder call site can break it.
    NIXL_ASSERT_ALWAYS(operation.has_value() == carriesOperation(method))
        << "method=" << methodName(method) << " - the call site and carriesOperation() disagree";
    // One call decrements every counter that matches it, and grouping those decrements is what
    // this lock is for. Each decrement is atomic on its own, but two concurrent calls can
    // interleave so that one counter ranks them A then B while another ranks them B then A.
    // The call that comes first on both then claims two rules, and only one action can be
    // applied, so the other rule's counter reaches zero without its action ever reaching a
    // caller. For one-shot rules that fault is gone: the run quietly injects one fault fewer
    // than the configuration asked for, with nothing to show it happened.
    std::unique_lock lock(orderingMutex_, std::defer_lock);
    if (std::find(serializedMethods_.begin(), serializedMethods_.end(), method) !=
        serializedMethods_.end()) {
        bool shared = false;
        bool active = false;
        for (const auto &rule_state : rules_) {
            if (rule_state.sharesCalls && matchesCall(rule_state.rule, method, operation, peer)) {
                shared = true;
                active = active || rule_state.remaining.load(std::memory_order_relaxed) != 0;
            }
        }
        // A call that matches a rule without shared calls matches no other rule.
        if (shared) {
            if (!active) {
                return nullptr;
            }
            lock.lock();
        }
    }
    const faultRule *firing = nullptr;
    for (auto &rule_state : rules_) {
        // Rule definitions are immutable, so a call that matches nothing touches no
        // shared state at all.
        if (!matchesCall(rule_state.rule, method, operation, peer)) {
            continue;
        }
        const auto remaining = claimOccurrence(rule_state.remaining);
        if (remaining == 0) {
            continue;
        }
        const auto &rule = rule_state.rule;
        const auto current = rule.lastOccurrence() - remaining + 1;
        if (current >= rule.injectOnOccurrence) {
            if (rule.samples() &&
                !sampleOccurrence(rule_state.stream, current, *rule.probability)) {
                continue;
            }
            // The parser rejects rules that can fire on the same call, so at most one
            // claims this call. A future selector that overlapReason does not know about
            // would break that, and the first rule would lose this occurrence forever.
            // Say so before taking the later one, because release builds
            // define NDEBUG and lose the assert that would otherwise stop here.
            if (firing != nullptr) {
                NIXL_WARN << "event=nixl_fault_double_claim dropped_rule_id="
                          << std::quoted(firing->id)
                          << " kept_rule_id=" << std::quoted(rule_state.rule.id)
                          << " method=" << methodName(method)
                          << " - one call claimed two rules and only one action is applied";
            }
            assert(firing == nullptr);
            firing = &rule;
            if (occurrence) {
                *occurrence = current;
            }
        }
    }
    return firing;
}

} // namespace nixl::fault

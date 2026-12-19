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

#include <gtest/gtest.h>

#include <atomic>
#include <barrier>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using nixl::fault::backend_method_t;
using nixl::fault::faultConfig;
using nixl::fault::ruleEvaluator;

namespace {

faultConfig
makeConfig(std::string_view rules = {}) {
    return faultConfig::parse(std::string(R"([fault_injection]
schema_version = 1
experiment_id = "evaluator-test"
real_plugin_path = "/not-installed/libplugin_UCX.so"
)") + std::string(rules));
}

TEST(ruleEvaluatorTest, ForwardsWithoutRules) {
    ruleEvaluator evaluator(makeConfig());
    EXPECT_EQ(evaluator.evaluate(backend_method_t::CONNECT, std::nullopt), nullptr);
    EXPECT_EQ(evaluator.evaluate(backend_method_t::POST_XFER, NIXL_WRITE), nullptr);
}

// The pairing is a forwarder obligation that no configuration can break, so it is held in
// every build: a mispaired call stops the process instead of quietly matching no directional
// rule and leaving the run looking clean.
TEST(ruleEvaluatorTest, MispairedCallTerminatesRatherThanMatchingNothingQuietly) {
    ruleEvaluator evaluator(makeConfig());
    // postXfer carries an operation, so std::nullopt is the mistake under test.
    EXPECT_DEATH(
        static_cast<void>(evaluator.evaluate(backend_method_t::POST_XFER, std::nullopt)),
        "carriesOperation");
}

TEST(ruleEvaluatorTest, CountsOnlyMatchingCallsAndFiresOnce) {
    ruleEvaluator evaluator(makeConfig(R"([[fault_injection.rules]]
id = "second-write"
method = "postXfer"
operation = "NIXL_WRITE"
inject_on_occurrence = 2
status = "NIXL_ERR_BACKEND"
)"));
    EXPECT_EQ(evaluator.evaluate(backend_method_t::CONNECT, std::nullopt), nullptr);
    EXPECT_EQ(evaluator.evaluate(backend_method_t::POST_XFER, NIXL_READ), nullptr);
    EXPECT_EQ(evaluator.evaluate(backend_method_t::POST_XFER, NIXL_WRITE), nullptr);
    const auto *rule = evaluator.evaluate(backend_method_t::POST_XFER, NIXL_WRITE);
    ASSERT_NE(rule, nullptr);
    EXPECT_EQ(rule->id, "second-write");
    EXPECT_EQ(std::get<nixl_status_t>(rule->action), NIXL_ERR_BACKEND);
    EXPECT_EQ(evaluator.evaluate(backend_method_t::POST_XFER, NIXL_WRITE), nullptr);
}

TEST(ruleEvaluatorTest, DistinctPeersHaveIndependentCounts) {
    ruleEvaluator evaluator(makeConfig(R"(
[[fault_injection.rules]]
id = "upper"
method = "connect"
peer = "A"
inject_on_occurrence = 1
count = 2
delay_ms = 1
[[fault_injection.rules]]
id = "lower"
method = "connect"
peer = "a"
inject_on_occurrence = 1
status = "NIXL_ERR_BACKEND"
)"));
    const auto connect = [&](std::string_view peer) {
        const auto *rule =
            evaluator.evaluate(backend_method_t::CONNECT, std::nullopt, nullptr, peer);
        return rule ? rule->id : "";
    };
    EXPECT_EQ(connect("AA"), "");
    EXPECT_EQ(connect("A"), "upper");
    EXPECT_EQ(connect("a"), "lower");
    EXPECT_EQ(connect("a"), "");
    EXPECT_EQ(connect("A"), "upper");
    EXPECT_EQ(connect("A"), "");
}

TEST(ruleEvaluatorTest, FiresAdjacentRangesAndSamplesTheOtherDirection) {
    ruleEvaluator evaluator(makeConfig(R"([[fault_injection.rules]]
id = "burst"
method = "postXfer"
operation = "NIXL_READ"
inject_on_occurrence = 2
count = 2
status = "NIXL_ERR_BACKEND"
[[fault_injection.rules]]
id = "sustained"
method = "postXfer"
operation = "NIXL_READ"
inject_on_occurrence = 4
probability = 1.0
status = "NIXL_ERR_CANCELED"
[[fault_injection.rules]]
id = "intermittent"
method = "postXfer"
operation = "NIXL_WRITE"
inject_on_occurrence = 1
probability = 0.5
status = "NIXL_ERR_BACKEND"
)"));
    constexpr auto method = backend_method_t::POST_XFER;
    EXPECT_EQ(evaluator.evaluate(method, NIXL_READ), nullptr);
    unsigned injections = 0;
    for (unsigned i = 0; i < 256; ++i) {
        if (evaluator.evaluate(method, NIXL_WRITE)) {
            ++injections;
        }
    }
    EXPECT_GT(injections, 1U);
    EXPECT_LT(injections, 256U);
    for (const auto *id : {"burst", "burst", "sustained", "sustained"}) {
        const auto *rule = evaluator.evaluate(method, NIXL_READ);
        ASSERT_NE(rule, nullptr);
        EXPECT_EQ(rule->id, id);
    }
}

TEST(ruleEvaluatorTest, SeedFixesSampledOccurrences) {
    const std::string write_rule = R"([[fault_injection.rules]]
id = "sampled-write"
method = "postXfer"
operation = "NIXL_WRITE"
inject_on_occurrence = 1
probability = 0.5
status = "NIXL_ERR_BACKEND"
)";
    const std::string check_rule = R"([[fault_injection.rules]]
id = "sampled-check"
method = "checkXfer"
inject_on_occurrence = 1
probability = 0.5
status = "NIXL_ERR_BACKEND"
)";
    const auto writes_fired = [](ruleEvaluator &evaluator, bool interleave_checks) {
        std::vector<bool> fired;
        for (int call = 0; call < 64; ++call) {
            if (interleave_checks) {
                static_cast<void>(evaluator.evaluate(backend_method_t::CHECK_XFER, std::nullopt));
            }
            fired.push_back(evaluator.evaluate(backend_method_t::POST_XFER, NIXL_WRITE));
        }
        return fired;
    };
    ruleEvaluator alone(makeConfig("seed = 7\n" + write_rule));
    const auto expected = writes_fired(alone, false);
    // Another sampled rule, declared first and called in between, changes nothing here.
    ruleEvaluator busy(makeConfig("seed = 7\n" + check_rule + write_rule));
    EXPECT_EQ(writes_fired(busy, true), expected);
    ruleEvaluator reseeded(makeConfig("seed = 8\n" + write_rule));
    EXPECT_NE(writes_fired(reseeded, false), expected);

    // A drawn seed, once configured, replays the run.
    ruleEvaluator drawn(makeConfig(write_rule));
    ASSERT_TRUE(drawn.getSeed());
    ruleEvaluator replay(
        makeConfig("seed = " + std::to_string(*drawn.getSeed()) + "\n" + write_rule));
    EXPECT_EQ(writes_fired(replay, false), writes_fired(drawn, false));
}

TEST(ruleEvaluatorTest, CountsCallsMadeRatherThanCallsForwarded) {
    ruleEvaluator evaluator(makeConfig(R"([[fault_injection.rules]]
id = "first-write"
method = "postXfer"
operation = "NIXL_WRITE"
inject_on_occurrence = 1
status = "NIXL_ERR_BACKEND"
[[fault_injection.rules]]
id = "third-write"
method = "postXfer"
operation = "NIXL_WRITE"
inject_on_occurrence = 3
status = "NIXL_ERR_CANCELED"
)"));
    // The first call is injected, so the genuine backend never runs it, yet it still
    // advances the second rule. third-write fires on the third call made, by which point
    // the backend has run one write.
    const auto *first = evaluator.evaluate(backend_method_t::POST_XFER, NIXL_WRITE);
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(first->id, "first-write");
    EXPECT_EQ(evaluator.evaluate(backend_method_t::POST_XFER, NIXL_WRITE), nullptr);
    const auto *third = evaluator.evaluate(backend_method_t::POST_XFER, NIXL_WRITE);
    ASSERT_NE(third, nullptr);
    EXPECT_EQ(third->id, "third-write");
}

TEST(ruleEvaluatorTest, AdvancesEveryMatchingRuleWithIndependentRuntimeCounters) {
    const auto config = makeConfig(R"([[fault_injection.rules]]
id = "first"
method = "connect"
inject_on_occurrence = 1
status = "NIXL_SUCCESS"
[[fault_injection.rules]]
id = "third"
method = "connect"
inject_on_occurrence = 3
status = "NIXL_ERR_REMOTE_DISCONNECT"
)");
    ruleEvaluator first(config), second(config);
    const auto *rule = first.evaluate(backend_method_t::CONNECT, std::nullopt);
    ASSERT_NE(rule, nullptr);
    EXPECT_EQ(rule->id, "first");
    EXPECT_EQ(std::get<nixl_status_t>(rule->action), NIXL_SUCCESS);
    EXPECT_EQ(first.evaluate(backend_method_t::CONNECT, std::nullopt), nullptr);
    rule = first.evaluate(backend_method_t::CONNECT, std::nullopt);
    ASSERT_NE(rule, nullptr);
    EXPECT_EQ(rule->id, "third");
    EXPECT_EQ(first.evaluate(backend_method_t::CONNECT, std::nullopt), nullptr);
    rule = second.evaluate(backend_method_t::CONNECT, std::nullopt);
    ASSERT_NE(rule, nullptr);
    EXPECT_EQ(rule->id, "first");
}

TEST(ruleEvaluatorTest, WildcardAndSpecificRulesCountTheirOwnMatchingCalls) {
    const auto config = makeConfig(R"([[fault_injection.rules]]
id = "any-direction"
method = "prepXfer"
inject_on_occurrence = 1
status = "NIXL_ERR_CANCELED"
[[fault_injection.rules]]
id = "second-write"
method = "prepXfer"
operation = "NIXL_WRITE"
inject_on_occurrence = 2
status = "NIXL_ERR_BACKEND"
)");
    ruleEvaluator mixed(config), writes_only(config);
    const auto *rule = mixed.evaluate(backend_method_t::PREP_XFER, NIXL_READ);
    ASSERT_NE(rule, nullptr);
    EXPECT_EQ(rule->id, "any-direction");
    EXPECT_EQ(mixed.evaluate(backend_method_t::PREP_XFER, NIXL_WRITE), nullptr);
    rule = mixed.evaluate(backend_method_t::PREP_XFER, NIXL_WRITE);
    ASSERT_NE(rule, nullptr);
    EXPECT_EQ(rule->id, "second-write");
    rule = writes_only.evaluate(backend_method_t::PREP_XFER, NIXL_WRITE);
    ASSERT_NE(rule, nullptr);
    EXPECT_EQ(rule->id, "any-direction");
    rule = writes_only.evaluate(backend_method_t::PREP_XFER, NIXL_WRITE);
    ASSERT_NE(rule, nullptr);
    EXPECT_EQ(rule->id, "second-write");
}

TEST(ruleEvaluatorTest, ConcurrentMatchingCallsRespectInjectionCounts) {
    // Eight threads share one evaluator and make 256 calls per method. Check that
    // connect occurrence 17 fires once and disconnect occurrences 31 through 50
    // fire exactly twenty times under contention, leaving both rules spent.
    // Seeded genNotif sampling selects the same occurrences as a sequential run.
    constexpr int thread_count = 8;
    constexpr int calls_per_method_per_thread = 32;
    const auto config = makeConfig(R"(seed = 3
[[fault_injection.rules]]
id = "seventeenth-connect"
method = "connect"
inject_on_occurrence = 17
status = "NIXL_ERR_BACKEND"
[[fault_injection.rules]]
id = "thirty-first-disconnect"
method = "disconnect"
inject_on_occurrence = 31
count = 20
status = "NIXL_ERR_REMOTE_DISCONNECT"
[[fault_injection.rules]]
id = "sampled-notification"
method = "genNotif"
inject_on_occurrence = 1
probability = 0.5
status = "NIXL_ERR_BACKEND"
)");
    ruleEvaluator evaluator(config);
    std::atomic<unsigned> connections{0}, disconnections{0}, notifications{0};
    std::barrier start(thread_count);
    std::vector<std::jthread> workers;
    workers.reserve(thread_count);
    for (int index = 0; index < thread_count; ++index) {
        workers.emplace_back([&] {
            start.arrive_and_wait();
            for (int call = 0; call < calls_per_method_per_thread; ++call) {
                if (evaluator.evaluate(backend_method_t::CONNECT, std::nullopt)) {
                    connections.fetch_add(1, std::memory_order_relaxed);
                }
                if (evaluator.evaluate(backend_method_t::DISCONNECT, std::nullopt)) {
                    disconnections.fetch_add(1, std::memory_order_relaxed);
                }
                if (evaluator.evaluate(backend_method_t::GEN_NOTIF, std::nullopt)) {
                    notifications.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto &worker : workers) {
        worker.join();
    }
    EXPECT_EQ(connections.load(), 1U);
    EXPECT_EQ(disconnections.load(), 20U);
    ruleEvaluator sequential(config);
    unsigned sequential_notifications = 0;
    for (int call = 0; call < thread_count * calls_per_method_per_thread; ++call) {
        if (sequential.evaluate(backend_method_t::GEN_NOTIF, std::nullopt)) {
            ++sequential_notifications;
        }
    }
    EXPECT_EQ(notifications.load(), sequential_notifications);
    EXPECT_EQ(evaluator.evaluate(backend_method_t::CONNECT, std::nullopt), nullptr);
    EXPECT_EQ(evaluator.evaluate(backend_method_t::DISCONNECT, std::nullopt), nullptr);
}

TEST(ruleEvaluatorTest, ConcurrentRulesForSameMethodShareCallOrder) {
    // Every rule here counts every call, so the counters must agree on which call came first.
    // They can only disagree while more than one is still live, which is the opening calls of
    // an evaluator's life; once the rules are spent there is nothing left to order. Racing at
    // a fresh evaluator many times therefore catches what repeated calls on one evaluator miss:
    // with the ordering removed this fails every run, where one evaluator and thirty-two calls
    // needed around two hundred repeats to fail once.
    constexpr int rule_count = 8;
    constexpr int thread_count = 4;
    constexpr int attempts = 400;

    std::string rules;
    for (int occurrence = 1; occurrence <= rule_count; ++occurrence) {
        rules += "[[fault_injection.rules]]\nid = \"rule-" + std::to_string(occurrence) +
            "\"\nmethod = \"connect\"\ninject_on_occurrence = " + std::to_string(occurrence) +
            "\nstatus = \"NIXL_ERR_BACKEND\"\n";
    }
    const faultConfig config = makeConfig(rules);

    // Rebuilt by the controller between phases; the barriers publish it to the workers.
    std::optional<ruleEvaluator> evaluator;
    std::atomic<unsigned> selections{0};
    std::barrier ready(thread_count + 1);
    std::barrier finished(thread_count + 1);

    std::vector<std::jthread> workers;
    workers.reserve(thread_count);
    for (int index = 0; index < thread_count; ++index) {
        workers.emplace_back([&] {
            for (int attempt = 0; attempt < attempts; ++attempt) {
                ready.arrive_and_wait();
                // Enough calls between them to spend every rule, so a lost claim shows up as a
                // rule that never selected rather than as one that had no call to fire on.
                for (int call = 0; call < rule_count; ++call) {
                    if (evaluator->evaluate(backend_method_t::CONNECT, std::nullopt)) {
                        selections.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                finished.arrive_and_wait();
            }
        });
    }

    // A call that claims two rules can only report one, so the other is spent unseen and the
    // tally falls short. Summed rather than checked inside the loop so that a regression
    // reports once instead of four hundred times.
    unsigned attempts_short = 0;
    for (int attempt = 0; attempt < attempts; ++attempt) {
        evaluator.emplace(config);
        selections.store(0, std::memory_order_relaxed);
        ready.arrive_and_wait();
        finished.arrive_and_wait();
        if (selections.load(std::memory_order_relaxed) != rule_count) {
            ++attempts_short;
        }
    }
    EXPECT_EQ(attempts_short, 0U) << attempts_short << " of " << attempts
                                  << " concurrent runs lost a rule to counters that disagreed "
                                     "about call order";
}

} // namespace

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

#ifndef NIXL_SRC_PLUGINS_FAULT_INJECTION_FAULT_CONFIG_H
#define NIXL_SRC_PLUGINS_FAULT_INJECTION_FAULT_CONFIG_H

#include "nixl_types.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iosfwd>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace nixl::fault {

/** Status-returning backend methods supported by schema version 1. */
enum class backend_method_t {
    REGISTER_MEM,
    DEREGISTER_MEM,
    CONNECT,
    DISCONNECT,
    UNLOAD_MD,
    PREP_XFER,
    POST_XFER,
    CHECK_XFER,
    RELEASE_REQ_H,
    PREP_MEM_VIEW,
    GET_PUBLIC_DATA,
    GET_CONN_INFO,
    LOAD_REMOTE_CONN_INFO,
    LOAD_REMOTE_MD,
    LOAD_LOCAL_MD,
    GET_NOTIFS,
    GEN_NOTIF,
    QUERY_MEM,
    ESTIMATE_XFER_COST,
    COUNT,
};

struct methodProperties {
    backend_method_t method;
    bool carriesOperation = false;
    bool carriesPeer = false;
    bool writesOutputOnSuccess = false;
    bool releaseOnError = false;
};

inline constexpr std::pair<std::string_view, methodProperties> methods[] = {
    {"registerMem", {.method = backend_method_t::REGISTER_MEM, .writesOutputOnSuccess = true}},
    {"deregisterMem", {.method = backend_method_t::DEREGISTER_MEM, .releaseOnError = true}},
    {"connect", {.method = backend_method_t::CONNECT, .carriesPeer = true}},
    {"disconnect",
     {.method = backend_method_t::DISCONNECT, .carriesPeer = true, .releaseOnError = true}},
    {"unloadMD", {.method = backend_method_t::UNLOAD_MD, .releaseOnError = true}},
    {"prepXfer",
     {.method = backend_method_t::PREP_XFER,
      .carriesOperation = true,
      .carriesPeer = true,
      .writesOutputOnSuccess = true}},
    {"postXfer",
     {.method = backend_method_t::POST_XFER,
      .carriesOperation = true,
      .carriesPeer = true,
      .writesOutputOnSuccess = true}},
    {"checkXfer", {.method = backend_method_t::CHECK_XFER}},
    {"releaseReqH", {.method = backend_method_t::RELEASE_REQ_H}},
    {"prepMemView", {.method = backend_method_t::PREP_MEM_VIEW, .writesOutputOnSuccess = true}},
    {"getPublicData", {.method = backend_method_t::GET_PUBLIC_DATA, .writesOutputOnSuccess = true}},
    {"getConnInfo", {.method = backend_method_t::GET_CONN_INFO, .writesOutputOnSuccess = true}},
    {"loadRemoteConnInfo",
     {.method = backend_method_t::LOAD_REMOTE_CONN_INFO, .carriesPeer = true}},
    {"loadRemoteMD",
     {.method = backend_method_t::LOAD_REMOTE_MD,
      .carriesPeer = true,
      .writesOutputOnSuccess = true}},
    {"loadLocalMD", {.method = backend_method_t::LOAD_LOCAL_MD, .writesOutputOnSuccess = true}},
    {"getNotifs", {.method = backend_method_t::GET_NOTIFS}},
    {"genNotif", {.method = backend_method_t::GEN_NOTIF, .carriesPeer = true}},
    {"queryMem", {.method = backend_method_t::QUERY_MEM, .writesOutputOnSuccess = true}},
    {"estimateXferCost",
     {.method = backend_method_t::ESTIMATE_XFER_COST,
      .carriesOperation = true,
      .carriesPeer = true,
      .writesOutputOnSuccess = true}},
};

static_assert(
    [] {
        if (std::size(methods) != static_cast<size_t>(backend_method_t::COUNT)) {
            return false;
        }
        for (size_t i = 0; i < std::size(methods); ++i) {
            if (static_cast<size_t>(methods[i].second.method) != i) {
                return false;
            }
        }
        return true;
    }(),
    "List every backend method in enum order");

[[nodiscard]] constexpr methodProperties
properties(backend_method_t method) {
    const auto index = static_cast<size_t>(method);
    return index < std::size(methods) ? methods[index].second : methodProperties{.method = method};
}

/** Whether the method takes a transfer operation argument.
 *
 * Opaque request handles expose no transfer operation; these methods take one directly.
 * A rule may name an operation only for these methods, and a caller evaluating one must
 * supply the operation it was called with.
 */
[[nodiscard]] constexpr bool
carriesOperation(backend_method_t method) {
    return properties(method).carriesOperation;
}

/** Whether this status reports a failure rather than a result. */
[[nodiscard]] bool
isErrorStatus(nixl_status_t status);

/** Whether a successful call must write an output argument the caller then reads.
 *
 * Injection substitutes a status for a call that never ran, so a non-error status here leaves
 * core reading an argument nothing filled in. The crash that follows belongs to the harness
 * rather than the system under test, so these methods take error statuses only. The rest keep
 * the whole vocabulary, getNotifs included: core clears its list before each call, so a call
 * that writes nothing truthfully reports no notifications.
 */
[[nodiscard]] bool
writesOutputOnSuccess(backend_method_t method);

/** Whether core drops the resource even on failure, so an injected error must run cleanup. */
[[nodiscard]] bool
releaseOnError(backend_method_t method);

[[nodiscard]] std::string_view
methodName(backend_method_t method);

[[nodiscard]] std::string_view
statusName(nixl_status_t status);

[[nodiscard]] std::string_view
operationName(nixl_xfer_op_t operation);

/** Writes a value as a TOML basic string, so a logged agent name can be pasted into a rule. */
struct tomlQuoted {
    std::string_view value;
};

std::ostream &
operator<<(std::ostream &out, const tomlQuoted &quoted);

/** A validated rule definition. Occurrence counters belong to the runtime evaluator.
 *
 * Rules within one configuration never overlap, so at most one rule fires on any call and
 * the evaluator needs no precedence order. Omitted operation and peer fields match any value.
 */
struct faultRule {
    std::string id;
    backend_method_t method{};
    std::optional<nixl_xfer_op_t> operation;
    std::optional<std::string> peer;
    uint64_t injectOnOccurrence{};
    std::variant<nixl_status_t, std::chrono::milliseconds> action;
    uint64_t count = 1;
    std::optional<double> probability;

    bool
    operator==(const faultRule &) const = default;

    /** Whether a single call can advance both rules' counters. */
    [[nodiscard]] bool
    sharesCallsWith(const faultRule &other) const {
        return method == other.method &&
            (!operation || !other.operation || operation == other.operation) &&
            (!peer || !other.peer || peer == other.peer);
    }

    [[nodiscard]] bool
    samples() const {
        return probability && *probability < 1;
    }

    [[nodiscard]] uint64_t
    lastOccurrence() const {
        // Both TOML integers fit in int64_t, so their sum fits in uint64_t.
        return probability ? std::numeric_limits<uint64_t>::max() : injectOnOccurrence + count - 1;
    }
};

/** Owns a validated configuration snapshot.
 *
 * Example configuration targeting the first postXfer write:
 * @code{.toml}
 * [fault_injection]
 * schema_version = 1
 * experiment_id = "fail-first-write"
 * real_plugin_path = "/usr/lib/nixl/plugins/libplugin_UCX.so"
 *
 * [[fault_injection.rules]]
 * id = "first-write"
 * method = "postXfer"
 * operation = "NIXL_WRITE"
 * inject_on_occurrence = 1
 * status = "NIXL_ERR_BACKEND"
 * @endcode
 */
class faultConfig {
public:
    bool
    operator==(const faultConfig &) const = default;

    /** Parse schema version 1. Throws std::invalid_argument for invalid TOML or schema. */
    [[nodiscard]] static faultConfig
    parse(std::string_view text);

    /** Read and parse one file. Throws std::runtime_error for file access failures, and
     * std::invalid_argument for invalid TOML or schema, with the path prepended.
     */
    [[nodiscard]] static faultConfig
    load(const std::filesystem::path &path);

    [[nodiscard]] const std::string &
    getExperimentId() const {
        return experimentId_;
    }

    /** Stable CRC32C checksum of the original TOML bytes, for run correlation. */
    [[nodiscard]] const std::string &
    getDigest() const {
        return digest_;
    }

    [[nodiscard]] const std::filesystem::path &
    getRealPluginPath() const {
        return realPluginPath_;
    }

    [[nodiscard]] const std::vector<faultRule> &
    getRules() const {
        return rules_;
    }

    /** Configured sampling seed, or nullopt when the evaluator should draw one. */
    [[nodiscard]] std::optional<uint64_t>
    getSeed() const {
        return seed_;
    }

private:
    faultConfig() = default;

    std::string experimentId_;
    // CRC32C checksum of the TOML bytes, used to correlate configuration and injection logs.
    std::string digest_;
    std::filesystem::path realPluginPath_;
    std::vector<faultRule> rules_;
    std::optional<uint64_t> seed_;
};

} // namespace nixl::fault

#endif

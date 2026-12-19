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

#include "fault_config.h"

#include "table_scope.h"
#include "common/scoped_fd.h"

#include <absl/crc/crc32c.h>
#include <toml++/toml.hpp>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <iomanip>
#include <initializer_list>
#include <limits>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

namespace nixl::fault {

bool
carriesOperation(backend_method_t method) {
    return method == backend_method_t::PREP_XFER || method == backend_method_t::POST_XFER ||
        method == backend_method_t::ESTIMATE_XFER_COST;
}

bool
writesOutputOnSuccess(backend_method_t method) {
    // Classify by the method's own signature. The true arm is every method whose success
    // contract fills a non-const reference argument that core then reads, whether that is a
    // handle, a metadata pointer, a string, or a measurement. The false arm is the methods whose
    // returned status is the whole answer; checkXfer is the clearest of those, and injecting
    // NIXL_SUCCESS on it is a real fault rather than a lie, because it reports a transfer as
    // finished.
    //
    // getNotifs is the deliberate exception, an output argument sitting in the false arm. Core
    // clears the list before every call, so a call that writes nothing reports no notifications
    // rather than stale ones, which makes an injected success a dropped-notification fault.
    switch (method) {
    case backend_method_t::REGISTER_MEM:
    case backend_method_t::PREP_XFER:
    case backend_method_t::POST_XFER:
    case backend_method_t::PREP_MEM_VIEW:
    case backend_method_t::GET_PUBLIC_DATA:
    case backend_method_t::GET_CONN_INFO:
    case backend_method_t::LOAD_REMOTE_MD:
    case backend_method_t::LOAD_LOCAL_MD:
    case backend_method_t::QUERY_MEM:
    case backend_method_t::ESTIMATE_XFER_COST:
        return true;
    case backend_method_t::DEREGISTER_MEM:
    case backend_method_t::CONNECT:
    case backend_method_t::DISCONNECT:
    case backend_method_t::UNLOAD_MD:
    case backend_method_t::CHECK_XFER:
    case backend_method_t::RELEASE_REQ_H:
    case backend_method_t::LOAD_REMOTE_CONN_INFO:
    case backend_method_t::GET_NOTIFS:
    case backend_method_t::GEN_NOTIF:
        return false;
    }
    return false;
}

bool
isErrorStatus(nixl_status_t status) {
    switch (status) {
    case NIXL_SUCCESS:
    case NIXL_IN_PROG:
        return false;
    case NIXL_ERR_NOT_POSTED:
    case NIXL_ERR_INVALID_PARAM:
    case NIXL_ERR_BACKEND:
    case NIXL_ERR_NOT_FOUND:
    case NIXL_ERR_MISMATCH:
    case NIXL_ERR_NOT_ALLOWED:
    case NIXL_ERR_REPOST_ACTIVE:
    case NIXL_ERR_UNKNOWN:
    case NIXL_ERR_NOT_SUPPORTED:
    case NIXL_ERR_REMOTE_DISCONNECT:
    case NIXL_ERR_CANCELED:
    case NIXL_ERR_NO_TELEMETRY:
        return true;
    }
    // Unreachable for the statuses a rule can name, which the table above fixes. An
    // unclassified value counts as a non-error so it meets the output check rather than
    // slipping past it.
    return false;
}

namespace {

    bool
    carriesPeer(backend_method_t method) {
        return carriesOperation(method) || method == backend_method_t::CONNECT ||
            method == backend_method_t::DISCONNECT ||
            method == backend_method_t::LOAD_REMOTE_CONN_INFO ||
            method == backend_method_t::LOAD_REMOTE_MD || method == backend_method_t::GEN_NOTIF;
    }

    constexpr std::pair<std::string_view, backend_method_t> methods[] = {
        {"registerMem", backend_method_t::REGISTER_MEM},
        {"deregisterMem", backend_method_t::DEREGISTER_MEM},
        {"connect", backend_method_t::CONNECT},
        {"disconnect", backend_method_t::DISCONNECT},
        {"unloadMD", backend_method_t::UNLOAD_MD},
        {"prepXfer", backend_method_t::PREP_XFER},
        {"postXfer", backend_method_t::POST_XFER},
        {"checkXfer", backend_method_t::CHECK_XFER},
        {"releaseReqH", backend_method_t::RELEASE_REQ_H},
        {"prepMemView", backend_method_t::PREP_MEM_VIEW},
        {"getPublicData", backend_method_t::GET_PUBLIC_DATA},
        {"getConnInfo", backend_method_t::GET_CONN_INFO},
        {"loadRemoteConnInfo", backend_method_t::LOAD_REMOTE_CONN_INFO},
        {"loadRemoteMD", backend_method_t::LOAD_REMOTE_MD},
        {"loadLocalMD", backend_method_t::LOAD_LOCAL_MD},
        {"getNotifs", backend_method_t::GET_NOTIFS},
        {"genNotif", backend_method_t::GEN_NOTIF},
        {"queryMem", backend_method_t::QUERY_MEM},
        {"estimateXferCost", backend_method_t::ESTIMATE_XFER_COST},
    };

    constexpr std::pair<std::string_view, nixl_status_t> statuses[] = {
        {"NIXL_SUCCESS", NIXL_SUCCESS},
        {"NIXL_IN_PROG", NIXL_IN_PROG},
        {"NIXL_ERR_NOT_POSTED", NIXL_ERR_NOT_POSTED},
        {"NIXL_ERR_INVALID_PARAM", NIXL_ERR_INVALID_PARAM},
        {"NIXL_ERR_BACKEND", NIXL_ERR_BACKEND},
        {"NIXL_ERR_NOT_FOUND", NIXL_ERR_NOT_FOUND},
        {"NIXL_ERR_MISMATCH", NIXL_ERR_MISMATCH},
        {"NIXL_ERR_NOT_ALLOWED", NIXL_ERR_NOT_ALLOWED},
        {"NIXL_ERR_REPOST_ACTIVE", NIXL_ERR_REPOST_ACTIVE},
        {"NIXL_ERR_UNKNOWN", NIXL_ERR_UNKNOWN},
        {"NIXL_ERR_NOT_SUPPORTED", NIXL_ERR_NOT_SUPPORTED},
        {"NIXL_ERR_REMOTE_DISCONNECT", NIXL_ERR_REMOTE_DISCONNECT},
        {"NIXL_ERR_CANCELED", NIXL_ERR_CANCELED},
        {"NIXL_ERR_NO_TELEMETRY", NIXL_ERR_NO_TELEMETRY},
    };


    constexpr std::pair<std::string_view, nixl_xfer_op_t> operations[] = {
        {"NIXL_READ", NIXL_READ},
        {"NIXL_WRITE", NIXL_WRITE},
    };

    toml::table
    parseDocument(std::string_view text) {
        try {
            return toml::parse(text);
        }
        catch (const toml::parse_error &error) {
            std::ostringstream message;
            message << "Invalid fault configuration TOML: " << error;
            throw std::invalid_argument(message.str());
        }
    }

    faultRule
    parseRule(const tableScope &fields) {
        fields.rejectUnknownKeysAndThrow({"id",
                                          "method",
                                          "operation",
                                          "peer",
                                          "inject_on_occurrence",
                                          "count",
                                          "probability",
                                          "match_all_calls",
                                          "status",
                                          "delay_ms"});
        faultRule rule;
        rule.id = fields.requiredString("id");
        rule.method = fields.requiredSymbol("method", methods);
        if (fields.contains("status") == fields.contains("delay_ms")) {
            fields.rejectAndThrow("status", "specify exactly one of status and delay_ms");
        }
        if (fields.contains("delay_ms")) {
            const auto delay = fields.positiveInteger("delay_ms");
            if (delay > std::numeric_limits<uint32_t>::max()) {
                fields.rejectAndThrow("delay_ms", "must fit in an unsigned 32-bit integer");
            }
            rule.action = std::chrono::milliseconds(delay);
        } else {
            const auto status = fields.requiredSymbol("status", statuses);
            // Both non-error statuses promise core a result the suppressed call never produced.
            if (!isErrorStatus(status) && writesOutputOnSuccess(rule.method)) {
                fields.rejectAndThrow("status",
                                      std::string(statusName(status)) + " would leave " +
                                          std::string(methodName(rule.method)) +
                                          "'s output argument unwritten, and injection cannot "
                                          "fabricate one; this method takes error statuses only");
            }
            rule.action = status;
        }
        rule.injectOnOccurrence = fields.positiveInteger("inject_on_occurrence");
        if (fields.contains("count")) {
            rule.count = fields.positiveInteger("count");
        }
        if (fields.contains("probability")) {
            if (fields.contains("count")) {
                fields.rejectAndThrow("probability", "cannot be combined with count");
            }
            rule.probability = fields.probability("probability");
        }
        if (fields.optionalFlag("match_all_calls")) {
            if (fields.contains("count") || rule.probability) {
                fields.rejectAndThrow("match_all_calls",
                                      "cannot be combined with count or probability");
            }
            rule.probability = 1.0;
        }
        if (fields.contains("operation")) {
            if (!carriesOperation(rule.method)) {
                fields.rejectAndThrow("operation", "method has no transfer operation argument");
            }
            rule.operation = fields.requiredSymbol("operation", operations);
        }
        if (fields.contains("peer")) {
            if (!carriesPeer(rule.method)) {
                fields.rejectAndThrow("peer", "method has no peer argument");
            }
            rule.peer = fields.requiredString("peer");
        }
        return rule;
    }

    // Returns why one call can fire both rules, or an empty string if it cannot.
    // A broader rule must finish firing before a narrower rule that it contains starts.
    std::string
    overlapReason(const faultRule &rule, const faultRule &earlier) {
        if (!rule.sharesCallsWith(earlier)) {
            return {};
        }
        if (rule.peer != earlier.peer) {
            const auto &all_peers = rule.peer ? earlier : rule;
            const auto &one_peer = rule.peer ? rule : earlier;
            if (all_peers.operation && !one_peer.operation) {
                // Other peers and the opposite direction can advance either counter alone.
                return "the peer-only and operation-only rules can fire on the same call";
            }
            if (all_peers.lastOccurrence() < one_peer.injectOnOccurrence) {
                return {};
            }
            return "the all-peer rule can fire on the same call as the rule for one peer";
        }
        if (rule.operation == earlier.operation) {
            if (rule.lastOccurrence() < earlier.injectOnOccurrence ||
                earlier.lastOccurrence() < rule.injectOnOccurrence) {
                return {};
            }
            // Intersecting ranges share their later start.
            return "same method and operation, and both can fire on occurrence " +
                std::to_string(std::max(rule.injectOnOccurrence, earlier.injectOnOccurrence));
        }
        // Exactly one of the two omits the operation.
        const faultRule &wildcard = rule.operation ? earlier : rule;
        const faultRule &directional = rule.operation ? rule : earlier;
        if (wildcard.lastOccurrence() < directional.injectOnOccurrence) {
            return {};
        }
        return "the rule without an operation counts both directions, so its occurrence " +
            std::to_string(std::max(wildcard.injectOnOccurrence, directional.injectOnOccurrence)) +
            " can be occurrence " + std::to_string(directional.injectOnOccurrence) +
            " of the directional rule";
    }

    std::vector<faultRule>
    parseRules(const tableScope &section) {
        std::vector<faultRule> rules;
        const auto *array = section.optionalArray("rules");
        if (array == nullptr) {
            return rules;
        }
        std::unordered_set<std::string> identifiers;
        for (size_t index = 0; index < array->size(); ++index) {
            const auto element = "rules[" + std::to_string(index) + "]";
            const auto *table = (*array)[index].as_table();
            if (table == nullptr) {
                section.rejectAndThrow(element, "must be a table");
            }
            auto rule = parseRule(section.child(*table, element));
            if (!identifiers.insert(rule.id).second) {
                section.rejectAndThrow(element + ".id", "duplicate rule ID '" + rule.id + "'");
            }
            for (const auto &earlier : rules) {
                const auto reason = overlapReason(rule, earlier);
                if (!reason.empty()) {
                    section.rejectAndThrow(element,
                                           "overlaps rule '" + earlier.id + "': " + reason);
                }
            }
            rules.push_back(std::move(rule));
        }
        return rules;
    }

    std::string
    readFile(const std::filesystem::path &path) {
        // A replacement may be a FIFO. Open without blocking and check the opened inode.
        scopedFd file(open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
        if (!file.valid()) {
            throw std::system_error(errno,
                                    std::generic_category(),
                                    "Cannot open fault configuration: " + path.string());
        }
        struct stat info;
        if (fstat(file.get(), &info) < 0) {
            throw std::system_error(errno,
                                    std::generic_category(),
                                    "Cannot stat fault configuration: " + path.string());
        }
        if (!S_ISREG(info.st_mode)) {
            throw std::runtime_error("Not a regular file, cannot read fault configuration: " +
                                     path.string());
        }
        std::string text;
        char buffer[4096];
        for (;;) {
            const auto count = read(file.get(), buffer, sizeof(buffer));
            if (count > 0) {
                text.append(buffer, count);
            } else if (count == 0) {
                return text;
            } else if (errno != EINTR) {
                throw std::system_error(errno,
                                        std::generic_category(),
                                        "Cannot read fault configuration: " + path.string());
            }
        }
    }

    // These tables and the fallback reference string literals; returned views stay
    // valid while this library remains loaded.
    template<class T, size_t N>
    std::string_view
    symbolName(T symbol, const std::pair<std::string_view, T> (&symbols)[N]) {
        for (const auto &[name, value] : symbols) {
            if (value == symbol) {
                return name;
            }
        }
        return "unknown";
    }

} // namespace

std::string_view
methodName(backend_method_t method) {
    return symbolName(method, methods);
}

std::string_view
statusName(nixl_status_t status) {
    return symbolName(status, statuses);
}

std::string_view
operationName(nixl_xfer_op_t operation) {
    return symbolName(operation, operations);
}

std::ostream &
operator<<(std::ostream &out, const tomlQuoted &quoted) {
    out << '"';
    for (const char character : quoted.value) {
        const auto byte = static_cast<unsigned char>(character);
        if (character == '"' || character == '\\') {
            out << '\\' << character;
        } else if (byte < 0x20 || byte == 0x7F) {
            constexpr std::string_view hex = "0123456789ABCDEF";
            out << "\\u00" << hex[byte >> 4] << hex[byte & 0xF];
        } else {
            out << character;
        }
    }
    return out << '"';
}

faultConfig
faultConfig::parse(std::string_view text) {
    const auto document = parseDocument(text);
    const tableScope root(document, "");
    root.rejectUnknownKeysAndThrow({"fault_injection"});
    const auto *table = document["fault_injection"].as_table();
    if (table == nullptr) {
        root.rejectAndThrow("fault_injection", "must be a table");
    }

    const auto section = root.child(*table, "fault_injection");
    section.rejectUnknownKeysAndThrow(
        {"schema_version", "experiment_id", "real_plugin_path", "seed", "rules"});
    if (section.requiredInteger("schema_version") != 1) {
        section.rejectAndThrow("schema_version", "must be integer 1");
    }

    faultConfig config;
    config.experimentId_ = section.requiredString("experiment_id");
    config.realPluginPath_ = section.requiredString("real_plugin_path");
    if (!config.realPluginPath_.is_absolute()) {
        section.rejectAndThrow("real_plugin_path", "must be an absolute path");
    }
    if (!config.realPluginPath_.has_filename()) {
        section.rejectAndThrow("real_plugin_path", "must name a file, not a directory");
    }
    if (section.contains("seed")) {
        const auto seed = section.requiredInteger("seed");
        if (seed < 0) {
            section.rejectAndThrow("seed", "must be a non-negative integer");
        }
        config.seed_ = static_cast<uint64_t>(seed);
    }
    config.rules_ = parseRules(section);
    const auto digest = static_cast<uint32_t>(absl::ComputeCrc32c(text));
    std::ostringstream fingerprint;
    fingerprint << "crc32c:" << std::hex << std::setfill('0') << std::setw(8) << digest;
    config.digest_ = fingerprint.str();
    return config;
}

faultConfig
faultConfig::load(const std::filesystem::path &path) {
    const auto text = readFile(path);
    try {
        return parse(text);
    }
    catch (const std::invalid_argument &error) {
        throw std::invalid_argument(path.string() + ": " + error.what());
    }
}

} // namespace nixl::fault

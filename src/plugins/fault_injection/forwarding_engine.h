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
#ifndef NIXL_FAULT_INJECTION_FORWARDING_ENGINE_H
#define NIXL_FAULT_INJECTION_FORWARDING_ENGINE_H

#include "engine_ptr.h"
#include "fault_runtime.h"

#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace nixl::fault {

// Owns an initialized engine; opaque handles remain owned by that engine.
// Base-class getters expose a snapshot of initialization state. The nonvirtual
// telemetry getter reads this wrapper's own queue, which stays empty; core does
// not currently drain backend telemetry queues, so no events are lost.
class forwardingEngine : public nixlBackendEngine {
public:
    forwardingEngine(const nixlBackendInitParams *params,
                     engine_ptr_t engine,
                     std::shared_ptr<faultRuntime> runtime = nullptr,
                     std::shared_ptr<liveRuntime> updates = nullptr)
        : nixlBackendEngine(validateParams(params), snapshotCapabilities(engine.get())),
          runtime_(std::move(runtime)),
          updates_(std::move(updates)),
          engine_(std::move(engine)) {
        if (!engine_) {
            throw std::invalid_argument("A wrapped backend engine is required");
        }
        if (getType() != engine_->getType()) {
            throw std::invalid_argument(
                "Wrapped backend type does not match initialization parameters");
        }
        initErr = engine_->getInitErr();
        // Adopt engine-discovered keys, preserve caller-only keys, and reject conflicts.
        for (const auto &[key, value] : engine_->getCustomParams()) {
            static_cast<void>(setInitParam(key, value));
            if (getCustomParams().at(key) != value) {
                throw std::invalid_argument(
                    "Wrapped backend parameters do not match initialization parameters");
            }
        }
    }

    bool
    supportsRemote() const override {
        return engine_->supportsRemote();
    }

    bool
    supportsLocal() const override {
        return engine_->supportsLocal();
    }

    bool
    supportsNotif() const override {
        return engine_->supportsNotif();
    }

    nixl_mem_list_t
    getSupportedMems() const override {
        return engine_->getSupportedMems();
    }

    nixl_status_t
    registerMem(const nixlBlobDesc &mem, const nixl_mem_t &type, nixlBackendMD *&out) override {
        return forward<backend_method_t::REGISTER_MEM>(
            [&] { return engine_->registerMem(mem, type, out); });
    }

    nixl_status_t
    deregisterMem(nixlBackendMD *meta) override {
        return forward<backend_method_t::DEREGISTER_MEM>(
            [&] { return engine_->deregisterMem(meta); });
    }

    nixl_status_t
    connect(const std::string &peer) override {
        return forward<backend_method_t::CONNECT>(peer, [&] { return engine_->connect(peer); });
    }

    nixl_status_t
    disconnect(const std::string &peer) override {
        return forward<backend_method_t::DISCONNECT>(peer,
                                                     [&] { return engine_->disconnect(peer); });
    }

    nixl_status_t
    unloadMD(nixlBackendMD *meta) override {
        return forward<backend_method_t::UNLOAD_MD>([&] { return engine_->unloadMD(meta); });
    }

    nixl_status_t
    prepXfer(const nixl_xfer_op_t &operation,
             const nixl_meta_dlist_t &local,
             const nixl_meta_dlist_t &remote,
             const std::string &peer,
             nixlBackendReqH *&handle,
             const nixl_opt_b_args_t *args = nullptr) const override {
        return forward<backend_method_t::PREP_XFER>(operation, peer, [&] {
            return engine_->prepXfer(operation, local, remote, peer, handle, args);
        });
    }

    nixlXferPrepResult
    prepXfer(nixl_xfer_op_t operation,
             const nixlXferDescs &descs,
             const std::string &peer,
             nixlBackendReqH *&handle,
             const nixl_opt_b_args_t *args = nullptr) const override {
        nixlXferPrepResult result{};
        result.status = forward<backend_method_t::PREP_XFER>(operation, peer, [&] {
            result = engine_->prepXfer(operation, descs, peer, handle, args);
            return result.status;
        });
        return result;
    }

    nixl_status_t
    postXfer(const nixl_xfer_op_t &operation,
             const nixl_meta_dlist_t &local,
             const nixl_meta_dlist_t &remote,
             const std::string &peer,
             nixlBackendReqH *&handle,
             const nixl_opt_b_args_t *args = nullptr) const override {
        return forward<backend_method_t::POST_XFER>(operation, peer, [&] {
            return engine_->postXfer(operation, local, remote, peer, handle, args);
        });
    }

    nixl_status_t
    checkXfer(nixlBackendReqH *handle) const override {
        return forward<backend_method_t::CHECK_XFER>([&] { return engine_->checkXfer(handle); });
    }

    void
    cancelXfer(nixlBackendReqH *handle) const override {
        engine_->cancelXfer(handle);
    }

    // Core keeps the request after a failed release. Do not release it here.
    nixl_status_t
    releaseReqH(nixlBackendReqH *handle) const override {
        return forward<backend_method_t::RELEASE_REQ_H>(
            [&] { return engine_->releaseReqH(handle); });
    }

    nixl_status_t
    prepMemView(const nixl_remote_meta_dlist_t &descs,
                nixlMemViewH &handle,
                const nixl_opt_b_args_t *args = nullptr) const override {
        return forward<backend_method_t::PREP_MEM_VIEW>(
            [&] { return engine_->prepMemView(descs, handle, args); });
    }

    nixl_status_t
    prepMemView(const nixl_meta_dlist_t &descs,
                nixlMemViewH &handle,
                const nixl_opt_b_args_t *args = nullptr) const override {
        return forward<backend_method_t::PREP_MEM_VIEW>(
            [&] { return engine_->prepMemView(descs, handle, args); });
    }

    void
    releaseMemView(nixlMemViewH handle) const override {
        engine_->releaseMemView(handle);
    }

    nixl_status_t
    getPublicData(const nixlBackendMD *meta, std::string &data) const override {
        return forward<backend_method_t::GET_PUBLIC_DATA>(
            [&] { return engine_->getPublicData(meta, data); });
    }

    nixl_status_t
    getConnInfo(std::string &data) const override {
        return forward<backend_method_t::GET_CONN_INFO>([&] { return engine_->getConnInfo(data); });
    }

    nixl_status_t
    loadRemoteConnInfo(const std::string &peer, const std::string &data) override {
        return forward<backend_method_t::LOAD_REMOTE_CONN_INFO>(
            peer, [&] { return engine_->loadRemoteConnInfo(peer, data); });
    }

    nixl_status_t
    loadRemoteMD(const nixlBlobDesc &desc,
                 const nixl_mem_t &type,
                 const std::string &peer,
                 nixlBackendMD *&out) override {
        return forward<backend_method_t::LOAD_REMOTE_MD>(
            peer, [&] { return engine_->loadRemoteMD(desc, type, peer, out); });
    }

    nixl_status_t
    loadLocalMD(nixlBackendMD *meta, nixlBackendMD *&out) override {
        return forward<backend_method_t::LOAD_LOCAL_MD>(
            [&] { return engine_->loadLocalMD(meta, out); });
    }

    nixl_status_t
    getNotifs(notif_list_t &notifs) override {
        return forward<backend_method_t::GET_NOTIFS>([&] { return engine_->getNotifs(notifs); });
    }

    nixl_status_t
    genNotif(const std::string &peer, const std::string &message) const override {
        return forward<backend_method_t::GEN_NOTIF>(
            peer, [&] { return engine_->genNotif(peer, message); });
    }

    nixl_status_t
    queryMem(const nixl_reg_dlist_t &descs,
             std::vector<nixl_query_resp_t> &responses) const override {
        return forward<backend_method_t::QUERY_MEM>(
            [&] { return engine_->queryMem(descs, responses); });
    }

    nixl_status_t
    estimateXferCost(const nixl_xfer_op_t &operation,
                     const nixl_meta_dlist_t &local,
                     const nixl_meta_dlist_t &remote,
                     const std::string &peer,
                     nixlBackendReqH *const &handle,
                     std::chrono::microseconds &duration,
                     std::chrono::microseconds &margin,
                     nixl_cost_t &method,
                     const nixl_opt_args_t *args = nullptr) const override {
        return forward<backend_method_t::ESTIMATE_XFER_COST>(operation, peer, [&] {
            return engine_->estimateXferCost(
                operation, local, remote, peer, handle, duration, margin, method, args);
        });
    }

private:
    static nixl_backend_capability_t
    snapshotCapabilities(const nixlBackendEngine *engine) {
        auto capabilities = nixl_backend_capability_t::NONE;
        if (engine) {
            for (const auto capability : {nixl_backend_capability_t::REMOTE,
                                          nixl_backend_capability_t::LOCAL,
                                          nixl_backend_capability_t::NOTIF,
                                          nixl_backend_capability_t::TRACE_CONTEXT,
                                          nixl_backend_capability_t::XFER_CANCEL,
                                          nixl_backend_capability_t::TRANSFORM,
                                          nixl_backend_capability_t::NOTIF_CALLBACK,
                                          nixl_backend_capability_t::COMPLETION,
                                          nixl_backend_capability_t::PREP_RAW_DESCS}) {
                if (engine->supportsCapability(capability)) {
                    capabilities = capabilities | capability;
                }
            }
        }
        return capabilities;
    }

    // Require the selectors declared by the method table even in release builds.
    template<backend_method_t method>
    nixl_status_t
    forward(const auto &call) const {
        static_assert(!properties(method).carriesPeer && !properties(method).carriesOperation);
        return applyFault(method, std::nullopt, {}, call);
    }

    template<backend_method_t method>
    nixl_status_t
    forward(const auto &peer, const auto &call) const {
        static_assert(properties(method).carriesPeer && !properties(method).carriesOperation);
        return applyFault(method, std::nullopt, peer, call);
    }

    template<backend_method_t method>
    nixl_status_t
    forward(nixl_xfer_op_t operation, const auto &peer, const auto &call) const {
        static_assert(properties(method).carriesPeer && properties(method).carriesOperation);
        return applyFault(method, operation, peer, call);
    }

    // Apply any selected fault, then forward the call unless a status was injected.
    nixl_status_t
    applyFault(backend_method_t method,
               std::optional<nixl_xfer_op_t> operation,
               std::string_view peer,
               const auto &call) const {
        // Use the same rules through delay-end logging, even if the watcher replaces them.
        auto *runtime = updates_ ? updates_->get() : runtime_.get();
        if (!runtime) {
            return call();
        }
        const auto outcome = runtime->evaluate(method, operation, peer);
        if (outcome.status) {
            // Core drops these resources even on failure. An injected success simulates
            // cleanup claimed but never performed.
            if (releaseOnError(method) && isErrorStatus(*outcome.status)) {
                call();
            }
            return *outcome.status;
        }
        const auto status = call();
        if (outcome.delayRule) {
            runtime->logDelayEnd(*outcome.delayRule, outcome.occurrence, operation, peer, status);
        }
        return status;
    }

    // Validate before the base constructor dereferences params; a null parameter map is valid.
    static const nixlBackendInitParams *
    validateParams(const nixlBackendInitParams *params) {
        if (!params) {
            throw std::invalid_argument("Backend initialization parameters are required");
        }
        return params;
    }

    std::shared_ptr<faultRuntime> runtime_;
    std::shared_ptr<liveRuntime> updates_;
    // Own the genuine engine and invoke its deleter on destruction or constructor failure.
    engine_ptr_t engine_;
};

} // namespace nixl::fault

#endif

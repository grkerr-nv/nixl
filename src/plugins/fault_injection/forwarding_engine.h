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
        return forward(backend_method_t::REGISTER_MEM, std::nullopt, {}, [&] {
            return engine_->registerMem(mem, type, out);
        });
    }

    nixl_status_t
    deregisterMem(nixlBackendMD *meta) override {
        return forwardCleanup(
            backend_method_t::DEREGISTER_MEM, {}, [&] { return engine_->deregisterMem(meta); });
    }

    nixl_status_t
    connect(const std::string &peer) override {
        return forward(
            backend_method_t::CONNECT, std::nullopt, peer, [&] { return engine_->connect(peer); });
    }

    nixl_status_t
    disconnect(const std::string &peer) override {
        return forwardCleanup(
            backend_method_t::DISCONNECT, peer, [&] { return engine_->disconnect(peer); });
    }

    nixl_status_t
    unloadMD(nixlBackendMD *meta) override {
        return forwardCleanup(
            backend_method_t::UNLOAD_MD, {}, [&] { return engine_->unloadMD(meta); });
    }

    nixl_status_t
    prepXfer(const nixl_xfer_op_t &operation,
             const nixl_meta_dlist_t &local,
             const nixl_meta_dlist_t &remote,
             const std::string &peer,
             nixlBackendReqH *&handle,
             const nixl_opt_b_args_t *args = nullptr) const override {
        return forward(backend_method_t::PREP_XFER, operation, peer, [&] {
            return engine_->prepXfer(operation, local, remote, peer, handle, args);
        });
    }

    nixl_status_t
    postXfer(const nixl_xfer_op_t &operation,
             const nixl_meta_dlist_t &local,
             const nixl_meta_dlist_t &remote,
             const std::string &peer,
             nixlBackendReqH *&handle,
             const nixl_opt_b_args_t *args = nullptr) const override {
        return forward(backend_method_t::POST_XFER, operation, peer, [&] {
            return engine_->postXfer(operation, local, remote, peer, handle, args);
        });
    }

    nixl_status_t
    checkXfer(nixlBackendReqH *handle) const override {
        return forward(backend_method_t::CHECK_XFER, std::nullopt, {}, [&] {
            return engine_->checkXfer(handle);
        });
    }

    void
    cancelXfer(nixlBackendReqH *handle) const override {
        engine_->cancelXfer(handle);
    }

    // Core keeps the request after a failed release. Do not release it here.
    nixl_status_t
    releaseReqH(nixlBackendReqH *handle) const override {
        return forward(backend_method_t::RELEASE_REQ_H, std::nullopt, {}, [&] {
            return engine_->releaseReqH(handle);
        });
    }

    nixl_status_t
    prepMemView(const nixl_remote_meta_dlist_t &descs,
                nixlMemViewH &handle,
                const nixl_opt_b_args_t *args = nullptr) const override {
        return forward(backend_method_t::PREP_MEM_VIEW, std::nullopt, {}, [&] {
            return engine_->prepMemView(descs, handle, args);
        });
    }

    nixl_status_t
    prepMemView(const nixl_meta_dlist_t &descs,
                nixlMemViewH &handle,
                const nixl_opt_b_args_t *args = nullptr) const override {
        return forward(backend_method_t::PREP_MEM_VIEW, std::nullopt, {}, [&] {
            return engine_->prepMemView(descs, handle, args);
        });
    }

    void
    releaseMemView(nixlMemViewH handle) const override {
        engine_->releaseMemView(handle);
    }

    nixl_status_t
    getPublicData(const nixlBackendMD *meta, std::string &data) const override {
        return forward(backend_method_t::GET_PUBLIC_DATA, std::nullopt, {}, [&] {
            return engine_->getPublicData(meta, data);
        });
    }

    nixl_status_t
    getConnInfo(std::string &data) const override {
        return forward(backend_method_t::GET_CONN_INFO, std::nullopt, {}, [&] {
            return engine_->getConnInfo(data);
        });
    }

    nixl_status_t
    loadRemoteConnInfo(const std::string &peer, const std::string &data) override {
        return forward(backend_method_t::LOAD_REMOTE_CONN_INFO, std::nullopt, peer, [&] {
            return engine_->loadRemoteConnInfo(peer, data);
        });
    }

    nixl_status_t
    loadRemoteMD(const nixlBlobDesc &desc,
                 const nixl_mem_t &type,
                 const std::string &peer,
                 nixlBackendMD *&out) override {
        return forward(backend_method_t::LOAD_REMOTE_MD, std::nullopt, peer, [&] {
            return engine_->loadRemoteMD(desc, type, peer, out);
        });
    }

    nixl_status_t
    loadLocalMD(nixlBackendMD *meta, nixlBackendMD *&out) override {
        return forward(backend_method_t::LOAD_LOCAL_MD, std::nullopt, {}, [&] {
            return engine_->loadLocalMD(meta, out);
        });
    }

    nixl_status_t
    getNotifs(notif_list_t &notifs) override {
        return forward(backend_method_t::GET_NOTIFS, std::nullopt, {}, [&] {
            return engine_->getNotifs(notifs);
        });
    }

    nixl_status_t
    genNotif(const std::string &peer, const std::string &message) const override {
        return forward(backend_method_t::GEN_NOTIF, std::nullopt, peer, [&] {
            return engine_->genNotif(peer, message);
        });
    }

    nixl_status_t
    queryMem(const nixl_reg_dlist_t &descs,
             std::vector<nixl_query_resp_t> &responses) const override {
        return forward(backend_method_t::QUERY_MEM, std::nullopt, {}, [&] {
            return engine_->queryMem(descs, responses);
        });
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
        return forward(backend_method_t::ESTIMATE_XFER_COST, operation, peer, [&] {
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
                                          nixl_backend_capability_t::TRANSFORM}) {
                if (engine->supportsCapability(capability)) {
                    capabilities = capabilities | capability;
                }
            }
        }
        return capabilities;
    }

    // Apply any selected fault, then forward the call unless a status was injected.
    template<typename call_t>
    nixl_status_t
    forward(backend_method_t method,
            std::optional<nixl_xfer_op_t> operation,
            std::string_view peer,
            call_t &&call,
            bool release_on_error = false) const {
        // Pin the selected rules through delay-end logging, even if the watcher replaces them.
        const auto snapshot = updates_ ? updates_->get() : nullptr;
        const auto &runtime = updates_ ? snapshot : runtime_;
        if (!runtime) {
            return call();
        }
        const auto outcome = runtime->evaluate(method, operation, peer);
        if (outcome.status) {
            if (release_on_error && isErrorStatus(*outcome.status)) {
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

    // An injected cleanup error means the call failed, not that it never ran, so release the
    // resource anyway. A non-error status is the other fault: cleanup claimed but not done.
    template<typename call_t>
    nixl_status_t
    forwardCleanup(backend_method_t method, std::string_view peer, call_t &&call) const {
        return forward(method, std::nullopt, peer, std::forward<call_t>(call), true);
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

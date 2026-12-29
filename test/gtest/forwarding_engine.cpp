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
#include "../../src/plugins/fault_injection/forwarding_engine.h"
#include "mocks/gmock_engine.h"
#include "backend_xfer_descs.h"

#include <absl/log/globals.h>
#include <functional>
#include <string_view>

using testing::AllOf;
using testing::DoAll;
using testing::Eq;
using testing::Ref;
using testing::Return;
using testing::SetArgReferee;
using nixl::fault::engineDeleter;
using nixl::fault::engine_ptr_t;
using nixl::fault::forwardingEngine;

namespace {

// Add state and lifetime controls specific to the forwarding tests.
class ForwardingMock : public mocks::GMockBackendEngine {
public:
    using mocks::GMockBackendEngine::GMockBackendEngine;
    using mocks::GMockBackendEngine::gmock_prepXfer;
    using mocks::GMockBackendEngine::prepXfer;
    using nixlBackendEngine::setInitParam;

    MOCK_METHOD(nixlXferPrepResult,
                prepXfer,
                (nixl_xfer_op_t operation,
                 const nixlXferDescs &descs,
                 const std::string &peer,
                 nixlBackendReqH *&handle,
                 const nixl_opt_b_args_t *args),
                (const, override));

    ~ForwardingMock() override {
        if (destructions) {
            ++*destructions;
        }
    }

    void
    failInitialization() {
        initErr = true;
    }

    int *destructions = nullptr;
    int *destroyCallbacks = nullptr;
    std::weak_ptr<void> pluginOwner;
};

class ForwardingEngineTest : public testing::Test {
protected:
    nixl_b_params_t custom{{"caller", "value"}};
    nixlBackendInitParams params{.localAgent = "local",
                                 .type = "UCX",
                                 .customParams = &custom,
                                 .syncMode = nixl_thread_sync_t::NIXL_THREAD_SYNC_NONE};
    using Mock = testing::StrictMock<ForwardingMock>;

    std::shared_ptr<nixl::fault::faultRuntime>
    makeRuntime(const std::string &rules) {
        return std::make_shared<nixl::fault::faultRuntime>(nixl::fault::faultConfig::parse(
            "[fault_injection]\nschema_version = 1\nexperiment_id = 'injection-test'\n"
            "real_plugin_path = '/not-installed/libplugin_UCX.so'\n" +
            rules));
    }

    std::unique_ptr<Mock, engineDeleter>
    makeEngine(int *destructions = nullptr) {
        auto *mock = new Mock(&params);
        mock->destructions = destructions;
        return std::unique_ptr<Mock, engineDeleter>(mock, engineDeleter::forOwnedEngine());
    }
};

TEST_F(ForwardingEngineTest, PreservesInitializationStateThroughBasePointer) {
    auto engine = makeEngine();
    engine->failInitialization();
    // OBJ backends can add caller parameters after their base class snapshots them.
    custom.emplace("resp_checksum", "required");
    ASSERT_EQ(engine->setInitParam("backend", "discovered-value"), NIXL_SUCCESS);
    forwardingEngine wrapper(&params, std::move(engine));
    nixlBackendEngine &base = wrapper;
    EXPECT_TRUE(base.getInitErr());
    EXPECT_EQ(base.getType(), "UCX");
    EXPECT_EQ(base.getCustomParams(),
              (nixl_b_params_t{{"caller", "value"},
                               {"resp_checksum", "required"},
                               {"backend", "discovered-value"}}));
    EXPECT_TRUE(base.getTelemetryEvents().empty());
    EXPECT_EQ(custom.size(), 2U);
}

TEST_F(ForwardingEngineTest, ForwardsCapabilities) {
    auto engine = makeEngine();
    EXPECT_CALL(*engine, supportsRemote()).WillOnce(Return(false));
    EXPECT_CALL(*engine, supportsLocal()).WillOnce(Return(true));
    EXPECT_CALL(*engine, getSupportedMems()).WillOnce(Return(nixl_mem_list_t{DRAM_SEG, VRAM_SEG}));
    forwardingEngine wrapper(&params, std::move(engine));
    nixlBackendEngine &base = wrapper;
    EXPECT_FALSE(base.supportsRemote());
    EXPECT_TRUE(base.supportsLocal());
    EXPECT_FALSE(base.supportsNotif());
    EXPECT_FALSE(base.supportsCapability(nixl_backend_capability_t::TRACE_CONTEXT));
    EXPECT_EQ(base.getSupportedMems(), (nixl_mem_list_t{DRAM_SEG, VRAM_SEG}));
}

TEST_F(ForwardingEngineTest, PreservesCapabilityFlagsThroughBasePointer) {
    const auto capabilities = nixl_backend_capability_t::REMOTE |
        nixl_backend_capability_t::TRACE_CONTEXT | nixl_backend_capability_t::XFER_CANCEL |
        nixl_backend_capability_t::TRANSFORM | nixl_backend_capability_t::NOTIF_CALLBACK |
        nixl_backend_capability_t::COMPLETION | nixl_backend_capability_t::PREP_RAW_DESCS;
    engine_ptr_t engine(new Mock(&params, capabilities), engineDeleter::forOwnedEngine());
    forwardingEngine wrapper(&params, std::move(engine));
    const nixlBackendEngine &base = wrapper;
    EXPECT_TRUE(base.supportsCapability(nixl_backend_capability_t::REMOTE));
    EXPECT_TRUE(base.supportsCapability(nixl_backend_capability_t::TRACE_CONTEXT));
    EXPECT_TRUE(base.supportsCapability(nixl_backend_capability_t::XFER_CANCEL));
    EXPECT_TRUE(base.supportsCapability(nixl_backend_capability_t::TRANSFORM));
    EXPECT_TRUE(base.supportsCapability(nixl_backend_capability_t::NOTIF_CALLBACK));
    EXPECT_TRUE(base.supportsCapability(nixl_backend_capability_t::COMPLETION));
    EXPECT_TRUE(base.supportsCapability(nixl_backend_capability_t::PREP_RAW_DESCS));
    EXPECT_FALSE(base.supportsCapability(nixl_backend_capability_t::LOCAL));
    EXPECT_FALSE(base.supportsCapability(nixl_backend_capability_t::NOTIF));
}

TEST_F(ForwardingEngineTest, DestroysOwnedEngineExactlyOnce) {
    int destructions = 0;
    auto engine = makeEngine(&destructions);
    {
        std::unique_ptr<nixlBackendEngine> wrapper =
            std::make_unique<forwardingEngine>(&params, std::move(engine));
        EXPECT_EQ(destructions, 0);
    }
    EXPECT_EQ(destructions, 1);
}

TEST_F(ForwardingEngineTest, KeepsPluginAliveThroughEngineDestruction) {
    int destructions = 0;
    int callbacks = 0;
    auto plugin_owner = std::make_shared<int>(0);
    std::weak_ptr<void> observer = plugin_owner;
    auto *mock = new Mock(&params);
    mock->destructions = &destructions;
    mock->destroyCallbacks = &callbacks;
    mock->pluginOwner = plugin_owner;
    engine_ptr_t engine(mock,
                        engineDeleter(
                            [](nixlBackendEngine *engine) {
                                const auto *mock = static_cast<ForwardingMock *>(engine);
                                EXPECT_FALSE(mock->pluginOwner.expired());
                                ++*mock->destroyCallbacks;
                                delete engine;
                            },
                            plugin_owner));
    plugin_owner.reset();
    EXPECT_FALSE(observer.expired());
    { forwardingEngine wrapper(&params, std::move(engine)); }
    EXPECT_TRUE(observer.expired());
    EXPECT_EQ(callbacks, 1);
    EXPECT_EQ(destructions, 1);
}

TEST_F(ForwardingEngineTest, RejectsNullEngineAndInvalidPluginDeleter) {
    EXPECT_THROW(forwardingEngine(&params, engine_ptr_t(nullptr, engineDeleter::forOwnedEngine())),
                 std::invalid_argument);
    EXPECT_THROW(engineDeleter(nullptr, std::make_shared<int>(0)), std::invalid_argument);
    EXPECT_THROW(engineDeleter([](nixlBackendEngine *) {}, nullptr), std::invalid_argument);
}

TEST_F(ForwardingEngineTest, RejectsInvalidInitializationParametersAndCleansUp) {
    int destructions = 0;
    auto engine = makeEngine(&destructions);
    EXPECT_THROW(forwardingEngine(nullptr, std::move(engine)), std::invalid_argument);
    EXPECT_EQ(destructions, 1);
}

TEST_F(ForwardingEngineTest, AcceptsNullParameterMapAndTelemetry) {
    params.customParams = nullptr;
    params.enableTelemetry_ = true;
    forwardingEngine wrapper(&params, makeEngine());
    nixlBackendEngine &base = wrapper;
    EXPECT_FALSE(base.getInitErr());
    EXPECT_EQ(base.getType(), params.type);
    EXPECT_TRUE(base.getCustomParams().empty());
    EXPECT_TRUE(base.getTelemetryEvents().empty());
}

TEST_F(ForwardingEngineTest, RejectsMismatchedBackendIdentityAndCleansUp) {
    int destructions = 0;
    auto engine = makeEngine(&destructions);
    params.type = "POSIX";
    EXPECT_THROW(forwardingEngine(&params, std::move(engine)), std::invalid_argument);
    EXPECT_EQ(destructions, 1);
}

TEST_F(ForwardingEngineTest, RejectsMismatchedBackendParametersAndCleansUp) {
    int destructions = 0;
    auto engine = makeEngine(&destructions);
    custom["caller"] = "changed-after-engine-creation";
    EXPECT_THROW(forwardingEngine(&params, std::move(engine)), std::invalid_argument);
    EXPECT_EQ(destructions, 1);
}

// Cover every forwarding route once, using representative error, in-progress, and
// success results across these groups. Check arguments, outputs, and handles too.
TEST_F(ForwardingEngineTest, PreservesRegistrationMetadataAndConnectionResults) {
    const auto status = NIXL_ERR_BACKEND;
    auto engine = makeEngine();
    nixlBlobDesc desc(0x1234, 256, 7);
    const nixl_mem_t memory = DRAM_SEG;
    nixlBackendMD metadata(false);
    nixlBackendMD *output = nullptr;
    const std::string peer = "peer";
    const std::string connection = "connection";
    std::string publicData;
    std::string connInfo;
    EXPECT_CALL(*engine, registerMem(Ref(desc), Ref(memory), Ref(output)))
        .WillOnce(DoAll(SetArgReferee<2>(&metadata), Return(status)));
    EXPECT_CALL(*engine, deregisterMem(&metadata)).WillOnce(Return(status));
    EXPECT_CALL(*engine, connect(Ref(peer))).WillOnce(Return(status));
    EXPECT_CALL(*engine, disconnect(Ref(peer))).WillOnce(Return(status));
    EXPECT_CALL(*engine, unloadMD(&metadata)).WillOnce(Return(status));
    EXPECT_CALL(*engine, getPublicData(&metadata, Ref(publicData)))
        .WillOnce(DoAll(SetArgReferee<1>("public-data"), Return(status)));
    EXPECT_CALL(*engine, getConnInfo(Ref(connInfo)))
        .WillOnce(DoAll(SetArgReferee<0>(connection), Return(status)));
    EXPECT_CALL(*engine, loadRemoteConnInfo(Ref(peer), Ref(connection))).WillOnce(Return(status));
    EXPECT_CALL(*engine, loadRemoteMD(Ref(desc), Ref(memory), Ref(peer), Ref(output)))
        .WillOnce(DoAll(SetArgReferee<3>(&metadata), Return(status)));
    EXPECT_CALL(*engine, loadLocalMD(&metadata, Ref(output)))
        .WillOnce(DoAll(SetArgReferee<1>(&metadata), Return(status)));
    forwardingEngine wrapper(&params, std::move(engine));
    nixlBackendEngine &base = wrapper;
    EXPECT_EQ(base.registerMem(desc, memory, output), status);
    EXPECT_EQ(output, &metadata);
    EXPECT_EQ(base.deregisterMem(output), status);
    EXPECT_EQ(base.connect(peer), status);
    EXPECT_EQ(base.disconnect(peer), status);
    EXPECT_EQ(base.unloadMD(output), status);
    EXPECT_EQ(base.getPublicData(output, publicData), status);
    EXPECT_EQ(publicData, "public-data");
    EXPECT_EQ(base.getConnInfo(connInfo), status);
    EXPECT_EQ(connInfo, connection);
    EXPECT_EQ(base.loadRemoteConnInfo(peer, connection), status);
    output = nullptr;
    EXPECT_EQ(base.loadRemoteMD(desc, memory, peer, output), status);
    EXPECT_EQ(output, &metadata);
    output = nullptr;
    EXPECT_EQ(base.loadLocalMD(&metadata, output), status);
    EXPECT_EQ(output, &metadata);
}

TEST_F(ForwardingEngineTest, PreservesTransferHandlesAndOptionalArguments) {
    const auto status = NIXL_IN_PROG;
    auto engine = makeEngine();
    const nixl_xfer_op_t operation = NIXL_WRITE;
    const nixl_meta_dlist_t local(DRAM_SEG);
    const nixl_meta_dlist_t remote(VRAM_SEG);
    const std::string peer = "peer";
    const nixl::trace::TraceContext traceContext;
    nixl_opt_b_args_t args{.notifMsg = "notification",
                           .hasNotif = true,
                           .customParam = "custom",
                           .traceContext = &traceContext};
    nixlBackendReqH prepared;
    nixlBackendReqH posted;
    nixlBackendReqH *handle = nullptr;
    const auto emptyHandle = AllOf(Ref(handle), Eq(nullptr));
    const auto preparedHandle = AllOf(Ref(handle), Eq(&prepared));
    EXPECT_CALL(*engine,
                prepXfer(Ref(operation), Ref(local), Ref(remote), Ref(peer), emptyHandle, &args))
        .WillOnce(DoAll(SetArgReferee<4>(&prepared), Return(status)));
    EXPECT_CALL(*engine,
                postXfer(Ref(operation), Ref(local), Ref(remote), Ref(peer), preparedHandle, &args))
        .WillOnce(DoAll(SetArgReferee<4>(&posted), Return(status)));
    EXPECT_CALL(*engine, checkXfer(&posted)).WillOnce(Return(status));
    EXPECT_CALL(*engine, cancelXfer(&posted));
    EXPECT_CALL(*engine, releaseReqH(&posted)).WillOnce(Return(status));
    forwardingEngine wrapper(&params, std::move(engine));
    const nixlBackendEngine &base = wrapper;
    EXPECT_EQ(base.prepXfer(operation, local, remote, peer, handle, &args), status);
    EXPECT_EQ(handle, &prepared);
    EXPECT_EQ(base.postXfer(operation, local, remote, peer, handle, &args), status);
    EXPECT_EQ(handle, &posted);
    EXPECT_EQ(base.checkXfer(handle), status);
    base.cancelXfer(handle);
    EXPECT_EQ(base.releaseReqH(handle), status);
}

TEST_F(ForwardingEngineTest, PreservesRawTransferResultAndInjectsBeforeForwarding) {
    auto engine = makeEngine();
    const nixl_meta_stride_dlist_t local(DRAM_SEG), remote(DRAM_SEG);
    const nixlXferDescs descs(nixlIndexDescs(local, remote, {}, {}, false));
    const std::string peer = "peer";
    nixl_opt_b_args_t args;
    nixlBackendReqH request;
    nixlBackendReqH *handle = nullptr;
    const auto runtime =
        makeRuntime("[[fault_injection.rules]]\nid = 'raw-prep'\nmethod = 'prepXfer'\n"
                    "operation = 'NIXL_WRITE'\npeer = 'peer'\ninject_on_occurrence = 1\n"
                    "status = 'NIXL_ERR_BACKEND'\n");
    EXPECT_CALL(*engine, prepXfer(NIXL_WRITE, Ref(descs), Ref(peer), Ref(handle), &args))
        .WillOnce(
            DoAll(SetArgReferee<3>(&request), Return(nixlXferPrepResult{NIXL_SUCCESS, 2, 64})));
    forwardingEngine wrapper(&params, std::move(engine), runtime);
    const nixlBackendEngine &base = wrapper;
    const auto injected = base.prepXfer(NIXL_WRITE, descs, peer, handle, &args);
    EXPECT_EQ(injected.status, NIXL_ERR_BACKEND);
    EXPECT_EQ(injected.descCount, 0U);
    EXPECT_EQ(injected.totalBytes, 0U);
    EXPECT_EQ(handle, nullptr);
    const auto forwarded = base.prepXfer(NIXL_WRITE, descs, peer, handle, &args);
    EXPECT_EQ(forwarded.status, NIXL_SUCCESS);
    EXPECT_EQ(forwarded.descCount, 2U);
    EXPECT_EQ(forwarded.totalBytes, 64U);
    EXPECT_EQ(handle, &request);
}

TEST_F(ForwardingEngineTest, PreservesOptionalMethodOutputs) {
    const auto status = NIXL_SUCCESS;
    auto engine = makeEngine();
    const nixl_meta_dlist_t local(DRAM_SEG);
    const nixl_remote_meta_dlist_t remote(DRAM_SEG);
    const nixl_reg_dlist_t registration(DRAM_SEG);
    nixl_opt_b_args_t args;
    int localView = 0, remoteView = 0;
    nixlMemViewH view = nullptr;
    notif_list_t notifications;
    const std::string peer = "peer", message = "message";
    std::vector<nixl_query_resp_t> responses;
    const nixl_xfer_op_t operation = NIXL_READ;
    nixlBackendReqH request;
    nixlBackendReqH *const handle = &request;
    const nixl_meta_dlist_t remoteTransfer(DRAM_SEG);
    std::chrono::microseconds duration{0}, margin{0};
    nixl_cost_t method = nixl_cost_t::ANALYTICAL_BACKEND;
    nixl_opt_args_t costArgs;
    EXPECT_CALL(
        *engine,
        prepMemView(testing::Matcher<const nixl_meta_dlist_t &>(Ref(local)), Ref(view), &args))
        .WillOnce(DoAll(SetArgReferee<1>(&localView), Return(status)));
    EXPECT_CALL(*engine,
                prepMemView(testing::Matcher<const nixl_remote_meta_dlist_t &>(Ref(remote)),
                            Ref(view),
                            &args))
        .WillOnce(DoAll(SetArgReferee<1>(&remoteView), Return(status)));
    EXPECT_CALL(*engine, releaseMemView(&localView));
    EXPECT_CALL(*engine, releaseMemView(&remoteView));
    EXPECT_CALL(*engine, getNotifs(Ref(notifications)))
        .WillOnce(DoAll(SetArgReferee<0>(notif_list_t{{peer, message}}), Return(status)));
    EXPECT_CALL(*engine, genNotif(Ref(peer), Ref(message))).WillOnce(Return(status));
    EXPECT_CALL(*engine, queryMem(Ref(registration), Ref(responses)))
        .WillOnce(DoAll(
            SetArgReferee<1>(std::vector<nixl_query_resp_t>{nixl_b_params_t{{"size", "4096"}}}),
            Return(status)));
    EXPECT_CALL(*engine,
                estimateXferCost(Ref(operation),
                                 Ref(local),
                                 Ref(remoteTransfer),
                                 Ref(peer),
                                 Ref(handle),
                                 Ref(duration),
                                 Ref(margin),
                                 Ref(method),
                                 &costArgs))
        .WillOnce(DoAll(SetArgReferee<5>(std::chrono::microseconds{123}),
                        SetArgReferee<6>(std::chrono::microseconds{7}),
                        SetArgReferee<7>(nixl_cost_t::ANALYTICAL_BACKEND),
                        Return(status)));
    forwardingEngine wrapper(&params, std::move(engine));
    nixlBackendEngine &base = wrapper;
    EXPECT_EQ(base.prepMemView(local, view, &args), status);
    EXPECT_EQ(view, &localView);
    base.releaseMemView(view);
    EXPECT_EQ(base.prepMemView(remote, view, &args), status);
    EXPECT_EQ(view, &remoteView);
    base.releaseMemView(view);
    EXPECT_EQ(base.getNotifs(notifications), status);
    EXPECT_EQ(notifications, (notif_list_t{{peer, message}}));
    EXPECT_EQ(base.genNotif(peer, message), status);
    EXPECT_EQ(base.queryMem(registration, responses), status);
    ASSERT_EQ(responses.size(), 1U);
    EXPECT_EQ(responses.front(), (nixl_b_params_t{{"size", "4096"}}));
    EXPECT_EQ(
        base.estimateXferCost(
            operation, local, remoteTransfer, peer, handle, duration, margin, method, &costArgs),
        status);
    EXPECT_EQ(duration.count(), 123);
    EXPECT_EQ(margin.count(), 7);
    EXPECT_EQ(method, nixl_cost_t::ANALYTICAL_BACKEND);
}

// The three cleanup methods are deliberately absent: they forward an injected error rather
// than suppress it, and RunsCleanupOnlyForAnInjectedError covers them.
TEST_F(ForwardingEngineTest, SuppressesStatusMethodsAndPreservesOutputs) {
    nixlBlobDesc desc(0x1234, 256, 7);
    nixlBackendMD metadata(false);
    nixlBackendMD *output = &metadata;
    nixlBackendReqH request;
    nixlBackendReqH *handle = &request;
    int view_marker = 0;
    nixlMemViewH view = &view_marker;
    nixl_meta_dlist_t local(DRAM_SEG), remote(DRAM_SEG);
    nixl_remote_meta_dlist_t remote_view(DRAM_SEG);
    nixl_reg_dlist_t registration(DRAM_SEG);
    std::string data = "unchanged";
    notif_list_t notifications{{"peer", "unchanged"}};
    std::vector<nixl_query_resp_t> responses{nixl_b_params_t{{"keep", "value"}}};
    std::chrono::microseconds duration{123}, margin{7};
    nixl_cost_t cost_method = nixl_cost_t::ANALYTICAL_BACKEND;

    struct statusCall {
        const char *method;
        std::function<nixl_status_t(nixlBackendEngine &)> invoke;
        bool hasPeer = false;
    };

    const statusCall calls[] = {
        {"registerMem", [&](auto &engine) { return engine.registerMem(desc, DRAM_SEG, output); }},
        {"connect", [](auto &engine) { return engine.connect("peer"); }, true},
        {"prepXfer",
         [&](auto &engine) { return engine.prepXfer(NIXL_WRITE, local, remote, "peer", handle); },
         true},
        {"postXfer",
         [&](auto &engine) { return engine.postXfer(NIXL_READ, local, remote, "peer", handle); },
         true},
        {"checkXfer", [&](auto &engine) { return engine.checkXfer(handle); }},
        {"prepMemView", [&](auto &engine) { return engine.prepMemView(local, view); }},
        {"prepMemView", [&](auto &engine) { return engine.prepMemView(remote_view, view); }},
        {"getPublicData", [&](auto &engine) { return engine.getPublicData(output, data); }},
        {"getConnInfo", [&](auto &engine) { return engine.getConnInfo(data); }},
        {"loadRemoteConnInfo",
         [](auto &engine) { return engine.loadRemoteConnInfo("peer", "connection"); },
         true},
        {"loadRemoteMD",
         [&](auto &engine) { return engine.loadRemoteMD(desc, DRAM_SEG, "peer", output); },
         true},
        {"loadLocalMD", [&](auto &engine) { return engine.loadLocalMD(&metadata, output); }},
        {"getNotifs", [&](auto &engine) { return engine.getNotifs(notifications); }},
        {"genNotif", [](auto &engine) { return engine.genNotif("peer", "message"); }, true},
        {"queryMem", [&](auto &engine) { return engine.queryMem(registration, responses); }},
        {"estimateXferCost",
         [&](auto &engine) {
             return engine.estimateXferCost(
                 NIXL_WRITE, local, remote, "peer", handle, duration, margin, cost_method);
         },
         true},
    };
    for (const auto &call : calls) {
        SCOPED_TRACE(call.method);
        const auto runtime =
            makeRuntime("[[fault_injection.rules]]\nid = 'suppress-call'\nmethod = '" +
                        std::string(call.method) +
                        "'\ninject_on_occurrence = 1\nstatus = 'NIXL_ERR_BACKEND'\n" +
                        (call.hasPeer ? "peer = 'peer'\n" : ""));
        // StrictMock rejects any genuine call; each route gets its own isolated rule.
        forwardingEngine wrapper(&params, makeEngine(), runtime);
        EXPECT_EQ(call.invoke(wrapper), NIXL_ERR_BACKEND);
    }
    EXPECT_EQ(output, &metadata);
    EXPECT_EQ(handle, &request);
    EXPECT_EQ(view, &view_marker);
    EXPECT_EQ(data, "unchanged");
    EXPECT_EQ(notifications, (notif_list_t{{"peer", "unchanged"}}));
    EXPECT_EQ(responses, (std::vector<nixl_query_resp_t>{nixl_b_params_t{{"keep", "value"}}}));
    EXPECT_EQ(duration.count(), 123);
    EXPECT_EQ(margin.count(), 7);
    EXPECT_EQ(cost_method, nixl_cost_t::ANALYTICAL_BACKEND);
}

TEST_F(ForwardingEngineTest, RunsCleanupOnlyForAnInjectedError) {
    nixlBackendMD metadata(false);

    struct cleanupCall {
        const char *method;
        std::function<void(Mock &)> expectGenuine;
        std::function<nixl_status_t(nixlBackendEngine &)> invoke;
    };

    const cleanupCall calls[] = {
        {"deregisterMem",
         [&](Mock &mock) {
             EXPECT_CALL(mock, deregisterMem(&metadata)).WillOnce(Return(NIXL_SUCCESS));
         },
         [&](auto &engine) { return engine.deregisterMem(&metadata); }},
        {"disconnect",
         [](Mock &mock) { EXPECT_CALL(mock, disconnect("peer")).WillOnce(Return(NIXL_SUCCESS)); },
         [](auto &engine) { return engine.disconnect("peer"); }},
        {"unloadMD",
         [&](Mock &mock) { EXPECT_CALL(mock, unloadMD(&metadata)).WillOnce(Return(NIXL_SUCCESS)); },
         [&](auto &engine) { return engine.unloadMD(&metadata); }},
    };

    const auto ruleFor = [this](const char *method, const char *status) {
        return makeRuntime("[[fault_injection.rules]]\nid = 'cleanup'\nmethod = '" +
                           std::string(method) + "'\ninject_on_occurrence = 1\nstatus = '" +
                           status + "'\n" +
                           (std::string_view(method) == "disconnect" ? "peer = 'peer'\n" : ""));
    };

    for (const auto &call : calls) {
        SCOPED_TRACE(call.method);
        {
            // An error says the operation failed, not that it never happened. The genuine
            // call runs so the resource is released, and its result is discarded so the
            // caller still sees the injected failure.
            auto engine = makeEngine();
            call.expectGenuine(*engine);
            forwardingEngine wrapper(
                &params, std::move(engine), ruleFor(call.method, "NIXL_ERR_BACKEND"));
            EXPECT_EQ(call.invoke(wrapper), NIXL_ERR_BACKEND);
        }
        {
            // Success is the other fault: cleanup claimed and not performed. StrictMock sets
            // no expectation here, so forwarding would fail the test.
            forwardingEngine wrapper(&params, makeEngine(), ruleFor(call.method, "NIXL_SUCCESS"));
            EXPECT_EQ(call.invoke(wrapper), NIXL_SUCCESS);
        }
    }
}

TEST_F(ForwardingEngineTest, PreservesRequestForRetryAfterInjectedReleaseError) {
    const auto runtime = makeRuntime(R"([[fault_injection.rules]]
id = "fail-two-releases"
method = "releaseReqH"
inject_on_occurrence = 1
count = 2
status = "NIXL_ERR_BACKEND"
)");
    nixlBackendReqH request;
    auto engine = makeEngine();
    auto &mock = *engine;
    forwardingEngine wrapper(&params, std::move(engine), runtime);

    EXPECT_EQ(wrapper.releaseReqH(&request), NIXL_ERR_BACKEND);
    EXPECT_EQ(wrapper.releaseReqH(&request), NIXL_ERR_BACKEND);

    EXPECT_CALL(mock, releaseReqH(&request)).WillOnce(Return(NIXL_SUCCESS));
    EXPECT_EQ(wrapper.releaseReqH(&request), NIXL_SUCCESS);
}

TEST_F(ForwardingEngineTest, InjectsSuccessAndInProgressThenResumesForwarding) {
    const auto runtime = makeRuntime(R"([[fault_injection.rules]]
id = "first"
method = "connect"
inject_on_occurrence = 1
status = "NIXL_SUCCESS"
[[fault_injection.rules]]
id = "second"
method = "connect"
inject_on_occurrence = 2
status = "NIXL_IN_PROG"
)");
    auto engine = makeEngine();
    EXPECT_CALL(*engine, connect("peer")).WillOnce(Return(NIXL_ERR_REMOTE_DISCONNECT));
    forwardingEngine wrapper(&params, std::move(engine), runtime);
    EXPECT_EQ(wrapper.connect("peer"), NIXL_SUCCESS);
    EXPECT_EQ(wrapper.connect("peer"), NIXL_IN_PROG);
    EXPECT_EQ(wrapper.connect("peer"), NIXL_ERR_REMOTE_DISCONNECT);
}

TEST_F(ForwardingEngineTest, SeedSelectsTheSameCallsForDelaysAndStatuses) {
    const std::string rule = R"(seed = 7
[[fault_injection.rules]]
id = "sampled-write"
method = "postXfer"
operation = "NIXL_WRITE"
peer = "peer"
inject_on_occurrence = 1
probability = 0.5
)";
    const auto errors = makeRuntime(rule + "status = 'NIXL_ERR_BACKEND'");
    const auto delays = makeRuntime(rule + "delay_ms = 1");
    constexpr auto method = nixl::fault::backend_method_t::POST_XFER;
    unsigned delayed = 0;
    for (unsigned call = 1; call <= 16; ++call) {
        EXPECT_EQ(delays->evaluate(method, NIXL_WRITE, "other").delayRule, nullptr);
        const auto error = errors->evaluate(method, NIXL_WRITE, "peer");
        const auto delay = delays->evaluate(method, NIXL_WRITE, "peer");
        EXPECT_FALSE(delay.status);
        EXPECT_EQ(delay.delayRule != nullptr, error.status.has_value());
        if (delay.delayRule) {
            EXPECT_EQ(delay.occurrence, call);
            ++delayed;
        }
    }
    EXPECT_GT(delayed, 0U);
    EXPECT_LT(delayed, 16U);
}

TEST_F(ForwardingEngineTest, KeepsDelayedRuleAndGenerationAcrossReloads) {
    auto initial = makeRuntime("[[fault_injection.rules]]\nid = 'delay'\nmethod = 'connect'\n"
                               "inject_on_occurrence = 1\ndelay_ms = 1\n");
    const auto config = initial->getConfig();
    std::weak_ptr<nixl::fault::faultRuntime> original = initial;
    auto updates = std::make_shared<nixl::fault::liveRuntime>(std::move(initial));
    auto engine = makeEngine();
    auto &mock = *engine;
    const auto previous_min = absl::MinLogLevel();
    absl::SetMinLogLevel(absl::LogSeverityAtLeast::kInfo);
    const absl::ScopedStderrThreshold threshold(absl::LogSeverityAtLeast::kInfo);
    testing::internal::CaptureStderr();
    {
        forwardingEngine wrapper(&params, std::move(engine), nullptr, updates);
        EXPECT_CALL(mock, connect("peer"))
            .WillOnce([&](const std::string &) {
                updates->reload(config);
                EXPECT_EQ(updates->get(), original.lock().get());
                updates->reload(makeRuntime("rules = []")->getConfig());
                EXPECT_EQ(updates->get(), nullptr);
                EXPECT_FALSE(original.expired());
                // Restore the same rule and finish its first delay before the original returns.
                updates->reload(config);
                EXPECT_EQ(wrapper.connect("peer"), NIXL_SUCCESS);
                return NIXL_SUCCESS;
            })
            .WillOnce(Return(NIXL_SUCCESS));
        EXPECT_EQ(wrapper.connect("peer"), NIXL_SUCCESS);
        updates.reset();
        EXPECT_FALSE(original.expired());
    }
    EXPECT_TRUE(original.expired());
    const auto log = testing::internal::GetCapturedStderr();
    absl::SetMinLogLevel(previous_min);
    size_t cursor = 0;
    const auto expect_record = [&](std::string_view event, int generation) {
        const auto start = log.find(event, cursor);
        ASSERT_NE(start, std::string::npos) << event;
        cursor = log.find('\n', start);
        EXPECT_LT(log.find(" config_generation=" + std::to_string(generation) + " ", start), cursor)
            << log.substr(start, cursor - start);
    };
    expect_record("event=nixl_fault_injection", 0);
    expect_record("event=nixl_fault_config", 1);
    expect_record("event=nixl_fault_config", 2);
    expect_record("event=nixl_fault_rule", 2);
    expect_record("event=nixl_fault_injection", 2);
    expect_record("event=nixl_fault_delay_end", 2);
    expect_record("event=nixl_fault_delay_end", 0);
}

TEST_F(ForwardingEngineTest, LogsConfigurationAndInjectionWithStableIdentity) {
    const auto runtime = makeRuntime(R"([[fault_injection.rules]]
id = 'quoted "rule"'
method = "postXfer"
peer = 'agent "A"'
inject_on_occurrence = 1
count = 2
status = "NIXL_ERR_BACKEND"
[[fault_injection.rules]]
id = "sampled-notification"
method = "genNotif"
inject_on_occurrence = 1
probability = 0.1
status = "NIXL_ERR_BACKEND"
[[fault_injection.rules]]
id = "once"
method = "connect"
inject_on_occurrence = 1
status = "NIXL_ERR_BACKEND"
[[fault_injection.rules]]
id = "slow-check"
method = "checkXfer"
inject_on_occurrence = 2
count = 2
delay_ms = 1
)");
    auto engine = makeEngine();
    nixlBackendReqH posted;
    EXPECT_CALL(*engine, checkXfer(&posted)).Times(4).WillRepeatedly(Return(NIXL_IN_PROG));
    forwardingEngine wrapper(&params, std::move(engine), runtime);
    const auto previous_min = absl::MinLogLevel();
    const auto previous_stderr = absl::StderrThreshold();
    absl::SetMinLogLevel(absl::LogSeverityAtLeast::kInfo);
    absl::SetStderrThreshold(absl::LogSeverityAtLeast::kInfo);
    testing::internal::CaptureStderr();
    runtime->logConfiguration();
    const auto post = [&] {
        return runtime->evaluate(
            nixl::fault::backend_method_t::POST_XFER, NIXL_WRITE, "agent \"A\"");
    };
    const auto first = post();
    const auto second = post();
    const auto third = post();
    for (int call = 1; call <= 4; ++call) {
        EXPECT_EQ(wrapper.checkXfer(&posted), NIXL_IN_PROG);
    }
    const auto log = testing::internal::GetCapturedStderr();
    absl::SetMinLogLevel(previous_min);
    absl::SetStderrThreshold(previous_stderr);
    EXPECT_EQ(first.status, NIXL_ERR_BACKEND);
    EXPECT_EQ(second.status, NIXL_ERR_BACKEND);
    EXPECT_FALSE(third.status);
    EXPECT_NE(log.find("event=nixl_fault_config"), std::string::npos);
    // The sampled rule draws a seed, and the configuration record must keep it for replay.
    EXPECT_NE(log.find(" rule_count=4 seed="), std::string::npos);
    // Rule records use the configuration's key names and always name the repetition.
    EXPECT_NE(log.find("event=nixl_fault_rule"), std::string::npos);
    EXPECT_NE(
        log.find(
            "peer=\"agent \\\"A\\\"\" method=postXfer operation=any inject_on_occurrence=1 count=2 "
            "status=NIXL_ERR_BACKEND"),
        std::string::npos);
    EXPECT_NE(log.find("method=genNotif operation=none inject_on_occurrence=1 probability=0.1 "
                       "status=NIXL_ERR_BACKEND"),
              std::string::npos);
    EXPECT_NE(log.find("method=connect operation=none inject_on_occurrence=1 count=1 "
                       "status=NIXL_ERR_BACKEND"),
              std::string::npos);
    EXPECT_NE(log.find("method=checkXfer operation=none inject_on_occurrence=2 count=2 delay_ms=1"),
              std::string::npos);
    const auto injection = log.find("event=nixl_fault_injection");
    ASSERT_NE(injection, std::string::npos);
    // Rule records do not have an occurrence field.
    EXPECT_GT(log.find(" occurrence="), injection);
    const auto next = log.find("event=nixl_fault_injection", injection + 1);
    ASSERT_NE(next, std::string::npos);
    EXPECT_NE(log.find("occurrence=2 status=NIXL_ERR_BACKEND", next), std::string::npos);
    auto cursor = next + 1;
    for (const auto call : {2, 3}) {
        const auto start = log.find("event=nixl_fault_injection", cursor);
        ASSERT_NE(start, std::string::npos);
        const auto end = log.find("event=nixl_fault_delay_end", start);
        ASSERT_NE(end, std::string::npos);
        const auto fields =
            "method=checkXfer operation=none occurrence=" + std::to_string(call) + " delay_ms=1";
        EXPECT_LT(log.find(fields, start), end);
        EXPECT_LT(log.find(fields + " backend_status=NIXL_IN_PROG", end), log.find('\n', end));
        cursor = end + 1;
    }
    EXPECT_EQ(log.find("event=nixl_fault_injection", cursor), std::string::npos);
    EXPECT_EQ(log.find("event=nixl_fault_delay_end", cursor), std::string::npos);
    EXPECT_NE(log.find("experiment_id=\"injection-test\"", injection), std::string::npos);
    EXPECT_NE(log.find("config_digest=" + runtime->getConfig().getDigest(), injection),
              std::string::npos);
    EXPECT_NE(log.find("rule_id=\"quoted \\\"rule\\\"\"", injection), std::string::npos);
    EXPECT_NE(log.find("method=postXfer operation=NIXL_WRITE occurrence=1 status=NIXL_ERR_BACKEND",
                       injection),
              std::string::npos);
    const auto same = nixl::fault::faultConfig::parse(
        "[fault_injection]\nschema_version = 1\nexperiment_id = 'injection-test'\n"
        "real_plugin_path = '/not-installed/libplugin_UCX.so'\n");
    EXPECT_NE(same.getDigest(), runtime->getConfig().getDigest());
}

TEST_F(ForwardingEngineTest, LogsTheCallPeerForARuleWithoutPeer) {
    const auto runtime = makeRuntime(R"([[fault_injection.rules]]
id = "slow-connect"
method = "connect"
inject_on_occurrence = 1
delay_ms = 1
)");
    auto engine = makeEngine();
    EXPECT_CALL(*engine, connect("B")).WillOnce(Return(NIXL_SUCCESS));
    forwardingEngine wrapper(&params, std::move(engine), runtime);
    const auto previous_min = absl::MinLogLevel();
    const auto previous_stderr = absl::StderrThreshold();
    absl::SetMinLogLevel(absl::LogSeverityAtLeast::kInfo);
    absl::SetStderrThreshold(absl::LogSeverityAtLeast::kInfo);
    testing::internal::CaptureStderr();
    runtime->logConfiguration();
    EXPECT_EQ(wrapper.connect("B"), NIXL_SUCCESS);
    const auto log = testing::internal::GetCapturedStderr();
    absl::SetMinLogLevel(previous_min);
    absl::SetStderrThreshold(previous_stderr);

    const auto record = [&log](std::string_view event) {
        const auto start = log.find(event);
        return start == std::string::npos ? std::string() :
                                            log.substr(start, log.find('\n', start) - start);
    };
    // The rule record has no peer field.
    EXPECT_NE(record("event=nixl_fault_rule").find("rule_id=\"slow-connect\" method=connect"),
              std::string::npos);
    EXPECT_NE(record("event=nixl_fault_injection").find("peer=\"B\" method=connect"),
              std::string::npos);
    EXPECT_NE(record("event=nixl_fault_delay_end").find("peer=\"B\" method=connect"),
              std::string::npos);
}

} // namespace

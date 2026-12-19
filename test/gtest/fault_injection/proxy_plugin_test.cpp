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

#include "plugin_loader_fixture_api.h"
#include "backend/backend_plugin.h"
#include "plugin_manager.h"
#include "../common.h"
#include "../mocks/gmock_engine.h"

#include <absl/log/globals.h>
#include <absl/log/log_sink_registry.h>
#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <vector>

using loader_fixture::fixture_event_t;
using loader_fixture::fixture_mode_t;
using testing::_;
using testing::Ref;
using testing::Return;

namespace {

class proxyPluginTest : public testing::Test {
protected:
    void
    SetUp() override {
        // Match production: core exists before it loads any proxy globals.
        static_cast<void>(nixlPluginManager::getInstance());
        auto pattern = (std::filesystem::temp_directory_path() / "nixl-proxy-test-XXXXXX").string();
        const char *created = mkdtemp(pattern.data());
        ASSERT_NE(created, nullptr);
        directory_ = created;
        configPath_ = directory_ / "config.toml";
        env_.addVar("NIXL_FAULT_CONFIG_FILE", configPath_.string());
        std::filesystem::create_symlink(PROXY_PLUGIN_PATH,
                                        directory_ / "libplugin_LOADER_FIXTURE.so");
        fixture_ = dlopen(LOADER_FIXTURE_PATH, RTLD_NOW | RTLD_LOCAL);
        ASSERT_NE(fixture_, nullptr) << dlerror();
        configure_ = reinterpret_cast<loader_fixture::configure_t>(
            dlsym(fixture_, "loader_fixture_configure"));
        ASSERT_NE(configure_, nullptr);
        configure();
        proxy_ =
            dlopen((directory_ / "libplugin_LOADER_FIXTURE.so").c_str(), RTLD_NOW | RTLD_LOCAL);
        ASSERT_NE(proxy_, nullptr) << dlerror();
        initialize_ = reinterpret_cast<nixlBackendPlugin *(*)()>(dlsym(proxy_, "nixl_plugin_init"));
        finalize_ = reinterpret_cast<void (*)()>(dlsym(proxy_, "nixl_plugin_fini"));
        ASSERT_NE(initialize_, nullptr);
        ASSERT_NE(finalize_, nullptr);
        writeConfig();
    }

    void
    TearDown() override {
        while (initializations_) {
            finalize();
        }
        if (proxy_) {
            dlclose(proxy_);
        }
        if (configure_) {
            configure_(fixture_mode_t::VALID, {});
        }
        if (fixture_) {
            dlclose(fixture_);
        }
        if (!directory_.empty()) {
            std::filesystem::remove_all(directory_);
        }
    }

    void
    configure(fixture_mode_t mode = fixture_mode_t::VALID) {
        events_.clear();
        genuine_ = nullptr;
        configure_(mode,
                   {.context = this, .record = recordEvent, .engineCreated = onEngineCreated});
    }

    void
    writeConfig(const std::string &contents = "") {
        const auto replacement = directory_ / "next.toml";
        std::ofstream file(replacement);
        ASSERT_TRUE(file);
        if (contents.empty()) {
            file << "[fault_injection]\nschema_version = 1\nexperiment_id = 'inert-test'\n"
                 << "real_plugin_path = '" << LOADER_FIXTURE_PATH << "'\nrules = []\n";
        } else {
            file << contents;
        }
        file.close();
        ASSERT_TRUE(file);
        std::filesystem::rename(replacement, configPath_);
    }

    nixlBackendPlugin *
    initialize() {
        auto *plugin = initialize_();
        if (plugin) {
            ++initializations_;
        }
        return plugin;
    }

    void
    finalize() {
        finalize_();
        --initializations_;
    }

    nixl_b_params_t custom_{{"caller", "value"}};
    nixlBackendInitParams params_{.localAgent = "local",
                                  .type = "LOADER_FIXTURE",
                                  .customParams = &custom_,
                                  .syncMode = nixl_thread_sync_t::NIXL_THREAD_SYNC_NONE};
    std::filesystem::path directory_;
    std::filesystem::path configPath_;
    std::vector<fixture_event_t> events_;
    const nixlBackendInitParams *createParams_ = nullptr;
    mocks::GMockBackendEngine *genuine_ = nullptr;
    gtest::ScopedEnv env_;
    bool changeParams_ = false;

private:
    static void
    recordEvent(void *context, fixture_event_t event, const nixlBackendInitParams *params) {
        auto &test = *static_cast<proxyPluginTest *>(context);
        test.events_.push_back(event);
        if (event == fixture_event_t::CREATE) {
            test.createParams_ = params;
        }
    }

    static void
    onEngineCreated(void *context, nixlBackendEngine *engine) {
        auto &test = *static_cast<proxyPluginTest *>(context);
        test.genuine_ = dynamic_cast<mocks::GMockBackendEngine *>(engine);
        if (test.changeParams_) {
            test.custom_["caller"] = "changed after genuine initialization";
        }
    }

    void *fixture_ = nullptr;
    void *proxy_ = nullptr;
    loader_fixture::configure_t configure_ = nullptr;
    nixlBackendPlugin *(*initialize_)() = nullptr;
    void (*finalize_)() = nullptr;
    size_t initializations_ = 0;
};

TEST_F(proxyPluginTest, PreservesIdentityAndForwardsTransferWithOriginalHandles) {
    auto *plugin = initialize();
    ASSERT_NE(plugin, nullptr);
    EXPECT_STREQ(plugin->get_plugin_name(), "LOADER_FIXTURE");
    EXPECT_STREQ(plugin->get_plugin_version(), "1.2.3");
    EXPECT_EQ(plugin->get_backend_options(), (nixl_b_params_t{{"transport", "fixture"}}));
    EXPECT_EQ(plugin->get_backend_mems(), (nixl_mem_list_t{DRAM_SEG, VRAM_SEG}));
    auto engine = std::unique_ptr<nixlBackendEngine, void (*)(nixlBackendEngine *)>(
        plugin->create_engine(&params_), plugin->destroy_engine);
    ASSERT_NE(engine, nullptr);
    ASSERT_NE(genuine_, nullptr);
    EXPECT_EQ(createParams_, &params_);
    EXPECT_EQ(engine->getType(), params_.type);
    EXPECT_EQ(engine->getCustomParams(), custom_);
    nixl_meta_dlist_t local(DRAM_SEG), remote(DRAM_SEG);
    const std::string peer = "peer";
    // A genuine backend owns this handle; the wrapper must never replace it.
    nixlBackendReqH request;
    nixlBackendReqH *handle = nullptr;
    EXPECT_CALL(*genuine_, prepXfer(NIXL_WRITE, Ref(local), Ref(remote), Ref(peer), _, nullptr))
        .WillOnce(testing::DoAll(testing::SetArgReferee<4>(&request), Return(NIXL_SUCCESS)));
    EXPECT_CALL(*genuine_,
                postXfer(NIXL_WRITE, Ref(local), Ref(remote), Ref(peer), Ref(handle), nullptr))
        .WillOnce(Return(NIXL_IN_PROG));
    EXPECT_CALL(*genuine_, checkXfer(&request)).WillOnce(Return(NIXL_ERR_REMOTE_DISCONNECT));
    EXPECT_CALL(*genuine_, releaseReqH(&request)).WillOnce(Return(NIXL_SUCCESS));
    EXPECT_EQ(engine->prepXfer(NIXL_WRITE, local, remote, peer, handle), NIXL_SUCCESS);
    EXPECT_EQ(handle, &request);
    EXPECT_EQ(engine->postXfer(NIXL_WRITE, local, remote, peer, handle), NIXL_IN_PROG);
    EXPECT_EQ(engine->checkXfer(handle), NIXL_ERR_REMOTE_DISCONNECT);
    EXPECT_EQ(engine->releaseReqH(handle), NIXL_SUCCESS);
    finalize();
    EXPECT_EQ(events_,
              (std::vector<fixture_event_t>{fixture_event_t::INIT, fixture_event_t::CREATE}));
    engine.reset();
    EXPECT_EQ(events_,
              (std::vector<fixture_event_t>{fixture_event_t::INIT,
                                            fixture_event_t::CREATE,
                                            fixture_event_t::DESTROY_CALLBACK,
                                            fixture_event_t::ENGINE_DESTROYED,
                                            fixture_event_t::FINALIZE}));
}

TEST_F(proxyPluginTest, SharesInjectionCountsAcrossEnginesAndFinalization) {
    writeConfig(
        "[fault_injection]\nschema_version = 1\nexperiment_id = 'shared-engines'\n"
        "real_plugin_path = '" +
        std::string(LOADER_FIXTURE_PATH) +
        "'\n[[fault_injection.rules]]\nid = 'second-write'\nmethod = 'postXfer'\n"
        "operation = 'NIXL_WRITE'\ninject_on_occurrence = 2\nstatus = 'NIXL_ERR_BACKEND'\n");
    auto *plugin = initialize();
    ASSERT_NE(plugin, nullptr);
    using engine_owner_t = std::unique_ptr<nixlBackendEngine, void (*)(nixlBackendEngine *)>;
    engine_owner_t first(plugin->create_engine(&params_), plugin->destroy_engine);
    ASSERT_NE(first, nullptr);
    auto *first_genuine = genuine_;
    engine_owner_t second(plugin->create_engine(&params_), plugin->destroy_engine);
    ASSERT_NE(second, nullptr);
    EXPECT_CALL(*first_genuine, postXfer(NIXL_READ, _, _, _, _, nullptr))
        .WillOnce(Return(NIXL_SUCCESS));
    EXPECT_CALL(*first_genuine, postXfer(NIXL_WRITE, _, _, _, _, nullptr))
        .WillOnce(Return(NIXL_IN_PROG))
        .WillOnce(Return(NIXL_SUCCESS));
    EXPECT_CALL(*genuine_, postXfer(_, _, _, _, _, _)).Times(0);
    nixl_meta_dlist_t local(DRAM_SEG), remote(DRAM_SEG);
    nixlBackendReqH request;
    nixlBackendReqH *handle = &request;
    finalize();
    // Both engines keep the same runtime alive after plugin callback state is cleared.
    EXPECT_EQ(first->postXfer(NIXL_READ, local, remote, "peer", handle), NIXL_SUCCESS);
    EXPECT_EQ(first->postXfer(NIXL_WRITE, local, remote, "peer", handle), NIXL_IN_PROG);
    EXPECT_EQ(second->postXfer(NIXL_WRITE, local, remote, "peer", handle), NIXL_ERR_BACKEND);
    EXPECT_EQ(handle, &request);
    EXPECT_EQ(first->postXfer(NIXL_WRITE, local, remote, "peer", handle), NIXL_SUCCESS);
    first.reset();
    second.reset();
    EXPECT_EQ(events_.back(), fixture_event_t::FINALIZE);
}

TEST_F(proxyPluginTest, DelaysBeforeForwardingAndPreservesBackendResult) {
    writeConfig("[fault_injection]\nschema_version = 1\nexperiment_id = 'delay-test'\n"
                "real_plugin_path = '" +
                std::string(LOADER_FIXTURE_PATH) +
                "'\n[[fault_injection.rules]]\nid = 'slow-info'\nmethod = 'getConnInfo'\n"
                "inject_on_occurrence = 1\ndelay_ms = 10\n");
    auto *plugin = initialize();
    ASSERT_NE(plugin, nullptr);
    auto engine = std::unique_ptr<nixlBackendEngine, void (*)(nixlBackendEngine *)>(
        plugin->create_engine(&params_), plugin->destroy_engine);
    ASSERT_NE(engine, nullptr);
    ASSERT_NE(genuine_, nullptr);
    using steady_t = std::chrono::steady_clock;
    steady_t::time_point start;
    std::string info;
    EXPECT_CALL(*genuine_, getConnInfo(Ref(info))).WillOnce([&](std::string &output) {
        EXPECT_GE(steady_t::now() - start, std::chrono::milliseconds(10));
        output = "fixture connection";
        return NIXL_SUCCESS;
    });
    start = steady_t::now();
    EXPECT_EQ(engine->getConnInfo(info), NIXL_SUCCESS);
    EXPECT_EQ(info, "fixture connection");
}

// File events arrive asynchronously. Wait for the engine or the diagnostic, not a fixed sleep.
template<class Predicate>
bool
waitForReload(Predicate ready) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!ready()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
}

// Calls the engine on the thread that logs a matching record.
class logProbe : private absl::LogSink {
public:
    logProbe(std::string needle, std::function<nixl_status_t()> call)
        : needle_(std::move(needle)),
          call_(std::move(call)),
          minLogLevel_(absl::MinLogLevel()) {
        absl::SetMinLogLevel(absl::LogSeverityAtLeast::kInfo);
        absl::AddLogSink(this);
    }

    ~logProbe() override {
        absl::RemoveLogSink(this);
        absl::SetMinLogLevel(minLogLevel_);
    }

    [[nodiscard]] std::vector<nixl_status_t>
    getStatuses() const {
        const std::lock_guard lock(mutex_);
        return statuses_;
    }

private:
    void
    Send(const absl::LogEntry &entry) override {
        if (entry.text_message().find(needle_) == std::string_view::npos) {
            return;
        }
        const auto status = call_();
        const std::lock_guard lock(mutex_);
        statuses_.push_back(status);
    }

    const std::string needle_;
    const std::function<nixl_status_t()> call_;
    const absl::LogSeverityAtLeast minLogLevel_;
    mutable std::mutex mutex_;
    std::vector<nixl_status_t> statuses_;
};

TEST_F(proxyPluginTest, ReloadsRulesInAnExistingEngine) {
    env_.addVar("NIXL_FAULT_CONFIG_RELOAD", "true");
    auto *plugin = initialize();
    ASSERT_NE(plugin, nullptr);
    auto engine = std::unique_ptr<nixlBackendEngine, void (*)(nixlBackendEngine *)>(
        plugin->create_engine(&params_), plugin->destroy_engine);
    ASSERT_NE(engine, nullptr);
    EXPECT_CALL(*genuine_, connect("peer")).WillRepeatedly(Return(NIXL_SUCCESS));
    const auto connect = [&] { return engine->connect("peer"); };
    ASSERT_EQ(connect(), NIXL_SUCCESS);

    const std::string header = "[fault_injection]\nschema_version = 1\nexperiment_id = 'reload'\n";
    const std::string armed = header + "real_plugin_path = '" + LOADER_FIXTURE_PATH +
        "'\n[[fault_injection.rules]]\nid = 'connect'\nmethod = 'connect'\n"
        "inject_on_occurrence = 1\nprobability = 1.0\nstatus = 'NIXL_ERR_BACKEND'\n";
    // Operators wait for this record, so the new rules must be active when it appears.
    const logProbe accepted("event=nixl_fault_config experiment_id=\"reload\"", connect);
    writeConfig(armed);
    ASSERT_TRUE(waitForReload([&] { return !accepted.getStatuses().empty(); }));
    EXPECT_EQ(accepted.getStatuses(), std::vector<nixl_status_t>{NIXL_ERR_BACKEND});

    // The ignore guards below count only when a problem counter is installed.
    gtest::LogProblemCounter logs;
    gtest::LogIgnoreGuard rejected("Rejected fault config reload");
    writeConfig("invalid TOML !");
    ASSERT_TRUE(waitForReload([&] { return rejected.getIgnoredCount() >= 1; }));
    EXPECT_EQ(connect(), NIXL_ERR_BACKEND);
    gtest::LogIgnoreGuard changed_backend("Changing real_plugin_path");
    writeConfig(header + "real_plugin_path = '/another/backend.so'\n");
    ASSERT_TRUE(waitForReload([&] { return changed_backend.getIgnoredCount() >= 1; }));
    EXPECT_EQ(connect(), NIXL_ERR_BACKEND);

    gtest::LogIgnoreGuard special_file("Not a regular file");
    const auto replacement = directory_ / "next.toml";
    ASSERT_EQ(mkfifo(replacement.c_str(), 0600), 0);
    std::filesystem::rename(replacement, configPath_);
    ASSERT_TRUE(waitForReload([&] { return special_file.getIgnoredCount() >= 1; }));
    EXPECT_EQ(connect(), NIXL_ERR_BACKEND);
    EXPECT_EQ(accepted.getStatuses().size(), 1U);
    writeConfig();
    EXPECT_TRUE(waitForReload([&] { return connect() == NIXL_SUCCESS; }));
}

TEST_F(proxyPluginTest, TargetsTheNextReadFromOnePeerAfterReload) {
    env_.addVar("NIXL_FAULT_CONFIG_RELOAD", "true");
    auto *plugin = initialize();
    ASSERT_NE(plugin, nullptr);
    gtest::LogMessageCounter created("event=nixl_fault_engine local_agent=\"local\"");
    auto engine = std::unique_ptr<nixlBackendEngine, void (*)(nixlBackendEngine *)>(
        plugin->create_engine(&params_), plugin->destroy_engine);
    ASSERT_NE(engine, nullptr);
    EXPECT_EQ(created.count(), 1U);

    gtest::LogMessageCounter loaded("event=nixl_fault_config experiment_id=\"target\"");
    gtest::LogMessageCounter injected(
        "peer=\"A\" method=postXfer operation=NIXL_READ occurrence=1");
    writeConfig("[fault_injection]\nschema_version = 1\nexperiment_id = 'target'\n"
                "real_plugin_path = '" +
                std::string(LOADER_FIXTURE_PATH) +
                "'\n[[fault_injection.rules]]\nid = 'first-A'\nmethod = 'postXfer'\n"
                "operation = 'NIXL_READ'\npeer = 'A'\ninject_on_occurrence = 1\n"
                "status = 'NIXL_ERR_BACKEND'\n");
    ASSERT_TRUE(waitForReload([&] { return loaded.count() == 1; }));

    nixl_meta_dlist_t local(DRAM_SEG), remote(DRAM_SEG);
    nixlBackendReqH request;
    nixlBackendReqH *handle = &request;
    EXPECT_CALL(*genuine_, postXfer(NIXL_WRITE, _, _, "A", _, _)).WillOnce(Return(NIXL_SUCCESS));
    EXPECT_CALL(*genuine_, postXfer(NIXL_READ, _, _, "B", _, _)).WillOnce(Return(NIXL_SUCCESS));
    EXPECT_CALL(*genuine_, postXfer(NIXL_READ, _, _, "A", _, _)).WillOnce(Return(NIXL_SUCCESS));
    EXPECT_EQ(engine->postXfer(NIXL_WRITE, local, remote, "A", handle), NIXL_SUCCESS);
    EXPECT_EQ(engine->postXfer(NIXL_READ, local, remote, "B", handle), NIXL_SUCCESS);
    EXPECT_EQ(engine->postXfer(NIXL_READ, local, remote, "A", handle), NIXL_ERR_BACKEND);
    EXPECT_EQ(engine->postXfer(NIXL_READ, local, remote, "A", handle), NIXL_SUCCESS);
    EXPECT_EQ(injected.count(), 1U);
}

TEST_F(proxyPluginTest, FollowsConfigMapDataSymlinkOnReplacement) {
    const auto first = directory_ / "..first";
    const auto second = directory_ / "..second";
    std::filesystem::create_directory(first);
    std::filesystem::create_directory(second);
    std::filesystem::rename(configPath_, first / "config.toml");
    std::filesystem::create_directory_symlink(first.filename(), directory_ / "..data");
    std::filesystem::create_symlink("..data/config.toml", configPath_);
    env_.addVar("NIXL_FAULT_CONFIG_RELOAD", "true");
    auto *plugin = initialize();
    ASSERT_NE(plugin, nullptr);
    auto engine = std::unique_ptr<nixlBackendEngine, void (*)(nixlBackendEngine *)>(
        plugin->create_engine(&params_), plugin->destroy_engine);
    ASSERT_NE(engine, nullptr);
    EXPECT_CALL(*genuine_, connect("peer")).WillRepeatedly(Return(NIXL_SUCCESS));

    std::ofstream(second / "config.toml")
        << "[fault_injection]\nschema_version = 1\nexperiment_id = 'rotated'\nreal_plugin_path = '"
        << LOADER_FIXTURE_PATH
        << "'\n[[fault_injection.rules]]\nid = 'armed'\nmethod = 'connect'\n"
           "inject_on_occurrence = 1\nprobability = 1.0\nstatus = 'NIXL_ERR_BACKEND'\n";
    std::filesystem::create_directory_symlink(second.filename(), directory_ / "..data_tmp");
    std::filesystem::rename(directory_ / "..data_tmp", directory_ / "..data");
    ASSERT_TRUE(waitForReload([&] { return engine->connect("peer") == NIXL_ERR_BACKEND; }));

    // Kubelet can publish ..data before recreating the symlink for a restored key.
    gtest::LogProblemCounter logs;
    gtest::LogIgnoreGuard rejected("Rejected fault config reload");
    std::filesystem::remove(configPath_);
    std::filesystem::create_directory_symlink(first.filename(), directory_ / "..data_tmp");
    std::filesystem::rename(directory_ / "..data_tmp", directory_ / "..data");
    ASSERT_TRUE(waitForReload([&] { return rejected.getIgnoredCount() >= 1; }));
    EXPECT_EQ(engine->connect("peer"), NIXL_ERR_BACKEND);
    std::filesystem::create_symlink("..data/config.toml", configPath_);
    EXPECT_TRUE(waitForReload([&] { return engine->connect("peer") == NIXL_SUCCESS; }));
}

TEST_F(proxyPluginTest, KeepsIdentityReadableAfterFinalization) {
    auto *plugin = initialize();
    ASSERT_NE(plugin, nullptr);
    const char *name = plugin->get_plugin_name();
    const char *version = plugin->get_plugin_version();
    finalize();
    // Core still holds the handle after the last finalization. Accessors must not throw
    // across the plugin ABI, and strings returned earlier must stay readable.
    EXPECT_STREQ(name, "LOADER_FIXTURE");
    EXPECT_STREQ(version, "1.2.3");
    EXPECT_STREQ(plugin->get_plugin_name(), "unknown");
    EXPECT_STREQ(plugin->get_plugin_version(), "unknown");
    EXPECT_TRUE(plugin->get_backend_options().empty());
    EXPECT_TRUE(plugin->get_backend_mems().empty());
    ASSERT_NE(initialize(), nullptr);
    EXPECT_STREQ(plugin->get_plugin_name(), "LOADER_FIXTURE");
    EXPECT_EQ(plugin->get_plugin_name(), name);
    EXPECT_EQ(plugin->get_plugin_version(), version);
}

TEST_F(proxyPluginTest, RejectsIdentityChangesOnReinitialization) {
    auto *plugin = initialize();
    ASSERT_NE(plugin, nullptr);
    const char *name = plugin->get_plugin_name();
    const char *version = plugin->get_plugin_version();
    finalize();
    for (const auto mode : {fixture_mode_t::DIFFERENT_NAME, fixture_mode_t::DIFFERENT_VERSION}) {
        SCOPED_TRACE(mode == fixture_mode_t::DIFFERENT_NAME ? "DIFFERENT_NAME" :
                                                              "DIFFERENT_VERSION");
        configure(mode);
        EXPECT_EQ(initialize(), nullptr);
        EXPECT_EQ(events_,
                  (std::vector<fixture_event_t>{fixture_event_t::INIT, fixture_event_t::FINALIZE}));
        EXPECT_STREQ(plugin->get_plugin_name(), "unknown");
        EXPECT_STREQ(plugin->get_plugin_version(), "unknown");
    }
    // The strings handed out before the rejected reinitializations stay readable.
    EXPECT_STREQ(name, "LOADER_FIXTURE");
    EXPECT_STREQ(version, "1.2.3");
    configure();
    ASSERT_NE(initialize(), nullptr);
    EXPECT_EQ(plugin->get_plugin_name(), name);
    EXPECT_EQ(plugin->get_plugin_version(), version);
}

TEST_F(proxyPluginTest, BalancesRepeatedInitializationAndReadsConfigurationOnce) {
    auto *first = initialize();
    ASSERT_NE(first, nullptr);
    writeConfig("invalid TOML !");
    EXPECT_EQ(initialize(), first);
    EXPECT_EQ(events_, (std::vector<fixture_event_t>{fixture_event_t::INIT}));
    finalize();
    EXPECT_EQ(events_.size(), 1U);
    finalize();
    EXPECT_EQ(events_.back(), fixture_event_t::FINALIZE);
    EXPECT_EQ(initialize(), nullptr);
}

TEST_F(proxyPluginTest, RejectsMissingAndInvalidConfiguration) {
    env_.unsetVar("NIXL_FAULT_CONFIG_FILE");
    EXPECT_EQ(initialize(), nullptr);
    env_.popVar();
    std::filesystem::remove(configPath_);
    EXPECT_EQ(initialize(), nullptr);
    const std::string base = "[fault_injection]\nschema_version = 1\nexperiment_id = 'test'\n";
    // fault_config_test covers the schema vocabulary and plugin_loader_test the loader's
    // own failures. Keep one of each here to show the proxy reports them instead of
    // throwing.
    for (const auto &contents : std::vector<std::string>{
             "invalid TOML !", base + "real_plugin_path = '/absent/plugin.so'\n"}) {
        SCOPED_TRACE(contents);
        writeConfig(contents);
        EXPECT_EQ(initialize(), nullptr);
    }
    EXPECT_TRUE(events_.empty());
    writeConfig();
    EXPECT_NE(initialize(), nullptr);
}

TEST_F(proxyPluginTest, ContainsFactoryFailuresAndCleansUpWrapperConstructionFailure) {
    auto *plugin = initialize();
    ASSERT_NE(plugin, nullptr);
    EXPECT_EQ(plugin->create_engine(nullptr), nullptr);
    configure(fixture_mode_t::NULL_ENGINE);
    EXPECT_EQ(plugin->create_engine(&params_), nullptr);
    configure(fixture_mode_t::THROW_CREATE);
    EXPECT_EQ(plugin->create_engine(&params_), nullptr);
    configure();
    changeParams_ = true;
    EXPECT_EQ(plugin->create_engine(&params_), nullptr);
    EXPECT_EQ(events_,
              (std::vector<fixture_event_t>{fixture_event_t::CREATE,
                                            fixture_event_t::DESTROY_CALLBACK,
                                            fixture_event_t::ENGINE_DESTROYED}));
}

TEST_F(proxyPluginTest, RejectsGenuinePluginThatIsNotTheDiscoveredBackend) {
    auto *plugin = initialize();
    ASSERT_NE(plugin, nullptr);
    configure(fixture_mode_t::DIFFERENT_NAME);
    EXPECT_EQ(plugin->create_engine(&params_), nullptr);
    EXPECT_TRUE(events_.empty());
}

TEST_F(proxyPluginTest, ContainsOptionAndMemoryAccessorExceptions) {
    auto *plugin = initialize();
    ASSERT_NE(plugin, nullptr);
    configure(fixture_mode_t::THROW_OPTIONAL);
    // Core calls these without a handler, so an exception must not cross the plugin ABI.
    EXPECT_TRUE(plugin->get_backend_options().empty());
    EXPECT_TRUE(plugin->get_backend_mems().empty());
}

// Run in its own process: the core plugin manager retains its loaded plugin until process exit.
TEST_F(proxyPluginTest, CoreDiscovery) {
    auto &manager = nixlPluginManager::getInstance();
    manager.addPluginDirectory(directory_.string());
    auto plugin = manager.loadBackendPlugin("LOADER_FIXTURE");
    ASSERT_NE(plugin, nullptr);
    EXPECT_STREQ(plugin->getName(), "LOADER_FIXTURE");
    // Tear down the way core does, through the plugin handle, not with a raw delete.
    const auto destroy = [&plugin](nixlBackendEngine *value) { plugin->destroyEngine(value); };
    std::unique_ptr<nixlBackendEngine, decltype(destroy)> engine(plugin->createEngine(&params_),
                                                                 destroy);
    ASSERT_NE(engine, nullptr);
    ASSERT_NE(genuine_, nullptr);
    EXPECT_CALL(*genuine_, connect("peer")).WillOnce(Return(NIXL_ERR_BACKEND));
    EXPECT_EQ(engine->connect("peer"), NIXL_ERR_BACKEND);
}

} // namespace

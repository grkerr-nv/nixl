<!--
SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
SPDX-License-Identifier: Apache-2.0

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
-->

# Resiliency backend proxy

The fault-injection proxy connects `pluginLoader` to `forwardingEngine` through the normal
NIXL plugin entrypoints. It preserves the genuine plugin's name, version, backend
options, memory types, engine initialization parameters, and forwarding behavior.
It requires the existing toml++ and dynamic-loader dependencies; UCX is needed
only when UCX is the genuine backend.

## Build and deployment

Build and install explicitly with `-Dbuild_fault_injection=true`. The default
leaves the proxy uninstalled; focused tests may still build it.

```bash
meson setup build --buildtype=debugoptimized -Denable_plugins=UCX -Dbuild_fault_injection=true -Dbuild_examples=false -Dwith_trace=false
meson compile -C build nixl_fault_proxy
```

The installed library lives in `<libdir>/plugins/fault_injection`, separately
from genuine plugins. Select it using a backend-name symlink in a dedicated
directory. For a build-tree UCX experiment:

```bash
mkdir -p /tmp/nixl-proxy-plugins
ln -s "$PWD/build/src/plugins/fault_injection/libnixl_fault_proxy.so" /tmp/nixl-proxy-plugins/libplugin_UCX.so
export NIXL_PLUGIN_DIR=/tmp/nixl-proxy-plugins
export NIXL_FAULT_CONFIG_FILE=/absolute/path/to/inert.toml
```

Use `debugoptimized` for this discovery path: debug builds may prioritize their
generated `pluginlist` over `NIXL_PLUGIN_DIR`. Statically built-in backends also
bypass dynamic discovery. Keep the framework's backend selection as `UCX`.

Core caches loaded plugins. By default, start a fresh process after editing the
configuration. To update rules in a running worker, enable [live reload](#live-reload)
before startup. Changes to the backend library or its deep-binding policy still
require a process restart. Creating another agent does not reload configuration
or reset injection counters. In-process proxy unload/reinitialization is
unsupported for harness runs.

The current [vLLM testing path](../../../contrib/README.vllm-fault-injection.md)
uses one proxied UCX backend per process and does not require in-process
reinitialization. Testing distinct backends together does not itself require
overlapping loader lifetimes for the same genuine library. Injecting faults into
multiple backends in one process requires additional proxy isolation and
configuration support: one loaded proxy library has one backend identity and
configuration. Multiple symlinks to that library do not provide independent
proxy instances.

```toml
[fault_injection]
schema_version = 1
experiment_id = "inert-ucx"
real_plugin_path = "/absolute/path/to/genuine/libplugin_UCX.so"
rules = []
```

`real_plugin_path` must point to the genuine library, never the proxy or its
symlink. The configuration file is required even with no injection rules because
the proxy cannot infer the genuine library's location. Missing or invalid
configuration fails plugin initialization with a NIXL error log. The proxy uses
`faultConfig::load` for the shared [TOML schema and validation](fault_config.md).
An empty rule list forwards all calls. To fail the first write submitted through
`postXfer`, replace `rules = []` above with:

```toml
[[fault_injection.rules]]
id = "first-write"
method = "postXfer"
operation = "NIXL_WRITE"
inject_on_occurrence = 1
status = "NIXL_ERR_BACKEND"
```

By default, the rule fires once. Add `count = 3` to fail the first three writes,
`probability = 1.0` to fail every write, or `probability = 0.25` to fail each
write with a 25% chance. See [repeated faults](fault_config.md#repeated-faults).

The selected call returns the configured status without invoking the genuine
backend. An injected `releaseReqH` error preserves the request for retry.
An injected error on `deregisterMem`, `disconnect`, or `unloadMD` runs the genuine
call first, so the resource is released while the caller still sees the
failure. A non-error status on those suppresses the call as usual, which is
how to inject cleanup that was claimed but never performed.
Engines share one evaluator for the active configuration. Creating another
engine does not restart the counts. Status injection leaves output arguments
unchanged and fabricates no metadata, memory views, or request handles. Because
it cannot write one, the parser rejects `NIXL_SUCCESS` and `NIXL_IN_PROG` for
methods that owe the caller an output argument. See [the status vocabulary](fault_config.md).

To delay the first write, replace the `status` line with `delay_ms = 250`.
The same repetition settings apply. For example, add `probability = 0.25` to
give each write a 25% chance of a delay. For each selected write, the proxy
blocks the calling thread for at least 250 ms before invoking `postXfer`
and passes through the backend's status and outputs. Core holds the agent
lock during `postXfer`, so the delay can also make other agent threads wait.
See [delays and the agent lock](fault_config.md#delays-and-the-agent-lock).

Set `NIXL_LOG_LEVEL=INFO` before starting the process to capture configuration,
rule, and injection records. `NIXL_LOG_FILE` can also mirror them to a file.
Each record carries `experiment_id`, `config_digest`, and `config_generation`.
The generation starts at 0 for each proxy lifetime and advances on each accepted
change, including a return to an earlier configuration. Identical rewrites and
rejected updates leave it unchanged.

Rule records include
`rule_id`, `method`, the configured `operation`, `inject_on_occurrence`, `count`
or `probability`, and either `status` or `delay_ms`. A rule targeting one agent
also records its `peer`. Injection
records carry `rule_id`, `method`, the actual `operation`, the matching call
number that fired as `occurrence`, and either `status` or `delay_ms`. Join them
to rule records on `config_generation` and `rule_id`. Include `occurrence` to pair
delays within one proxy lifetime.
A delay logs an injection at the start and
`event=nixl_fault_delay_end` with the same fields plus `backend_status` when the
backend returns. For methods that receive a peer, both records include the
actual `peer` even when the rule matches every peer. When a rule samples, the
configuration record adds `seed`. Set it in the configuration to replay the
sampled occurrences. String values are TOML basic strings. The digest is an
Abseil CRC32C checksum of the original TOML bytes for run correlation, not a
cryptographic integrity check.

Matching calls to `nixl_plugin_init` and `nixl_plugin_fini` share one proxy
state. The first initialization of that state reads the configuration and loads
the genuine plugin. Genuine engines retain their plugin until their destruction,
including after proxy finalization.
Matching initialization/finalization calls own the callback state explicitly,
avoiding C++ static-destructor ordering during late core shutdown. No plugin ABI
entry point throws across the boundary: initialization, engine creation, and the
option and memory accessors turn exceptions into a logged error and an empty
result. After the last finalization the identity accessors report `unknown` and
the option and memory lists are empty, as core reports for an accessor a plugin
omits. One immutable name/version pair keeps returned pointers stable across
finalization and reinitialization while the proxy library remains loaded.
Reinitialization with a different name or version fails; start a new process to
change backend identity. When `real_plugin_path` names `libplugin_UCX.so`, the
proxy applies core's `NIXL_PLUGIN_UCX_DEEPBIND` policy to it. See
[loader limitations](plugin_loader.md).

The proxy mutex serializes its initialization and finalization callbacks, but
does not protect cleanup triggered later by an engine's destruction. Direct
plugin-ABI callers can encounter this teardown race when restarting the proxy
within one process:

1. An old engine keeps the genuine plugin alive after proxy finalization.
2. The proxy reinitializes and creates new engines using the same genuine library.
3. The old engine and its deleter are destroyed. Releasing the last owner of the
   earlier loader calls the genuine plugin's finalizer outside the proxy mutex.
4. That finalizer can tear down plugin state the new engines still need.

An engine pointer's deleter retains plugin ownership even after the pointer is
reset. Direct plugin-ABI callers must destroy all earlier engines and their
deleters and complete teardown before reinitializing the same genuine library.

Retarget by changing the discovery symlink to `libplugin_<backend>.so` and
`real_plugin_path`; the proxy library needs no rebuild. The symlink name must
match the genuine backend name: engine creation rejects a genuine plugin whose
name differs from the one core looked up.

## Live reload

Set `NIXL_FAULT_CONFIG_RELOAD=true` before starting the worker. The proxy installs
one Linux inotify watch on the directory containing `NIXL_FAULT_CONFIG_FILE`.
Existing engines, including those started with `rules = []`, use the next valid
configuration. Reloading `rules = []` disarms injection. File I/O and TOML parsing
run on the watcher thread.

To update a regular file, write and close a temporary file in the same directory,
then rename it over the configured filename. Creating or editing the file in
place does not trigger a reload.

Each accepted change resets occurrence counters and sampling state. A rule that
already fired can fire again. Even a whitespace or comment change resets the
state. Replacing the file with identical bytes preserves it. In-flight calls
finish with their original configuration, including any delay. An invalid
replacement or a change to `real_plugin_path` leaves the last good rules active.

Each call reads the current rules through one atomic pointer load. To keep
in-flight calls safe without locking or copying a shared pointer on every call,
the proxy retains each accepted configuration and its evaluator until the
watcher and the last engine are gone. Memory use grows with each accepted
change. Plan for this when running long experiments with frequent reloads.

For containers, mount the directory so the replacement is visible. The watcher
monitors only the directory that contains the configured path. If that path is a
symbolic link to a file in a different directory, the proxy does not see changes
to that file. For Kubernetes, mount the full ConfigMap volume. The watcher
reopens the configured path when kubelet swaps `..data`. If the key is missing,
the last good rules stay active. The watcher retries when kubelet recreates
the key's symlink. A ConfigMap `subPath` mount does not receive updates.

Each worker logs `event=nixl_fault_config` with the accepted digest. Wait for
each worker's digest before sending a request that depends on the new rules.

Keep the watched directory mounted at the same path. If the directory watch is
lost, the proxy logs an error and keeps the active rules until restart. Remote
writes on a network filesystem may produce no local inotify event. The last
`nixl_plugin_fini` stops the watcher. An engine that outlives it keeps its last
rules.

## Targeting a peer

With `NIXL_LOG_LEVEL=INFO`, the proxy logs `event=nixl_fault_engine` once per
successfully created engine. Read `local_agent` from the target worker's log
to discover its current NIXL agent name. After a restart, check the name again.

For example, suppose a decode worker reads from prefill workers A and B.
If A logs `local_agent="a17f"`, add this rule to the **decode worker's**
configuration after warmup. Copy the full value from the log, including its
double quotes. The log escapes the name as a TOML string, so a UTF-8 name is
valid as written.

```toml
[[fault_injection.rules]]
id = "fail-next-read-from-a"
method = "postXfer"
operation = "NIXL_READ"
peer = "a17f"
inject_on_occurrence = 1
status = "NIXL_ERR_BACKEND"
```

Wait for the decode worker to [accept the update](#live-reload). A read from B
passes through without consuming the rule. The next read from A fails and
logs `peer="a17f"`. Later reads from A pass through.

Each proxy process counts independently, and each process that loads the
configuration gets the rule. A rule with `peer` fires separately in each process
that calls that peer. To inject one fault in total, choose a peer that only one
process calls. See the [peer matching rules](fault_config.md#peer-matching) for
supported methods.

## Forwarding helper

`forwarding_engine.h` provides `nixl::fault::forwardingEngine`, a header-only
helper for the fault-injection proxy. It forwards every current
`nixlBackendEngine` virtual method, including optional methods and both
memory-view overloads.

See [fault configuration](fault_config.md) for the parsed configuration and
rule schema used by the proxy, and [plugin loading](plugin_loader.md)
for loading a genuine backend by path.

## Ownership and use

The proxy plugin creates the genuine engine with the original initialization
parameters, moves it into `forwardingEngine`, and returns the wrapper to NIXL.
vLLM continues requesting UCX normally.

The ownership example below shows an inert wrapper. Passing a shared
`faultRuntime` as the third constructor argument enables rule evaluation; the
wrapper retains it until engine destruction.

The proxy's `create_engine` callback must catch construction failures and return
`nullptr`, as core does not catch exceptions from this callback. Here `plugin`
is the genuine plugin interface and `plugin_owner` retains its library:

```cpp
nixlBackendEngine *
createEngine(const nixlBackendInitParams *params) {
    try {
        const nixl::fault::engineDeleter destroy(plugin->destroy_engine, plugin_owner);
        nixl::fault::engine_ptr_t engine(plugin->create_engine(params), destroy);
        return new nixl::fault::forwardingEngine(params, std::move(engine));
    }
    catch (const std::exception &error) {
        NIXL_ERROR << "Failed to create forwarding engine: " << error.what();
        return nullptr;
    }
}
```

The loader and forwarder share `engine_ptr_t`, defined in `engine_ptr.h` as
`std::unique_ptr<nixlBackendEngine, engineDeleter>`. Moving it into the constructor
transfers exclusive engine ownership with its original deleter. Pass
`loader.createEngine(&params)` directly, without releasing the raw pointer.

`engine_ptr_t` owns the engine. Supply the genuine plugin's `destroy_engine` callback
through `engineDeleter`, along with `plugin_owner`, a shared owner that finalizes
and unloads the plugin. The deleter retains that owner until engine cleanup has
finished. Directly allocated engines, including mocks, use the explicit
`engineDeleter::forOwnedEngine()` factory, which calls `delete` and retains no
plugin owner. Use the callback-and-owner constructor for plugin-created engines.
Cleanup runs once, including when wrapper construction fails.

Null initialization parameters, a null engine, missing plugin ownership or destroy
callback, and conflicting backend types or parameter values throw
`std::invalid_argument`. A null parameter map is valid. Engine-discovered keys are
adopted; caller-only keys added during engine initialization are preserved.

Calls preserve arguments, return values, and output references. Metadata, request
handles, and memory views stay genuine-backend objects. Release them through the
corresponding methods before destroying the engine.

## Limitations

Nonvirtual getters expose a construction-time snapshot of the genuine engine's
initialization error, type, and parameters, including discovered parameters.

Telemetry-enabled initialization is accepted. The nonvirtual telemetry getter
reads the wrapper's own empty queue. No backend currently calls
`addTelemetryEvent`, and core does not call `getTelemetryEvents`. If that changes,
drain the genuine engine's public `getTelemetryEvents()` into the wrapper queue.

Overhead measurement remains separate work.
Functional tests do not prove the design's
statistical non-perturbation requirement.

That measurement has to separate an armed run from a spent one: while two rules can
count the same calls, every such call takes a mutex, and an unlocked check skips it
once those rules are spent. Probability rules are never
spent, so when one shares calls with another rule, the calls that it matches
take the mutex for the whole run. Calls that match only rules without shared
calls use only atomic counters.

## Validation

With NIXL dependencies and Google Test/Mock installed:

```bash
meson setup build --buildtype=debugoptimized -Denable_plugins=POSIX -Dbuild_examples=false -Dwith_trace=false
meson compile -C build forwarding_engine_test
meson test -C build --no-rebuild forwarding_engine --print-errorlogs
```

For focused component and proxy coverage:

```bash
meson test -C build plugin_loader forwarding_engine proxy_plugin proxy_discovery --print-errorlogs
```

With a dynamic UCX backend and a non-debug build,
`meson test -C build proxy_ucx proxy_ucx_injection --print-errorlogs` exercises a
two-agent, same-host DRAM transfer through normal NIXL discovery, both inert and
with an injected first-write failure followed by a successful transfer. Each mode
runs in a fresh process because core caches loaded plugins. UCX must be able to open
its transport sockets; restricted sandboxes may prevent this test from running.
This smoke test does not establish multi-node behavior or inert-proxy overhead.

Forwarding-helper tests need no GPUs, network peers, or inference framework. They cover every
current virtual method, argument identity, representative statuses, outputs,
opaque handles, initialization, and cleanup. Extend the wrapper and tests when
the interface grows. A build check compares virtual method names and overload
counts, including optional methods. C++ `override` checks enforce signatures.
The `methods` table in `fault_config.h` defines each method's name, peer and
operation arguments, output requirements, and cleanup policy. The compiler checks
that each `forward` call supplies the selectors declared in the table.

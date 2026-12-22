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

# Fault configuration

`fault_config.h` provides `nixl::fault::faultConfig`, an owning, validated snapshot
of the schema-version-1 fault-rule configuration. `rule_evaluator.h` provides
`nixl::fault::ruleEvaluator`, which applies those rules to backend calls.

## API

### Configuration

```cpp
#include "fault_config.h"

const auto config = nixl::fault::faultConfig::load("/absolute/path/to/fault.toml");
const auto &plugin_path = config.getRealPluginPath();
const auto &experiment_id = config.getExperimentId();
const auto &digest = config.getDigest();
const auto &rules = config.getRules();
```

`parse` takes TOML text instead of a path. Both copy what they need, so the
source can change or disappear afterwards.

`getDigest()` returns a stable `crc32c:` checksum with eight hexadecimal digits,
computed by Abseil from the original TOML bytes for run correlation. Whitespace
changes alter it; it is not a cryptographic hash.

The proxy loads the file named by `NIXL_FAULT_CONFIG_FILE` and uses
`getRealPluginPath()` to load the genuine backend. Enable
[live reload](README.md#live-reload) to apply rule changes after initialization.

### Rule evaluator

`rule_evaluator.h` provides `nixl::fault::ruleEvaluator`, which owns a copy of the
validated rules and their runtime counters:

```cpp
nixl::fault::ruleEvaluator evaluator(config);
const auto *rule = evaluator.evaluate(nixl::fault::backend_method_t::POST_XFER, NIXL_WRITE);
// nullptr means forward. Otherwise rule->action holds the status or delay.
```

Pass the operation the backend call carried, or `std::nullopt` for the methods
that take none; `carriesOperation` says which, and the two must agree. A missing
operation matches no rule and would report a clean run instead of the configured
fault, so the pairing is asserted rather than defaulted.

Each evaluator has independent counters. Only matching methods, operations, and
peers advance them, and all matching rules advance even when another rule fires
on the same call. An occurrence therefore counts the calls the caller made, not
the calls the genuine backend ran: with two rules over the same calls, the
earlier rule's injection still advances the later rule, which can reach its
occurrence before the backend has run that many. Each occurrence belongs to one
caller, even under contention. Pass the remote agent name as the optional third
argument for calls that carry one, for example
`evaluator.evaluate(method, NIXL_READ, peer)`. Pass a `uint64_t *` as the
optional fourth argument to get the actual occurrence when a rule fires.
Returned rule pointers remain valid until the evaluator is destroyed.

Rules whose selectors overlap advance together, so every counter agrees on the
order of concurrent calls. Sampling reads no shared state and takes no lock.

Counters live in the evaluator, so a second evaluator over the same configuration
restarts them. Engines share the active evaluator. Creating a new engine leaves
the counters unchanged. Accepting a changed configuration starts a new evaluator.

## Schema

```toml
[fault_injection]
schema_version = 1
experiment_id = "first-write-postxfer-001"
real_plugin_path = "/usr/lib/nixl/plugins/libplugin_UCX.so"

[[fault_injection.rules]]
id = "fail-first-post"
method = "postXfer"
operation = "NIXL_WRITE"
inject_on_occurrence = 1
status = "NIXL_ERR_BACKEND"
```

`schema_version`, `experiment_id`, and `real_plugin_path` are required. The
optional `seed` fixes which occurrences probability rules select; see
[repeated faults](#repeated-faults).
`schema_version` must be integer `1`. IDs and paths must be nonempty and free of
control characters, which would corrupt error messages and logs.
`real_plugin_path` must be absolute and name a file, not a directory; the loader
checks existence and plugin validity.

`rules` may be omitted or `[]` for an inert configuration. Each rule requires a
unique `id`, a `method`, a positive `inject_on_occurrence`, and exactly one of
`status` or `delay_ms`.

To delay the first write in the example, replace the `status` line with
`delay_ms = 250`. See [delay rules](#delay-rules).

Omitting `operation` makes a rule count both reads and writes. Replace the rule
in the example above with:

```toml
[[fault_injection.rules]]
id = "fail-second-post"
method = "postXfer"
inject_on_occurrence = 2
status = "NIXL_ERR_BACKEND"
```

The evaluator selects this rule on the second `postXfer` call. For example, a read
followed by a write selects it on the write.

### Repeated faults

`inject_on_occurrence` is the first eligible matching call. The default rule
fires once. The same settings apply to `status` and `delay_ms`. To repeat
either action, add one of the following settings to the rule.

| Setting | Effect with `inject_on_occurrence = 2` |
| --- | --- |
| `count = 3` | Inject on calls 2, 3, and 4, then stop. |
| `probability = 1.0` | Inject on every call from call 2 onward. |
| `probability = 0.25` | Give each call from call 2 onward an independent 25% chance of injection. |

`count` must be a positive integer. `probability` must be a number greater than
zero and at most one. Sampling continues after a miss or a hit.

Each sampling decision depends only on the seed, the rule `id`, and the
occurrence number, using [SplitMix64](lib/README.md). Thread timing and calls
to other rules cannot change which occurrences a seed selects. Adding,
removing, or reordering other rules leaves a rule's selections unchanged;
renaming the rule changes them.

Set `seed = 42` in `[fault_injection]` to fix the selections. The seed must be a
non-negative integer. Without it, each evaluator draws a seed when a rule
samples. The `nixl_fault_config` record logs the seed in use, so configuring
that value replays the same occurrences. Which call becomes a given occurrence
still depends on the order of calls.

Set `inject_on_occurrence = 1` to start on the first matching call.
Use only one of `count` or `probability`.

### Peer matching

The optional `peer` field matches one full, case-sensitive remote NIXL agent
name. It must be a nonempty UTF-8 string without control characters. Omit it to
count all peers together. Only calls matching both `operation` and `peer`
advance the rule's counter or participate in sampling.

Use `peer` with `connect`, `disconnect`, `prepXfer`, `postXfer`,
`loadRemoteConnInfo`, `loadRemoteMD`, `genNotif`, or `estimateXferCost`. These
methods receive the remote name directly. Other methods reject `peer`, including
`checkXfer` and `releaseReqH`, which take opaque request handles. See the
[live targeting example](README.md#targeting-a-peer).

### Overlap checks

The parser rejects any pair of rules that could fire on the same call, regardless
of declaration order. Different methods, opposite directions, or distinct
explicit peers are independent.
For identical selectors, the firing ranges must be disjoint. Calls 1–5 and 6–10
are valid. A probability rule covers every occurrence from its start onward
because any of those calls could trigger it.

A broader rule can count every call of a narrower rule. For example, all reads
include the reads from A, and the second read overall can be the first read
from A. The broader rule must finish before the narrower rule starts.

Two rules can also share calls when neither contains the other. For example,
all reads and all calls to A share the reads from A. Each counter can advance
alone, so any two occurrences can fall on one read from A. The parser always
rejects such a pair.

### Methods and statuses

`method` names a status-returning `nixlBackendEngine` virtual method:

- `registerMem`, `deregisterMem`, `connect`, `disconnect`, `unloadMD`.
- `prepXfer`, `postXfer`, `checkXfer`, `releaseReqH`, `prepMemView`.
- `getPublicData`, `getConnInfo`, `loadRemoteConnInfo`, `loadRemoteMD`, `loadLocalMD`.
- `getNotifs`, `genNotif`, `queryMem`, `estimateXferCost`.

`prepMemView` selects both overloads. Optional `operation` accepts `NIXL_READ` or
`NIXL_WRITE`, and only for the methods with an explicit operation argument:
`prepXfer`, `postXfer`, and `estimateXferCost`. An omitted `operation` matches
both transfer directions.

`status` accepts every symbolic `nixl_status_t` value: all 12 error statuses,
`NIXL_SUCCESS`, and `NIXL_IN_PROG`. Numeric statuses are rejected, as are unknown
keys at the document, section, or rule level.

The two non-error statuses are rejected for methods whose success contract writes
an output argument: `registerMem`, `prepXfer`, `postXfer`, `prepMemView`,
`getPublicData`, `getConnInfo`, `loadRemoteMD`, `loadLocalMD`, `queryMem`, and
`estimateXferCost`. Status injection suppresses the genuine call and never
writes an output argument, so `NIXL_SUCCESS` there would hand core a handle,
pointer, or value no backend produced. On `registerMem` that is a null or stale
`nixlBackendMD*` that the genuine backend later dereferences or frees twice.
Those methods take error statuses only; the remaining nine take all 14.

`getNotifs` is in the second group even though it writes a list, because core
clears that list before each call. An untouched list is an accurate "no
notifications" result, which makes `getNotifs` with `NIXL_SUCCESS` the way to
inject silently dropped notifications.

### Delay rules

`delay_ms` accepts an integer from 1 through 4294967295 milliseconds and works on
every supported method. The proxy pauses the calling thread for at least that
long, then invokes the genuine backend once. The caller receives the
backend's status and output arguments, so the status restrictions above do not
apply. The injection record is logged when the delay starts, and an
`event=nixl_fault_delay_end` record with the backend's `backend_status` is
logged when the call returns. Within one proxy lifetime, match each start to
its completion by `config_generation`, `rule_id`, and `occurrence`. Both records
use the generation that started the delay, even if the rules change mid-call.

A delay cannot be interrupted. Shutdown waits for delayed calls to finish.
A rule cannot both delay a call and fail it. Two rules also cannot do this. See
[overlap checks](#overlap-checks).

#### Delays and the agent lock

Core holds the agent lock during most backend calls. Core also holds the lock
during a delay in one of these calls, as it does for a slow genuine backend.

| Lock | Methods |
| --- | --- |
| Exclusive | `registerMem`, `deregisterMem`, `loadLocalMD`, `getPublicData`, `unloadMD`, `connect`, `disconnect`, `getConnInfo`, `loadRemoteConnInfo`, `loadRemoteMD`, `getNotifs`, `prepMemView` |
| Shared | `prepXfer`, `postXfer`, `checkXfer`, `releaseReqH`, `estimateXferCost`, `genNotif` |
| None | `queryMem` |

Core holds the lock exclusively during `releaseReqH` if the remote metadata is
not valid.

The effect of a delay depends on the sync mode of the agent:

- `NIXL_THREAD_SYNC_STRICT` uses one mutex for shared and exclusive calls. All
  other locked calls wait for a delayed locked call.
- `NIXL_THREAD_SYNC_RW` lets shared calls run at the same time. All other
  locked calls wait for a delayed exclusive call. A delayed shared call makes
  the next exclusive call wait. Shared calls that start after that exclusive
  call also wait.
- Because each agent now runs a metadata thread, core changes
  `NIXL_THREAD_SYNC_NONE`, the default, to `NIXL_THREAD_SYNC_STRICT`.

The metadata thread also uses the lock. If it waits, the metadata exchange with
peers also waits.

Applications often poll for notifications and transfer status. With a repeated
delay on `getNotifs` or `checkXfer`, core holds the lock for the delay on each
poll.

## Errors

Schema violations raise `std::invalid_argument` naming the field and rule index;
invalid TOML raises it with the parser's source location. `load` raises
`std::runtime_error` when the path is not a regular file or cannot be opened or
read, and prepends the path to schema and TOML errors.

## Scope and validation

This component supports status and delay rules. Request-handle corruption fields
are rejected until their schema is defined.

The proxy evaluates these rules before each status-returning backend call. When
a status rule fires, it logs the injection and returns that status without invoking the
genuine backend. For `releaseReqH`, this preserves the request so core can retry
after a release error. A rule that keeps failing `releaseReqH` leaves the
genuine request unreleased, as a backend that never releases it would.
An injected error on `deregisterMem`, `disconnect`, or `unloadMD` runs the genuine
call first because core drops its handle even on error. Suppressing those calls
would strand the resource. A non-error status on those still suppresses the call,
injecting cleanup claimed but not performed.
Non-status methods always forward. Output arguments remain unchanged on
suppressed calls, which is why the status vocabulary above is narrowed for the
methods that owe one; request-handle corruption is not implemented.

Tests extend the existing `plugin_loader_test` target and reuse its GoogleTest
setup. The whole target runs in milliseconds, so run it unfiltered; a suite filter
only risks skipping the component you changed:

```bash
meson test -C build plugin_loader --print-errorlogs
```

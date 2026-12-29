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

# SplitMix64

`splitmix64.h` implements SplitMix64, a small 64-bit pseudorandom number
generator, as `constexpr` functions. Fault injection uses it to sample
probability rules.

The generator adds a constant, `golden_gamma`, to a 64-bit state and scrambles
the result:

```cpp
state += 0x9e3779b97f4a7c15;  // 2^64 divided by the golden ratio
uint64_t z = state;
z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9;
z = (z ^ (z >> 27)) * 0x94d049bb133111eb;
return z ^ (z >> 31);
```

## Why fault injection uses it

- **Any output is directly addressable.** After n steps the state is
  `seed + n * golden_gamma`, so `output(seed, n)` computes output n without the
  outputs before it. Each probability rule decides occurrence n from output n of
  its own sequence. No state is shared or updated, so sampling needs no lock.
  The same seed selects the same occurrences regardless of thread timing or
  calls to other rules.
- **Results are stable everywhere.** The algorithm is fixed 64-bit integer
  arithmetic, so a seed gives the same outputs on every platform, compiler, and
  standard library. `<random>` distributions can differ between standard
  libraries, and `absl::BitGen` mixes non-deterministic data into any seed, so
  neither can replay a logged seed reliably.
- **It is small.** The whole generator is the code above, with no dependency.
- **Its quality is sufficient.** The reference implementation's author reports
  that it passes the BigCrush statistical test suite. Over its 2^64 period it
  never repeats an output, so it fails tests based on collisions, which does
  not matter for independent sampling decisions. It is not cryptographically
  secure.

## Origin and license

Guy Steele, Doug Lea, and Christine Flood published the algorithm in "Fast
Splittable Pseudorandom Number Generators" (OOPSLA 2014,
[doi:10.1145/2714064.2660195](https://doi.org/10.1145/2714064.2660195)) as
the basis of Java 8's `SplittableRandom`. Sebastiano Vigna's reference
implementation, [`splitmix.c`](https://prng.di.unimi.it/splitmix.c), fixes the
increment. Its author dedicated it to the public domain and grants permission
to use, copy, modify, and distribute it for any purpose. `splitmix64.h`
reimplements that reference and carries this repository's Apache-2.0 header.

## Interface

- `golden_gamma`: the state increment.
- `mix(state)`: the output function. It is a bijection, so distinct states
  give distinct outputs.
- `output(seed, n)`: output n of a generator seeded with `seed`, counting from
  1. It equals the nth `next()` call in the reference implementation.
- `toUnitInterval(value)`: a uniform `double` in [0, 1) from the top 53 bits.

The rule evaluator derives each probability rule's sequence as
`mix(seed ^ crc32c(rule id))`. It injects occurrence n when
`toUnitInterval(output(sequence, n))` is below the rule's probability.

## Tests

`test/gtest/fault_injection/splitmix64_test.cpp` compares outputs with values
printed by the reference implementation, including a distant position and a
seed whose state wraps around. It also checks the bounds of `toUnitInterval`.

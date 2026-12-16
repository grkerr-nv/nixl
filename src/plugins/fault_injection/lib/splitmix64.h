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

#ifndef NIXL_SRC_PLUGINS_FAULT_INJECTION_LIB_SPLITMIX64_H
#define NIXL_SRC_PLUGINS_FAULT_INJECTION_LIB_SPLITMIX64_H

#include <cstdint>

/** SplitMix64, addressed by position rather than stepped. See README.md in this directory.
 *
 * The algorithm is Steele, Lea and Flood's (OOPSLA 2014). This reimplements Sebastiano
 * Vigna's public-domain reference, splitmix.c, as constexpr functions.
 */
namespace nixl::fault::splitmix64 {

/** The state increment: 2^64 divided by the golden ratio, rounded down. It is odd, so
 * the state visits every 64-bit value before repeating.
 */
inline constexpr uint64_t golden_gamma = 0x9e3779b97f4a7c15ULL;

/** Scramble one state into one output. A bijection, so distinct states give distinct
 * outputs.
 */
[[nodiscard]] constexpr uint64_t
mix(uint64_t state) {
    state = (state ^ (state >> 30)) * 0xbf58476d1ce4e5b9ULL;
    state = (state ^ (state >> 27)) * 0x94d049bb133111ebULL;
    return state ^ (state >> 31);
}

/** Output n of a generator seeded with seed, counting from 1, without computing the
 * outputs before it. Equals the nth call to next() in the reference implementation.
 */
[[nodiscard]] constexpr uint64_t
output(uint64_t seed, uint64_t n) {
    // The reference adds golden_gamma before each output, so output n sees
    // seed + n * golden_gamma. Unsigned arithmetic wraps exactly as the reference does.
    return mix(seed + n * golden_gamma);
}

/** Map an output to a uniform double in [0, 1) from its top 53 bits, the precision of a
 * double's significand.
 */
[[nodiscard]] constexpr double
toUnitInterval(uint64_t value) {
    return static_cast<double>(value >> 11) * 0x1.0p-53;
}

} // namespace nixl::fault::splitmix64

#endif

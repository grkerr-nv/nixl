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

#include "lib/splitmix64.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>

namespace splitmix64 = nixl::fault::splitmix64;

namespace {

TEST(splitMix64Test, MatchesReferenceImplementation) {
    // Printed by successive next() calls of https://prng.di.unimi.it/splitmix.c. A typo in
    // any constant still looks random, so only fixed outputs catch it.
    struct referenceOutput {
        uint64_t seed;
        uint64_t n;
        uint64_t value;
    };

    constexpr referenceOutput outputs[] = {
        {0, 1, 0xe220a8397b1dcdafULL},
        {0, 2, 0x6e789e6aa1b965f4ULL},
        {0, 3, 0x06c45d188009454fULL},
        {0, 4, 0xf88bb8a8724c81ecULL},
        {0, 5, 0x1b39896a51a8749bULL},
        // A distant position, reached directly rather than by stepping.
        {0, 1000000, 0x1dce9b7929c530f1ULL},
        {1234567, 1, 0x599ed017fb08fc85ULL},
        {1234567, 3, 0x883ebce5a3f27c77ULL},
        // The state wraps past 2^64 on the first step.
        {std::numeric_limits<uint64_t>::max(), 1, 0xe4d971771b652c20ULL},
        {std::numeric_limits<uint64_t>::max(), 2, 0xe99ff867dbf682c9ULL},
    };
    for (const auto &[seed, n, value] : outputs) {
        SCOPED_TRACE(testing::Message() << "seed=" << seed << " n=" << n);
        EXPECT_EQ(splitmix64::output(seed, n), value);
    }
}

TEST(splitMix64Test, MapsOutputsIntoHalfOpenUnitInterval) {
    EXPECT_EQ(splitmix64::toUnitInterval(0), 0.0);
    EXPECT_EQ(splitmix64::toUnitInterval(uint64_t{1} << 63), 0.5);
    // The largest output maps just below 1, which keeps the interval half open.
    EXPECT_EQ(splitmix64::toUnitInterval(std::numeric_limits<uint64_t>::max()), 1.0 - 0x1.0p-53);
}

} // namespace

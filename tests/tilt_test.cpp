// Copyright 2026 Inggrit Setya Budi
// SPDX-License-Identifier: Apache-2.0
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <gtest/gtest.h>
#include "../src/core/tilt.h"
#include "../src/core/coeff_table_stream.h"
#include <vector>

using namespace wk;

namespace {

// Tilt set filled with 1.0 (Q24), so tests control exactly which cells differ.
TiltMultipliers IdentityTilt() {
    TiltMultipliers t{};
    for (auto& pg : t) {
        for (auto& band : pg) {
            for (auto& bucket : band) {
                bucket.fill(kTiltScaleQ24);
            }
        }
    }
    return t;
}

LossyCoeffTable TableFromCounts(std::vector<uint32_t> counts) {
    LossyCoeffTable table;
    table.build_from_counts(counts.data(), static_cast<int>(counts.size()));
    return table;
}

}  // namespace

TEST(TiltTest, BandBoundaries) {
    EXPECT_EQ(tilt_band_of(0), 0);
    EXPECT_EQ(tilt_band_of(1), 1);
    EXPECT_EQ(tilt_band_of(5), 1);
    EXPECT_EQ(tilt_band_of(6), 2);
    EXPECT_EQ(tilt_band_of(15), 2);
    EXPECT_EQ(tilt_band_of(16), 3);
    EXPECT_EQ(tilt_band_of(35), 3);
    EXPECT_EQ(tilt_band_of(36), 4);
    EXPECT_EQ(tilt_band_of(63), 4);
}

TEST(TiltTest, MagClassBoundaries) {
    EXPECT_EQ(tilt_mag_class(0), 0);
    EXPECT_EQ(tilt_mag_class(1), 1);
    EXPECT_EQ(tilt_mag_class(2), 2);
    EXPECT_EQ(tilt_mag_class(3), 2);
    EXPECT_EQ(tilt_mag_class(4), 3);
    EXPECT_EQ(tilt_mag_class(7), 3);
    EXPECT_EQ(tilt_mag_class(8), 4);
    EXPECT_EQ(tilt_mag_class(15), 4);
    EXPECT_EQ(tilt_mag_class(16), 5);
    EXPECT_EQ(tilt_mag_class(1024), 5);
}

TEST(TiltTest, EnergyBucketBoundaries) {
    EXPECT_EQ(tilt_energy_bucket(0), 0);
    EXPECT_EQ(tilt_energy_bucket(1), 1);
    EXPECT_EQ(tilt_energy_bucket(2), 2);
    EXPECT_EQ(tilt_energy_bucket(3), 2);
    EXPECT_EQ(tilt_energy_bucket(4), 3);
    EXPECT_EQ(tilt_energy_bucket(7), 3);
    EXPECT_EQ(tilt_energy_bucket(8), 4);
    EXPECT_EQ(tilt_energy_bucket(15), 4);
    EXPECT_EQ(tilt_energy_bucket(16), 5);
    EXPECT_EQ(tilt_energy_bucket(100000), 5);
}

TEST(TiltTest, PrefixEnergySumsPriorPositionsOnly) {
    DctBlockI16 block{};
    block[0] = 5;
    block[1] = -3;
    block[2] = 0;
    block[3] = 7;
    EXPECT_EQ(tilt_prefix_energy(block, 0), 0);
    EXPECT_EQ(tilt_prefix_energy(block, 1), 5);
    EXPECT_EQ(tilt_prefix_energy(block, 2), 8);
    EXPECT_EQ(tilt_prefix_energy(block, 3), 8);
    EXPECT_EQ(tilt_prefix_energy(block, 4), 15);
}

TEST(TiltTest, TiltedCountsSplitKnownValue) {
    // Base freq [2048, 2048, 0, 0] (num_symbols 4); tilt class 0 x2.0,
    // class 1 x1.0. pm = [1.0, 0.5], tot 1.5.
    const LossyCoeffTable base = TableFromCounts({2048, 2048, 0, 0});
    TiltMultipliers tilt = IdentityTilt();
    tilt[0][1][2][0] = 2 * kTiltScaleQ24;  // pg 0, band 1, bucket 2, class 0
    std::vector<uint32_t> counts;
    tilted_counts(base, 4, tilt, 0, 1, 2, counts, true);
    ASSERT_EQ(counts.size(), 4u);
    EXPECT_EQ(counts[0], 11184811u);  // round(2/3 * 2^24)
    EXPECT_EQ(counts[1], 5592405u);   // round(1/3 * 2^24)
    EXPECT_EQ(counts[2], 0u);
    EXPECT_EQ(counts[3], 0u);
}

TEST(TiltTest, TiltedCountsPreservesSupport) {
    // Scattered support, extreme multipliers (tiny + huge) — a supported
    // symbol must stay supported, an unsupported one must stay zero.
    std::vector<uint32_t> raw = {100, 0, 50, 0, 0, 200, 0, 0, 0, 0, 30, 0, 0, 0, 0, 7};
    const LossyCoeffTable base = TableFromCounts(raw);
    TiltMultipliers tilt = IdentityTilt();
    tilt[0][2][3][0] = 62165;              // ~0.0037x, the smallest baked value
    tilt[0][2][3][1] = 8220835840LL;       // ~490x, the largest baked value
    tilt[0][2][3][2] = kTiltScaleQ24 / 2;  // 0.5x
    tilt[0][2][3][3] = 3 * kTiltScaleQ24;  // 3x
    std::vector<uint32_t> counts;
    tilted_counts(base, 16, tilt, 0, 2, 3, counts, true);
    ASSERT_EQ(counts.size(), 16u);
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] > 0) {
            EXPECT_GT(counts[i], 0u) << "supported symbol " << i << " lost its count";
        } else {
            EXPECT_EQ(counts[i], 0u) << "unsupported symbol " << i << " gained a count";
        }
    }
}

TEST(TiltTest, TiltedCountsSignedPreservesSignSplit) {
    // Signed alphabet (2049 symbols, offset 1024). Magnitude distribution
    // is tilted, the conditional sign ratio within each magnitude is kept.
    std::vector<uint32_t> raw(2049, 0);
    raw[1024] = 1000;  // m = 0
    raw[1025] = 600;   // +1
    raw[1023] = 400;   // -1
    raw[1026] = 300;   // +2
    raw[1022] = 100;   // -2
    const LossyCoeffTable base = TableFromCounts(raw);
    TiltMultipliers tilt = IdentityTilt();
    tilt[1][0][0][1] = 2 * kTiltScaleQ24;  // class 1 x2.0
    tilt[1][0][0][2] = kTiltScaleQ24 / 2;  // class 2 x0.5
    std::vector<uint32_t> counts;
    tilted_counts(base, 2049, tilt, 1, 0, 0, counts, false);
    ASSERT_EQ(counts.size(), 2049u);
    // The sign ratio within each magnitude is preserved: +1/-1 stays 600/400
    // and +2/-2 stays 300/100 (up to the 12-bit table rounding of the base
    // frequencies and the 2^24 count rounding).
    EXPECT_GT(counts[1024], 0u);
    EXPECT_GT(counts[1025], 0u);
    EXPECT_GT(counts[1023], 0u);
    EXPECT_GT(counts[1026], 0u);
    EXPECT_GT(counts[1022], 0u);
    const double ratio1 = static_cast<double>(counts[1025]) / counts[1023];
    const double ratio2 = static_cast<double>(counts[1026]) / counts[1022];
    EXPECT_NEAR(ratio1, 1.5, 0.01);
    EXPECT_NEAR(ratio2, 3.0, 0.01);
    uint64_t total = 0;
    for (size_t i = 0; i < counts.size(); ++i) {
        if (i != 1024 && i != 1025 && i != 1023 && i != 1026 && i != 1022) {
            EXPECT_EQ(counts[i], 0u) << "unexpected count at symbol " << i;
        } else {
            total += counts[i];
        }
    }
    EXPECT_GE(total, 16777216u - 5u);
    EXPECT_LE(total, 16777216u + 5u);
}

TEST(TiltTest, MakeTiltedTableIsDeterministicAndPreservesSupport) {
    std::vector<uint32_t> raw = {100, 0, 50, 0, 0, 200, 0, 0, 0, 0, 30, 0, 0, 0, 0, 7};
    const LossyCoeffTable base = TableFromCounts(raw);
    TiltMultipliers tilt = IdentityTilt();
    tilt[0][2][3][0] = 62165;
    tilt[0][2][3][1] = 8220835840LL;
    const LossyCoeffTable t1 = make_tilted_table(base, 16, tilt, 0, 2, 3, true);
    const LossyCoeffTable t2 = make_tilted_table(base, 16, tilt, 0, 2, 3, true);
    uint32_t total = 0;
    for (size_t i = 0; i < raw.size(); ++i) {
        EXPECT_EQ(t1.symbol(static_cast<int>(i)).freq, t2.symbol(static_cast<int>(i)).freq)
            << "tilted table not deterministic at symbol " << i;
        if (base.symbol(static_cast<int>(i)).freq > 0) {
            EXPECT_GT(t1.symbol(static_cast<int>(i)).freq, 0u)
                << "supported symbol " << i << " lost in tilted table";
        } else {
            EXPECT_EQ(t1.symbol(static_cast<int>(i)).freq, 0u)
                << "unsupported symbol " << i << " gained in tilted table";
        }
        total += t1.symbol(static_cast<int>(i)).freq;
    }
    EXPECT_EQ(total, 4096u);
}

TEST(TiltTest, MakeTiltedTableIdentityWhenTiltIsOne) {
    std::vector<uint32_t> raw = {100, 0, 50, 0, 0, 200, 0, 0, 0, 0, 30, 0, 0, 0, 0, 7};
    const LossyCoeffTable base = TableFromCounts(raw);
    const TiltMultipliers tilt = IdentityTilt();
    const LossyCoeffTable tilted = make_tilted_table(base, 16, tilt, 0, 2, 3, true);
    for (size_t i = 0; i < raw.size(); ++i) {
        EXPECT_EQ(tilted.symbol(static_cast<int>(i)).freq, base.symbol(static_cast<int>(i)).freq)
            << "all-ones tilt must reproduce the base table at symbol " << i;
    }
}

TEST(TiltTest, TableCacheReturnsBaseForPositionZeroAndNegativeBucket) {
    const LossyCoeffTable b0 = TableFromCounts({2048, 2048, 0, 0});
    const LossyCoeffTable b1 = TableFromCounts({1024, 1024, 1024, 1024});
    const LossyCoeffTable b2 = TableFromCounts({4096, 0, 0, 0});
    const std::vector<LossyCoeffTable> bases = {b0, b1, b2};
    TiltMultipliers tilt = IdentityTilt();
    tilt[0][1][2][0] = 2 * kTiltScaleQ24;
    tilt[0][1][3][0] = kTiltScaleQ24 / 2;
    const TiltTableCache cache(bases, 0, 4, true, tilt);
    EXPECT_EQ(&cache.table_for(0, 3), &bases[0]);
    EXPECT_EQ(&cache.table_for(1, -1), &bases[1]);
    // A tilted table differs from base and is cached (same address twice);
    // a different bucket builds a different table.
    const LossyCoeffTable& tilted2 = cache.table_for(1, 2);
    EXPECT_NE(&tilted2, &bases[1]);
    EXPECT_EQ(&cache.table_for(1, 2), &tilted2);
    EXPECT_NE(&cache.table_for(1, 3), &tilted2);
}

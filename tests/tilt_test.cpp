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

#include <cmath>
#include <cstdint>
#include <vector>

#include <wk/wk.hpp>

#include "../src/core/coeff_table_stream.h"
#include "../src/core/container.h"
#include "../src/core/decoder_internal.h"
#include "../src/core/metrics.h"
#include "../src/core/mode_stream.h"
#include "../src/core/tilt.h"
#include "../src/core/tile_util.h"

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

// ---- Tilt at 10/12-bit (SPEC v0.2.17) -------------------------------------
// The tilt rule's alphabets are parameterized by offset = 1024 << (bd-8):
// split 4097 symbols at 10-bit (16385 at 12-bit), signed 8193 (32769).

TEST(TiltTest, TiltedCountsWideAlphabet10BitSplit) {
    std::vector<uint32_t> raw(4097, 0);
    raw[0] = 2000;
    raw[1] = 1000;
    raw[2] = 500;
    raw[3] = 250;
    raw[4096] = 100;  // largest magnitude stays supported
    const LossyCoeffTable base = TableFromCounts(raw);
    TiltMultipliers tilt = IdentityTilt();
    tilt[0][2][3][0] = kTiltScaleQ24 / 2;  // class 0 x0.5
    tilt[0][2][3][5] = 2 * kTiltScaleQ24;  // class 5 x2.0
    std::vector<uint32_t> counts;
    tilted_counts(base, 4097, tilt, 0, 2, 3, counts, true);
    ASSERT_EQ(counts.size(), 4097u);
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] > 0) {
            EXPECT_GT(counts[i], 0u) << "supported symbol " << i << " lost its count";
        } else {
            EXPECT_EQ(counts[i], 0u) << "unsupported symbol " << i << " gained a count";
        }
    }
}

TEST(TiltTest, TiltedCountsWideAlphabet10BitSigned) {
    // Signed alphabet at 10-bit: 8193 symbols, offset 4096.
    std::vector<uint32_t> raw(8193, 0);
    raw[4096] = 1000;  // m = 0
    raw[4097] = 600;   // +1
    raw[4095] = 400;   // -1
    raw[4098] = 300;   // +2
    raw[4094] = 100;   // -2
    const LossyCoeffTable base = TableFromCounts(raw);
    TiltMultipliers tilt = IdentityTilt();
    tilt[1][0][0][1] = 2 * kTiltScaleQ24;  // class 1 x2.0
    tilt[1][0][0][2] = kTiltScaleQ24 / 2;  // class 2 x0.5
    std::vector<uint32_t> counts;
    tilted_counts(base, 8193, tilt, 1, 0, 0, counts, false);
    ASSERT_EQ(counts.size(), 8193u);
    EXPECT_GT(counts[4096], 0u);
    EXPECT_GT(counts[4097], 0u);
    EXPECT_GT(counts[4095], 0u);
    EXPECT_GT(counts[4098], 0u);
    EXPECT_GT(counts[4094], 0u);
    const double ratio1 = static_cast<double>(counts[4097]) / counts[4095];
    const double ratio2 = static_cast<double>(counts[4098]) / counts[4094];
    EXPECT_NEAR(ratio1, 1.5, 0.01);
    EXPECT_NEAR(ratio2, 3.0, 0.01);
    uint64_t total = 0;
    for (size_t i = 0; i < counts.size(); ++i) {
        if (i != 4096 && i != 4097 && i != 4095 && i != 4098 && i != 4094) {
            EXPECT_EQ(counts[i], 0u) << "unexpected count at symbol " << i;
        } else {
            total += counts[i];
        }
    }
    EXPECT_GE(total, 16777216u - 5u);
    EXPECT_LE(total, 16777216u + 5u);
}

TEST(TiltTest, TiltedCountsWideAlphabet12BitSigned) {
    // Signed alphabet at 12-bit: 32769 symbols, offset 16384.
    std::vector<uint32_t> raw(32769, 0);
    raw[16384] = 1000;  // m = 0
    raw[16385] = 600;   // +1
    raw[16383] = 400;   // -1
    raw[16386] = 300;   // +2
    raw[16382] = 100;   // -2
    const LossyCoeffTable base = TableFromCounts(raw);
    TiltMultipliers tilt = IdentityTilt();
    tilt[1][0][0][1] = 2 * kTiltScaleQ24;  // class 1 x2.0
    tilt[1][0][0][2] = kTiltScaleQ24 / 2;  // class 2 x0.5
    std::vector<uint32_t> counts;
    tilted_counts(base, 32769, tilt, 1, 0, 0, counts, false);
    ASSERT_EQ(counts.size(), 32769u);
    EXPECT_GT(counts[16384], 0u);
    EXPECT_GT(counts[16385], 0u);
    EXPECT_GT(counts[16383], 0u);
    EXPECT_GT(counts[16386], 0u);
    EXPECT_GT(counts[16382], 0u);
    const double ratio1 = static_cast<double>(counts[16385]) / counts[16383];
    const double ratio2 = static_cast<double>(counts[16386]) / counts[16382];
    EXPECT_NEAR(ratio1, 1.5, 0.01);
    EXPECT_NEAR(ratio2, 3.0, 0.01);
    for (size_t i = 0; i < counts.size(); ++i) {
        if (i != 16384 && i != 16385 && i != 16383 && i != 16386 && i != 16382) {
            EXPECT_EQ(counts[i], 0u) << "unexpected count at symbol " << i;
        }
    }
}

// Smooth sine texture, generalized to any depth (same shape as
// group_roi_test's make_sine_like at 8-bit). Tilt wins on smooth
// content: measured via enc12-tilt, this pattern carries a V13 tile at
// 8-, 10- AND 12-bit, while noisy photo-like textures only won at
// 10-bit (and a white-noise grain kills the win everywhere).
Image MakeSineLike(uint32_t w, uint32_t h, BitDepth bd) {
    Image img(w, h, bd, false);
    const double maxv = static_cast<double>((1 << static_cast<int>(bd)) - 1);
    auto put = [&](uint32_t x, uint32_t y, int luma, int cb, int cr) {
        const size_t i = (static_cast<size_t>(y) * w + x) * 3;
        if (bd == BitDepth::Bits8) {
            auto* px8 = img.pixels().data();
            px8[i + 0] = static_cast<uint8_t>(luma);
            px8[i + 1] = static_cast<uint8_t>(cb);
            px8[i + 2] = static_cast<uint8_t>(cr);
        } else {
            auto* px16 = reinterpret_cast<uint16_t*>(img.pixels().data());
            px16[i + 0] = static_cast<uint16_t>(luma);
            px16[i + 1] = static_cast<uint16_t>(cb);
            px16[i + 2] = static_cast<uint16_t>(cr);
        }
    };
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const double r = maxv / 2 + 0.39 * maxv * std::sin(x * 0.05) * std::cos(y * 0.04);
            const double g = maxv / 2 + 0.35 * maxv * std::sin((x + y) * 0.03);
            const double b = maxv / 2 + 0.31 * maxv * std::sin(x * 0.02 + y * 0.06);
            const int maxvi = static_cast<int>(maxv);
            put(x, y, std::clamp(static_cast<int>(r), 0, maxvi),
                std::clamp(static_cast<int>(g), 0, maxvi),
                std::clamp(static_cast<int>(b), 0, maxvi));
        }
    }
    return img;
}

uint32_t CountV13Tiles(const std::vector<uint8_t>& encoded) {
    auto parsed = parse_container(encoded);
    if (!parsed) return 0;
    uint32_t v13 = 0;
    for (const auto& chunk : parsed->tile_chunks) {
        TileHeader header;
        auto view = tile_payload_view(chunk, header);
        if (!view) continue;
        const auto tag = peek_lossy_layout_tag(*view);
        if (tag && *tag == kLossyTileLayoutTagV13) ++v13;
    }
    return v13;
}

TEST(TiltWideTest, TiltActiveAt10Bit) {
    // #bitdepth: V13 (tilt) must be written at 10-bit — winning-only
    // means a V13 tile is proof tilt both activated and won bytes.
    auto img = MakeSineLike(256, 256, BitDepth::Bits10);
    EncoderConfig cfg;
    cfg.quality = 75.0f;
    cfg.bit_depth = BitDepth::Bits10;
    auto enc = encode(img, cfg);
    ASSERT_TRUE(enc.has_value()) << enc.error().message;
    EXPECT_GT(CountV13Tiles(*enc), 0u) << "no V13 tile at 10-bit; tilt did not activate";
    auto dec = decode(*enc);
    ASSERT_TRUE(dec.has_value()) << dec.error().message;
    EXPECT_EQ(dec->bit_depth(), BitDepth::Bits10);
    auto m = metrics::compare_images(img, *dec);
    ASSERT_TRUE(m.has_value());
    EXPECT_GT(m->psnr, 30.0);
}

TEST(TiltWideTest, TiltActiveAt12Bit) {
    auto img = MakeSineLike(256, 256, BitDepth::Bits12);
    EncoderConfig cfg;
    cfg.quality = 75.0f;
    cfg.bit_depth = BitDepth::Bits12;
    auto enc = encode(img, cfg);
    ASSERT_TRUE(enc.has_value()) << enc.error().message;
    EXPECT_GT(CountV13Tiles(*enc), 0u) << "no V13 tile at 12-bit; tilt did not activate";
    auto dec = decode(*enc);
    ASSERT_TRUE(dec.has_value()) << dec.error().message;
    EXPECT_EQ(dec->bit_depth(), BitDepth::Bits12);
    auto m = metrics::compare_images(img, *dec);
    ASSERT_TRUE(m.has_value());
    EXPECT_GT(m->psnr, 30.0);
}

TEST(TiltWideTest, TiltStillActiveAt8Bit) {
    // Guard for the gate edit: removing `bit_depth == 8` must not
    // break the 8-bit tilt that shipped in v0.2.13.
    auto img = MakeSineLike(256, 256, BitDepth::Bits8);
    EncoderConfig cfg;
    cfg.quality = 75.0f;
    cfg.bit_depth = BitDepth::Bits8;
    auto enc = encode(img, cfg);
    ASSERT_TRUE(enc.has_value()) << enc.error().message;
    EXPECT_GT(CountV13Tiles(*enc), 0u) << "no V13 tile at 8-bit; gate edit broke 8-bit tilt";
    auto dec = decode(*enc);
    ASSERT_TRUE(dec.has_value()) << dec.error().message;
    auto m = metrics::compare_images(img, *dec);
    ASSERT_TRUE(m.has_value());
    EXPECT_GT(m->psnr, 30.0);
}

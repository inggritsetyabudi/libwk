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

// Haar transform (lossy, text/UI only) + V14/V15 layout tags + I90
// TextUI content selection. #haar

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <random>
#include <vector>

#include <wk/wk.hpp>

#include "../src/core/container.h"
#include "../src/core/dct.h"
#include "../src/core/decoder_internal.h"
#include "../src/core/mode_stream.h"
#include "../src/core/textui_detect.h"
#include "../src/core/tile_util.h"

using namespace wk;

namespace {

// Synthetic 16x16 tile planes: horizontal black bars 2 px tall every
// 4 px on white — every 8x8 block carries hard ink-to-paper steps.
void fill_text_bars(std::vector<int16_t>& y, std::vector<int16_t>& cb,
                    std::vector<int16_t>& cr, uint32_t w, uint32_t h) {
    y.assign(w * h, 255);
    cb.assign(w * h, 128);
    cr.assign(w * h, 128);
    for (uint32_t yy = 0; yy < h; ++yy) {
        if ((yy % 4) < 2) {
            for (uint32_t x = 0; x < w; ++x) y[yy * w + x] = 0;
        }
    }
}

Image make_text_image(uint32_t w, uint32_t h) {
    Image image(w, h, BitDepth::Bits8, false);
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t* row = image.row(y);
        for (uint32_t x = 0; x < w; ++x) {
            const uint8_t v = ((y % 4) < 2) ? 0u : 255u;
            row[x * 3 + 0] = v;
            row[x * 3 + 1] = v;
            row[x * 3 + 2] = v;
        }
    }
    return image;
}

// Smooth sine gradients, like group_roi_test's make_sine_like: a
// photo-like pattern with no hard steps (max adjacent step ~5), so
// no block trips the I90 rule. (A checker/wrap pattern is NOT
// photo-like for I90: its 160-step edges fire max_grad in every
// block.)
Image make_photo_like(uint32_t width, uint32_t height) {
    Image image(width, height, BitDepth::Bits8, false);
    for (uint32_t y = 0; y < height; ++y) {
        uint8_t* row = image.row(y);
        for (uint32_t x = 0; x < width; ++x) {
            const double r = 128.0 + 100.0 * std::sin(x * 0.05) * std::cos(y * 0.04);
            const double g = 128.0 + 90.0 * std::sin((x + y) * 0.03);
            const double b = 128.0 + 80.0 * std::sin(x * 0.02 + y * 0.06);
            row[x * 3 + 0] = static_cast<uint8_t>(std::clamp(static_cast<int>(r), 0, 255));
            row[x * 3 + 1] = static_cast<uint8_t>(std::clamp(static_cast<int>(g), 0, 255));
            row[x * 3 + 2] = static_cast<uint8_t>(std::clamp(static_cast<int>(b), 0, 255));
        }
    }
    return image;
}

}  // namespace

TEST(HaarTransformTest, RoundTripIdentity) {
    DctBlock block;
    std::mt19937 rng(42);
    std::uniform_real_distribution<float> dist(0, 255);
    for (int i = 0; i < 64; i++) block[i] = dist(rng);

    DctBlock original = block;
    haar_2d_forward(block);
    haar_2d_inverse(block);

    for (int i = 0; i < 64; i++) {
        EXPECT_NEAR(block[i], original[i], 0.5f) << "Mismatch at index " << i;
    }
}

TEST(HaarTransformTest, DcOnlyBlock) {
    DctBlock block;
    std::fill(block.begin(), block.end(), 128.0f);
    haar_2d_forward(block);
    // Constant 128: DC = 128 * 8 (two 1D passes of sqrt(8)), rest zero.
    EXPECT_NEAR(block[0], 1024.0f, 1e-3f);
    for (int i = 1; i < 64; i++) {
        EXPECT_NEAR(block[i], 0.0f, 1e-3f) << "AC coeff " << i << " not zero";
    }
}

TEST(HaarTransformTest, EnergyConservation) {
    // Parseval: an orthonormal transform preserves energy exactly.
    DctBlock block;
    std::mt19937 rng(789);
    std::uniform_real_distribution<float> dist(-128, 127);
    for (int i = 0; i < 64; i++) block[i] = dist(rng);
    double spatial_energy = 0;
    for (int i = 0; i < 64; i++) spatial_energy += block[i] * block[i];
    haar_2d_forward(block);
    double freq_energy = 0;
    for (int i = 0; i < 64; i++) freq_energy += block[i] * block[i];
    EXPECT_NEAR(freq_energy, spatial_energy, spatial_energy * 1e-4);
}

TEST(HaarTransformTest, OrthonormalBasis) {
    // H * H^T = I, checked directly: the forward transform of a unit
    // vector is a row of H, so rows must be pairwise orthonormal.
    // (The first Haar kernel tried in angle 3 failed this at 0.707 and
    // produced fake -37%..-62% wins — never trust a Haar number
    // without this check.)
    std::array<std::array<float, 8>, 8> rows{};
    for (int k = 0; k < 8; ++k) {
        DctBlock block{};
        block[k] = 1.0f;
        haar_1d_forward(block.data());
        for (int n = 0; n < 8; ++n) rows[k][n] = block[n];
    }
    for (int i = 0; i < 8; ++i) {
        for (int j = 0; j < 8; ++j) {
            float dot = 0;
            for (int n = 0; n < 8; ++n) dot += rows[i][n] * rows[j][n];
            if (i == j) {
                EXPECT_NEAR(dot, 1.0f, 1e-5f) << "row " << i << " not unit";
            } else {
                EXPECT_NEAR(dot, 0.0f, 1e-5f)
                    << "rows " << i << " and " << j << " not orthogonal";
            }
        }
    }
}

TEST(HaarTransformTest, DispatchMatchesDirect) {
    DctBlock block;
    std::mt19937 rng(7);
    std::uniform_real_distribution<float> dist(-128, 127);
    for (int i = 0; i < 64; i++) block[i] = dist(rng);
    DctBlock via_dispatch = block;
    transform_2d_forward(via_dispatch, true);
    DctBlock direct = block;
    haar_2d_forward(direct);
    for (int i = 0; i < 64; i++) {
        EXPECT_FLOAT_EQ(via_dispatch[i], direct[i]) << "index " << i;
    }
    DctBlock via_dct = block;
    transform_2d_forward(via_dct, false);
    DctBlock dct_direct = block;
    dct_2d_forward(dct_direct);
    for (int i = 0; i < 64; i++) {
        EXPECT_FLOAT_EQ(via_dct[i], dct_direct[i]) << "index " << i;
    }
}

TEST(TextUIDetectTest, SharpBarsAreText) {
    std::vector<int16_t> y, cb, cr;
    fill_text_bars(y, cb, cr, 16, 16);
    EXPECT_TRUE(tile_is_textui(y.data(), cb.data(), cr.data(), 16, 16, 0, 0, 16, 16));
    EXPECT_GT(tile_textui_fraction(y.data(), cb.data(), cr.data(), 16, 16, 0, 0, 16, 16), 0.9);
}

TEST(TextUIDetectTest, FlatIsNotText) {
    std::vector<int16_t> y(16 * 16, 128), cb(16 * 16, 128), cr(16 * 16, 128);
    EXPECT_FALSE(tile_is_textui(y.data(), cb.data(), cr.data(), 16, 16, 0, 0, 16, 16));
    EXPECT_EQ(tile_textui_fraction(y.data(), cb.data(), cr.data(), 16, 16, 0, 0, 16, 16), 0.0);
}

TEST(TextUIDetectTest, SmoothRampIsNotText) {
    std::vector<int16_t> y(16 * 16), cb(16 * 16, 128), cr(16 * 16, 128);
    for (uint32_t yy = 0; yy < 16; ++yy)
        for (uint32_t x = 0; x < 16; ++x)
            y[yy * 16 + x] = static_cast<int16_t>((x + yy) * 8);
    EXPECT_FALSE(tile_is_textui(y.data(), cb.data(), cr.data(), 16, 16, 0, 0, 16, 16));
}

TEST(TextUIDetectTest, DenseSubTileMakesTileText) {
    // Text is spatially concentrated: a 1024x512 tile with dense bars
    // in exactly one 256x256 sub-tile has whole-tile fraction 0.125
    // (below the 0.17 threshold) but a sub-tile fraction of 1.0, so
    // the tile IS a Haar candidate.
    const uint32_t w = 1024, h = 512;
    std::vector<int16_t> y(w * h, 255), cb(w * h, 128), cr(w * h, 128);
    for (uint32_t yy = 0; yy < 256; ++yy) {
        if ((yy % 4) < 2) {
            for (uint32_t x = 0; x < 256; ++x) y[yy * w + x] = 0;
        }
    }
    EXPECT_NEAR(tile_textui_fraction(y.data(), cb.data(), cr.data(), w, h, 0, 0, w, h),
                0.125, 0.001);
    EXPECT_TRUE(tile_is_textui(y.data(), cb.data(), cr.data(), w, h, 0, 0, w, h));
}

TEST(TextUIDetectTest, SparseBarsAreNotText) {
    // Bars in only the top two rows of a 1024x512 tile: 128 of 8192
    // blocks carry an edge (fraction ~0.016), no sub-tile is dense.
    const uint32_t w = 1024, h = 512;
    std::vector<int16_t> y(w * h, 255), cb(w * h, 128), cr(w * h, 128);
    for (uint32_t x = 0; x < w; ++x) {
        y[x] = 0;
        y[w + x] = 0;
    }
    EXPECT_FALSE(tile_is_textui(y.data(), cb.data(), cr.data(), w, h, 0, 0, w, h));
}

// #skinbox: skin-box regression. A sharp luma step (50 -> 200) through
// a block whose chroma sits in the skin box must be vetoed as skin, so
// it never counts as TextUI; the same step through sky-blue chroma
// (Cb high, Cr low) must NOT be vetoed. The old (swapped) box did the
// exact opposite on both, so these tests fail on the old code.
void fill_skin_step(std::vector<int16_t>& y, std::vector<int16_t>& cb,
                    std::vector<int16_t>& cr, uint32_t w, uint32_t h, int16_t cb0,
                    int16_t cb1, int16_t cr0, int16_t cr1) {
    y.assign(w * h, 0);
    cb.assign(w * h, 0);
    cr.assign(w * h, 0);
    for (uint32_t yy = 0; yy < h; ++yy) {
        for (uint32_t x = 0; x < w; ++x) {
            const size_t i = yy * w + x;
            y[i] = (x % 8 < 4) ? 50 : 200;
            const bool alt = ((yy + x) % 2 == 0);
            cb[i] = alt ? cb0 : cb1;
            cr[i] = alt ? cr0 : cr1;
        }
    }
}

TEST(TextUIDetectTest, SkinBlockWithSharpStepIsVetoed) {
    // Beige skin fixture chroma (brief §4: Cb ~110 / Cr ~147): means
    // inside the empirical skin box, hue atan2(Cb-128, Cr-128) ~ -43
    // deg, chroma std 3. The sharp step would trip the TextUI rule,
    // so only the skin veto keeps the fraction at 0.
    std::vector<int16_t> y, cb, cr;
    fill_skin_step(y, cb, cr, 16, 16, 107, 113, 144, 150);
    EXPECT_EQ(tile_textui_fraction(y.data(), cb.data(), cr.data(), 16, 16, 0, 0, 16, 16),
              0.0);
    EXPECT_FALSE(tile_is_textui(y.data(), cb.data(), cr.data(), 16, 16, 0, 0, 16, 16));
}

TEST(TextUIDetectTest, BlueBlockWithSharpStepIsNotVetoed) {
    // Sky blue (Cb ~156 / Cr ~111): the OLD swapped box vetoed this
    // as "skin". The corrected box must not veto it, so the sharp
    // step counts as TextUI in every block.
    std::vector<int16_t> y, cb, cr;
    fill_skin_step(y, cb, cr, 16, 16, 153, 159, 108, 114);
    EXPECT_GT(tile_textui_fraction(y.data(), cb.data(), cr.data(), 16, 16, 0, 0, 16, 16),
              0.9);
    EXPECT_TRUE(tile_is_textui(y.data(), cb.data(), cr.data(), 16, 16, 0, 0, 16, 16));
}

TEST(TextUIDetectTest, SkinVetoNeedsOnlyOneChromaStd) {
    // Uniformity gate is OR, like control_field: Cb std 3 alone
    // vetoes even with Cr std 0 (the old AND gate required both).
    std::vector<int16_t> y, cb, cr;
    fill_skin_step(y, cb, cr, 16, 16, 107, 113, 147, 147);
    EXPECT_EQ(tile_textui_fraction(y.data(), cb.data(), cr.data(), 16, 16, 0, 0, 16, 16),
              0.0);
    EXPECT_FALSE(tile_is_textui(y.data(), cb.data(), cr.data(), 16, 16, 0, 0, 16, 16));
}

TEST(HaarLayoutTest, TextImageUsesHaarTile) {
    EncoderConfig config;
    config.quality = 75.0f;
    config.tile_size_log2 = 8;  // 256 px tiles -> 1 tile on 256x256
    auto encoded = encode(make_text_image(256, 256), config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto parsed = parse_container(*encoded);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    uint32_t haar = 0;
    for (const auto& chunk : parsed->tile_chunks) {
        TileHeader header;
        auto view = tile_payload_view(chunk, header);
        ASSERT_TRUE(view.has_value()) << view.error().message;
        const auto tag = peek_lossy_layout_tag(*view);
        if (tag && (*tag == kLossyTileLayoutTagV14 || *tag == kLossyTileLayoutTagV15)) ++haar;
    }
    EXPECT_GT(haar, 0u) << "no Haar tile in text encode";
    auto decoded = decode(*encoded);
    ASSERT_TRUE(decoded.has_value()) << decoded.error().message;
    EXPECT_EQ(decoded->width(), 256u);
    EXPECT_EQ(decoded->height(), 256u);
}

TEST(HaarLayoutTest, TextImageWithAlphaUsesHaarAndRoundTrips) {
    // Alpha + Haar interaction: the alpha plane is transformed with
    // the same Haar/DCT choice as luma/chroma (SPEC 3.2 item 9), so a
    // mismatch would corrupt the alpha channel, not just the pixels.
    // Alpha varies with the bars (255 on white, 64 on black), so a
    // constant-alpha image cannot hide a dispatch bug.
    Image image(256, 256, BitDepth::Bits8, true);
    for (uint32_t y = 0; y < 256; ++y) {
        uint8_t* row = image.row(y);
        for (uint32_t x = 0; x < 256; ++x) {
            const uint8_t v = ((y % 4) < 2) ? 0u : 255u;
            row[x * 4 + 0] = v;
            row[x * 4 + 1] = v;
            row[x * 4 + 2] = v;
            row[x * 4 + 3] = ((y % 4) < 2) ? 64u : 255u;
        }
    }
    EncoderConfig config;
    config.quality = 75.0f;
    config.tile_size_log2 = 8;  // 256 px tiles -> 1 tile on 256x256
    auto encoded = encode(image, config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto parsed = parse_container(*encoded);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    uint32_t haar = 0;
    for (const auto& chunk : parsed->tile_chunks) {
        TileHeader header;
        auto view = tile_payload_view(chunk, header);
        ASSERT_TRUE(view.has_value()) << view.error().message;
        const auto tag = peek_lossy_layout_tag(*view);
        if (tag && (*tag == kLossyTileLayoutTagV14 || *tag == kLossyTileLayoutTagV15)) ++haar;
    }
    EXPECT_GT(haar, 0u) << "no Haar tile in text+alpha encode";
    auto decoded = decode(*encoded);
    ASSERT_TRUE(decoded.has_value()) << decoded.error().message;
    ASSERT_TRUE(decoded->has_alpha());
    EXPECT_EQ(decoded->width(), 256u);
    EXPECT_EQ(decoded->height(), 256u);
    // Mean abs error per channel must stay small: a Haar/DCT dispatch
    // mismatch on any plane would blow it out (wrong basis = wrong
    // pixels everywhere, not just ringing at the steps).
    double err[4] = {0, 0, 0, 0};
    for (uint32_t y = 0; y < 256; ++y) {
        const uint8_t* src = image.row(y);
        const uint8_t* dst = decoded->row(y);
        for (uint32_t x = 0; x < 256; ++x) {
            for (int c = 0; c < 4; ++c) {
                err[c] += std::abs(static_cast<int>(src[x * 4 + c]) -
                                   static_cast<int>(dst[x * 4 + c]));
            }
        }
    }
    for (int c = 0; c < 4; ++c) {
        err[c] /= (256.0 * 256.0);
        EXPECT_LT(err[c], 10.0) << "channel " << c << " mean abs error";
    }
}

TEST(HaarLayoutTest, HaarTileRoiDecodeMatchesFullDecode) {
    // The V14/V15 tile path through the region decoder (decoder.cpp
    // mixed path + group_decode.cpp halo check): a Haar tile takes
    // the per-tile chroma path like V12/V13 — tile path, no halo, no
    // full-decode fallback — and the ROI is pixel-identical to the
    // same crop of the full decode.
    EncoderConfig config;
    config.quality = 75.0f;
    config.tile_size_log2 = 8;  // 256 px tiles -> 1 tile on 256x256
    auto encoded = encode(make_text_image(256, 256), config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto full = decode(*encoded);
    ASSERT_TRUE(full.has_value()) << full.error().message;
    RoiStats stats;
    auto roi = decode_roi_with_stats(*encoded, 64, 64, 128, 128, stats);
    ASSERT_TRUE(roi.has_value()) << roi.error().message;
    EXPECT_EQ(roi->width(), 128u);
    EXPECT_EQ(roi->height(), 128u);
    EXPECT_FALSE(stats.full_decode_fallback);
    EXPECT_EQ(stats.halo_tiles, 0u);
    EXPECT_EQ(stats.tiles_decoded, 1u);
    for (uint32_t y = 0; y < 128; ++y) {
        const uint8_t* roi_row = roi->row(y);
        const uint8_t* full_row = full->row(64 + y);
        for (uint32_t x = 0; x < 128; ++x) {
            for (int c = 0; c < 3; ++c) {
                EXPECT_EQ(roi_row[x * 3 + c], full_row[(64 + x) * 3 + c])
                    << "pixel mismatch at (" << x << "," << y << ") ch " << c;
            }
        }
    }
}

TEST(HaarLayoutTest, PhotoImageStaysDct) {
    EncoderConfig config;
    config.quality = 75.0f;
    config.tile_size_log2 = 8;
    auto encoded = encode(make_photo_like(256, 256), config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto parsed = parse_container(*encoded);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    for (const auto& chunk : parsed->tile_chunks) {
        TileHeader header;
        auto view = tile_payload_view(chunk, header);
        ASSERT_TRUE(view.has_value()) << view.error().message;
        const auto tag = peek_lossy_layout_tag(*view);
        ASSERT_TRUE(tag.has_value());
        EXPECT_NE(*tag, kLossyTileLayoutTagV14);
        EXPECT_NE(*tag, kLossyTileLayoutTagV15);
    }
}

TEST(HaarLayoutTest, UnknownTagRejected) {
    // The old-decoder rejection path: a tile whose layout tag no
    // decoder knows must fail cleanly, never decode as garbage. V14/V15
    // rely on exactly this branch (a decoder from before this slice
    // sees them as unknown tags).
    EncoderConfig config;
    config.quality = 75.0f;
    auto encoded = encode(make_photo_like(64, 64), config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto parsed = parse_container(*encoded);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    ASSERT_FALSE(parsed->tile_chunks.empty());
    // Layout tag sits 9 (tile header) + 256 (quant tables: 64 x u16
    // luma + 64 x u16 chroma) + 8 (block dims) bytes into the tile
    // chunk payload (SPEC 3.2 items 1-3).
    auto& payload = parsed->tile_chunks[0].payload;
    ASSERT_GE(payload.size(), 277u);
    payload[273] = 0x40;
    payload[274] = 0x4d;
    payload[275] = 0x48;
    payload[276] = 0x43;
    auto mutated = write_container(*parsed);
    ASSERT_TRUE(mutated.has_value()) << mutated.error().message;
    auto decoded = decode(*mutated);
    EXPECT_FALSE(decoded.has_value()) << "unknown layout tag decoded";
}

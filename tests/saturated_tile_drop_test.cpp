// Copyright 2026 Inggrit Setya Budi
// SPDX-License-Identifier: Apache-2.0
//
// P2 (CAPCF) saturated-tile drop: q85-only, default ON since
// 2026-12-11 (blind A/B 34/34, Gate C 12/12; PR #75 merged).
// TDD tests for the feature (desain P2 2026-12-10, Gate D3).

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>

#include <wk/wk.hpp>

using namespace wk;

namespace {

// Solid RGB image: a flat tile saturates at q85 (SSIM ~1) and must drop.
Image make_solid_rgb(uint32_t w, uint32_t h, uint8_t v = 128) {
    Image image(w, h, BitDepth::Bits8, false);
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t* row = image.row(y);
        for (uint32_t x = 0; x < w; ++x) {
            row[x * 3 + 0] = v;
            row[x * 3 + 1] = v;
            row[x * 3 + 2] = v;
        }
    }
    return image;
}

// Photo-like RGB image: smooth gradients plus mid-frequency sine
// texture. At q85 its SSIM is ~0.992 (below the 0.997 threshold),
// so no tile saturates — unlike white noise, which the codec
// reproduces near-losslessly at q85 (SSIM ~0.999).
Image make_photo_like_rgb(uint32_t w, uint32_t h) {
    Image image(w, h, BitDepth::Bits8, false);
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t* row = image.row(y);
        for (uint32_t x = 0; x < w; ++x) {
            const double r = 128 + 60 * std::sin(x / 23.0) + 40 * std::sin(y / 17.0) +
                             25 * std::sin((x + y) / 6.0);
            const double g = 128 + 50 * std::sin(x / 29.0 + 1) + 45 * std::sin(y / 19.0) +
                             20 * std::sin((x - y) / 8.0);
            const double b = 128 + 55 * std::sin(x / 31.0 + 2) + 35 * std::sin(y / 21.0) +
                             22 * std::sin((x + 2 * y) / 9.0);
            row[x * 3 + 0] = static_cast<uint8_t>(std::clamp(r, 0.0, 255.0));
            row[x * 3 + 1] = static_cast<uint8_t>(std::clamp(g, 0.0, 255.0));
            row[x * 3 + 2] = static_cast<uint8_t>(std::clamp(b, 0.0, 255.0));
        }
    }
    return image;
}

// Solid RGBA image: alpha tiles must never drop.
Image make_solid_rgba(uint32_t w, uint32_t h, uint8_t v, uint8_t a) {
    Image image(w, h, BitDepth::Bits8, true);
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t* row = image.row(y);
        for (uint32_t x = 0; x < w; ++x) {
            row[x * 4 + 0] = v;
            row[x * 4 + 1] = v;
            row[x * 4 + 2] = v;
            row[x * 4 + 3] = a;
        }
    }
    return image;
}

// Solid 10-bit RGB image (uint16 samples).
Image make_solid_rgb10(uint32_t w, uint32_t h, uint16_t v) {
    Image image(w, h, BitDepth::Bits10, false);
    for (uint32_t y = 0; y < h; ++y) {
        uint16_t* row = reinterpret_cast<uint16_t*>(image.row(y));
        for (uint32_t x = 0; x < w; ++x) {
            row[x * 3 + 0] = v;
            row[x * 3 + 1] = v;
            row[x * 3 + 2] = v;
        }
    }
    return image;
}

EncoderConfig q85_p2() {
    EncoderConfig config;
    config.quality = 85.0f;
    config.use_saturated_tile_drop = true;
    return config;
}

}  // namespace

TEST(SaturatedTileDropTest, FlagDefaultIsOn) {
    // Default (now ON) must equal an explicit ON config, on both a
    // flat and a noisy image. On the flat image the default must also
    // differ from an explicit OFF config: the default really drops.
    using Maker = std::function<Image(uint32_t, uint32_t)>;
    for (const Maker& make : {Maker([](uint32_t w, uint32_t h) { return make_solid_rgb(w, h); }),
                              Maker(make_photo_like_rgb)}) {
        Image image = make(64, 64);
        EncoderConfig on;
        on.quality = 85.0f;
        on.use_saturated_tile_drop = true;
        auto a = encode(image, on);
        ASSERT_TRUE(a.has_value());
        auto b = encode(image, EncoderConfig{.quality = 85.0f});
        ASSERT_TRUE(b.has_value());
        EXPECT_EQ(*a, *b);
    }
    // The flat image drops under the default: default != explicit OFF.
    Image flat = make_solid_rgb(64, 64);
    EncoderConfig off;
    off.quality = 85.0f;
    off.use_saturated_tile_drop = false;
    auto c = encode(flat, off);
    ASSERT_TRUE(c.has_value());
    auto d = encode(flat, EncoderConfig{.quality = 85.0f});
    ASSERT_TRUE(d.has_value());
    EXPECT_NE(*c, *d);
}

TEST(SaturatedTileDropTest, FlatTileDropsAndMatchesQ75Standalone) {
    Image image = make_solid_rgb(64, 64);
    EncodeStats stats;
    auto mixed = encode_with_stats(image, q85_p2(), stats);
    ASSERT_TRUE(mixed.has_value());
    ASSERT_EQ(stats.tiles.size(), 1u);
    EXPECT_TRUE(stats.tiles[0].p2_dropped);
    // A dropped tile is a q75 tile: the whole file must equal a
    // standalone q75 encode of the same pixels.
    auto q75 = encode(image, EncoderConfig{.quality = 75.0f});
    ASSERT_TRUE(q75.has_value());
    EXPECT_EQ(*mixed, *q75);
}

TEST(SaturatedTileDropTest, PhotoLikeTileNotDropped) {
    Image image = make_photo_like_rgb(256, 256);
    EncodeStats stats;
    auto mixed = encode_with_stats(image, q85_p2(), stats);
    ASSERT_TRUE(mixed.has_value());
    ASSERT_EQ(stats.tiles.size(), 1u);
    EXPECT_FALSE(stats.tiles[0].p2_dropped);
    auto ref = encode(image, EncoderConfig{.quality = 85.0f});
    ASSERT_TRUE(ref.has_value());
    EXPECT_EQ(*mixed, *ref);
}

TEST(SaturatedTileDropTest, AlphaTileNeverDropped) {
    Image image = make_solid_rgba(64, 64, 200, 128);
    EncodeStats stats;
    auto mixed = encode_with_stats(image, q85_p2(), stats);
    ASSERT_TRUE(mixed.has_value());
    ASSERT_EQ(stats.tiles.size(), 1u);
    EXPECT_FALSE(stats.tiles[0].p2_dropped);
    auto ref = encode(image, EncoderConfig{.quality = 85.0f});
    ASSERT_TRUE(ref.has_value());
    EXPECT_EQ(*mixed, *ref);
}

TEST(SaturatedTileDropTest, QualityNot85IsInert) {
    Image image = make_solid_rgb(64, 64);
    EncoderConfig config;
    config.quality = 75.0f;
    config.use_saturated_tile_drop = true;
    EncodeStats stats;
    auto mixed = encode_with_stats(image, config, stats);
    ASSERT_TRUE(mixed.has_value());
    ASSERT_EQ(stats.tiles.size(), 1u);
    EXPECT_FALSE(stats.tiles[0].p2_dropped);
    auto ref = encode(image, EncoderConfig{.quality = 75.0f});
    ASSERT_TRUE(ref.has_value());
    EXPECT_EQ(*mixed, *ref);
}

TEST(SaturatedTileDropTest, TenBitIsInert) {
    Image image = make_solid_rgb10(64, 64, 512);
    EncoderConfig on;
    on.quality = 85.0f;
    on.bit_depth = BitDepth::Bits10;
    on.use_saturated_tile_drop = true;
    EncodeStats stats;
    auto mixed = encode_with_stats(image, on, stats);
    ASSERT_TRUE(mixed.has_value());
    ASSERT_EQ(stats.tiles.size(), 1u);
    EXPECT_FALSE(stats.tiles[0].p2_dropped);
    EncoderConfig off;
    off.quality = 85.0f;
    off.bit_depth = BitDepth::Bits10;
    auto ref = encode(image, off);
    ASSERT_TRUE(ref.has_value());
    EXPECT_EQ(*mixed, *ref);
}

TEST(SaturatedTileDropTest, LosslessIsInert) {
    Image image = make_solid_rgb(64, 64);
    EncoderConfig on;
    on.lossless = true;
    on.use_saturated_tile_drop = true;
    auto mixed = encode(image, on);
    ASSERT_TRUE(mixed.has_value());
    EncoderConfig off;
    off.lossless = true;
    auto ref = encode(image, off);
    ASSERT_TRUE(ref.has_value());
    EXPECT_EQ(*mixed, *ref);
}

TEST(SaturatedTileDropTest, DeterministicAcrossThreads) {
    // Two 64px tiles (one flat, one steep gradient) must encode
    // identically with threads=1 and auto.
    Image image(128, 64, BitDepth::Bits8, false);
    for (uint32_t y = 0; y < 64; ++y) {
        uint8_t* row = image.row(y);
        for (uint32_t x = 0; x < 128; ++x) {
            const uint8_t v = x < 64 ? 200 : static_cast<uint8_t>((x * 37 + y * 91) & 0xff);
            row[x * 3 + 0] = v;
            row[x * 3 + 1] = v;
            row[x * 3 + 2] = v;
        }
    }
    EncoderConfig one = q85_p2();
    one.tile_size_log2 = 6;
    one.threads = 1;
    EncoderConfig automatic = q85_p2();
    automatic.tile_size_log2 = 6;
    automatic.threads = 0;
    auto a = encode(image, one);
    auto b = encode(image, automatic);
    ASSERT_TRUE(a.has_value());
    ASSERT_TRUE(b.has_value());
    EXPECT_EQ(*a, *b);
}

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

// Slice 1 (SPEC v0.2.16, Section 3.3 items 1, 6-8; Section 10 rule 17):
// rejection tests for the wide-samples format, written BEFORE the
// implementation (TDD). The wide format does not exist yet in the
// decoder, so the tests that assert the SPEC-named error
// (ErrorCode::LosslessError) for wide inputs are RED: the decoder
// still answers every 10/12-bit lossless input with the blanket
// UnsupportedFeature ("lossless currently only supports 8-bit").
// Tests that assert only "an error, no crash" are green today for the
// vacuous reason (the blanket rejection fires before any payload byte
// is read) and become real guards in Slice 2, when the blanket
// rejection is lifted. The bit-3-on-8-bit tests are green from the
// start: the reserved-bits rule (SPEC 3.3 item 1) is already
// implemented in lossless_decode; these tests lock it in.

#include <gtest/gtest.h>
#include <wk/wk.hpp>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>
#include "../src/core/lossless.h"

using namespace wk;

namespace {

// Transform-flags bit 3: wide samples (SPEC v0.2.16 Section 3.3 item 1).
constexpr uint8_t kWideFlag = 0x08;
// Transform-flags bit 1: adaptive frequency tables.
constexpr uint8_t kAdaptiveTablesFlag = 0x02;

std::vector<uint8_t> MakeGradient8(uint32_t w, uint32_t h) {
    std::vector<uint8_t> img(static_cast<size_t>(w) * h * 4, 0);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            size_t i = (static_cast<size_t>(y) * w + x) * 4;
            img[i + 0] = static_cast<uint8_t>((x * 16) & 0xFF);
            img[i + 1] = static_cast<uint8_t>((y * 16) & 0xFF);
            img[i + 2] = static_cast<uint8_t>(((x + y) * 8) & 0xFF);
            img[i + 3] = 255;
        }
    return img;
}

// A valid 8-bit lossless tile payload (flags + predictor mode + data).
// Payload byte 0 is the transform-flags byte, byte 1 the predictor
// mode byte (see lossless_best_test.cpp).
std::vector<uint8_t> ValidPayload8(uint32_t w, uint32_t h) {
    auto img = MakeGradient8(w, h);
    auto enc = lossless_encode(img.data(), w, h, 8);
    EXPECT_TRUE(enc.has_value()) << enc.error().message;
    if (!enc.has_value()) return {};
    EXPECT_GE(enc->size(), 2u);
    return *enc;
}

// Offset of the transform-flags byte of the first TILE chunk in a
// complete .wk file: magic(5) + version u16(2), then chunk headers
// (type 4 + flags 1 + size u32 LE 4) + 9-byte tile header. Returns 0
// when no TILE chunk is found.
size_t FindTileFlagsOffset(const std::vector<uint8_t>& file) {
    if (file.size() < 7) return 0;
    size_t pos = 7;
    while (pos + 9 <= file.size()) {
        const bool is_tile = std::memcmp(file.data() + pos, "TILE", 4) == 0;
        const uint32_t size = static_cast<uint32_t>(file[pos + 5]) |
            (static_cast<uint32_t>(file[pos + 6]) << 8) |
            (static_cast<uint32_t>(file[pos + 7]) << 16) |
            (static_cast<uint32_t>(file[pos + 8]) << 24);
        if (is_tile) {
            const size_t payload = pos + 9;
            if (payload + 9 <= file.size()) return payload + 9;
            return 0;
        }
        pos += 9 + size;
    }
    return 0;
}

}  // namespace

TEST(LosslessWideTest, Valid8BitPayloadDecodes) {
    // Control: the harness produces a real payload. If this fails,
    // every other test in this file fails for the wrong reason.
    auto payload = ValidPayload8(8, 8);
    ASSERT_FALSE(payload.empty());
    auto dec = lossless_decode(payload, 8, 8, 8);
    ASSERT_TRUE(dec.has_value()) << dec.error().message;
    auto img = MakeGradient8(8, 8);
    ASSERT_EQ(dec->size(), img.size());
    EXPECT_EQ(std::memcmp(dec->data(), img.data(), img.size()), 0);
}

TEST(LosslessWideTest, RejectsWideFlagOn8BitPayload) {
    // SPEC 3.3 item 1: bit 3 set in an 8-bit file must be rejected
    // (reserved-bits rule). Already implemented; this test locks it in.
    auto payload = ValidPayload8(8, 8);
    ASSERT_FALSE(payload.empty());
    payload[0] |= kWideFlag;
    auto dec = lossless_decode(payload, 8, 8, 8);
    ASSERT_FALSE(dec.has_value());
    EXPECT_EQ(dec.error().code, ErrorCode::LosslessError);
}

TEST(LosslessWideTest, RejectsWideFlagOn8BitFile) {
    // Same rule, end to end through the whole-file decoder.
    Image image(16, 16, BitDepth::Bits8, true);
    for (uint32_t y = 0; y < 16; ++y) {
        uint8_t* row = image.row(y);
        for (uint32_t x = 0; x < 16; ++x) {
            row[x * 4 + 0] = static_cast<uint8_t>(x * 16);
            row[x * 4 + 1] = static_cast<uint8_t>(y * 16);
            row[x * 4 + 2] = static_cast<uint8_t>((x + y) * 8);
            row[x * 4 + 3] = 255;
        }
    }
    EncoderConfig config;
    config.lossless = true;
    auto encoded = encode(image, config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    const size_t flags_off = FindTileFlagsOffset(*encoded);
    ASSERT_NE(flags_off, 0u) << "no TILE chunk found in encoded file";
    (*encoded)[flags_off] |= kWideFlag;
    auto decoded = decode(*encoded);
    ASSERT_FALSE(decoded.has_value());
    EXPECT_EQ(decoded.error().code, ErrorCode::LosslessError);
}

TEST(LosslessWideTest, RejectsBit3ClearAt10Bit) {
    // SPEC 3.3 item 1 / Section 10 rule 17: a lossless tile with bit 3
    // clear in a 10-bit file must be rejected with the lossless
    // validation error. RED: the decoder answers UnsupportedFeature
    // (blanket 8-bit-only rejection) instead.
    auto payload = ValidPayload8(8, 8);
    ASSERT_FALSE(payload.empty());
    ASSERT_EQ(payload[0] & kWideFlag, 0);
    auto dec = lossless_decode(payload, 8, 8, 10);
    ASSERT_FALSE(dec.has_value());
    EXPECT_EQ(dec.error().code, ErrorCode::LosslessError);
}

TEST(LosslessWideTest, RejectsBit3ClearAt12Bit) {
    auto payload = ValidPayload8(8, 8);
    ASSERT_FALSE(payload.empty());
    ASSERT_EQ(payload[0] & kWideFlag, 0);
    auto dec = lossless_decode(payload, 8, 8, 12);
    ASSERT_FALSE(dec.has_value());
    EXPECT_EQ(dec.error().code, ErrorCode::LosslessError);
}

TEST(LosslessWideTest, RejectsWideFlagWithoutAdaptiveTablesAt10Bit) {
    // SPEC 3.3 item 1: on the wide path bit 1 MUST be set (the raw
    // legacy table form is not defined for wide samples). RED: the
    // decoder answers UnsupportedFeature instead of LosslessError.
    auto payload = ValidPayload8(8, 8);
    ASSERT_FALSE(payload.empty());
    payload[0] = kWideFlag;  // wide, bit 1 clear
    auto dec = lossless_decode(payload, 8, 8, 10);
    ASSERT_FALSE(dec.has_value());
    EXPECT_EQ(dec.error().code, ErrorCode::LosslessError);
}

TEST(LosslessWideTest, RejectsWidePayloadWithBadPredictor) {
    // SPEC 3.3 item 2 + Section 10 rule 17: a wide payload with a
    // predictor mode >= 14 must be rejected, not decoded. Flags are a
    // valid wide combination (bit 3 + bit 1), so the only defect is
    // the predictor byte. RED: UnsupportedFeature instead of
    // LosslessError.
    auto payload = ValidPayload8(8, 8);
    ASSERT_FALSE(payload.empty());
    payload[0] = kWideFlag | kAdaptiveTablesFlag;
    payload[1] = 14;  // NUM_PREDS: out of range
    auto dec = lossless_decode(payload, 8, 8, 10);
    ASSERT_FALSE(dec.has_value());
    EXPECT_EQ(dec.error().code, ErrorCode::LosslessError);
}

TEST(LosslessWideTest, RejectsPaletteWithWideFlagAt10Bit) {
    // SPEC 3.3 item 1: bit 3 set on the palette path must be rejected
    // (palette is 8-bit only in v1, item 8). RED: UnsupportedFeature
    // instead of LosslessError.
    auto payload = ValidPayload8(8, 8);
    ASSERT_FALSE(payload.empty());
    payload[0] = 0x01 | kWideFlag;  // palette + wide
    auto dec = lossless_decode(payload, 8, 8, 10);
    ASSERT_FALSE(dec.has_value());
    EXPECT_EQ(dec.error().code, ErrorCode::LosslessError);
}

TEST(LosslessWideTest, RejectsPaletteAt10Bit) {
    // SPEC 3.3 items 1 and 8: a palette-path tile in a 10-bit file
    // must be rejected (the palette payload is defined for 8-bit
    // samples only). RED: UnsupportedFeature instead of LosslessError.
    auto payload = ValidPayload8(8, 8);
    ASSERT_FALSE(payload.empty());
    payload[0] = 0x01;  // palette, bit 3 clear
    auto dec = lossless_decode(payload, 8, 8, 10);
    ASSERT_FALSE(dec.has_value());
    EXPECT_EQ(dec.error().code, ErrorCode::LosslessError);
}

TEST(LosslessWideTest, TruncatedWidePayloadFailsWithoutCrash) {
    // SPEC Section 10 rules 8 and 17: a truncated wide payload must
    // fail, never crash. Green today for the vacuous reason (the
    // blanket 8-bit-only rejection fires before any payload byte is
    // read); a real guard from Slice 2 on, when the blanket rejection
    // is lifted and the table parser must fail on its own.
    auto payload = ValidPayload8(8, 8);
    ASSERT_FALSE(payload.empty());
    payload[0] = kWideFlag | kAdaptiveTablesFlag;
    payload[1] = 11;  // SELECT: valid predictor
    payload.resize(3);  // flags + predictor + 1 byte of table
    auto dec = lossless_decode(payload, 8, 8, 10);
    ASSERT_FALSE(dec.has_value());
}

TEST(LosslessWideTest, GarbageWidePayloadFailsWithoutCrash) {
    // Same rule as above, with garbage instead of truncation.
    std::vector<uint8_t> payload = {kWideFlag | kAdaptiveTablesFlag, 11};
    payload.insert(payload.end(), 64, 0xFF);
    auto dec = lossless_decode(payload, 8, 8, 10);
    ASSERT_FALSE(dec.has_value());
}

// ---- Slice 2 (SPEC v0.2.16 Section 3.3 items 6-7): round-trip tests
// for the wide lossless implementation. These prove the wide
// encoder/decoder round-trip bit-exact at tile level, whole-file
// level, and through the animation / ROI / GRUP paths.

namespace {

uint16_t WideMaxv(uint8_t bit_depth) {
    return static_cast<uint16_t>((1u << bit_depth) - 1);
}

// Full-range deterministic pattern: gradient + LCG noise + extremes
// (0 and maxv), so every BEST path (PLAIN/GC1/COMB2/RLE) is exercised.
std::vector<uint16_t> MakeWideRaster(uint32_t w, uint32_t h, uint8_t bit_depth,
                                     bool with_alpha) {
    const uint16_t maxv = WideMaxv(bit_depth);
    const size_t ch = with_alpha ? 4 : 3;
    std::vector<uint16_t> img(static_cast<size_t>(w) * h * ch);
    uint32_t state = 12345;
    auto rnd = [&]() {
        state = state * 1664525u + 1013904223u;
        return (state >> 16) & 0x7fff;
    };
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const size_t i = (static_cast<size_t>(y) * w + x) * ch;
            uint16_t r = static_cast<uint16_t>(
                (static_cast<uint32_t>(x) * maxv) / (w - 1));
            uint16_t g = static_cast<uint16_t>(
                (static_cast<uint32_t>(y) * maxv) / (h - 1));
            uint16_t b = static_cast<uint16_t>(maxv / 2);
            if (x >= w / 2) {
                const uint16_t chk = ((x / 2 + y / 2) % 2 == 0) ? maxv : 0;
                const int noise = static_cast<int>(rnd() % 64) - 32;
                r = static_cast<uint16_t>(std::clamp(
                    static_cast<int>(chk) + noise, 0,
                    static_cast<int>(maxv)));
                g = static_cast<uint16_t>(std::clamp(
                    static_cast<int>(b) + noise, 0,
                    static_cast<int>(maxv)));
                b = static_cast<uint16_t>(std::clamp(
                    static_cast<int>(g) + noise / 2, 0,
                    static_cast<int>(maxv)));
            }
            img[i + 0] = r;
            img[i + 1] = g;
            img[i + 2] = b;
            if (with_alpha) {
                img[i + 3] = (x % 3 == 0)
                    ? maxv
                    : static_cast<uint16_t>(maxv / 3);
            }
        }
    }
    return img;
}

// Tile-level round-trip through the byte signatures: the input buffer
// holds uint16 samples little-endian, 4 per pixel.
void ExpectWideTileRoundTrip(uint32_t w, uint32_t h, uint8_t bit_depth,
                             const std::vector<uint16_t>& raster) {
    const size_t bytes = raster.size() * sizeof(uint16_t);
    auto enc = lossless_encode(
        reinterpret_cast<const uint8_t*>(raster.data()), w, h, bit_depth);
    ASSERT_TRUE(enc.has_value()) << enc.error().message;
    ASSERT_GE(enc->size(), 2u);
    // The wide flag must be set (SPEC 3.3 item 1).
    EXPECT_NE((*enc)[0] & kWideFlag, 0);
    auto dec = lossless_decode(*enc, w, h, bit_depth);
    ASSERT_TRUE(dec.has_value()) << dec.error().message;
    ASSERT_EQ(dec->size(), bytes);
    EXPECT_EQ(std::memcmp(dec->data(), raster.data(), bytes), 0);
}

Image MakeWideImage(uint32_t w, uint32_t h, BitDepth bd, bool with_alpha) {
    Image img(w, h, bd, with_alpha);
    uint16_t* px = reinterpret_cast<uint16_t*>(img.pixels().data());
    auto raster = MakeWideRaster(w, h, static_cast<uint8_t>(bd), with_alpha);
    std::memcpy(px, raster.data(), raster.size() * sizeof(uint16_t));
    return img;
}

void ExpectImagesEqual(const Image& got, const Image& want) {
    ASSERT_EQ(got.width(), want.width());
    ASSERT_EQ(got.height(), want.height());
    ASSERT_EQ(got.bit_depth(), want.bit_depth());
    ASSERT_EQ(got.has_alpha(), want.has_alpha());
    ASSERT_EQ(got.pixels().size(), want.pixels().size());
    EXPECT_EQ(std::memcmp(got.pixels().data(), want.pixels().data(),
                          got.pixels().size()),
              0);
}

}  // namespace

TEST(LosslessWideTest, WideTileRoundTrip10Bit) {
    auto raster = MakeWideRaster(32, 24, 10, true);
    ExpectWideTileRoundTrip(32, 24, 10, raster);
}

TEST(LosslessWideTest, WideTileRoundTrip12Bit) {
    auto raster = MakeWideRaster(32, 24, 12, true);
    ExpectWideTileRoundTrip(32, 24, 12, raster);
}

TEST(LosslessWideTest, WideTileRoundTripSolidMax12Bit) {
    // Solid max-value tile: exercises the RLE path and the full-scale
    // alpha (subtract_green at the modulo boundary).
    const uint16_t maxv = WideMaxv(12);
    std::vector<uint16_t> raster(16 * 16 * 4, maxv);
    ExpectWideTileRoundTrip(16, 16, 12, raster);
    std::vector<uint16_t> zeros(16 * 16 * 4, 0);
    ExpectWideTileRoundTrip(16, 16, 12, zeros);
}

TEST(LosslessWideTest, WideTileRoundTripSinglePixel10Bit) {
    // Degenerate tile: 1x1, value at the modulo boundary.
    std::vector<uint16_t> raster = {1023, 0, 512, 1023};
    ExpectWideTileRoundTrip(1, 1, 10, raster);
}

TEST(LosslessWideTest, WideWholeFileRoundTrip10BitRGBA) {
    Image img = MakeWideImage(64, 48, BitDepth::Bits10, true);
    EncoderConfig config;
    config.lossless = true;
    config.bit_depth = BitDepth::Bits10;
    auto encoded = encode(img, config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto decoded = decode(*encoded);
    ASSERT_TRUE(decoded.has_value()) << decoded.error().message;
    ExpectImagesEqual(*decoded, img);
}

TEST(LosslessWideTest, WideWholeFileRoundTrip12BitRGB) {
    // No alpha: exercises the RGB16 -> RGBA16 expansion
    // (encoder.cpp) and the sample-size-aware no-alpha copy
    // (decoder.cpp).
    Image img = MakeWideImage(64, 48, BitDepth::Bits12, false);
    EncoderConfig config;
    config.lossless = true;
    config.bit_depth = BitDepth::Bits12;
    auto encoded = encode(img, config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto decoded = decode(*encoded);
    ASSERT_TRUE(decoded.has_value()) << decoded.error().message;
    ExpectImagesEqual(*decoded, img);
}

TEST(LosslessWideTest, WideWholeFileRoundTrip10BitMultiTile) {
    // 300x300 at the default 256 tile size: 2x2 tiles, edge-clipped
    // tiles included. Whole-file decode must be bit-exact.
    Image img = MakeWideImage(300, 300, BitDepth::Bits10, true);
    EncoderConfig config;
    config.lossless = true;
    config.bit_depth = BitDepth::Bits10;
    auto encoded = encode(img, config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto decoded = decode(*encoded);
    ASSERT_TRUE(decoded.has_value()) << decoded.error().message;
    ExpectImagesEqual(*decoded, img);
}

TEST(LosslessWideTest, WideAnimationRoundTrip10Bit) {
    // Two full-canvas 10-bit lossless frames; frame 1 shares three of
    // four quadrants with frame 0, so the inter-frame reuse (REFR)
    // path is exercised as well as the wide tile path.
    const uint16_t maxv = WideMaxv(10);
    auto quad = [&](uint16_t a, uint16_t b, uint16_t c, uint16_t d) {
        Image img(128, 128, BitDepth::Bits10, true);
        uint16_t* px = reinterpret_cast<uint16_t*>(img.pixels().data());
        for (uint32_t y = 0; y < 128; ++y) {
            for (uint32_t x = 0; x < 128; ++x) {
                const uint16_t v = (y < 64) ? (x < 64 ? a : b)
                                            : (x < 64 ? c : d);
                const size_t i = (static_cast<size_t>(y) * 128 + x) * 4;
                px[i + 0] = v;
                px[i + 1] = static_cast<uint16_t>(maxv - v);
                px[i + 2] = static_cast<uint16_t>(v / 2);
                px[i + 3] = maxv;
            }
        }
        return img;
    };
    Image frame0 = quad(100, 400, 700, 1000);
    Image frame1 = quad(100, 400, 700, 37);
    EncoderConfig config;
    config.lossless = true;
    config.bit_depth = BitDepth::Bits10;
    config.tile_size_log2 = 6;
    AnimFrameInput f0;
    f0.image = frame0;
    f0.delay_ms = 100;
    AnimFrameInput f1;
    f1.image = frame1;
    f1.delay_ms = 100;
    config.animation.frames = {std::move(f0), std::move(f1)};
    config.animation.loop_count = 0;
    config.animation.background_rgba = 0x00000000u;
    auto encoded = encode_animation(config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto dec0 = decode_frame(*encoded, 0);
    ASSERT_TRUE(dec0.has_value()) << dec0.error().message;
    ExpectImagesEqual(*dec0, frame0);
    auto dec1 = decode_frame(*encoded, 1);
    ASSERT_TRUE(dec1.has_value()) << dec1.error().message;
    ExpectImagesEqual(*dec1, frame1);
}

TEST(LosslessWideTest, WideRoiAndGroupRoundTrip10Bit) {
    // 300x300 10-bit lossless still: ROI and GRUP (group = tile)
    // decodes must be pixel-identical to the same region of the full
    // decode.
    Image img = MakeWideImage(300, 300, BitDepth::Bits10, true);
    EncoderConfig config;
    config.lossless = true;
    config.bit_depth = BitDepth::Bits10;
    auto encoded = encode(img, config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto full = decode(*encoded);
    ASSERT_TRUE(full.has_value()) << full.error().message;

    auto groups = list_groups(*encoded, 0);
    ASSERT_TRUE(groups.has_value()) << groups.error().message;
    ASSERT_EQ(groups->size(), 4u);  // 2x2 tiles at 256
    for (const auto& g : *groups) {
        auto tile = decode_group(*encoded, g.group_index, 0);
        ASSERT_TRUE(tile.has_value()) << tile.error().message;
        ASSERT_EQ(tile->width(), g.w);
        ASSERT_EQ(tile->height(), g.h);
        // Compare tile pixels against the same rect of the full decode.
        const size_t bpp = full->bytes_per_pixel();
        for (uint32_t y = 0; y < g.h; ++y) {
            const uint8_t* want = full->row(g.y + y) +
                                  static_cast<size_t>(g.x) * bpp;
            EXPECT_EQ(std::memcmp(tile->row(y), want,
                                  static_cast<size_t>(g.w) * bpp),
                      0);
        }
    }

    // ROI crossing a tile boundary (tiles are 256x256).
    auto roi = decode_roi(*encoded, 200, 100, 90, 80, 0);
    ASSERT_TRUE(roi.has_value()) << roi.error().message;
    ASSERT_EQ(roi->width(), 90u);
    ASSERT_EQ(roi->height(), 80u);
    const size_t bpp = full->bytes_per_pixel();
    for (uint32_t y = 0; y < 80; ++y) {
        const uint8_t* want = full->row(100 + y) + static_cast<size_t>(200) * bpp;
        EXPECT_EQ(std::memcmp(roi->row(y), want, static_cast<size_t>(90) * bpp),
                  0);
    }
}

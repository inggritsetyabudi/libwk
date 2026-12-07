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

TEST(LosslessWideTest, WideAnimationRoundTrip12Bit) {
    // Mirror of WideAnimationRoundTrip10Bit at 12-bit (#bitdepth
    // MATANG #1): two full-canvas 12-bit lossless frames; frame 1
    // shares three of four quadrants with frame 0, so the inter-frame
    // reuse (REFR) path is exercised as well as the wide tile path.
    // Values are the 10-bit quadrants scaled x4 (maxv 4095).
    const uint16_t maxv = WideMaxv(12);
    auto quad = [&](uint16_t a, uint16_t b, uint16_t c, uint16_t d) {
        Image img(128, 128, BitDepth::Bits12, true);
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
    Image frame0 = quad(400, 1600, 2800, 4000);
    Image frame1 = quad(400, 1600, 2800, 148);
    EncoderConfig config;
    config.lossless = true;
    config.bit_depth = BitDepth::Bits12;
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

// ---- Slice 3 (SPEC v0.2.16 Section 3.3 item 8; Slice 1 decision:
// wide palette EXCLUDED in v1): rejection tests proving the exclusion
// is clean on every path a palette tile can take into a 10/12-bit
// file, plus encoder-side proof that no palette flag is ever written
// at wide, and the 8-bit mirror (the encoder still chooses palette
// at 8-bit). Nothing here builds a wide palette.

namespace {

// Transform-flags bit 0: palette path.
constexpr uint8_t kPaletteFlag = 0x01;
// Transform-flags bit 2: BEST path.
constexpr uint8_t kBestFlag = 0x04;

// Flags offset of the index-th TILE chunk in a complete .wk file
// (same chunk walk as FindTileFlagsOffset, generalized). Returns 0
// when the file has fewer TILE chunks.
size_t FindTileFlagsOffsetAt(const std::vector<uint8_t>& file, size_t index) {
    if (file.size() < 7) return 0;
    size_t pos = 7;
    size_t seen = 0;
    while (pos + 9 <= file.size()) {
        const bool is_tile = std::memcmp(file.data() + pos, "TILE", 4) == 0;
        const uint32_t size = static_cast<uint32_t>(file[pos + 5]) |
            (static_cast<uint32_t>(file[pos + 6]) << 8) |
            (static_cast<uint32_t>(file[pos + 7]) << 16) |
            (static_cast<uint32_t>(file[pos + 8]) << 24);
        if (is_tile) {
            const size_t payload = pos + 9;
            if (payload + 9 > file.size()) return 0;
            if (seen == index) return payload + 9;
            ++seen;
        }
        pos += 9 + size;
    }
    return 0;
}

// Flags offsets of every TILE chunk in a complete .wk file, in order.
std::vector<size_t> CollectTileFlagsOffsets(const std::vector<uint8_t>& file) {
    std::vector<size_t> offsets;
    for (size_t i = 0;; ++i) {
        const size_t off = FindTileFlagsOffsetAt(file, i);
        if (off == 0) break;
        offsets.push_back(off);
    }
    return offsets;
}

// Two-color uint16 raster (checkerboard): the image class where the
// 8-bit encoder picks the palette path, so the wide encoder's refusal
// to write it is a real decision, not a vacuous one.
std::vector<uint16_t> MakeTwoColorWideRaster(uint32_t w, uint32_t h,
                                             uint8_t bit_depth) {
    const uint16_t maxv = WideMaxv(bit_depth);
    const uint16_t a[4] = {static_cast<uint16_t>(maxv / 10),
                           static_cast<uint16_t>(maxv / 5),
                           static_cast<uint16_t>(maxv / 3), maxv};
    const uint16_t b[4] = {static_cast<uint16_t>(maxv * 9 / 10),
                           static_cast<uint16_t>(maxv / 10),
                           static_cast<uint16_t>(maxv / 2), maxv};
    std::vector<uint16_t> img(static_cast<size_t>(w) * h * 4);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            const uint16_t* c = ((x + y) % 2 == 0) ? a : b;
            const size_t i = (static_cast<size_t>(y) * w + x) * 4;
            for (int ch = 0; ch < 4; ++ch) img[i + ch] = c[ch];
        }
    return img;
}

Image MakeTwoColorWideImage(uint32_t w, uint32_t h, BitDepth bd) {
    Image img(w, h, bd, true);
    uint16_t* px = reinterpret_cast<uint16_t*>(img.pixels().data());
    auto raster = MakeTwoColorWideRaster(w, h, static_cast<uint8_t>(bd));
    std::memcpy(px, raster.data(), raster.size() * sizeof(uint16_t));
    return img;
}

Image MakeTwoColor8Image(uint32_t w, uint32_t h) {
    Image img(w, h, BitDepth::Bits8, true);
    uint8_t* px = img.pixels().data();
    const uint8_t a[4] = {25, 51, 85, 255};
    const uint8_t b[4] = {229, 25, 127, 255};
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            const uint8_t* c = ((x + y) % 2 == 0) ? a : b;
            const size_t i = (static_cast<size_t>(y) * w + x) * 4;
            for (int ch = 0; ch < 4; ++ch) px[i + ch] = c[ch];
        }
    return img;
}

// A valid lossless 10/12-bit still file (whole-file encode of the
// wide gradient raster), for patch-the-tile-flags rejection tests.
std::vector<uint8_t> EncodeWideStill(uint32_t w, uint32_t h, BitDepth bd) {
    Image img = MakeWideImage(w, h, bd, true);
    EncoderConfig config;
    config.lossless = true;
    config.bit_depth = bd;
    auto encoded = encode(img, config);
    EXPECT_TRUE(encoded.has_value()) << encoded.error().message;
    if (!encoded.has_value()) return {};
    return *encoded;
}

}  // namespace

TEST(LosslessWideTest, RejectsPaletteWithWideFlagAt12Bit) {
    // 12-bit mirror of C2 (Slice 1): bit 0 + bit 3 in a 12-bit file
    // must be rejected with the lossless validation error.
    auto payload = ValidPayload8(8, 8);
    ASSERT_FALSE(payload.empty());
    payload[0] = kPaletteFlag | kWideFlag;
    auto dec = lossless_decode(payload, 8, 8, 12);
    ASSERT_FALSE(dec.has_value());
    EXPECT_EQ(dec.error().code, ErrorCode::LosslessError);
}

TEST(LosslessWideTest, RejectsPaletteAt12Bit) {
    // 12-bit mirror of C3 (Slice 1): a palette-path tile in a 12-bit
    // file must be rejected.
    auto payload = ValidPayload8(8, 8);
    ASSERT_FALSE(payload.empty());
    payload[0] = kPaletteFlag;
    auto dec = lossless_decode(payload, 8, 8, 12);
    ASSERT_FALSE(dec.has_value());
    EXPECT_EQ(dec.error().code, ErrorCode::LosslessError);
}

TEST(LosslessWideTest, RejectsPaletteWithOtherFlagsAt12Bit) {
    // Palette wins over every other flag combination: palette +
    // adaptive tables + BEST in a 12-bit file is still a palette
    // tile, so it is rejected before any of those paths is read.
    auto payload = ValidPayload8(8, 8);
    ASSERT_FALSE(payload.empty());
    payload[0] = kPaletteFlag | kAdaptiveTablesFlag | kBestFlag;
    auto dec = lossless_decode(payload, 8, 8, 12);
    ASSERT_FALSE(dec.has_value());
    EXPECT_EQ(dec.error().code, ErrorCode::LosslessError);
}

TEST(LosslessWideTest, TruncatedPalettePayloadAt10BitFailsWithoutCrash) {
    // A palette-flagged payload truncated after the predictor byte
    // must fail with the validation error, never by reading past the
    // payload: the flag check fires before a single payload byte is
    // parsed (SPEC Section 10 rules 8 and 17).
    std::vector<uint8_t> payload = {kPaletteFlag, 11, 0x00};
    auto dec = lossless_decode(payload, 8, 8, 10);
    ASSERT_FALSE(dec.has_value());
    EXPECT_EQ(dec.error().code, ErrorCode::LosslessError);
}

TEST(LosslessWideTest, GarbagePalettePayloadAt12BitFailsWithoutCrash) {
    // Same rule with garbage instead of truncation, palette + wide
    // flags together at 12-bit.
    std::vector<uint8_t> payload = {static_cast<uint8_t>(kPaletteFlag | kWideFlag), 11};
    payload.insert(payload.end(), 64, 0xFF);
    auto dec = lossless_decode(payload, 8, 8, 12);
    ASSERT_FALSE(dec.has_value());
    EXPECT_EQ(dec.error().code, ErrorCode::LosslessError);
}

TEST(LosslessWideTest, RejectsPaletteTileIn10BitFile) {
    // Palette tile in a 10-bit file, end to end through wk::decode:
    // encode a real lossless 10-bit still, patch the first TILE
    // chunk's flags byte to palette, decode must fail clean.
    auto file = EncodeWideStill(64, 48, BitDepth::Bits10);
    ASSERT_FALSE(file.empty());
    const size_t flags_off = FindTileFlagsOffset(file);
    ASSERT_NE(flags_off, 0u) << "no TILE chunk found in encoded file";
    file[flags_off] = kPaletteFlag;
    auto decoded = decode(file);
    ASSERT_FALSE(decoded.has_value());
    EXPECT_EQ(decoded.error().code, ErrorCode::LosslessError);
}

TEST(LosslessWideTest, RejectsPaletteTileIn12BitFile) {
    // Same, at 12-bit.
    auto file = EncodeWideStill(64, 48, BitDepth::Bits12);
    ASSERT_FALSE(file.empty());
    const size_t flags_off = FindTileFlagsOffset(file);
    ASSERT_NE(flags_off, 0u) << "no TILE chunk found in encoded file";
    file[flags_off] = kPaletteFlag;
    auto decoded = decode(file);
    ASSERT_FALSE(decoded.has_value());
    EXPECT_EQ(decoded.error().code, ErrorCode::LosslessError);
}

TEST(LosslessWideTest, RejectsPaletteTileInAnimationFrame10Bit) {
    // Palette tile owned by animation frame 1 (10-bit lossless):
    // two full-canvas frames sharing three of four quadrants, so
    // frame 1 owns exactly the last TILE chunk (its differing
    // quadrant); the other tiles are reused from frame 0 via REFR.
    // Patching only that last tile must leave frame 0 decoding fine
    // (control) and make frame 1 fail with the validation error.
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

    const auto offsets = CollectTileFlagsOffsets(*encoded);
    ASSERT_GE(offsets.size(), 2u) << "expected tiles from both frames";
    (*encoded)[offsets.back()] = kPaletteFlag;

    // Control: frame 0 does not read the patched tile.
    auto dec0 = decode_frame(*encoded, 0);
    ASSERT_TRUE(dec0.has_value()) << dec0.error().message;
    ExpectImagesEqual(*dec0, frame0);
    // Frame 1 owns the patched tile: clean rejection.
    auto dec1 = decode_frame(*encoded, 1);
    ASSERT_FALSE(dec1.has_value());
    EXPECT_EQ(dec1.error().code, ErrorCode::LosslessError);
}

TEST(LosslessWideTest, RejectsPaletteTileInRoiAndGroup10Bit) {
    // Palette tile inside a 10-bit still's tile grid (300x300, 2x2
    // tiles at 256): patch tile index 1 (x in [256,300), y in
    // [0,256)) and prove the ROI and GRUP paths reject it, while the
    // untouched tile next to it still decodes.
    auto file = EncodeWideStill(300, 300, BitDepth::Bits10);
    ASSERT_FALSE(file.empty());
    const auto offsets = CollectTileFlagsOffsets(file);
    ASSERT_EQ(offsets.size(), 4u) << "expected 2x2 tiles";
    file[offsets[1]] = kPaletteFlag;

    // ROI covering only the patched tile.
    auto roi_bad = decode_roi(file, 260, 10, 30, 30, 0);
    ASSERT_FALSE(roi_bad.has_value());
    EXPECT_EQ(roi_bad.error().code, ErrorCode::LosslessError);

    // The group owning the patched tile.
    auto groups = list_groups(file, 0);
    ASSERT_TRUE(groups.has_value()) << groups.error().message;
    ASSERT_EQ(groups->size(), 4u);
    const GroupInfo* bad_group = nullptr;
    const GroupInfo* good_group = nullptr;
    for (const auto& g : *groups) {
        if (g.x == 256 && g.y == 0) bad_group = &g;
        if (g.x == 0 && g.y == 0) good_group = &g;
    }
    ASSERT_NE(bad_group, nullptr) << "no group at (256,0)";
    ASSERT_NE(good_group, nullptr) << "no group at (0,0)";
    auto bad = decode_group(file, bad_group->group_index, 0);
    ASSERT_FALSE(bad.has_value());
    EXPECT_EQ(bad.error().code, ErrorCode::LosslessError);

    // Controls: the untouched tile and its ROI still decode.
    auto good = decode_group(file, good_group->group_index, 0);
    ASSERT_TRUE(good.has_value()) << good.error().message;
    auto roi_good = decode_roi(file, 10, 10, 30, 30, 0);
    ASSERT_TRUE(roi_good.has_value()) << roi_good.error().message;
}

TEST(LosslessWideTest, WideEncoderNeverWritesPaletteFlag10Bit) {
    // Encoder side: a 2-color image is exactly where the 8-bit
    // encoder picks the palette path, so the wide encoder's flags
    // byte must carry bit 3 and never bit 0.
    auto raster = MakeTwoColorWideRaster(16, 16, 10);
    auto enc = lossless_encode(
        reinterpret_cast<const uint8_t*>(raster.data()), 16, 16, 10);
    ASSERT_TRUE(enc.has_value()) << enc.error().message;
    ASSERT_GE(enc->size(), 2u);
    EXPECT_EQ((*enc)[0] & kPaletteFlag, 0);
    EXPECT_NE((*enc)[0] & kWideFlag, 0);
    auto dec = lossless_decode(*enc, 16, 16, 10);
    ASSERT_TRUE(dec.has_value()) << dec.error().message;
    EXPECT_EQ(std::memcmp(dec->data(), raster.data(),
                          raster.size() * sizeof(uint16_t)),
              0);
}

TEST(LosslessWideTest, WideEncoderNeverWritesPaletteFlag12Bit) {
    auto raster = MakeTwoColorWideRaster(16, 16, 12);
    auto enc = lossless_encode(
        reinterpret_cast<const uint8_t*>(raster.data()), 16, 16, 12);
    ASSERT_TRUE(enc.has_value()) << enc.error().message;
    ASSERT_GE(enc->size(), 2u);
    EXPECT_EQ((*enc)[0] & kPaletteFlag, 0);
    EXPECT_NE((*enc)[0] & kWideFlag, 0);
    auto dec = lossless_decode(*enc, 16, 16, 12);
    ASSERT_TRUE(dec.has_value()) << dec.error().message;
    EXPECT_EQ(std::memcmp(dec->data(), raster.data(),
                          raster.size() * sizeof(uint16_t)),
              0);
}

TEST(LosslessWideTest, WholeFileWideEncoderNeverWritesPaletteFlag) {
    // Whole-file version: a 2-color 300x300 10-bit still (2x2 tiles)
    // must carry no palette flag on any tile — neither the
    // whole-image palette (skipped above 8-bit in encoder.cpp) nor
    // any per-tile palette — and must round-trip bit-exact.
    Image img = MakeTwoColorWideImage(300, 300, BitDepth::Bits10);
    EncoderConfig config;
    config.lossless = true;
    config.bit_depth = BitDepth::Bits10;
    auto encoded = encode(img, config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    const auto offsets = CollectTileFlagsOffsets(*encoded);
    ASSERT_EQ(offsets.size(), 4u) << "expected 2x2 tiles";
    for (const size_t off : offsets) {
        EXPECT_EQ((*encoded)[off] & kPaletteFlag, 0)
            << "palette flag set on a wide tile";
        EXPECT_NE((*encoded)[off] & kWideFlag, 0);
    }
    auto decoded = decode(*encoded);
    ASSERT_TRUE(decoded.has_value()) << decoded.error().message;
    ExpectImagesEqual(*decoded, img);
}

TEST(LosslessWideTest, EightBitEncoderStillChoosesPalette) {
    // The 8-bit mirror: the same 2-color image at 8-bit must still
    // take the palette path (flags bit 0 set) and round-trip
    // bit-exact — the exclusion is wide-only, not a palette removal.
    Image img = MakeTwoColor8Image(64, 48);
    EncoderConfig config;
    config.lossless = true;
    auto encoded = encode(img, config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    const size_t flags_off = FindTileFlagsOffset(*encoded);
    ASSERT_NE(flags_off, 0u) << "no TILE chunk found in encoded file";
    EXPECT_NE((*encoded)[flags_off] & kPaletteFlag, 0)
        << "8-bit encoder stopped choosing the palette path";
    auto decoded = decode(*encoded);
    ASSERT_TRUE(decoded.has_value()) << decoded.error().message;
    ExpectImagesEqual(*decoded, img);
}

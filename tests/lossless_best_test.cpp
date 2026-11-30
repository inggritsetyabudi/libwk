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
#include "../src/core/lossless.h"
#include "../src/core/coeff_table_stream.h"
#include "../src/core/rans.h"
#include <cstring>
#include <string>
#include <vector>

using namespace wk;

namespace {

// Deterministic LCG (no <random> state surprises across platforms).
struct Lcg {
    uint32_t s;
    uint8_t next() {
        s = s * 1664525u + 1013904223u;
        return static_cast<uint8_t>(s >> 24);
    }
};

std::vector<uint8_t> MakeImage(uint32_t w, uint32_t h) {
    return std::vector<uint8_t>(static_cast<size_t>(w) * h * 4, 0);
}

void SetPixel(std::vector<uint8_t>& img, uint32_t w, uint32_t x, uint32_t y,
              uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) {
    size_t i = (static_cast<size_t>(y) * w + x) * 4;
    img[i + 0] = r;
    img[i + 1] = g;
    img[i + 2] = b;
    img[i + 3] = a;
}

std::vector<uint8_t> MakeFlat(uint32_t w, uint32_t h, uint8_t r, uint8_t g,
                              uint8_t b) {
    auto img = MakeImage(w, h);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) SetPixel(img, w, x, y, r, g, b);
    return img;
}

std::vector<uint8_t> MakeGradient(uint32_t w, uint32_t h) {
    auto img = MakeImage(w, h);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x)
            SetPixel(img, w, x, y, static_cast<uint8_t>(x & 0xFF),
                     static_cast<uint8_t>(255 - (x & 0xFF)), 128);
    return img;
}

std::vector<uint8_t> MakeNoise(uint32_t w, uint32_t h, uint32_t seed) {
    auto img = MakeImage(w, h);
    Lcg rng{seed};
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x)
            SetPixel(img, w, x, y, rng.next(), rng.next(), rng.next());
    return img;
}

std::vector<uint8_t> MakeGrayGradient(uint32_t w, uint32_t h) {
    auto img = MakeImage(w, h);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t v = static_cast<uint8_t>(x & 0xFF);
            SetPixel(img, w, x, y, v, v, v);
        }
    return img;
}

std::vector<uint8_t> MakePhotoLike(uint32_t w, uint32_t h) {
    // Smooth gradient base + alternating 64x64 blocks of fine
    // checkerboard detail (+/-8): GC1's gradient classes separate the
    // flat areas (residuals ~0) from the detailed ones (residuals
    // +/-16, two values only), so a GC1-family path must beat PLAIN
    // and RLE. (Uniform 0..63 noise blocks would NOT qualify: their
    // residual distribution is wide and flat, so GC1's per-class
    // tables eat the gain and RLE wins there by rights.)
    auto img = MakeGradient(w, h);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            if (((x / 64) + (y / 64)) % 2 == 0) continue;
            int d = ((x + y) % 2 == 0) ? 8 : -8;
            size_t i = (static_cast<size_t>(y) * w + x) * 4;
            for (int ch = 0; ch < 3; ++ch) {
                int v = static_cast<int>(img[i + ch]) + d;
                if (v < 0) v = 0;
                if (v > 255) v = 255;
                img[i + ch] = static_cast<uint8_t>(v);
            }
        }
    }
    return img;
}

std::vector<uint8_t> MakeDottedGradient(uint32_t w, uint32_t h) {
    // 2D gradient background (65k colours: the palette path cannot win)
    // with black dots on a regular 8px grid: run lengths are nearly
    // constant (so the runs stream costs ~0 bits) while the nonzero
    // residuals are sparse, so RLE must win over PLAIN and GC1.
    auto img = MakeImage(w, h);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x)
            SetPixel(img, w, x, y, static_cast<uint8_t>(x & 0xFF),
                     static_cast<uint8_t>(y & 0xFF), 128);
    for (uint32_t y = 0; y < h; y += 8)
        for (uint32_t x = 0; x < w; x += 8)
            SetPixel(img, w, x, y, 0, 0, 0);
    return img;
}

// Encodes one rANS stream (adaptive table + u32 length + payload) from
// raw symbols — the same shape every lossless path uses per stream.
std::vector<uint8_t> RansStreamBytes(const std::vector<uint8_t>& symbols) {
    uint32_t counts[256] = {};
    for (uint8_t s : symbols) counts[s]++;
    RansTable<RANS_PRECISION_BITS> table;
    table.build_from_counts(counts, 256);
    ByteWriter w;
    auto r = write_coefficient_table(w, table, 256, nullptr);
    EXPECT_TRUE(r.has_value()) << r.error().message;
    RansEncoder<RANS_PRECISION_BITS> enc;
    enc.init();
    for (size_t i = symbols.size(); i > 0; --i) enc.encode(table, symbols[i - 1]);
    auto stream = enc.finish();
    w.write_u32(static_cast<uint32_t>(stream.size()));
    w.write_bytes(stream);
    return w.finish();
}

void ExpectRoundTrip(const std::vector<uint8_t>& img, uint32_t w, uint32_t h) {
    auto enc = lossless_encode(img.data(), w, h, 8);
    ASSERT_TRUE(enc.has_value()) << enc.error().message;
    auto dec = lossless_decode(*enc, w, h, 8);
    ASSERT_TRUE(dec.has_value()) << dec.error().message;
    ASSERT_EQ(dec->size(), img.size());
    EXPECT_EQ(std::memcmp(dec->data(), img.data(), img.size()), 0);
}

}  // namespace

TEST(BestLosslessTest, RoundTripFlat) {
    ExpectRoundTrip(MakeFlat(64, 64, 200, 210, 220), 64, 64);
}

TEST(BestLosslessTest, RoundTripGradient) {
    ExpectRoundTrip(MakeGradient(256, 256), 256, 256);
}

TEST(BestLosslessTest, RoundTripNoise) {
    ExpectRoundTrip(MakeNoise(256, 256, 42), 256, 256);
}

TEST(BestLosslessTest, RoundTripGrayGradient) {
    // R-G and B-G are constant zero: the RLE value streams (if RLE is
    // chosen) are empty, and GC1 sees a single gradient class.
    ExpectRoundTrip(MakeGrayGradient(256, 256), 256, 256);
}

TEST(BestLosslessTest, RoundTripPhotoLike) {
    ExpectRoundTrip(MakePhotoLike(256, 256), 256, 256);
}

TEST(BestLosslessTest, RoundTripCheckerboard) {
    auto img = MakeImage(256, 256);
    for (uint32_t y = 0; y < 256; ++y)
        for (uint32_t x = 0; x < 256; ++x) {
            uint8_t v = ((x / 8) + (y / 8)) % 2 ? 0 : 255;
            SetPixel(img, 256, x, y, v, v, v);
        }
    ExpectRoundTrip(img, 256, 256);
}

TEST(BestLosslessTest, BestWinsOnPhotoLike) {
    // #best: flat blocks alternate with noisy blocks, so GC1's gradient
    // classes separate narrow residuals from wide ones and a GC1-family
    // path must beat PLAIN. (Pure iid noise would NOT qualify: its
    // residuals are independent of the gradient class, so PLAIN wins
    // there by rights.)
    auto img = MakePhotoLike(256, 256);
    auto enc = lossless_encode(img.data(), 256, 256, 8);
    ASSERT_TRUE(enc.has_value()) << enc.error().message;
    ASSERT_GE(enc->size(), 3u);
    ASSERT_NE((*enc)[0] & 0x04, 0) << "BEST flag (bit 2) not set on photo-like";
    EXPECT_TRUE((*enc)[2] == 1 || (*enc)[2] == 2 || (*enc)[2] == 3)
        << "expected a GC1-family path, got " << (int)(*enc)[2];
}

TEST(BestLosslessTest, PlainWinsOnTinyFlat) {
    // #best: on a tiny flat tile the BEST overhead (bitmaps, extra
    // tables, path byte) must lose to the legacy payload.
    auto img = MakeFlat(8, 8, 200, 210, 220);
    auto enc = lossless_encode(img.data(), 8, 8, 8);
    ASSERT_TRUE(enc.has_value()) << enc.error().message;
    EXPECT_EQ((*enc)[0] & 0x04, 0) << "BEST flag set on a tiny flat tile";
}

TEST(BestLosslessTest, RleWinsOnDottedGradient) {
    // #best: dots on a regular grid make run lengths nearly constant
    // (runs stream ~0 bits) while nonzero residuals stay sparse, so
    // RLE (path 4) must win. The gradient background has 65k colours
    // so the palette path cannot apply.
    auto img = MakeDottedGradient(256, 256);
    auto enc = lossless_encode(img.data(), 256, 256, 8);
    ASSERT_TRUE(enc.has_value()) << enc.error().message;
    ASSERT_GE(enc->size(), 3u);
    ASSERT_NE((*enc)[0] & 0x04, 0) << "BEST flag not set on dotted gradient";
    EXPECT_EQ((*enc)[2], 4) << "expected RLE path (4) on dotted gradient";
}

TEST(BestLosslessTest, RejectsBestPlusPalette) {
    // Flags bit 2 (BEST) together with bit 0 (palette) is invalid.
    std::vector<uint8_t> payload = {0x05, 13};
    auto dec = lossless_decode(payload, 8, 8, 8);
    ASSERT_FALSE(dec.has_value());
    EXPECT_NE(dec.error().message.find("BEST flag set on palette path"),
              std::string::npos);
}

TEST(BestLosslessTest, RejectsUnknownPath) {
    // The path byte is validated before any stream is read.
    std::vector<uint8_t> payload = {0x06, 13, 5};
    auto dec = lossless_decode(payload, 8, 8, 8);
    ASSERT_FALSE(dec.has_value());
    EXPECT_NE(dec.error().message.find("path out of range"),
              std::string::npos);
}

TEST(BestLosslessTest, RejectsTruncatedBest) {
    auto img = MakePhotoLike(256, 256);
    auto enc = lossless_encode(img.data(), 256, 256, 8);
    ASSERT_TRUE(enc.has_value()) << enc.error().message;
    ASSERT_NE((*enc)[0] & 0x04, 0);
    auto truncated = *enc;
    truncated.resize(truncated.size() / 2);
    auto dec = lossless_decode(truncated, 256, 256, 8);
    EXPECT_FALSE(dec.has_value());
}

TEST(BestLosslessTest, RejectsRleRunBomb) {
    // #best: a runs stream of pure 255 escape tokens decodes to an
    // unbounded symbol count from a 4-byte rANS state (single-symbol
    // table consumes zero bits per symbol), so the decoder MUST bound
    // the run-token count. 1x1 tile: bound = 1 + 0 + 2 = 3 tokens.
    ByteWriter w;
    w.write_u8(0x06);  // BEST, adaptive tables
    w.write_u8(13);    // MED
    w.write_u8(4);     // RLE path
    std::vector<uint8_t> bomb(10, 255);
    auto bomb_stream = RansStreamBytes(bomb);
    auto empty_stream = RansStreamBytes({});
    auto one_run = RansStreamBytes({1});
    for (int ch = 0; ch < 4; ++ch) {
        w.write_bytes(ch == 0 ? bomb_stream : one_run);
        w.write_bytes(empty_stream);
    }
    auto payload = w.finish();
    auto dec = lossless_decode(payload, 1, 1, 8);
    ASSERT_FALSE(dec.has_value());
    EXPECT_NE(dec.error().message.find("run-token count exceeds tile"),
              std::string::npos);
}

TEST(BestLosslessTest, RejectsRleRunOverflow) {
    // #best: one run token emitting more zeros than the tile holds.
    ByteWriter w;
    w.write_u8(0x06);
    w.write_u8(13);
    w.write_u8(4);
    auto big_run = RansStreamBytes({5});
    auto one_run = RansStreamBytes({1});
    auto empty_stream = RansStreamBytes({});
    for (int ch = 0; ch < 4; ++ch) {
        w.write_bytes(ch == 0 ? big_run : one_run);
        w.write_bytes(empty_stream);
    }
    auto payload = w.finish();
    auto dec = lossless_decode(payload, 1, 1, 8);
    ASSERT_FALSE(dec.has_value());
    EXPECT_NE(dec.error().message.find("run exceeds tile"),
              std::string::npos);
}

TEST(BestLosslessTest, RejectsGc1MissingClass) {
    // #best: clearing the whole class bitmap of channel 0 leaves every
    // pixel without a stream; the decoder must reject instead of
    // decoding from a missing table.
    auto img = MakePhotoLike(256, 256);
    auto enc = lossless_encode(img.data(), 256, 256, 8);
    ASSERT_TRUE(enc.has_value()) << enc.error().message;
    ASSERT_GE(enc->size(), 4u);
    ASSERT_NE((*enc)[0] & 0x04, 0);
    ASSERT_TRUE((*enc)[2] == 1 || (*enc)[2] == 2 || (*enc)[2] == 3)
        << "expected a GC1-family path, got " << (int)(*enc)[2];
    auto corrupted = *enc;
    corrupted[3] = 0;  // channel 0 class bitmap: no class present
    auto dec = lossless_decode(corrupted, 256, 256, 8);
    ASSERT_FALSE(dec.has_value());
    EXPECT_NE(dec.error().message.find("no stream"), std::string::npos);
}

TEST(BestLosslessTest, RejectsXchBitmapBit15) {
    // #best: COMB2-X channel 2 carries a 2-byte bitmap (bits 0-14);
    // bit 15 set is corrupt. Hand-built 1x1 payload: valid GC1 data
    // for channels 0, 1 and 3, then the bad bitmap for channel 2.
    ByteWriter w;
    w.write_u8(0x06);
    w.write_u8(13);
    w.write_u8(3);  // COMB2-X
    auto one_symbol = RansStreamBytes({0});
    for (int ch = 0; ch < 3; ++ch) {
        w.write_u8(0x01);  // GC1 bitmap: class 0 only
        w.write_bytes(one_symbol);
    }
    w.write_u8(0x00);
    w.write_u8(0x80);  // XCH bitmap bit 15 set
    auto payload = w.finish();
    auto dec = lossless_decode(payload, 1, 1, 8);
    ASSERT_FALSE(dec.has_value());
    EXPECT_NE(dec.error().message.find("bit 15 set"), std::string::npos);
}

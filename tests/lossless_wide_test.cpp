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

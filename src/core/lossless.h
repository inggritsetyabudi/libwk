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
#pragma once


#include "common.h"
#include "rans.h"
#include <array>
#include <vector>

namespace wk {



enum class LosslessPred : uint8_t {
    NONE     = 0,
    L        = 1,
    T        = 2,
    TR       = 3,
    TL       = 4,
    AVG_LT   = 5,
    AVG_LTR  = 6,
    AVG_LTL  = 7,
    AVG_TTR  = 8,
    AVG_TTL  = 9,
    AVG_LTRTL= 10,
    SELECT   = 11,
    CLAMP_ADD= 12,
    MED      = 13,
    NUM_PREDS= 14,
};

// Lossless tile transform-flags byte: the first byte of the tile's
// lossless payload (after the 9-byte tile header). Bit 0 selects the
// palette path; bit 1 selects adaptive frequency tables (see
// coeff_table_stream.h) instead of raw 256 x uint16 tables on the
// non-palette path; bit 2 selects the BEST payload (SPEC v0.2.12
// Section 3.3 items 4-5); bit 3 selects wide (10/12-bit) samples
// (SPEC v0.2.16 Section 3.3 items 6-7), only together with bit 1 and
// only on the non-palette path. Bits 4-7 are reserved and must be zero.
inline constexpr uint8_t kLosslessTransformFlagPalette = 0x01;
inline constexpr uint8_t kLosslessTransformFlagAdaptiveTables = 0x02;
inline constexpr uint8_t kLosslessTransformFlagBest = 0x04;
inline constexpr uint8_t kLosslessTransformFlagWide = 0x08;

// BEST residual coder path (SPEC v0.2.12, Section 3.3 item 4): the
// per-tile winning-only choice among the four residual coders.
enum class LosslessBestPath : uint8_t {
    PLAIN = 0,
    GC1 = 1,
    COMB2_G = 2,
    COMB2_X = 3,
    RLE = 4,
};




void apply_subtract_green(uint8_t* rgba, uint32_t width, uint32_t height);
void undo_subtract_green(uint8_t* rgba, uint32_t width, uint32_t height);

// Wide subtract-green (SPEC v0.2.16 Section 3.3 item 6): channel 0
// holds (R - G) mod 2^bd and channel 2 holds (B - G) mod 2^bd, channels
// 1 (G) and 3 (A) unchanged; the inverse adds modulo 2^bd. Samples are
// uint16 in [0, 2^bd - 1], RGBA order. #bitdepth
void apply_subtract_green16(uint16_t* rgba, uint32_t width, uint32_t height,
                            uint8_t bit_depth);
void undo_subtract_green16(uint16_t* rgba, uint32_t width, uint32_t height,
                           uint8_t bit_depth);



// Palette (SPEC v0.2.16 Section 3.3 item 8): 8-bit only in v1. Each
// color is one uint32_t (4 bytes, R, G, B, A order); a 12-bit RGBA
// color needs 48 bits and does not fit, so there is no wide palette:
// the wide encoder never writes it and the wide decoder rejects any
// palette-path tile at 10/12-bit. Reopening needs measured evidence
// (Slice 1 report): a real 10/12-bit image with at most 256 distinct
// colors where the wide predictor path loses by >= 2x against a 64-bit
// palette estimate. Until that evidence exists, this exclusion is a
// decision, not unfinished work. #bitdepth
struct Palette {
    uint32_t colors[256];
    int      count = 0;
};


bool build_palette(const uint8_t* rgba, uint32_t width, uint32_t height,
                   Palette& palette);


void apply_palette(const uint8_t* rgba, uint32_t width, uint32_t height,
                   const Palette& palette, uint8_t* indices);


void undo_palette(const uint8_t* indices, uint32_t width, uint32_t height,
                  const Palette& palette, uint8_t* rgba);



struct LzToken {
    enum Type : uint8_t { LITERAL, BACKREFERENCE };
    Type     type;
    uint8_t  literal;
    uint16_t distance;
    uint16_t length;
};

std::vector<LzToken> lz_encode_indices(const uint8_t* indices, size_t count);
// Decodes LZ tokens into exactly `count` indices. Every bound is checked
// against the caller-supplied output size because the token stream comes
// from an untrusted file: unknown types, distances that reach before the
// start of the output, and streams that produce too few or too many
// indices are all rejected instead of reading/writing out of bounds.
Result<void> lz_decode_indices(const std::vector<LzToken>& tokens, uint8_t* indices, size_t count);



[[nodiscard]] Result<std::vector<uint8_t>> lossless_encode(
    const uint8_t* rgba, uint32_t width, uint32_t height,
    uint8_t bit_depth);

// Wide tile encode/decode (SPEC v0.2.16 Section 3.3 items 6-7): samples
// are uint16 in [0, 2^bd - 1], RGBA order, 4 samples per pixel; the
// payload carries transform-flags bit 3. The palette path is 8-bit
// only in v1, so the wide encoder never writes it and the wide decoder
// rejects any palette-path tile at 10/12-bit. lossless_encode /
// lossless_decode dispatch to these for bit_depth 10/12 (the byte
// buffer holds the uint16 samples little-endian, 8 bytes per pixel).
// #bitdepth
[[nodiscard]] Result<std::vector<uint8_t>> lossless_encode_wide(
    const uint16_t* rgba16, uint32_t width, uint32_t height,
    uint8_t bit_depth);
[[nodiscard]] Result<std::vector<uint16_t>> lossless_decode_wide(
    std::span<const uint8_t> data, uint32_t width, uint32_t height,
    uint8_t bit_depth);


// Encodes just the palette path's inner payload (u16 count, count x u32
// colors, u32 token count, LZ tokens) for one image. Returns nullopt
// when the image has more than 256 colors. The caller writes the
// transform-flags and predictor-mode bytes around it; the predictor
// mode is meaningless on the palette path (the decoder ignores it).
// 8-bit only in v1 (SPEC 3.3 item 8): the wide path never calls this —
// lossless_encode routes 10/12-bit to lossless_encode_wide first, and
// the whole-image palette in encoder.cpp is skipped above 8-bit.
[[nodiscard]] std::optional<std::vector<uint8_t>> lossless_encode_palette(
    const uint8_t* rgba, uint32_t width, uint32_t height);


[[nodiscard]] Result<std::vector<uint8_t>> lossless_decode(
    std::span<const uint8_t> data, uint32_t width, uint32_t height,
    uint8_t bit_depth);

}

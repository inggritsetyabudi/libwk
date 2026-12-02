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
#include "predict.h"

namespace wk {

constexpr uint32_t kLossyTileLayoutTagV1 = 0x314d4843u;
constexpr uint32_t kLossyTileLayoutTagV2 = 0x324d4843u;
constexpr uint32_t kLossyTileLayoutTagV3 = 0x334d4843u;
constexpr uint32_t kLossyTileLayoutTagV4 = 0x344d4843u;
constexpr uint32_t kLossyTileLayoutTagV5 = 0x354d4843u;
constexpr uint32_t kLossyTileLayoutTagV6 = 0x364d4843u;
constexpr uint32_t kLossyTileLayoutTagV7 = 0x374d4843u;
constexpr uint32_t kLossyTileLayoutTagV8 = 0x384d4843u;
constexpr uint32_t kLossyTileLayoutTagV9 = 0x394d4843u;
constexpr uint32_t kLossyTileLayoutTagV10 = 0x3a4d4843u;
constexpr uint32_t kLossyTileLayoutTagV11 = 0x3b4d4843u;
constexpr uint32_t kLossyTileLayoutTagV12 = 0x3c4d4843u;
// #tilt: V13 is V12 plus prefix-energy tilted magnitude tables
// (SPEC v0.2.13); layout and all other streams are V12-identical.
constexpr uint32_t kLossyTileLayoutTagV13 = 0x3d4d4843u;
// #haar: V14 is V12 with every block's DCT replaced by the Haar
// wavelet; V15 is V13 with the same replacement (Haar + tilt).
// Written only for TextUI tiles at 8-bit, only when the whole tile is
// strictly smaller (SPEC v0.2.15).
constexpr uint32_t kLossyTileLayoutTagV14 = 0x3e4d4843u;
constexpr uint32_t kLossyTileLayoutTagV15 = 0x3f4d4843u;

constexpr uint8_t kLossyTileSyntaxFlagAdaptiveSpanStreams = 1u << 0;
constexpr uint8_t kLossyTileSyntaxFlagPlaneCoeffExtents = 1u << 1;
constexpr uint8_t kLossyTileSyntaxFlagSplitMagnitudeSigns = 1u << 2;
constexpr uint8_t kLossyTileSyntaxFlagSharedChromaCoeffTables = 1u << 3;
constexpr uint8_t kLossyTileSyntaxFlagCoefficientTableBank = 1u << 4;
constexpr uint8_t kLossyTileSyntaxFlagElideSingleSymbolStreams = 1u << 5;
constexpr uint8_t kLossyTileSyntaxFlagCoefficientSignificanceMaps = 1u << 6;
constexpr uint8_t kLossyTileSyntaxFlagAdaptiveCoefficientSigns = 1u << 7;

[[nodiscard]] constexpr size_t packed_prediction_mode_bytes(size_t mode_count) {
    return (mode_count + 1) / 2;
}

[[nodiscard]] Result<std::vector<uint8_t>> pack_prediction_modes(std::span<const PredMode> modes);
[[nodiscard]] Result<std::vector<PredMode>> unpack_prediction_modes(std::span<const uint8_t> bytes,
                                                                    size_t expected_count,
                                                                    std::string_view label);
[[nodiscard]] Result<void> write_packed_prediction_modes(ByteWriter& writer,
                                                         std::span<const PredMode> modes);
[[nodiscard]] Result<std::vector<PredMode>> read_packed_prediction_modes(ByteReader& reader,
                                                                         size_t expected_count,
                                                                         std::string_view label);

}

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

#include <cstdint>

namespace wk {

// #haar: TextUI (text/UI) detection per tile, I90 rule. A block is
// TextUI when it carries a hard 1-px ink-to-paper step (max_grad >= 150)
// or a two-tone split with enough edge density (otsu_sep >= 90 and
// edge_dens >= 0.05), excluding skin blocks. The rule was validated on
// sharp content only and is fragile under blur (see
// tools/textui_detector_diag.cpp). All thresholds are calibrated in
// 8-bit code values; use this only at 8-bit (the encoder writes Haar
// tiles only at 8-bit).
//
// tile_textui_fraction returns the fraction of the tile's 8x8 blocks
// classified TextUI (0..1). tile_is_textui is true when ANY 256 px
// sub-tile of the tile reaches kTextuiSubTileMinFraction: text is
// spatially concentrated (a dense paragraph inside a mostly-blank
// page), so the whole-tile fraction dilutes it below any threshold
// that still excludes photos — measured 2026-12-02 on the corpus
// (6 photos + 6 text/OOC, 256 px granularity): photo sub-tile max
// 0.1607, text sub-tile min-max 0.2090 (re-measured 2026-12-07 after
// the skin-box fix; was 0.1807); at 128 px the two overlap
// (0.2375 vs 0.2344) and at 512 px/1024 px they overlap too (ember
// 0.1415 beats ui_dark 0.1106/0.0393). 256 px is the only granularity
// that separates, and 0.17 sits in the gap.
constexpr uint32_t kTextuiSubTileSize = 256;
constexpr double kTextuiSubTileMinFraction = 0.17;

[[nodiscard]] double tile_textui_fraction(const int16_t* y, const int16_t* cb,
                                          const int16_t* cr, uint32_t width,
                                          uint32_t height, uint32_t x0,
                                          uint32_t y0, uint32_t tw, uint32_t th);

[[nodiscard]] bool tile_is_textui(const int16_t* y, const int16_t* cb,
                                  const int16_t* cr, uint32_t width,
                                  uint32_t height, uint32_t x0, uint32_t y0,
                                  uint32_t tw, uint32_t th);

}  // namespace wk

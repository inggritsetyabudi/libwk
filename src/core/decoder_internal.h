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

// Internal decoder entry points shared with the encoder's closed-loop
// canvas simulation (Fase 9 Slice 4.2) and the Slice 4.3 decoder.
// NOT public API: they operate on an in-memory WkFile and assume the
// caller upholds the invariants documented per function. Since 4.3,
// decode_frame_pixels resolves REFR entries against the canvas, so
// the public decode path and the encoder simulation agree.
// #anim #refr #fase9

#include "common.h"
#include "container.h"

namespace wk {

// Decodes one frame's own pixels (rect-sized raster) from an in-memory
// WkFile. A frame that uses REFR resolves its references against the
// canvas before it (SPEC Section 4.5, canvas definition): owned tiles
// are decoded, reference positions are filled from the canvas. The
// encoder's closed-loop simulation calls this for a frame whose
// references have not been decided yet (no REFR entries for it, so
// the owned-only path runs unchanged).
[[nodiscard]] Result<Image> decode_frame_pixels(const WkFile& file, uint32_t frame_index);

// The decoder canvas before frame frame_index: frames 0..frame_index-1
// composited in order onto a background-filled canvas, each frame's
// disposal applied after it is composited, REFR entries resolved
// against the running canvas (SPEC Section 4.5, canvas definition).
// frame_index == 0 returns the bare background canvas. Used by the
// encoder's closed-loop simulation (4.2) and by the Slice 4.3 decoder.
[[nodiscard]] Result<Image> animation_canvas_before(const WkFile& file, uint32_t frame_index);

// Full-image decoders (decoder.cpp): decode_still_image decodes a
// still file whole; decode_frame_impl composites frame frame_index
// of an animated file (frames 0..frame_index onto the background
// canvas, disposals applied). The ROI decoder (group_decode.cpp)
// uses them for the legacy-420 fallback (full decode + crop), which
// is pixel-identical by construction.
[[nodiscard]] Result<Image> decode_still_image(const WkFile& file, const DecoderConfig& config);
[[nodiscard]] Result<Image> decode_frame_impl(const WkFile& file, uint32_t frame_index,
                                              const DecoderConfig& config);

// Region decoders (decoder.cpp): decode a run of TILE chunks
// (tile_begin..tile_end) into a rect-sized raster. The caller
// guarantees the run covers the rect exactly once — the full decode
// proves it with validate_tile_grid_coverage, the ROI decoder
// (group_decode.cpp) with a region-scoped coverage check.
[[nodiscard]] Result<Image> decode_lossy_region(const WkFile& file, size_t tile_begin,
                                                size_t tile_end, uint32_t rect_x, uint32_t rect_y,
                                                uint32_t rect_w, uint32_t rect_h);
[[nodiscard]] Result<Image> decode_lossless_region(const WkFile& file, size_t tile_begin,
                                                   size_t tile_end, uint32_t rect_x,
                                                   uint32_t rect_y, uint32_t rect_w,
                                                   uint32_t rect_h);
[[nodiscard]] Result<Image> decode_lossless_single_tile(const WkFile& file, size_t tile_index);

// Peeks the lossy layout tag of a tile payload (decoder.cpp).
[[nodiscard]] std::optional<uint32_t> peek_lossy_layout_tag(std::span<const uint8_t> tile_data);

// Composites one decoded frame rectangle onto the canvas (SPEC Section
// 4.3): SOURCE replaces, OVER alpha-blends (decoder.cpp).
void composite_rect(Image& canvas, const Image& frame, const AnimFrame& anim_frame);
void composite_over(Image& canvas, const Image& frame, uint32_t rect_x, uint32_t rect_y);

// Fills a canvas rect with the animation background colour (decoder.cpp).
void fill_background_rect(Image& image, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                          uint32_t background_rgba);

}  // namespace wk

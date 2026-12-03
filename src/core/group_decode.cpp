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

// Fase 10 Slice 1 (G0): the group API. A group IS one tile — no format
// change, no new chunk, no new FHDR bit, 0 B overhead. decode_roi
// decodes only the tiles intersecting the requested rect, then crops
// to the rect; an animated frame's ROI resolves its inter-frame
// references against the canvas, decoding only the minimal tile set
// the backward worklist proves necessary. Legacy-420 files (no
// V11/V12/V13 tile, image-wide 420 subsampling) take a full decode +
// crop instead: the image-wide chroma upsample clamps to the region,
// so no tile halo can make their ROI pixel-identical. A corrupt or
// missing group never affects another group: group decode touches
// only the tiles it needs, and the region coverage check covers
// exactly those tiles.
// #gc1 #fase10

#include "common.h"
#include "container.h"
#include "decoder_internal.h"
#include "mode_stream.h"
#include "tile_util.h"

#include <wk/wk.hpp>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <set>
#include <vector>

namespace wk {
namespace {

// A tile position in canvas tile coordinates.
struct TilePos {
    uint16_t x = 0;
    uint16_t y = 0;
    bool operator<(const TilePos& o) const { return y < o.y || (y == o.y && x < o.x); }
    bool operator==(const TilePos& o) const { return x == o.x && y == o.y; }
};

// Pixel rect, half-open [x0, x1) x [y0, y1), in canvas coordinates.
struct PixelRect {
    uint32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    [[nodiscard]] bool empty() const { return x1 <= x0 || y1 <= y0; }
    [[nodiscard]] uint32_t w() const { return x1 - x0; }
    [[nodiscard]] uint32_t h() const { return y1 - y0; }
};

PixelRect intersect_rect(const PixelRect& a, const PixelRect& b) {
    return {std::max(a.x0, b.x0), std::max(a.y0, b.y0), std::min(a.x1, b.x1),
            std::min(a.y1, b.y1)};
}

// The tile grid a decode operates on: the canvas grid for stills, a
// frame's rect grid for animations. Tile coordinates are canvas tile
// coordinates in both cases (frames are tile-aligned, SPEC 4.1).
struct TileGrid {
    uint32_t tile_size = 0;
    uint32_t canvas_w = 0, canvas_h = 0;
    PixelRect area;  // pixel area the grid covers (canvas or frame rect)
    size_t chunk_begin = 0, chunk_end = 0;  // TILE chunk range in file.tile_chunks
};

// Pixel rect of one canvas tile, clipped to the grid area.
PixelRect tile_pixel_rect(const TileGrid& grid, TilePos pos) {
    const uint32_t x0 = static_cast<uint32_t>(pos.x) * grid.tile_size;
    const uint32_t y0 = static_cast<uint32_t>(pos.y) * grid.tile_size;
    PixelRect r{x0, y0, std::min(x0 + grid.tile_size, grid.canvas_w),
                std::min(y0 + grid.tile_size, grid.canvas_h)};
    return intersect_rect(r, grid.area);
}

// All grid positions whose pixel rect intersects `rect` (rect is
// pre-clipped to the grid area by the caller).
std::vector<TilePos> tiles_intersecting(const TileGrid& grid, const PixelRect& rect) {
    std::vector<TilePos> out;
    const PixelRect clipped = intersect_rect(rect, grid.area);
    if (clipped.empty()) return out;
    const uint32_t tx0 = clipped.x0 / grid.tile_size;
    const uint32_t ty0 = clipped.y0 / grid.tile_size;
    const uint32_t tx1 = (clipped.x1 - 1) / grid.tile_size;
    const uint32_t ty1 = (clipped.y1 - 1) / grid.tile_size;
    for (uint32_t ty = ty0; ty <= ty1; ++ty) {
        for (uint32_t tx = tx0; tx <= tx1; ++tx) {
            out.push_back({static_cast<uint16_t>(tx), static_cast<uint16_t>(ty)});
        }
    }
    return out;
}

// Chunk indices of a grid's tiles, keyed by canvas tile position. A
// chunk whose header fails to parse aborts the lookup: the file is
// malformed and no group decode may silently skip it.
Result<std::map<TilePos, size_t>> grid_chunk_map(const WkFile& file, const TileGrid& grid) {
    std::map<TilePos, size_t> map;
    for (size_t i = grid.chunk_begin; i < grid.chunk_end; ++i) {
        TileHeader header;
        auto view = tile_payload_view(file.tile_chunks[i], header);
        if (!view) return std::unexpected(view.error());
        const TilePos pos{header.tile_x, header.tile_y};
        if (map.count(pos) != 0) {
            return std::unexpected(Error{ErrorCode::InvalidTileCoord, "duplicate tile chunk"});
        }
        map[pos] = i;
    }
    return map;
}

// True when these tiles come from a legacy-420 file: lossy, none of
// them carries a V11/V12/V13 layout tag (per-tile chroma path), and the
// image-wide subsampling is 420. Lossless tiles never need it (no
// chroma upsample). The halo this used to request cannot make such a
// region pixel-identical (the image-wide upsample clamps to the
// region), so the predicate is now the detector for the full-decode
// fallback instead (option (c)); see decode_roi_still /
// decode_roi_frame.
Result<bool> tiles_need_halo(const WkFile& file, const std::vector<size_t>& chunk_indices) {
    const auto& hdr = file.header;
    if (hdr.is_lossless() || chunk_indices.empty()) return false;
    for (const size_t i : chunk_indices) {
        TileHeader header;
        auto view = tile_payload_view(file.tile_chunks[i], header);
        if (!view) return std::unexpected(view.error());
        const auto tag = peek_lossy_layout_tag(*view);
        // #haar: V14/V15 are V12/V13 with the Haar transform; a tile
        // carrying either one has its subsampling in the header flag,
        // so no halo is ever needed for it.
        if (tag && (*tag == kLossyTileLayoutTagV11 || *tag == kLossyTileLayoutTagV12 ||
                    *tag == kLossyTileLayoutTagV13 || *tag == kLossyTileLayoutTagV14 ||
                    *tag == kLossyTileLayoutTagV15)) {
            return false;
        }
    }
    TileHeader header0;
    auto view0 = tile_payload_view(file.tile_chunks[chunk_indices[0]], header0);
    if (!view0) return std::unexpected(view0.error());
    auto subsampling = infer_subsampling_from_tile(*view0, header0.tile_x, header0.tile_y,
                                                   hdr.tile_size(), hdr.width, hdr.height);
    if (!subsampling) return std::unexpected(subsampling.error());
    return *subsampling == ChromaSubsampling::YUV420;
}

Image crop_image(const Image& src, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    Image out(w, h, src.bit_depth(), src.has_alpha());
    const size_t bpp = src.bytes_per_pixel();
    for (uint32_t row = 0; row < h; ++row) {
        std::memcpy(out.row(row), src.row(y + row) + static_cast<size_t>(x) * bpp,
                    static_cast<size_t>(w) * bpp);
    }
    return out;
}

// Copies a pixel rect from one image to another (both in the same
// coordinate space after the caller applies origins).
void copy_rect(Image& dst, uint32_t dst_x, uint32_t dst_y, const Image& src, uint32_t src_x,
               uint32_t src_y, uint32_t w, uint32_t h) {
    const size_t bpp = dst.bytes_per_pixel();
    for (uint32_t row = 0; row < h; ++row) {
        std::memcpy(dst.row(dst_y + row) + static_cast<size_t>(dst_x) * bpp,
                    src.row(src_y + row) + static_cast<size_t>(src_x) * bpp,
                    static_cast<size_t>(w) * bpp);
    }
}

// Composites one tile rect of `src` onto `dst`. A frame blended OVER
// with an alpha channel blends over the running canvas (its pixels
// may be semi-transparent, so the canvas underneath still matters);
// otherwise the frame pixels replace the canvas outright.
void composite_tile_rect(Image& dst, const Image& src, uint32_t dst_x, uint32_t dst_y,
                         uint32_t src_x, uint32_t src_y, uint32_t w, uint32_t h,
                         bool over_alpha) {
    if (!over_alpha) {
        copy_rect(dst, dst_x, dst_y, src, src_x, src_y, w, h);
        return;
    }
    Image tile(w, h, src.bit_depth(), src.has_alpha());
    copy_rect(tile, 0, 0, src, src_x, src_y, w, h);
    composite_over(dst, tile, dst_x, dst_y);
}

// Decoded region: the image plus its canvas origin.
struct RegionImage {
    Image image;
    uint32_t origin_x = 0, origin_y = 0;  // canvas coords of image (0, 0)
};

// Decodes `positions` of one grid into a tile-aligned region image.
// The region is the bounding box of positions plus `cover` (tile
// positions whose rects extend the box but are NOT decoded — REFR
// targets, filled later from the canvas). Coverage is enforced for
// `positions` only: every needed position must be present exactly
// once (see the independence contract).
// `stats` counts the tiles actually decoded.
// With no positions to decode (an all-reference frame) the region is
// a zero-filled image over the cover box; the caller fills the
// covered rects from the canvas.
Result<RegionImage> decode_tiles_region(const WkFile& file, const TileGrid& grid,
                                        const std::map<TilePos, size_t>& chunks,
                                        const std::vector<TilePos>& positions,
                                        const std::vector<TilePos>& cover, RoiStats& stats) {
    const auto& hdr = file.header;
    // Needed positions must all be present.
    std::set<TilePos> present;
    for (const TilePos pos : positions) {
        if (chunks.count(pos) == 0) {
            return std::unexpected(Error{ErrorCode::DecodeFailed,
                                         "tile missing from ROI region"});
        }
        present.insert(pos);
    }
    // Bounding box of everything decoded or covered (tile-aligned on
    // the left/top; the right/bottom edge is the canvas edge where the
    // tiles are clipped — the region decoders place tiles by their
    // canvas coordinates, so that is exact).
    PixelRect box{grid.canvas_w, grid.canvas_h, 0, 0};
    for (const TilePos pos : present) {
        const PixelRect r = tile_pixel_rect(grid, pos);
        box.x0 = std::min(box.x0, r.x0);
        box.y0 = std::min(box.y0, r.y0);
        box.x1 = std::max(box.x1, r.x1);
        box.y1 = std::max(box.y1, r.y1);
    }
    for (const TilePos pos : cover) {
        const PixelRect r = tile_pixel_rect(grid, pos);
        box.x0 = std::min(box.x0, r.x0);
        box.y0 = std::min(box.y0, r.y0);
        box.x1 = std::max(box.x1, r.x1);
        box.y1 = std::max(box.y1, r.y1);
    }
    if (present.empty()) {
        Image blank(box.w(), box.h(), static_cast<BitDepth>(hdr.bit_depth), hdr.has_alpha());
        return RegionImage{std::move(blank), box.x0, box.y0};
    }
    // Filtered file holding only the decoded chunks, in original file
    // order (so the first tile's subsampling inference matches the
    // full decode wherever the tiles agree — always, except ambiguous
    // <=8 px tiles, see infer_tile_geometry).
    WkFile filtered;
    filtered.header = hdr;
    filtered.metadata = file.metadata;
    filtered.icc_profile = file.icc_profile;
    filtered.c2pa_manifest = file.c2pa_manifest;
    for (size_t i = grid.chunk_begin; i < grid.chunk_end; ++i) {
        TileHeader header;
        auto view = tile_payload_view(file.tile_chunks[i], header);
        if (!view) return std::unexpected(view.error());
        if (present.count(TilePos{header.tile_x, header.tile_y}) != 0) {
            filtered.tile_chunks.push_back(file.tile_chunks[i]);
        }
    }
    Result<Image> decoded;
    if (hdr.is_lossless()) {
        decoded = decode_lossless_region(filtered, 0, filtered.tile_chunks.size(), box.x0,
                                         box.y0, box.w(), box.h());
    } else {
        decoded = decode_lossy_region(filtered, 0, filtered.tile_chunks.size(), box.x0, box.y0,
                                      box.w(), box.h());
    }
    if (!decoded) return std::unexpected(decoded.error());
    for (const TilePos pos : present) {
        const auto it = chunks.find(pos);
        TileHeader header;
        auto view = tile_payload_view(file.tile_chunks[it->second], header);
        if (!view) return std::unexpected(view.error());
        stats.tile_bytes_decoded += view->size();
    }
    stats.tiles_decoded += static_cast<uint32_t>(present.size());
    return RegionImage{std::move(*decoded), box.x0, box.y0};
}

// Canvas tile position of a REFR entry's target within a frame's grid.
TilePos refr_target_pos(const AnimFrame& frame, uint32_t tile_size, const RefrEntry& e) {
    const uint32_t tx0 = frame.rect_x / tile_size;
    const uint32_t ty0 = frame.rect_y / tile_size;
    const uint32_t grid_w = (frame.rect_x + frame.rect_w - 1) / tile_size - tx0 + 1;
    return TilePos{static_cast<uint16_t>(tx0 + (e.tile_index % grid_w)),
                   static_cast<uint16_t>(ty0 + (e.tile_index / grid_w))};
}

// Grid of a still image (the canvas grid).
TileGrid still_grid(const WkFile& file) {
    const auto& hdr = file.header;
    return TileGrid{hdr.tile_size(), hdr.width, hdr.height,
                    PixelRect{0, 0, hdr.width, hdr.height}, 0, file.tile_chunks.size()};
}

// Grid of one animation frame (its rect grid, canvas tile coords).
TileGrid frame_grid(const WkFile& file, uint32_t frame_index) {
    const auto& hdr = file.header;
    const AnimFrame& frame = file.animation->frames[frame_index];
    const size_t begin = frame.tile_offset;
    const size_t end = (frame_index + 1 < file.animation->frames.size())
                           ? file.animation->frames[frame_index + 1].tile_offset
                           : file.tile_chunks.size();
    return TileGrid{hdr.tile_size(), hdr.width, hdr.height,
                    PixelRect{frame.rect_x, frame.rect_y, static_cast<uint32_t>(frame.rect_x + frame.rect_w),
                              static_cast<uint32_t>(frame.rect_y + frame.rect_h)},
                    begin, end};
}

// True when a frame's owned pixels are a single whole-frame tile
// (SPEC 4.4 lossless exception): exactly one owned tile at (0, 0),
// no references, rect is the full canvas.
bool frame_is_whole_frame_single_tile(const WkFile& file, uint32_t frame_index) {
    const auto& hdr = file.header;
    if (!hdr.is_lossless() || !file.animation.has_value()) return false;
    const AnimFrame& frame = file.animation->frames[frame_index];
    const bool no_refs = !file.refr || frame_index >= file.refr->frames.size() ||
                         file.refr->frames[frame_index].empty();
    const bool full_canvas = frame.rect_x == 0 && frame.rect_y == 0 &&
                             frame.rect_w == hdr.width && frame.rect_h == hdr.height;
    if (!no_refs || !full_canvas) return false;
    const size_t begin = frame.tile_offset;
    const size_t end = (frame_index + 1 < file.animation->frames.size())
                           ? file.animation->frames[frame_index + 1].tile_offset
                           : file.tile_chunks.size();
    if (end - begin != 1) return false;
    TileHeader header;
    auto view = tile_payload_view(file.tile_chunks[begin], header);
    return view.has_value() && header.tile_x == 0 && header.tile_y == 0;
}

// ROI decode of a still image.
Result<Image> decode_roi_still(const WkFile& file, const PixelRect& rect, RoiStats& stats) {
    const auto& hdr = file.header;
    // Whole-frame single tile (palette / pre-0.2.8): ROI = full decode
    // + crop, documented, no saving.
    if (hdr.is_lossless() && file.tile_chunks.size() == 1) {
        auto full = decode_lossless_single_tile(file, 0);
        if (!full) return std::unexpected(full.error());
        TileHeader header;
        auto view = tile_payload_view(file.tile_chunks[0], header);
        if (!view) return std::unexpected(view.error());
        stats.tiles_decoded += 1;
        stats.tile_bytes_decoded += view->size();
        return crop_image(*full, rect.x0, rect.y0, rect.w(), rect.h());
    }
    const TileGrid grid = still_grid(file);
    auto chunks = grid_chunk_map(file, grid);
    if (!chunks) return std::unexpected(chunks.error());
    const std::vector<TilePos> positions = tiles_intersecting(grid, rect);
    std::vector<size_t> indices;
    indices.reserve(positions.size());
    for (const TilePos pos : positions) {
        const auto it = chunks->find(pos);
        if (it == chunks->end()) {
            return std::unexpected(Error{ErrorCode::DecodeFailed,
                                         "tile missing from ROI region"});
        }
        indices.push_back(it->second);
    }
    // Legacy-420 fallback (option (c)): the image-wide chroma upsample
    // clamps to the region's [min, max], so no tile halo can make the
    // ROI pixel-identical. Decode the whole image and crop instead —
    // pixel-identical by construction, no skip saving on legacy files
    // only (the current encoder no longer produces them).
    auto legacy = tiles_need_halo(file, indices);
    if (!legacy) return std::unexpected(legacy.error());
    if (*legacy) {
        auto full = decode_still_image(file, DecoderConfig{});
        if (!full) return std::unexpected(full.error());
        stats.full_decode_fallback = true;
        stats.tiles_decoded = static_cast<uint32_t>(file.tile_chunks.size());
        for (const auto& chunk : file.tile_chunks) {
            TileHeader header;
            auto view = tile_payload_view(chunk, header);
            if (!view) return std::unexpected(view.error());
            stats.tile_bytes_decoded += view->size();
        }
        return crop_image(*full, rect.x0, rect.y0, rect.w(), rect.h());
    }
    auto region =
        decode_tiles_region(file, grid, *chunks, positions, std::vector<TilePos>{}, stats);
    if (!region) return std::unexpected(region.error());
    return crop_image(region->image, rect.x0 - region->origin_x, rect.y0 - region->origin_y,
                      rect.w(), rect.h());
}

// ---- Animation ROI (backward worklist + forward masked composite) ----

// Per-frame needs computed by the backward worklist: which owned tiles
// to decode, which REFR entries to resolve, and which canvas tile
// positions this frame determines (for the masked composite).
struct FrameNeeds {
    std::set<TilePos> owned;              // owned tiles to decode
    std::vector<RefrEntry> refs;          // REFR entries to resolve
    std::set<TilePos> determined;         // canvas positions this frame determines
    bool whole_frame_single_tile = false; // SPEC 4.4: one tile holds the frame
};

Result<Image> decode_roi_frame(const WkFile& file, uint32_t frame_index, const PixelRect& rect,
                               RoiStats& stats) {
    const auto& hdr = file.header;
    const AnimHeader& anim = *file.animation;
    const AnimFrame& target = anim.frames[frame_index];
    const uint32_t ts = hdr.tile_size();

    // Legacy-420 fallback (option (c)) — same detector as the still
    // path, over the chunks of frames 0..frame_index (every tile the
    // ROI decode could touch). A full frame decode + crop is
    // pixel-identical by construction; no skip saving on legacy files
    // only (the current encoder no longer produces them).
    {
        std::vector<size_t> all;
        for (uint32_t j = 0; j <= frame_index; ++j) {
            const AnimFrame& f = anim.frames[j];
            const size_t begin = f.tile_offset;
            const size_t end = (j + 1 < anim.frame_count) ? anim.frames[j + 1].tile_offset
                                                          : file.tile_chunks.size();
            for (size_t i = begin; i < end; ++i) all.push_back(i);
        }
        auto legacy = tiles_need_halo(file, all);
        if (!legacy) return std::unexpected(legacy.error());
        if (*legacy) {
            auto full = decode_frame_impl(file, frame_index, DecoderConfig{});
            if (!full) return std::unexpected(full.error());
            stats.full_decode_fallback = true;
            stats.tiles_decoded = static_cast<uint32_t>(all.size());
            for (const size_t i : all) {
                TileHeader header;
                auto view = tile_payload_view(file.tile_chunks[i], header);
                if (!view) return std::unexpected(view.error());
                stats.tile_bytes_decoded += view->size();
            }
            return crop_image(*full, rect.x0, rect.y0, rect.w(), rect.h());
        }
    }

    // Frame k's own needs over the ROI.
    const PixelRect frame_rect{target.rect_x, target.rect_y, static_cast<uint32_t>(target.rect_x + target.rect_w),
                               static_cast<uint32_t>(target.rect_y + target.rect_h)};
    const PixelRect target_overlap = intersect_rect(rect, frame_rect);
    const TileGrid target_grid = frame_grid(file, frame_index);
    auto target_chunks = grid_chunk_map(file, target_grid);
    if (!target_chunks) return std::unexpected(target_chunks.error());
    std::set<TilePos> owned_k;
    std::vector<RefrEntry> refs_k;
    if (!target_overlap.empty()) {
        for (const TilePos pos : tiles_intersecting(target_grid, target_overlap)) {
            owned_k.insert(pos);
        }
        // Owned tiles are exactly the ones with chunks; the rest of
        // the overlap positions are REFR targets (validation
        // guarantees every grid position is owned or referenced).
        if (file.refr && frame_index < file.refr->frames.size()) {
            const uint32_t tx0 = target.rect_x / ts;
            const uint32_t ty0 = target.rect_y / ts;
            const uint32_t grid_w =
                (target.rect_x + target.rect_w - 1) / ts - tx0 + 1;
            for (const RefrEntry& e : file.refr->frames[frame_index]) {
                const uint32_t tx = tx0 + (e.tile_index % grid_w);
                const uint32_t ty = ty0 + (e.tile_index / grid_w);
                const PixelRect tile_rect = tile_pixel_rect(target_grid, TilePos{
                    static_cast<uint16_t>(tx), static_cast<uint16_t>(ty)});
                if (!intersect_rect(tile_rect, target_overlap).empty()) {
                    refs_k.push_back(e);
                    owned_k.erase(TilePos{static_cast<uint16_t>(tx),
                                          static_cast<uint16_t>(ty)});
                }
            }
        }
        for (const TilePos pos : owned_k) {
            if (target_chunks->count(pos) == 0) {
                return std::unexpected(Error{ErrorCode::DecodeFailed,
                                             "tile missing from ROI region"});
            }
        }
    }

    // Backward worklist: canvas tile positions whose canvas-before-k
    // value is still undetermined. Starts as the ROI tiles plus the
    // source tiles of frame k's references.
    std::set<TilePos> work;
    for (const TilePos pos : tiles_intersecting(still_grid(file), rect)) work.insert(pos);
    for (const RefrEntry& e : refs_k) work.insert(TilePos{e.src_tx, e.src_ty});

    std::vector<FrameNeeds> needs(frame_index);
    std::set<TilePos> union_tiles = work;
    for (const TilePos pos : owned_k) union_tiles.insert(pos);
    for (uint32_t j = frame_index; j-- > 0;) {
        const AnimFrame& frame = anim.frames[j];
        const PixelRect frame_j_rect{frame.rect_x, frame.rect_y, static_cast<uint32_t>(frame.rect_x + frame.rect_w),
                                     static_cast<uint32_t>(frame.rect_y + frame.rect_h)};
        const TileGrid grid = frame_grid(file, j);
        auto chunks = grid_chunk_map(file, grid);
        if (!chunks) return std::unexpected(chunks.error());
        FrameNeeds& need = needs[j];
        if (frame_is_whole_frame_single_tile(file, j)) {
            // One tile determines every still-undetermined position.
            if (frame.disposal == 1) {
                // Disposed: the canvas returns to background, no decode.
                std::set<TilePos> remaining;
                for (const TilePos pos : work) {
                    const PixelRect r = tile_pixel_rect(still_grid(file), pos);
                    if (intersect_rect(r, frame_j_rect).empty()) remaining.insert(pos);
                }
                work = std::move(remaining);
            } else {
                need.whole_frame_single_tile = true;
                need.determined = work;
                // OVER with an alpha channel blends over the running
                // canvas: the canvas underneath is still needed.
                if (!(hdr.has_alpha() && frame.blend_mode == 0)) work.clear();
            }
            continue;
        }
        const uint32_t tx0 = frame.rect_x / ts;
        const uint32_t ty0 = frame.rect_y / ts;
        const uint32_t grid_w = (frame.rect_x + frame.rect_w - 1) / ts - tx0 + 1;
        std::map<uint16_t, RefrEntry> ref_by_index;
        if (file.refr && j < file.refr->frames.size()) {
            for (const RefrEntry& e : file.refr->frames[j]) ref_by_index[e.tile_index] = e;
        }
        std::set<TilePos> remaining;
        for (const TilePos pos : work) {
            const PixelRect tile_rect = tile_pixel_rect(still_grid(file), pos);
            if (intersect_rect(tile_rect, frame_j_rect).empty()) {
                remaining.insert(pos);  // frame j does not cover it
                continue;
            }
            if (frame.disposal == 1) continue;  // determined as background
            // OVER with an alpha channel blends over the running
            // canvas: the canvas underneath is still needed.
            const bool over_alpha = hdr.has_alpha() && frame.blend_mode == 0;
            if (over_alpha) remaining.insert(pos);
            const uint16_t local = static_cast<uint16_t>(
                (static_cast<uint32_t>(pos.y) - ty0) * grid_w +
                (static_cast<uint32_t>(pos.x) - tx0));
            const auto ref_it = ref_by_index.find(local);
            if (ref_it != ref_by_index.end()) {
                need.refs.push_back(ref_it->second);
                need.determined.insert(pos);
                const TilePos src{ref_it->second.src_tx, ref_it->second.src_ty};
                remaining.insert(src);
                union_tiles.insert(src);
            } else if (chunks->count(pos) != 0) {
                need.owned.insert(pos);
                need.determined.insert(pos);
            } else {
                return std::unexpected(Error{ErrorCode::DecodeFailed,
                                             "frame tile neither owned nor referenced"});
            }
        }
        work = std::move(remaining);
    }

    // Scratch canvas: the tile-aligned bounding box of every position
    // ever needed, background-filled.
    PixelRect box{hdr.width, hdr.height, 0, 0};
    for (const TilePos pos : union_tiles) {
        const PixelRect r = tile_pixel_rect(still_grid(file), pos);
        box.x0 = std::min(box.x0, r.x0);
        box.y0 = std::min(box.y0, r.y0);
        box.x1 = std::max(box.x1, r.x1);
        box.y1 = std::max(box.y1, r.y1);
    }
    Image scratch(box.w(), box.h(), static_cast<BitDepth>(hdr.bit_depth), hdr.has_alpha());
    fill_background_rect(scratch, 0, 0, box.w(), box.h(), anim.background_rgba);

    // Forward pass: frames 0..k-1 determine their canvas positions.
    for (uint32_t j = 0; j < frame_index; ++j) {
        const AnimFrame& frame = anim.frames[j];
        const PixelRect frame_j_rect{frame.rect_x, frame.rect_y, static_cast<uint32_t>(frame.rect_x + frame.rect_w),
                                     static_cast<uint32_t>(frame.rect_y + frame.rect_h)};
        const TileGrid grid = frame_grid(file, j);
        auto chunks = grid_chunk_map(file, grid);
        if (!chunks) return std::unexpected(chunks.error());
        FrameNeeds& need = needs[j];
        if (need.determined.empty() && !need.whole_frame_single_tile) {
            // Nothing to determine, but the disposal still applies.
            if (frame.disposal == 1) {
                const PixelRect d = intersect_rect(frame_j_rect, box);
                if (!d.empty()) {
                    fill_background_rect(scratch, d.x0 - box.x0, d.y0 - box.y0, d.w(), d.h(),
                                         anim.background_rgba);
                }
            }
            continue;
        }
        if (need.whole_frame_single_tile) {
            auto full = decode_lossless_single_tile(file, frame.tile_offset);
            if (!full) return std::unexpected(full.error());
            TileHeader header;
            auto view = tile_payload_view(file.tile_chunks[frame.tile_offset], header);
            if (!view) return std::unexpected(view.error());
            stats.tiles_decoded += 1;
            stats.tile_bytes_decoded += view->size();
            const bool over_alpha = hdr.has_alpha() && frame.blend_mode == 0;
            for (const TilePos pos : need.determined) {
                const PixelRect r = tile_pixel_rect(still_grid(file), pos);
                composite_tile_rect(scratch, *full, r.x0 - box.x0, r.y0 - box.y0, r.x0, r.y0,
                                    r.w(), r.h(), over_alpha);
            }
        } else {
            std::vector<TilePos> owned_list(need.owned.begin(), need.owned.end());
            std::vector<TilePos> cover;
            for (const RefrEntry& e : need.refs) cover.push_back(refr_target_pos(frame, ts, e));
            auto region =
                decode_tiles_region(file, grid, *chunks, owned_list, cover, stats);
            if (!region) return std::unexpected(region.error());
            // Resolve this frame's references from the running canvas.
            for (const RefrEntry& e : need.refs) {
                const TilePos target_pos = refr_target_pos(frame, ts, e);
                const PixelRect dst = tile_pixel_rect(grid, target_pos);
                const PixelRect src{static_cast<uint32_t>(e.src_tx) * ts,
                                    static_cast<uint32_t>(e.src_ty) * ts,
                                    std::min(static_cast<uint32_t>(e.src_tx) * ts + ts,
                                             hdr.width),
                                    std::min(static_cast<uint32_t>(e.src_ty) * ts + ts,
                                             hdr.height)};
                const PixelRect dst_in_region{dst.x0 - region->origin_x,
                                              dst.y0 - region->origin_y,
                                              dst.x1 - region->origin_x,
                                              dst.y1 - region->origin_y};
                copy_rect(region->image, dst_in_region.x0, dst_in_region.y0, scratch,
                          src.x0 - box.x0, src.y0 - box.y0, dst.w(), dst.h());
            }
            // Composite the determined tile rects onto the scratch.
            const bool over_alpha = hdr.has_alpha() && frame.blend_mode == 0;
            for (const TilePos pos : need.determined) {
                const PixelRect r = tile_pixel_rect(grid, pos);
                composite_tile_rect(scratch, region->image, r.x0 - box.x0, r.y0 - box.y0,
                                    r.x0 - region->origin_x, r.y0 - region->origin_y, r.w(),
                                    r.h(), over_alpha);
            }
        }
        if (frame.disposal == 1) {
            const PixelRect d = intersect_rect(frame_j_rect, box);
            if (!d.empty()) {
                fill_background_rect(scratch, d.x0 - box.x0, d.y0 - box.y0, d.w(), d.h(),
                                     anim.background_rgba);
            }
        }
    }

    // Frame k: owned tiles + references over the ROI, composited over
    // the canvas-before-k crop.
    Image output = crop_image(scratch, rect.x0 - box.x0, rect.y0 - box.y0, rect.w(), rect.h());
    if (!target_overlap.empty()) {
        if (frame_is_whole_frame_single_tile(file, frame_index)) {
            auto full = decode_lossless_single_tile(file, target.tile_offset);
            if (!full) return std::unexpected(full.error());
            TileHeader header;
            auto view = tile_payload_view(file.tile_chunks[target.tile_offset], header);
            if (!view) return std::unexpected(view.error());
            stats.tiles_decoded += 1;
            stats.tile_bytes_decoded += view->size();
            Image frame_roi = crop_image(*full, target_overlap.x0, target_overlap.y0,
                                         target_overlap.w(), target_overlap.h());
            AnimFrame shifted = target;
            shifted.rect_x = static_cast<uint16_t>(target_overlap.x0 - rect.x0);
            shifted.rect_y = static_cast<uint16_t>(target_overlap.y0 - rect.y0);
            composite_rect(output, frame_roi, shifted);
        } else {
            std::vector<TilePos> owned_list(owned_k.begin(), owned_k.end());
            std::vector<TilePos> cover;
            for (const RefrEntry& e : refs_k) cover.push_back(refr_target_pos(target, ts, e));
            auto region = decode_tiles_region(file, target_grid, *target_chunks, owned_list,
                                              cover, stats);
            if (!region) return std::unexpected(region.error());
            for (const RefrEntry& e : refs_k) {
                const TilePos target_pos = refr_target_pos(target, ts, e);
                const PixelRect dst = tile_pixel_rect(target_grid, target_pos);
                const PixelRect src{static_cast<uint32_t>(e.src_tx) * ts,
                                    static_cast<uint32_t>(e.src_ty) * ts,
                                    std::min(static_cast<uint32_t>(e.src_tx) * ts + ts,
                                             hdr.width),
                                    std::min(static_cast<uint32_t>(e.src_ty) * ts + ts,
                                             hdr.height)};
                const PixelRect dst_in_region{dst.x0 - region->origin_x,
                                              dst.y0 - region->origin_y,
                                              dst.x1 - region->origin_x,
                                              dst.y1 - region->origin_y};
                copy_rect(region->image, dst_in_region.x0, dst_in_region.y0, scratch,
                          src.x0 - box.x0, src.y0 - box.y0, dst.w(), dst.h());
            }
            Image frame_roi = crop_image(region->image, target_overlap.x0 - region->origin_x,
                                         target_overlap.y0 - region->origin_y,
                                         target_overlap.w(), target_overlap.h());
            AnimFrame shifted = target;
            shifted.rect_x = static_cast<uint16_t>(target_overlap.x0 - rect.x0);
            shifted.rect_y = static_cast<uint16_t>(target_overlap.y0 - rect.y0);
            composite_rect(output, frame_roi, shifted);
        }
    }
    return output;
}

// Shared ROI entry point: parses, clamps the rect to the canvas,
// dispatches to the still or frame path.
Result<Image> decode_roi_impl(std::span<const uint8_t> data, uint32_t x, uint32_t y, uint32_t w,
                              uint32_t h, RoiStats& stats, uint32_t frame_index) {
    auto file = parse_container(data);
    if (!file) return std::unexpected(file.error());
    const auto& hdr = file->header;
    if (w == 0 || h == 0) {
        return std::unexpected(Error{ErrorCode::InvalidParameter, "ROI rect is empty"});
    }
    if (x >= hdr.width || y >= hdr.height) {
        return std::unexpected(Error{ErrorCode::InvalidParameter, "ROI rect outside canvas"});
    }
    const PixelRect rect{x, y, std::min(x + w, hdr.width), std::min(y + h, hdr.height)};
    if (hdr.is_animated()) {
        if (frame_index >= file->animation->frame_count) {
            return std::unexpected(Error{ErrorCode::InvalidParameter, "frame index out of range"});
        }
        return decode_roi_frame(*file, frame_index, rect, stats);
    }
    if (frame_index != 0) {
        return std::unexpected(Error{ErrorCode::InvalidParameter,
                                     "frame index out of range: still image has 1 frame"});
    }
    return decode_roi_still(*file, rect, stats);
}

// Grid of a frame for list_groups / decode_group.
Result<TileGrid> grid_for_frame(const WkFile& file, uint32_t frame_index) {
    if (file.header.is_animated()) {
        if (frame_index >= file.animation->frame_count) {
            return std::unexpected(Error{ErrorCode::InvalidParameter, "frame index out of range"});
        }
        return frame_grid(file, frame_index);
    }
    if (frame_index != 0) {
        return std::unexpected(Error{ErrorCode::InvalidParameter,
                                     "frame index out of range: still image has 1 frame"});
    }
    return still_grid(file);
}

}  // namespace

Result<std::vector<GroupInfo>> list_groups(std::span<const uint8_t> data, uint32_t frame_index) {
    try {
        auto file = parse_container(data);
        if (!file) return std::unexpected(file.error());
        auto grid = grid_for_frame(*file, frame_index);
        if (!grid) return std::unexpected(grid.error());
        const auto& hdr = file->header;
        // Whole-frame single tile: one group covering the frame.
        if (hdr.is_lossless() && !hdr.is_animated() && file->tile_chunks.size() == 1) {
            TileHeader header;
            auto view = tile_payload_view(file->tile_chunks[0], header);
            if (!view) return std::unexpected(view.error());
            return std::vector<GroupInfo>{GroupInfo{0, 0, 0, 0, 0, hdr.width, hdr.height,
                                                    view->size()}};
        }
        if (hdr.is_lossless() && hdr.is_animated() &&
            frame_is_whole_frame_single_tile(*file, frame_index)) {
            const AnimFrame& frame = file->animation->frames[frame_index];
            TileHeader header;
            auto view = tile_payload_view(file->tile_chunks[frame.tile_offset], header);
            if (!view) return std::unexpected(view.error());
            return std::vector<GroupInfo>{GroupInfo{0, 0, 0, frame.rect_x, frame.rect_y,
                                                    frame.rect_w, frame.rect_h, view->size()}};
        }
        auto chunks = grid_chunk_map(*file, *grid);
        if (!chunks) return std::unexpected(chunks.error());
        const uint32_t tx0 = grid->area.x0 / grid->tile_size;
        const uint32_t ty0 = grid->area.y0 / grid->tile_size;
        const uint32_t grid_w = (grid->area.x1 - 1) / grid->tile_size - tx0 + 1;
        const uint32_t grid_h = (grid->area.y1 - 1) / grid->tile_size - ty0 + 1;
        std::vector<GroupInfo> groups;
        groups.reserve(static_cast<size_t>(grid_w) * grid_h);
        for (uint32_t gy = 0; gy < grid_h; ++gy) {
            for (uint32_t gx = 0; gx < grid_w; ++gx) {
                const TilePos pos{static_cast<uint16_t>(tx0 + gx),
                                  static_cast<uint16_t>(ty0 + gy)};
                const PixelRect r = tile_pixel_rect(*grid, pos);
                uint64_t bytes = 0;
                const auto it = chunks->find(pos);
                if (it != chunks->end()) {
                    TileHeader header;
                    auto view = tile_payload_view(file->tile_chunks[it->second], header);
                    if (!view) return std::unexpected(view.error());
                    bytes = view->size();
                }
                // Referenced positions (REFR) have no chunk: 0 bytes.
                groups.push_back(GroupInfo{gy * grid_w + gx, pos.x, pos.y, r.x0, r.y0, r.w(),
                                           r.h(), bytes});
            }
        }
        return groups;
    } catch (const std::bad_alloc&) {
        return std::unexpected(Error{ErrorCode::OutOfMemory, "out of memory while listing groups"});
    } catch (const std::exception& e) {
        return std::unexpected(Error{ErrorCode::DecodeFailed,
                                     std::string("exception while listing groups: ") + e.what()});
    } catch (...) {
        return std::unexpected(Error{ErrorCode::DecodeFailed,
                                     "unknown exception while listing groups"});
    }
}

Result<Image> decode_group(std::span<const uint8_t> data, uint32_t group_index,
                           uint32_t frame_index) {
    try {
        auto file = parse_container(data);
        if (!file) return std::unexpected(file.error());
        auto grid = grid_for_frame(*file, frame_index);
        if (!grid) return std::unexpected(grid.error());
        const uint32_t tx0 = grid->area.x0 / grid->tile_size;
        const uint32_t ty0 = grid->area.y0 / grid->tile_size;
        const uint32_t grid_w = (grid->area.x1 - 1) / grid->tile_size - tx0 + 1;
        const uint32_t grid_h = (grid->area.y1 - 1) / grid->tile_size - ty0 + 1;
        if (group_index >= grid_w * grid_h) {
            return std::unexpected(Error{ErrorCode::InvalidParameter, "group index out of range"});
        }
        const TilePos pos{static_cast<uint16_t>(tx0 + (group_index % grid_w)),
                          static_cast<uint16_t>(ty0 + (group_index / grid_w))};
        const PixelRect r = tile_pixel_rect(*grid, pos);
        RoiStats stats;
        return decode_roi_impl(data, r.x0, r.y0, r.w(), r.h(), stats, frame_index);
    } catch (const std::bad_alloc&) {
        return std::unexpected(Error{ErrorCode::OutOfMemory, "out of memory while decoding group"});
    } catch (const std::exception& e) {
        return std::unexpected(Error{ErrorCode::DecodeFailed,
                                     std::string("exception while decoding group: ") + e.what()});
    } catch (...) {
        return std::unexpected(Error{ErrorCode::DecodeFailed,
                                     "unknown exception while decoding group"});
    }
}

Result<Image> decode_roi(std::span<const uint8_t> data, uint32_t x, uint32_t y, uint32_t w,
                         uint32_t h, uint32_t frame_index) {
    RoiStats stats;
    return decode_roi_with_stats(data, x, y, w, h, stats, frame_index);
}

Result<Image> decode_roi_with_stats(std::span<const uint8_t> data, uint32_t x, uint32_t y,
                                    uint32_t w, uint32_t h, RoiStats& stats,
                                    uint32_t frame_index) {
    try {
        stats = RoiStats{};
        return decode_roi_impl(data, x, y, w, h, stats, frame_index);
    } catch (const std::bad_alloc&) {
        return std::unexpected(Error{ErrorCode::OutOfMemory, "out of memory while decoding ROI"});
    } catch (const std::exception& e) {
        return std::unexpected(Error{ErrorCode::DecodeFailed,
                                     std::string("exception while decoding ROI: ") + e.what()});
    } catch (...) {
        return std::unexpected(Error{ErrorCode::DecodeFailed,
                                     "unknown exception while decoding ROI"});
    }
}

}  // namespace wk

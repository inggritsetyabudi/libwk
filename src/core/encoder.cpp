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

#include "adaptive_chroma.h"
#include "container.h"
#include "control_field.h"
#include "textui_detect.h"
#include "colorspace.h"
#include "decoder_internal.h"
#include "lossless.h"
#include "lossy_tile_decode.h"
#include "lossy_tile_encode.h"
#include "metrics.h"
#include "threading.h"
#include <wk/wk.h>
#include <wk/wk.hpp>
#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace wk {


// Writes one V7 sparse quant-scale list: uint16 count, then
// (block_index uint16, scale_index uint8) per non-identity block, in
// raster order (strictly increasing by construction). A tile holds at
// most 1024x1024 pixels, so block indices always fit in uint16.

static Result<uint8_t> resolve_tile_size_log2(const EncoderConfig& config) {
    if (config.tile_size_log2 != 0) {
        if (config.tile_size_log2 < 6 || config.tile_size_log2 > 10) {
            return std::unexpected(Error{ErrorCode::InvalidParameter,
                "tile_size_log2 must be 0 or between 6 and 10"});
        }
        return config.tile_size_log2;
    }

    if (config.lossless) {
        // Per-tile lossless (v0.2.8): 256px tiles, each with its own
        // rANS tables. Measured 2026-11-15 (exp-h1): -7.3% vs the
        // whole-image tile on the 5 non-palette benchmark photos.
        return static_cast<uint8_t>(8);
    }

    return static_cast<uint8_t>(10);
}

// Auto-compute MaxCLL/MaxFALL from the source RGB (#hdr): PQ only, and
// only for fields the caller left unset (0). CTA-861: per pixel the max
// of R/G/B in linear light (PQ EOTF, nits); MaxCLL is the max, MaxFALL
// the mean over the frame. Manual values always win (see encode_impl).
// Alpha is ignored: luminance comes from R/G/B only.
struct PqMaxLuminance {
    uint16_t max_cll;
    uint16_t max_fall;
};

static PqMaxLuminance compute_pq_max_luminance(const Image& image) {
    const uint32_t max_code = (1u << static_cast<unsigned>(image.bit_depth())) - 1u;
    // One EOTF evaluation per code value, not per pixel: the table is
    // exact (same input gives the same output) and keeps the scan cheap
    // on large images.
    std::vector<double> lut(max_code + 1);
    for (uint32_t code = 0; code <= max_code; ++code) {
        lut[code] = apply_eotf(static_cast<double>(code) / static_cast<double>(max_code), 16);
    }
    const bool is_16bit = image.bit_depth() != BitDepth::Bits8;
    const size_t bpp = image.bytes_per_pixel();
    const uint8_t* px = image.pixels().data();
    const size_t count = static_cast<size_t>(image.width()) * image.height();
    double peak = 0.0;
    double sum = 0.0;
    for (size_t i = 0; i < count; ++i) {
        double m = 0.0;
        if (is_16bit) {
            const uint16_t* p = reinterpret_cast<const uint16_t*>(px + i * bpp);
            m = std::max(lut[p[0]], std::max(lut[p[1]], lut[p[2]]));
        } else {
            const uint8_t* p = px + i * bpp;
            m = std::max(lut[p[0]], std::max(lut[p[1]], lut[p[2]]));
        }
        peak = std::max(peak, m);
        sum += m;
    }
    const auto to_nits = [](double v) {
        return static_cast<uint16_t>(std::clamp(std::lround(v), 0L, 65535L));
    };
    return {to_nits(peak), to_nits(sum / static_cast<double>(count))};
}


// (clamp_quantized_to_stream_range lives in lossy_coeff_stream.h,
// next to coeff_symbol_offset, so the RDO can use it too.)

static std::vector<uint8_t> expand_rgb8_to_rgba8(const Image& image) {
    std::vector<uint8_t> expanded(static_cast<size_t>(image.width()) * image.height() * 4, 255);
    const auto pixels = image.pixels();
    const size_t pixel_count = static_cast<size_t>(image.width()) * image.height();
    for (size_t i = 0; i < pixel_count; ++i) {
        expanded[i * 4 + 0] = pixels[i * 3 + 0];
        expanded[i * 4 + 1] = pixels[i * 3 + 1];
        expanded[i * 4 + 2] = pixels[i * 3 + 2];
    }
    return expanded;
}

// #bitdepth: RGB16 (3 samples, 2 B each) to RGBA16, alpha = full-scale
// ((1<<bd)-1). The wide lossless path needs 4 samples per pixel.
static std::vector<uint16_t> expand_rgb16_to_rgba16(const Image& image) {
    const uint16_t maxv = static_cast<uint16_t>(
        (1u << static_cast<unsigned>(image.bit_depth())) - 1);
    const size_t pixel_count =
        static_cast<size_t>(image.width()) * image.height();
    std::vector<uint16_t> expanded(pixel_count * 4, maxv);
    const uint16_t* pixels =
        reinterpret_cast<const uint16_t*>(image.pixels().data());
    for (size_t i = 0; i < pixel_count; ++i) {
        expanded[i * 4 + 0] = pixels[i * 3 + 0];
        expanded[i * 4 + 1] = pixels[i * 3 + 1];
        expanded[i * 4 + 2] = pixels[i * 3 + 2];
    }
    return expanded;
}

// A tile is a smooth chroma ramp when its chroma spans a wide range
// (mean_deviation) yet changes only gradually (both gradients small) with
// no strong color edges. Only such tiles get the finer low-frequency
// chroma steps: on flat chroma the refinement is pure waste, and on
// textured content it costs bytes and can flip RDO modes for the worse.
// Thresholds measured against the 6 benchmark photos plus synthetic
// gradient/gray/solid tiles -- the ramp is the only tile that passes all
// five, with ~2-3x margin on each.


// One image's TILE chunks: a still's whole frame, or one animation
// frame's rectangle. tile_x0/tile_y0 are the image's origin in canvas
// tiles; the chunks carry absolute canvas coordinates, while the tile
// payloads are encoded from the image's own pixels exactly as if the
// image were a still (so a lossy animation frame decodes
// P2 (CAPCF) frozen constants (desain P2 2026-12-10): the q85 regime
// that was validated, the SSIM threshold, and the one-step drop target.
// Not configuration: changing them needs a new design + Setya's call.
constexpr float kP2BaseQuality = 85.0f;
constexpr float kP2SaturationSsimThreshold = 0.997f;
constexpr float kP2DropQuality = 75.0f;

// P2: RGB SSIM of a just-encoded tile against its source pixels, with
// the exact definition the research grid used (mean over R/G/B of the
// 8x8-window SSIM from metrics::compare_images). The tile payload is
// decoded through the real decoder path (per-tile 420 upsample, same
// YCbCr->RGB conversion as the frame decoder), so the pixels scored
// are the pixels the decoder will produce.
static Result<double> p2_tile_ssim(const Image& image,
                                   std::span<const uint8_t> compressed,
                                   uint32_t tx, uint32_t ty, uint32_t tile_size,
                                   ChromaSubsampling subsampling,
                                   uint8_t cicp_matrix, bool full_range) {
    const uint32_t width = image.width();
    const uint32_t height = image.height();
    // V11/V12 tiles take their subsampling from the header flag, so
    // the flag must match the tile's own subsampling.
    const uint8_t layer_flags = static_cast<uint8_t>(
        TILE_HAS_BASE |
        (subsampling == ChromaSubsampling::YUV420 ? TILE_CHROMA_420 : 0));
    auto decoded = decode_lossy_tile(compressed, static_cast<uint16_t>(tx),
                                     static_cast<uint16_t>(ty), tile_size,
                                     width, height, 8, subsampling,
                                     layer_flags, false, false);
    if (!decoded) return std::unexpected(decoded.error());
    const uint32_t tw = decoded->geometry.tw;
    const uint32_t th = decoded->geometry.th;
    const ChromaSubsampling decoded_subsampling = decoded->geometry.subsampling;
    std::vector<int16_t> cb_full(static_cast<size_t>(tw) * th);
    std::vector<int16_t> cr_full(static_cast<size_t>(tw) * th);
    if (decoded_subsampling == ChromaSubsampling::YUV420) {
        upsample_420(decoded->cb_plane.data(), cb_full.data(), tw, th);
        upsample_420(decoded->cr_plane.data(), cr_full.data(), tw, th);
    } else {
        cb_full = decoded->cb_plane;
        cr_full = decoded->cr_plane;
    }
    Image dec_tile(tw, th, BitDepth::Bits8, false);
    ycbcr_to_rgb(dec_tile.pixels().data(), decoded->y_plane.data(),
                 cb_full.data(), cr_full.data(), tw, th, cicp_matrix, 8,
                 full_range, false);
    Image src_tile(tw, th, BitDepth::Bits8, false);
    const uint32_t x0 = tx * tile_size;
    const uint32_t y0 = ty * tile_size;
    for (uint32_t row = 0; row < th; ++row) {
        const uint8_t* src_row = image.row(y0 + row) + static_cast<size_t>(x0) * 3;
        std::memcpy(src_tile.row(row), src_row, static_cast<size_t>(tw) * 3);
    }
    auto m = metrics::compare_images(src_tile, dec_tile, false);
    if (!m) return std::unexpected(m.error());
    return m->ssim;
}

// pixel-identically to that still). When allow_single_tile_at_origin
// is false, a single TILE at (0, 0) is rejected: the decoder reads it
// as the whole frame (SPEC 4.4), so a sub-rectangle frame must never
// produce one. When allow_palette is false (animation frames), the
// lossless whole-frame palette tile is never used: every frame owns
// exactly its rectangle's tile grid, so the container shape is uniform
// and predictable. #anim #fase9
struct FrameTiles {
    std::vector<Chunk> chunks;
    float avg_quality_score = 0.0f;  // lossy mean per-tile score; 0 when lossless
};

static Result<FrameTiles> encode_image_tiles(
    const Image& image, const EncoderConfig& config, uint8_t tile_size_log2,
    uint32_t tile_x0, uint32_t tile_y0, bool allow_single_tile_at_origin,
    bool allow_palette, EncodeStats* stats = nullptr,
    // P2 (CAPCF): false on the animation path, where the feature is
    // inert by design (frames must behave exactly as stills do today).
    bool allow_saturated_tile_drop = true) {
    const uint32_t width = image.width();
    const uint32_t height = image.height();

    if (width == 0 || height == 0) {
        return std::unexpected(Error{ErrorCode::InvalidParameter, "zero dimensions"});
    }

    // The config bit depth is the claim about the pixel data's sample
    // size (rgb_to_ycbcr reads uint16 samples above 8-bit): a
    // mismatch would read the buffer at the wrong stride, past its
    // end. The C API validates this too; the C++ entry point must
    // not trust the caller either.
    if (config.bit_depth != image.bit_depth()) {
        return std::unexpected(Error{ErrorCode::InvalidParameter,
            "config bit depth does not match image bit depth"});
    }

    const uint32_t tile_size = 1u << tile_size_log2;
    const uint32_t tiles_x = (width + tile_size - 1) / tile_size;
    const uint32_t tiles_y = (height + tile_size - 1) / tile_size;
    const bool source_has_alpha = image.has_alpha();
    const uint8_t bit_depth = static_cast<uint8_t>(config.bit_depth);

    FrameTiles out;

    if (config.lossless) {
        // #bitdepth: 10/12-bit lossless goes through the wide encoder
        // (SPEC v0.2.16 Section 3.3 item 6); the palette payload is
        // 8-bit only in v1, so no whole-image palette at 10/12-bit.
        if (bit_depth != 8 && bit_depth != 10 && bit_depth != 12) {
            return std::unexpected(Error{ErrorCode::UnsupportedFeature,
                "lossless bit depth must be 8, 10, or 12"});
        }

        std::vector<uint8_t> expanded_rgb;
        std::vector<uint16_t> expanded_rgb16;
        const uint8_t* lossless_pixels = image.pixels().data();
        if (!source_has_alpha && config.bit_depth == BitDepth::Bits8) {
            expanded_rgb = expand_rgb8_to_rgba8(image);
            lossless_pixels = expanded_rgb.data();
        }
        if (!source_has_alpha && config.bit_depth != BitDepth::Bits8) {
            expanded_rgb16 = expand_rgb16_to_rgba16(image);
            lossless_pixels =
                reinterpret_cast<const uint8_t*>(expanded_rgb16.data());
        }

        // Per-tile lossless (v0.2.8): the predictor path is split into
        // tiles, each encoded independently via lossless_encode (which
        // picks palette-vs-predictor per tile, so a tile that fits a
        // palette uses it). The whole-image palette is compared
        // against the per-tile total instead: a palette image keeps
        // its single whole-image tile when that is smaller.
        // Per-tile container overhead: 9 B chunk framing + 9 B tile
        // header per TILE chunk; counted in the comparison so the
        // choice is by true file size.
        constexpr size_t kPerTileOverhead = 18;

        // #bitdepth: the palette payload is 8-bit only in v1 (SPEC
        // 3.3 item 8), so no whole-image palette at 10/12-bit; the
        // per-tile predictor path always wins there.
        std::optional<std::vector<uint8_t>> palette_payload;
        if (bit_depth == 8) {
            palette_payload =
                lossless_encode_palette(lossless_pixels, width, height);
        }

        std::vector<std::vector<uint8_t>> tile_payloads;
        tile_payloads.reserve(static_cast<size_t>(tiles_x) * tiles_y);
        size_t per_tile_total = 0;
        // #bitdepth: 4 B/px at 8-bit, 8 B/px at 10/12-bit (uint16
        // samples, 4 per pixel).
        const size_t lossless_bpp = bit_depth == 8 ? 4 : 8;
        for (uint32_t ty = 0; ty < tiles_y; ++ty) {
            for (uint32_t tx = 0; tx < tiles_x; ++tx) {
                const uint32_t tw = std::min(tile_size, width - tx * tile_size);
                const uint32_t th = std::min(tile_size, height - ty * tile_size);
                std::vector<uint8_t> tile_rgba(
                    static_cast<size_t>(tw) * th * lossless_bpp);
                for (uint32_t y = 0; y < th; ++y) {
                    std::memcpy(tile_rgba.data() + static_cast<size_t>(y) * tw * lossless_bpp,
                                lossless_pixels +
                                    (static_cast<size_t>(ty * tile_size + y) * width +
                                     tx * tile_size) * lossless_bpp,
                                static_cast<size_t>(tw) * lossless_bpp);
                }
                auto encoded_tile = lossless_encode(tile_rgba.data(), tw, th,
                                                    bit_depth);
                if (!encoded_tile) return std::unexpected(encoded_tile.error());
                per_tile_total += encoded_tile->size() + kPerTileOverhead;
                tile_payloads.push_back(std::move(*encoded_tile));
            }
        }

        // The palette wins ties (same rule as the whole-image choice
        // before 0.2.8). A palette payload is flags(1) + pred_mode(1)
        // + inner payload, in one tile. A palette tile lands at the
        // frame's origin tile: when that is the canvas (0, 0) and the
        // rectangle is not the full canvas, the decoder reads the
        // single tile as the whole frame (SPEC 4.4), so the palette
        // form is not usable there -- per-tile wins by default.
        // Animation frames never use the palette form at all (see
        // encode_image_tiles): their tile grid is always explicit.
        const bool use_palette =
            allow_palette && palette_payload.has_value() &&
            (palette_payload->size() + 2 + kPerTileOverhead) <= per_tile_total &&
            (allow_single_tile_at_origin || tile_x0 != 0 || tile_y0 != 0);

        if (use_palette) {
            Chunk tile_chunk;
            std::memcpy(tile_chunk.type, CHUNK_TILE, 4);

            TileHeader th;
            th.tile_x = static_cast<uint16_t>(tile_x0);
            th.tile_y = static_cast<uint16_t>(tile_y0);
            th.layer_flags = TILE_HAS_BASE;
            th.compressed_size =
                static_cast<uint32_t>(palette_payload->size() + 2);

            ByteWriter tw;
            auto th_data = serialize_tile_header(th);
            tw.write_bytes(th_data);
            tw.write_u8(kLosslessTransformFlagPalette);
            // The predictor mode is ignored on the palette path; SELECT
            // is a valid value that keeps the byte well-formed.
            tw.write_u8(static_cast<uint8_t>(LosslessPred::SELECT));
            tw.write_bytes(*palette_payload);
            tile_chunk.payload = tw.finish();

            out.chunks.push_back(std::move(tile_chunk));
        } else {
            size_t tile_index = 0;
            for (uint32_t ty = 0; ty < tiles_y; ++ty) {
                for (uint32_t tx = 0; tx < tiles_x; ++tx) {
                    Chunk tile_chunk;
                    std::memcpy(tile_chunk.type, CHUNK_TILE, 4);

                    TileHeader th;
                    th.tile_x = static_cast<uint16_t>(tx + tile_x0);
                    th.tile_y = static_cast<uint16_t>(ty + tile_y0);
                    th.layer_flags = TILE_HAS_BASE;
                    th.compressed_size = static_cast<uint32_t>(
                        tile_payloads[tile_index].size());

                    ByteWriter tw;
                    auto th_data = serialize_tile_header(th);
                    tw.write_bytes(th_data);
                    tw.write_bytes(tile_payloads[tile_index]);
                    tile_chunk.payload = tw.finish();

                    out.chunks.push_back(std::move(tile_chunk));
                    ++tile_index;
                }
            }
        }

        // SPEC Section 4.4: one TILE at (0, 0) is always read as the
        // whole frame, so a sub-rectangle frame must never produce
        // exactly that (a single-tile rectangle at the origin).
        if (!allow_single_tile_at_origin && out.chunks.size() == 1 &&
            tile_x0 == 0 && tile_y0 == 0) {
            return std::unexpected(Error{ErrorCode::InvalidParameter,
                "lossless single-tile sub-rectangle frame at (0, 0) would be read as the whole frame"});
        }
    } else {
        size_t pixel_count = static_cast<size_t>(width) * height;

        // P2 (CAPCF): active only at q85, 8-bit, lossy, with the flag
        // on (and never on the animation path). Any other regime is
        // inert: the encoder below behaves exactly as before.
        const bool p2_active = allow_saturated_tile_drop &&
                               config.use_saturated_tile_drop &&
                               config.quality == kP2BaseQuality &&
                               bit_depth == 8;
        std::vector<int16_t> y_plane(pixel_count);
        std::vector<int16_t> cb_plane_full(pixel_count);
        std::vector<int16_t> cr_plane_full(pixel_count);

        rgb_to_ycbcr(y_plane.data(), cb_plane_full.data(), cr_plane_full.data(),
                      image.pixels().data(), width, height,
                      config.cicp.matrix, bit_depth, config.cicp.full_range,
                      source_has_alpha);

        // Full-resolution chroma for the control-field classification:
        // the tile planes handed to encode_lossy_tile below are at the
        // tile's subsampling resolution (half-res for a 420 tile), but
        // the classifier was measured on full-res chroma. Saved here,
        // before the moves below: the buffers move into cb_plane /
        // cr_plane (444 case) or stay put (420 case), but the
        // allocation outlives the tile futures either way.
        const int16_t* classify_cb_plane = cb_plane_full.data();
        const int16_t* classify_cr_plane = cr_plane_full.data();

        std::vector<int16_t> cb_plane;
        std::vector<int16_t> cr_plane;
        std::vector<int16_t> alpha_plane;
        if (source_has_alpha) {
            alpha_plane.resize(pixel_count);
            if (bit_depth == 8) {
                const auto pixels = image.pixels();
                for (size_t i = 0; i < pixel_count; ++i) {
                    alpha_plane[i] = pixels[i * 4 + 3];
                }
            } else {
                const uint16_t* pixels = reinterpret_cast<const uint16_t*>(image.pixels().data());
                for (size_t i = 0; i < pixel_count; ++i) {
                    alpha_plane[i] = static_cast<int16_t>(pixels[i * 4 + 3]);
                }
            }
        }

        // YUV420 is undecodable when the first tile is 8x8 or smaller:
        // the decoder infers subsampling from the first tile's chroma
        // block counts, and at <=8px the 4:4:4 and 4:2:0 counts coincide,
        // so it defaults to 4:4:4 and decodes the chroma wrong. FHDR
        // carries no subsampling field, so for tiny images fall back to
        // 4:4:4 instead of writing a file no decoder can read correctly.
        // Normal-size images are unaffected.
        const bool use_yuv420 =
            config.subsampling == Subsampling::YUV420 && (width > 8 || height > 8);

        // Adaptive subsampling applies only when the image is not
        // already image-wide 420 (then every tile is 420 by definition).
        const bool use_adaptive_chroma =
            config.adaptive_chroma_subsampling && config.subsampling == Subsampling::YUV444;

        // The 420 planes are built image-wide (identical to the
        // image-wide 420 path) so a 420 tile's chroma matches what
        // --yuv420 would have written for that region.
        std::vector<int16_t> cb_plane_420, cr_plane_420;
        if (use_yuv420 || use_adaptive_chroma) {
            const uint32_t chroma_w = (width + 1) / 2;
            const uint32_t chroma_h = (height + 1) / 2;
            cb_plane_420.resize(chroma_w * chroma_h);
            cr_plane_420.resize(chroma_w * chroma_h);
            subsample_420(cb_plane_full.data(), cb_plane_420.data(), width, height);
            subsample_420(cr_plane_full.data(), cr_plane_420.data(), width, height);
        }

        if (use_yuv420) {
            cb_plane = std::move(cb_plane_420);
            cr_plane = std::move(cr_plane_420);
        } else {
            cb_plane = std::move(cb_plane_full);
            cr_plane = std::move(cr_plane_full);
        }

        uint32_t num_tx = tiles_x;
        uint32_t num_ty = tiles_y;

        // Skin false-positive pre-pass (#skin-fp): the W+C3 rule needs
        // the Skin components of the whole frame, so the frame is
        // classified once here and a per-block drop mask is handed to
        // the tiles. The mask only refines which Skin blocks get the
        // 0.5 scale; the per-tile field stays the authority for what
        // counts as Skin. Runs only when the flag is on.
        std::vector<uint8_t> skin_drop_mask;
        if (config.use_control_field) {
            const std::vector<BlockControl> frame_field = analyze_control_field(
                y_plane.data(), width, height,
                classify_cb_plane, classify_cr_plane, bit_depth);
            skin_drop_mask = skin_false_positive_mask(
                frame_field, (width + 7) / 8, (height + 7) / 8);
        }

        ThreadPool pool(config.threads);
        std::vector<std::future<Result<TileEncodeResult>>> futures;

        for (uint32_t ty = 0; ty < num_ty; ty++) {
            for (uint32_t tx = 0; tx < num_tx; tx++) {
                auto future = pool.submit([&, tx, ty]() {
                    // Stats are collected only when the caller asked for
                    // them; otherwise encode_lossy_tile skips the work.
                    TileStats tile_stats{};
                    TileStats* tile_stats_ptr = (stats != nullptr) ? &tile_stats : nullptr;
                    ChromaSubsampling tile_subsampling =
                        use_yuv420 ? ChromaSubsampling::YUV420 : ChromaSubsampling::YUV444;
                    const int16_t* tile_cb = cb_plane.data();
                    const int16_t* tile_cr = cr_plane.data();
                    if (use_adaptive_chroma) {
                        // Per-tile decision from the source chroma
                        // (cb_plane is full-resolution here, since the
                        // image is not image-wide 420). The thresholds
                        // are calibrated in 8-bit code values, but the
                        // Laplacian stats grow with the code-value
                        // range, so the thresholds scale with it (x4
                        // at 10-bit, x16 at 12-bit) — measured slice
                        // 0: unscaled thresholds waste 171,943 B
                        // (10.9%) on the corpus by keeping 444 where
                        // the oracle says 420.
                        const double thr_scale = static_cast<double>(
                            1 << std::max(0, static_cast<int>(bit_depth) - 8));
                        const uint32_t x0 = tx * tile_size;
                        const uint32_t y0 = ty * tile_size;
                        const uint32_t tw = std::min(tile_size, width - x0);
                        const uint32_t th = std::min(tile_size, height - y0);
                        tile_subsampling = should_subsample_chroma_420(
                            cb_plane.data(), cr_plane.data(), width, height,
                            x0, y0, tw, th,
                            static_cast<double>(config.adaptive_chroma_laplacian_threshold) * thr_scale,
                            static_cast<double>(config.adaptive_chroma_lap_p999_threshold) * thr_scale,
                            static_cast<double>(config.adaptive_chroma_lap_sat_p999_threshold) * thr_scale,
                            bit_depth,
                            // Fractions: no thr_scale (dimensionless).
                            static_cast<double>(config.adaptive_chroma_lap_frac_gt2_threshold),
                            static_cast<double>(config.adaptive_chroma_dct_band_threshold))
                            ? ChromaSubsampling::YUV420 : ChromaSubsampling::YUV444;
                        if (tile_subsampling == ChromaSubsampling::YUV420) {
                            tile_cb = cb_plane_420.data();
                            tile_cr = cr_plane_420.data();
                        }
                    }
                    auto encode_tile = [&](bool use_haar, float quality,
                                           TileStats* tile_stats) {
                        return encode_lossy_tile(
                            y_plane.data(), tile_cb, tile_cr,
                            classify_cb_plane, classify_cr_plane,
                            alpha_plane.empty() ? nullptr : alpha_plane.data(),
                            width, height, tx, ty, tile_size,
                            quality, bit_depth,
                            source_has_alpha,
                            tile_subsampling,
                            config.use_control_field,
                            config.use_cclm,
                            use_adaptive_chroma,
                            tile_stats,
                            skin_drop_mask.empty() ? nullptr : skin_drop_mask.data(),
                            use_haar);
                    };
                    // One encode at the given base quality, with the
                    // normal Haar trial: exactly what a standalone
                    // encode at that quality does for this tile.
                    auto encode_once = [&](float quality, TileStats* tile_stats_ptr)
                        -> Result<TileEncodeResult> {
                        auto dct_result = encode_tile(false, quality, tile_stats_ptr);
                        if (!dct_result) return dct_result;
                        // #haar: a TextUI tile at 8-bit is also encoded
                        // with the Haar transform and the smaller whole
                        // tile wins (winning-only, like the V12/V13
                        // promotion inside encode_lossy_tile). Photos
                        // never reach here: the I90 fraction of a photo
                        // tile is ~0, so their bytes are untouched.
                        const uint32_t haar_x0 = tx * tile_size;
                        const uint32_t haar_y0 = ty * tile_size;
                        const uint32_t haar_tw = std::min(tile_size, width - haar_x0);
                        const uint32_t haar_th = std::min(tile_size, height - haar_y0);
                        if (bit_depth == 8 &&
                            tile_is_textui(y_plane.data(), classify_cb_plane, classify_cr_plane,
                                           width, height, haar_x0, haar_y0, haar_tw, haar_th)) {
                            TileStats haar_stats{};
                            TileStats* haar_stats_ptr = (stats != nullptr) ? &haar_stats : nullptr;
                            auto haar_result = encode_tile(true, quality, haar_stats_ptr);
                            if (!haar_result) return haar_result;
                            if (haar_result->compressed.size() < dct_result->compressed.size()) {
                                return haar_result;
                            }
                        }
                        return dct_result;
                    };
                    auto first_result = encode_once(config.quality, tile_stats_ptr);
                    if (!first_result) return first_result;
                    // P2 two-pass: a saturated tile (q85 SSIM vs
                    // source >= 0.997) is re-encoded at q75, the only
                    // change being the base quality. Tiles with alpha
                    // never drop: RGB SSIM cannot see alpha quality.
                    if (p2_active && !source_has_alpha) {
                        auto ssim = p2_tile_ssim(image, first_result->compressed,
                                                 tx, ty, tile_size,
                                                 first_result->subsampling,
                                                 config.cicp.matrix,
                                                 config.cicp.full_range);
                        if (!ssim) {
                            return Result<TileEncodeResult>(
                                std::unexpected(ssim.error()));
                        }
                        if (*ssim >= kP2SaturationSsimThreshold) {
                            TileStats drop_stats{};
                            TileStats* drop_stats_ptr = (stats != nullptr) ? &drop_stats : nullptr;
                            auto drop_result = encode_once(kP2DropQuality, drop_stats_ptr);
                            if (!drop_result) return drop_result;
                            drop_result->stats.p2_dropped = true;
                            return drop_result;
                        }
                    }
                    return first_result;
                });
                futures.push_back(std::move(future));
            }
        }

        float total_score = 0;
        int tile_count = 0;

        for (auto& future : futures) {
            auto result = future.get();
            if (!result) return std::unexpected(result.error());

            if (stats != nullptr) {
                stats->tiles.push_back(result->stats);
            }

            Chunk tile_chunk;
            std::memcpy(tile_chunk.type, CHUNK_TILE, 4);

            TileHeader th;
            th.tile_x = static_cast<uint16_t>(result->tile_x + tile_x0);
            th.tile_y = static_cast<uint16_t>(result->tile_y + tile_y0);
            th.layer_flags = static_cast<uint8_t>(
                TILE_HAS_BASE | (source_has_alpha ? TILE_HAS_ALPHA : 0) |
                (((result->is_v11 || result->is_v12 || result->is_v13 || result->is_v14 ||
                   result->is_v15) &&
                  result->subsampling == ChromaSubsampling::YUV420)
                     ? TILE_CHROMA_420
                     : 0));
            th.compressed_size = static_cast<uint32_t>(result->compressed.size());

            ByteWriter tw;
            auto th_data = serialize_tile_header(th);
            tw.write_bytes(th_data);
            tw.write_bytes(result->compressed);
            tile_chunk.payload = tw.finish();

            out.chunks.push_back(std::move(tile_chunk));
            total_score += result->quality_score;
            tile_count++;
        }

        if (tile_count > 0) {
            out.avg_quality_score = total_score / tile_count;
        }
    }

    return out;
}

Result<std::vector<uint8_t>> encode_impl(const Image& image, const EncoderConfig& config,
                                         EncodeStats* stats = nullptr) {
    uint32_t width = image.width();
    uint32_t height = image.height();

    if (width == 0 || height == 0) {
        return std::unexpected(Error{ErrorCode::InvalidParameter, "zero dimensions"});
    }

    // The config bit depth is the claim about the pixel data's sample
    // size (rgb_to_ycbcr reads uint16 samples above 8-bit): a
    // mismatch would read the buffer at the wrong stride, past its
    // end. The C API validates this too; the C++ entry point must
    // not trust the caller either.
    if (config.bit_depth != image.bit_depth()) {
        return std::unexpected(Error{ErrorCode::InvalidParameter,
            "config bit depth does not match image bit depth"});
    }

    // The decoder rejects CICP values the converter does not implement
    // (see parse_fhdr), so the encoder must not produce them either.
    if (config.cicp.matrix != 1 && config.cicp.matrix != 5 && config.cicp.matrix != 6 && config.cicp.matrix != 9) {
        return std::unexpected(Error{ErrorCode::InvalidParameter, "unknown CICP matrix coefficient"});
    }
    if (config.cicp.transfer != 1 && config.cicp.transfer != 13 && config.cicp.transfer != 16 && config.cicp.transfer != 18) {
        return std::unexpected(Error{ErrorCode::InvalidParameter, "unknown CICP transfer characteristic"});
    }
    // Same rule as the decoder (see parse_fhdr): primaries with no
    // ITU-T H.273 Table 2 entry must fail here, not produce a file
    // the decoder rejects.
    if (!cicp_primaries_is_defined(config.cicp.primaries)) {
        return std::unexpected(Error{ErrorCode::InvalidParameter, "unknown CICP primaries (no H.273 Table 2 entry)"});
    }

    // Auto-compute MaxCLL/MaxFALL (#hdr): PQ only, and only for fields
    // left unset (0). Manual values always win, per field.
    uint16_t max_cll = config.max_cll;
    uint16_t max_fall = config.max_fall;
    if (config.cicp.transfer == 16 && (max_cll == 0 || max_fall == 0)) {
        const PqMaxLuminance computed = compute_pq_max_luminance(image);
        if (max_cll == 0) max_cll = computed.max_cll;
        if (max_fall == 0) max_fall = computed.max_fall;
    }

    auto tile_size_log2 = resolve_tile_size_log2(config);
    if (!tile_size_log2) {
        return std::unexpected(tile_size_log2.error());
    }

    const bool source_has_alpha = image.has_alpha();

    FrameHeader fhdr;
    fhdr.width = width;
    fhdr.height = height;
    fhdr.bit_depth = static_cast<uint8_t>(config.bit_depth);
    fhdr.cicp_primaries = config.cicp.primaries;
    fhdr.cicp_transfer = config.cicp.transfer;
    fhdr.cicp_matrix = config.cicp.matrix;
    fhdr.max_cll = max_cll;
    fhdr.max_fall = max_fall;
    fhdr.tile_size_log2 = *tile_size_log2;

    fhdr.flags = 0;
    if (config.lossless) fhdr.flags |= wk::FHDR_FLAG_LOSSLESS;
    if (source_has_alpha) fhdr.flags |= wk::FHDR_FLAG_ALPHA;
    if (fhdr.hdr_flag_expected()) fhdr.flags |= wk::FHDR_FLAG_HDR;
    if (config.cicp.full_range) fhdr.flags |= wk::FHDR_FLAG_FULL_RANGE;
    // #meta: parse_container requires the HAS_C2PA flag to match
    // PROV chunk presence, so set it here when a manifest is given.
    if (!config.c2pa_manifest.empty()) fhdr.flags |= wk::FHDR_FLAG_HAS_C2PA;
    fhdr.flags |= FHDR_FLAG_TILED;
    // #g1: every file declares its groups (SPEC Section 11).
    fhdr.flags |= wk::FHDR_FLAG_HAS_GROUPS;

    WkFile file;
    file.header = fhdr;
    file.icc_profile = config.icc_profile;
    file.c2pa_manifest = config.c2pa_manifest;

    auto frame_tiles = encode_image_tiles(image, config, *tile_size_log2, 0, 0,
                                          /*allow_single_tile_at_origin=*/true,
                                          /*allow_palette=*/true, stats);
    if (!frame_tiles) return std::unexpected(frame_tiles.error());
    file.tile_chunks = std::move(frame_tiles->chunks);

    // Uniform 1x1 groups — one group per tile, the G0 contract in
    // format form. The decoder validates any uniform size; only
    // the encoder default is 1x1.
    GroupMap groups;
    groups.sections.push_back(GroupSection{1, 1});
    file.groups = std::move(groups);

    if (!config.lossless && config.write_quality_score) {
        meta::MetaBlock meta;
        meta.set(meta::Namespace::Rating, meta::rating::QUALITY_SCORE,
                 frame_tiles->avg_quality_score);
        file.metadata = std::move(meta);
        file.header.flags |= wk::FHDR_FLAG_HAS_WKMETA;
    }

    return write_container(file);
}

// Public API boundary: see the decode/get_info wrappers in decoder.cpp.
// Allocation failure must surface as a Result error, never escape.
Result<std::vector<uint8_t>> encode(const Image& image, const EncoderConfig& config) {
    try {
        return encode_impl(image, config);
    } catch (const std::bad_alloc&) {
        return std::unexpected(Error{ErrorCode::OutOfMemory, "out of memory while encoding"});
    } catch (const std::exception& e) {
        return std::unexpected(Error{ErrorCode::EncodeFailed, std::string("exception while encoding: ") + e.what()});
    } catch (...) {
        return std::unexpected(Error{ErrorCode::EncodeFailed, "unknown exception while encoding"});
    }
}

Result<std::vector<uint8_t>> encode_with_stats(const Image& image, const EncoderConfig& config,
                                               EncodeStats& stats) {
    try {
        stats.tiles.clear();
        return encode_impl(image, config, &stats);
    } catch (const std::bad_alloc&) {
        return std::unexpected(Error{ErrorCode::OutOfMemory, "out of memory while encoding"});
    } catch (const std::exception& e) {
        return std::unexpected(Error{ErrorCode::EncodeFailed, std::string("exception while encoding: ") + e.what()});
    } catch (...) {
        return std::unexpected(Error{ErrorCode::EncodeFailed, "unknown exception while encoding"});
    }
}

// Animation encoder (Fase 9 Slice 3, SPEC Section 4): frame 0 defines
// the canvas; later frames may be sub-rectangles. v1 has no
// inter-frame reference: every frame's tiles are encoded
// independently by encode_image_tiles, exactly as if the frame's
// rectangle were a still. The container is one FHDR (ANIMATED flag)
// Inter-frame tile reuse decision (SPEC Section 4.5, canvas
// definition): a frame tile may be replaced by a REFR entry pointing
// at a canvas tile position whose RGBA pixels are bit-identical to
// the frame tile's RECONSTRUCTED pixels — never the source pixels
// (on lossy the quantisation error makes source pixels almost never
// match the canvas, which holds reconstructions; matching sources
// would also change PSNR against the v1 baseline, while matching
// reconstructions is bit-exact by construction). Same position first,
// then the other canvas positions in row-major order. Returned in
// ascending tile_index order. #anim #refr #fase9
[[nodiscard]] static std::vector<RefrEntry> decide_frame_refs(
    const Image& recon, const Image& canvas_before, const AnimFrame& frame,
    uint32_t canvas_w, uint32_t canvas_h, uint32_t tile_size) {
    const uint32_t tx0 = frame.rect_x / tile_size;
    const uint32_t ty0 = frame.rect_y / tile_size;
    const uint32_t tx1 = (static_cast<uint32_t>(frame.rect_x) + frame.rect_w - 1) / tile_size;
    const uint32_t ty1 = (static_cast<uint32_t>(frame.rect_y) + frame.rect_h - 1) / tile_size;
    const uint32_t rect_tiles_x = tx1 - tx0 + 1;
    const uint32_t canvas_tiles_x = (canvas_w + tile_size - 1) / tile_size;
    const uint32_t canvas_tiles_y = (canvas_h + tile_size - 1) / tile_size;
    const size_t bpp = recon.bytes_per_pixel();
    std::vector<RefrEntry> refs;
    for (uint32_t ty = ty0; ty <= ty1; ++ty) {
        for (uint32_t tx = tx0; tx <= tx1; ++tx) {
            const uint32_t tile_index = (ty - ty0) * rect_tiles_x + (tx - tx0);
            // A REFR entry carries tile_index as u16: a grid past
            // 65,535 tiles cannot address its tail, so those tiles
            // simply stay owned.
            if (tile_index > 0xFFFFu) continue;
            const uint32_t tw = std::min(tile_size, static_cast<uint32_t>(frame.rect_x) +
                                                         frame.rect_w - tx * tile_size);
            const uint32_t th = std::min(tile_size, static_cast<uint32_t>(frame.rect_y) +
                                                         frame.rect_h - ty * tile_size);
            const auto matches = [&](uint32_t sx, uint32_t sy) {
                if (std::min(tile_size, canvas_w - sx * tile_size) != tw ||
                    std::min(tile_size, canvas_h - sy * tile_size) != th) {
                    return false;
                }
                for (uint32_t y = 0; y < th; ++y) {
                    const uint8_t* a = recon.row((ty - ty0) * tile_size + y) +
                                       static_cast<size_t>((tx - tx0) * tile_size) * bpp;
                    const uint8_t* b = canvas_before.row(sy * tile_size + y) +
                                       static_cast<size_t>(sx * tile_size) * bpp;
                    if (std::memcmp(a, b, static_cast<size_t>(tw) * bpp) != 0) return false;
                }
                return true;
            };
            if (matches(tx, ty)) {
                refs.push_back(RefrEntry{static_cast<uint16_t>(tile_index),
                                         static_cast<uint16_t>(tx),
                                         static_cast<uint16_t>(ty)});
                continue;
            }
            bool found = false;
            for (uint32_t sy = 0; sy < canvas_tiles_y && !found; ++sy) {
                for (uint32_t sx = 0; sx < canvas_tiles_x && !found; ++sx) {
                    if (sx == tx && sy == ty) continue;
                    if (matches(sx, sy)) {
                        refs.push_back(RefrEntry{static_cast<uint16_t>(tile_index),
                                                 static_cast<uint16_t>(sx),
                                                 static_cast<uint16_t>(sy)});
                        found = true;
                    }
                }
            }
        }
    }
    return refs;
}

// + one ANIM chunk + the frames' TILE chunks in order, so tile_offset
// is the running TILE-chunk index. No META chunk: the still's
// quality-score META is a per-still mean, which has no defined
// meaning across frames. #anim #fase9
Result<std::vector<uint8_t>> encode_animation_at_tile_size(const EncoderConfig& config,
                                                           uint8_t tile_size_log2) {
    const auto& frames = config.animation.frames;
    if (frames.empty()) {
        return std::unexpected(Error{ErrorCode::InvalidParameter,
            "animation has no frames"});
    }
    if (tile_size_log2 < 6 || tile_size_log2 > 10) {
        return std::unexpected(Error{ErrorCode::InvalidParameter,
            "tile size must be 64..1024 px (log2 6..10)"});
    }

    // The decoder rejects CICP values the converter does not implement
    // (see parse_fhdr), so the encoder must not produce them either.
    if (config.cicp.matrix != 1 && config.cicp.matrix != 5 && config.cicp.matrix != 6 && config.cicp.matrix != 9) {
        return std::unexpected(Error{ErrorCode::InvalidParameter, "unknown CICP matrix coefficient"});
    }
    if (config.cicp.transfer != 1 && config.cicp.transfer != 13 && config.cicp.transfer != 16 && config.cicp.transfer != 18) {
        return std::unexpected(Error{ErrorCode::InvalidParameter, "unknown CICP transfer characteristic"});
    }
    if (!cicp_primaries_is_defined(config.cicp.primaries)) {
        return std::unexpected(Error{ErrorCode::InvalidParameter, "unknown CICP primaries (no H.273 Table 2 entry)"});
    }

    const Image& canvas_image = frames[0].image;
    const uint32_t canvas_w = canvas_image.width();
    const uint32_t canvas_h = canvas_image.height();
    if (canvas_w == 0 || canvas_h == 0) {
        return std::unexpected(Error{ErrorCode::InvalidParameter, "zero dimensions"});
    }
    if (canvas_w > 65535 || canvas_h > 65535) {
        return std::unexpected(Error{ErrorCode::InvalidParameter,
            "animation canvas exceeds 65535 px per side"});
    }
    // Frame 0 defines the canvas and must sit at the origin (v1 rule:
    // the canvas has no other origin to come from).
    if (frames[0].rect_x != 0 || frames[0].rect_y != 0) {
        return std::unexpected(Error{ErrorCode::InvalidParameter,
            "frame 0 must sit at the origin"});
    }

    // All frames share the canvas bit depth and alpha: the container
    // carries one bit depth and one alpha flag, and the decoder
    // composites every frame onto the same canvas. A mismatch would
    // silently drop a frame's alpha or misread its samples.
    for (size_t k = 0; k < frames.size(); ++k) {
        const Image& image = frames[k].image;
        if (image.bit_depth() != config.bit_depth) {
            return std::unexpected(Error{ErrorCode::InvalidParameter,
                "config bit depth does not match frame bit depth"});
        }
        if (image.has_alpha() != canvas_image.has_alpha()) {
            return std::unexpected(Error{ErrorCode::InvalidParameter,
                "all animation frames must share the canvas alpha"});
        }
        if (image.width() > 65535 || image.height() > 65535) {
            return std::unexpected(Error{ErrorCode::InvalidParameter,
                "animation frame rect exceeds 65535 px per side"});
        }
    }

    // Auto-compute MaxCLL/MaxFALL (#hdr) from the canvas (frame 0):
    // PQ only, and only for fields left unset (0). Manual values
    // always win, per field.
    uint16_t max_cll = config.max_cll;
    uint16_t max_fall = config.max_fall;
    if (config.cicp.transfer == 16 && (max_cll == 0 || max_fall == 0)) {
        const PqMaxLuminance computed = compute_pq_max_luminance(canvas_image);
        if (max_cll == 0) max_cll = computed.max_cll;
        if (max_fall == 0) max_fall = computed.max_fall;
    }

    const uint32_t tile_size = 1u << tile_size_log2;

    FrameHeader fhdr;
    fhdr.width = canvas_w;
    fhdr.height = canvas_h;
    fhdr.bit_depth = static_cast<uint8_t>(config.bit_depth);
    fhdr.cicp_primaries = config.cicp.primaries;
    fhdr.cicp_transfer = config.cicp.transfer;
    fhdr.cicp_matrix = config.cicp.matrix;
    fhdr.max_cll = max_cll;
    fhdr.max_fall = max_fall;
    fhdr.tile_size_log2 = tile_size_log2;

    fhdr.flags = 0;
    if (config.lossless) fhdr.flags |= wk::FHDR_FLAG_LOSSLESS;
    if (canvas_image.has_alpha()) fhdr.flags |= wk::FHDR_FLAG_ALPHA;
    if (fhdr.hdr_flag_expected()) fhdr.flags |= wk::FHDR_FLAG_HDR;
    if (config.cicp.full_range) fhdr.flags |= wk::FHDR_FLAG_FULL_RANGE;
    if (!config.c2pa_manifest.empty()) fhdr.flags |= wk::FHDR_FLAG_HAS_C2PA;
    fhdr.flags |= FHDR_FLAG_TILED;
    fhdr.flags |= wk::FHDR_FLAG_ANIMATED;
    // #g1: every file declares its groups (SPEC Section 11).
    fhdr.flags |= wk::FHDR_FLAG_HAS_GROUPS;

    WkFile file;
    file.header = fhdr;
    file.icc_profile = config.icc_profile;
    file.c2pa_manifest = config.c2pa_manifest;

    AnimHeader anim;
    anim.frame_count = static_cast<uint32_t>(frames.size());
    anim.loop_count = config.animation.loop_count;
    anim.background_rgba = config.animation.background_rgba;

    // One 1x1 group section per frame (SPEC Section 11); see the
    // still path for why the default is 1x1.
    GroupMap groups;
    groups.sections.resize(frames.size(), GroupSection{1, 1});
    file.groups = std::move(groups);

    // The closed-loop simulation below (animation_canvas_before +
    // decode_frame_pixels) reads file.animation and file.refr, so both
    // are kept in step with the loop: frame k is visible as soon as
    // its chunks are appended, and its references as soon as they are
    // decided. RefrMap starts all-empty; at the end it is dropped
    // entirely when no frame reused anything, keeping the file
    // byte-identical to the Slice 3 (v1) form.
    RefrMap refr;
    refr.frames.resize(frames.size());
    file.animation = anim;
    file.refr = refr;

    for (size_t k = 0; k < frames.size(); ++k) {
        const AnimFrameInput& input = frames[k];
        const Image& image = input.image;
        const uint32_t rect_x = input.rect_x;
        const uint32_t rect_y = input.rect_y;
        const uint32_t rect_w = image.width();
        const uint32_t rect_h = image.height();

        if (input.blend_mode > 1) {
            return std::unexpected(Error{ErrorCode::InvalidParameter,
                "blend_mode must be 0 (OVER) or 1 (SOURCE)"});
        }
        if (input.disposal > 1) {
            return std::unexpected(Error{ErrorCode::InvalidParameter,
                "disposal must be 0 (keep) or 1 (restore-bg)"});
        }
        // Mirror the decoder's rectangle rules (SPEC 4.2) so the
        // encoder never writes a file its own decoder rejects.
        if (rect_w == 0 || rect_h == 0) {
            return std::unexpected(Error{ErrorCode::InvalidParameter,
                "animation frame rect must be non-empty"});
        }
        if (rect_x + rect_w > canvas_w || rect_y + rect_h > canvas_h) {
            return std::unexpected(Error{ErrorCode::InvalidParameter,
                "animation frame rect outside canvas"});
        }
        if (rect_x % tile_size != 0 || rect_y % tile_size != 0) {
            return std::unexpected(Error{ErrorCode::InvalidParameter,
                "animation frame rect must be tile-aligned"});
        }
        if (rect_x + rect_w < canvas_w && rect_w % tile_size != 0) {
            return std::unexpected(Error{ErrorCode::InvalidParameter,
                "animation frame rect width must be tile-aligned"});
        }
        if (rect_y + rect_h < canvas_h && rect_h % tile_size != 0) {
            return std::unexpected(Error{ErrorCode::InvalidParameter,
                "animation frame rect height must be tile-aligned"});
        }

        const bool is_full_canvas =
            rect_x == 0 && rect_y == 0 && rect_w == canvas_w && rect_h == canvas_h;
        auto frame_tiles = encode_image_tiles(
            image, config, tile_size_log2, rect_x / tile_size, rect_y / tile_size,
            /*allow_single_tile_at_origin=*/is_full_canvas,
            /*allow_palette=*/false, /*stats=*/nullptr,
            /*allow_saturated_tile_drop=*/false);
        if (!frame_tiles) return std::unexpected(frame_tiles.error());

        AnimFrame frame;
        frame.delay_ms = input.delay_ms;
        frame.blend_mode = input.blend_mode;
        frame.disposal = input.disposal;
        frame.rect_x = static_cast<uint16_t>(rect_x);
        frame.rect_y = static_cast<uint16_t>(rect_y);
        frame.rect_w = static_cast<uint16_t>(rect_w);
        frame.rect_h = static_cast<uint16_t>(rect_h);
        frame.tile_offset = static_cast<uint32_t>(file.tile_chunks.size());
        anim.frames.push_back(frame);
        file.animation = anim;

        for (auto& chunk : frame_tiles->chunks) {
            file.tile_chunks.push_back(std::move(chunk));
        }

        // Inter-frame tile reuse (SPEC Section 4.5, canvas
        // definition): compare the frame's RECONSTRUCTED pixels
        // against the decoder canvas before this frame — the same
        // compositing code the decoder runs (animation_canvas_before),
        // so the simulation cannot drift from the decoder, including
        // the OVER rounding and the post-disposal canvas state.
        // Frame 0 has no canvas before it to reuse from.
        if (k > 0 && !config.animation.disable_interframe_reuse) {
            auto canvas_before = animation_canvas_before(file, static_cast<uint32_t>(k));
            if (!canvas_before) return std::unexpected(canvas_before.error());
            auto recon = decode_frame_pixels(file, static_cast<uint32_t>(k));
            if (!recon) return std::unexpected(recon.error());
            auto refs = decide_frame_refs(*recon, *canvas_before, anim.frames[k],
                                          canvas_w, canvas_h, tile_size);
            // Lossless single-tile guard (SPEC Section 4.4): a
            // lossless frame that owns exactly one TILE at (0, 0) and
            // has any references is rejected by validation (a single
            // (0, 0) tile reads as the whole frame), so never leave
            // that state — drop the first reference, keeping one more
            // tile owned instead.
            const uint32_t gtx0 = frame.rect_x / tile_size;
            const uint32_t gty0 = frame.rect_y / tile_size;
            const uint32_t grtx =
                (frame.rect_x + frame.rect_w - 1) / tile_size - gtx0 + 1;
            const uint32_t grty =
                (frame.rect_y + frame.rect_h - 1) / tile_size - gty0 + 1;
            const size_t tile_count = static_cast<size_t>(grtx) * grty;
            if (config.lossless && !refs.empty() && refs.size() + 1 == tile_count) {
                size_t owned_idx = tile_count;
                size_t r = 0;
                for (size_t i = 0; i < tile_count; ++i) {
                    if (r < refs.size() &&
                        static_cast<size_t>(refs[r].tile_index) == i) {
                        ++r;
                        continue;
                    }
                    owned_idx = i;
                    break;
                }
                if (owned_idx < tile_count) {
                    const uint32_t otx = gtx0 + static_cast<uint32_t>(owned_idx % grtx);
                    const uint32_t oty = gty0 + static_cast<uint32_t>(owned_idx / grtx);
                    if (otx == 0 && oty == 0) refs.erase(refs.begin());
                }
            }
            if (!refs.empty()) {
                // Remove the reused chunks from the frame's tail run,
                // in descending tile_index order so earlier indices
                // stay valid. tile_offset itself does not move, so
                // every frame's run stays [offset, next offset).
                for (auto it = refs.rbegin(); it != refs.rend(); ++it) {
                    file.tile_chunks.erase(
                        file.tile_chunks.begin() +
                        static_cast<std::ptrdiff_t>(anim.frames[k].tile_offset +
                                                    it->tile_index));
                }
                refr.frames[k] = refs;
                file.refr = refr;
            }
        }
    }

    file.animation = std::move(anim);
    bool any_refs = false;
    for (const auto& f : refr.frames) {
        if (!f.empty()) {
            any_refs = true;
            break;
        }
    }
    if (any_refs) {
        file.refr = std::move(refr);
        file.header.flags |= wk::FHDR_FLAG_HAS_INTERFRAME_REF;
    } else {
        file.refr = std::nullopt;
    }
    return write_container(file);
}

// Tile size selection (design Section 2.4): an explicit
// tile_size_log2 is honoured as-is; auto (0) encodes at 256 and 1024
// and keeps the smaller file, breaking ties towards the mode default
// (lossless 256, lossy 1024). Encode time is not a cost here (23 Nov
// principle: time is traded for quality, speed comes later via SIMD).
Result<std::vector<uint8_t>> encode_animation_impl(const EncoderConfig& config) {
    if (config.tile_size_log2 != 0) {
        return encode_animation_at_tile_size(config, config.tile_size_log2);
    }
    const uint8_t first = config.lossless ? 8 : 10;
    const uint8_t second = config.lossless ? 10 : 8;
    auto a = encode_animation_at_tile_size(config, first);
    if (!a) return std::unexpected(a.error());
    auto b = encode_animation_at_tile_size(config, second);
    if (!b) return std::unexpected(b.error());
    if (b->size() < a->size()) return b;
    return a;
}

Result<std::vector<uint8_t>> encode_animation(const EncoderConfig& config) {
    try {
        return encode_animation_impl(config);
    } catch (const std::bad_alloc&) {
        return std::unexpected(Error{ErrorCode::OutOfMemory, "out of memory while encoding animation"});
    } catch (const std::exception& e) {
        return std::unexpected(Error{ErrorCode::EncodeFailed, std::string("exception while encoding animation: ") + e.what()});
    } catch (...) {
        return std::unexpected(Error{ErrorCode::EncodeFailed, "unknown exception while encoding animation"});
    }
}


Image::Image(uint32_t w, uint32_t h, BitDepth bd, bool alpha) {
    info_.width = w;
    info_.height = h;
    info_.bit_depth = bd;
    info_.has_alpha = alpha;

    size_t bpp = bytes_per_pixel();
    pixels_.resize(static_cast<size_t>(w) * h * bpp);
}

uint32_t Image::bytes_per_pixel() const {
    bool is_16 = (info_.bit_depth != BitDepth::Bits8);
    return (info_.has_alpha ? 4u : 3u) * (is_16 ? 2u : 1u);
}

size_t Image::stride() const {
    return static_cast<size_t>(info_.width) * bytes_per_pixel();
}

uint8_t* Image::row(uint32_t y) {
    return pixels_.data() + static_cast<size_t>(y) * stride();
}

const uint8_t* Image::row(uint32_t y) const {
    return pixels_.data() + static_cast<size_t>(y) * stride();
}

}


extern "C" {

void wk_encoder_config_init(wk_encoder_config_t* config) {
    config->quality = 75.0f;
    config->lossless = 0;
    config->bit_depth = 8;
    config->cicp_primaries = 1;
    config->cicp_transfer = 1;
    config->cicp_matrix = 1;
    config->tile_size_log2 = 0;
    config->threads = 0;
    config->target_ssimulacra2 = 0.0f;
    config->chroma_subsampling = 0;
    config->full_range = 1;
    config->adaptive_chroma_subsampling = 1;
    config->adaptive_chroma_laplacian_threshold = 2.1f;
    config->adaptive_chroma_lap_p999_threshold = 79.0f;
    config->adaptive_chroma_lap_sat_p999_threshold = 100.0f;
    config->adaptive_chroma_lap_frac_gt2_threshold = 0.28f;
    config->adaptive_chroma_dct_band_threshold = 0.50f;
    config->max_cll = 0;
    config->max_fall = 0;
}

wk_error_t wk_encode(
    const uint8_t* pixels, uint32_t width, uint32_t height,
    uint32_t pixel_stride, uint8_t bpp,
    const wk_encoder_config_t* config,
    uint8_t** out_data, size_t* out_size) {

    if (!pixels || !config || !out_data || !out_size) {
        return WK_ERROR_INVALID_PARAM;
    }
    if (width == 0 || height == 0) {
        return WK_ERROR_INVALID_PARAM;
    }

    // bit_depth is the caller's claim about the pixel data: anything other
    // than 8/10/12 used to be silently treated as 8-bit, encoding the
    // wrong data without telling the caller.
    if (config->bit_depth != 8 && config->bit_depth != 10 && config->bit_depth != 12) {
        return WK_ERROR_INVALID_PARAM;
    }

    // bpp must agree with bit depth: 3 (RGB) / 4 (RGBA) at 8-bit,
    // 6 / 8 at 10/12-bit. A mismatch used to make the row copies below
    // read/write past the Image rows -- e.g. bpp 6 at 8-bit copied twice
    // the row size (heap overflow).
    const bool is_16bit = config->bit_depth != 8;
    if (bpp != (is_16bit ? 6 : 3) && bpp != (is_16bit ? 8 : 4)) {
        return WK_ERROR_INVALID_PARAM;
    }

    bool has_alpha = (bpp == 4 || bpp == 8);
    const size_t row_bytes = static_cast<size_t>(width) * bpp;
    const size_t src_stride = pixel_stride > 0 ? pixel_stride : row_bytes;
    // An explicit stride smaller than the row would make the row copies
    // overlap. The API has no buffer-size parameter, so no bound on the
    // stride itself can be checked here -- a stride is just a row pitch.
    // The overflow guard below only matters on 32-bit targets: on
    // 64-bit, y < 2^32 and stride < 2^32, so (height-1)*stride can never
    // wrap size_t; on 32-bit it can, and this rejects it.
    if (pixel_stride > 0 && pixel_stride < row_bytes) {
        return WK_ERROR_INVALID_PARAM;
    }
    if (height > 1 && src_stride > (SIZE_MAX - row_bytes) / (height - 1)) {
        return WK_ERROR_INVALID_PARAM;
    }

    wk::BitDepth bd = wk::BitDepth::Bits8;
    if (config->bit_depth == 10) bd = wk::BitDepth::Bits10;
    else if (config->bit_depth == 12) bd = wk::BitDepth::Bits12;

    // The Image constructor allocates width*height*bpp bytes from
    // caller-supplied dimensions; guard it so a huge claim returns
    // WK_ERROR_OOM instead of letting bad_alloc escape extern "C"
    // (which would terminate the caller).
    std::optional<wk::Image> image;
    try {
        image.emplace(width, height, bd, has_alpha);
        for (uint32_t y = 0; y < height; y++) {
            std::memcpy(image->row(y), pixels + y * src_stride, row_bytes);
        }
    } catch (const std::bad_alloc&) {
        return WK_ERROR_OOM;
    } catch (...) {
        return WK_ERROR_ENCODE_FAIL;
    }

    wk::EncoderConfig enc_config;
    enc_config.quality = config->quality;
    enc_config.lossless = config->lossless != 0;
    enc_config.bit_depth = bd;
    enc_config.subsampling = config->chroma_subsampling ?
        wk::Subsampling::YUV420 : wk::Subsampling::YUV444;
    enc_config.cicp = {config->cicp_primaries, config->cicp_transfer,
                       config->cicp_matrix, config->full_range != 0};
    enc_config.max_cll = config->max_cll;
    enc_config.max_fall = config->max_fall;
    enc_config.tile_size_log2 = config->tile_size_log2;
    enc_config.threads = config->threads;
    enc_config.target_ssimulacra2 = config->target_ssimulacra2;
    enc_config.adaptive_chroma_subsampling = config->adaptive_chroma_subsampling != 0;
    enc_config.adaptive_chroma_laplacian_threshold = config->adaptive_chroma_laplacian_threshold;
    enc_config.adaptive_chroma_lap_p999_threshold = config->adaptive_chroma_lap_p999_threshold;
    enc_config.adaptive_chroma_lap_sat_p999_threshold = config->adaptive_chroma_lap_sat_p999_threshold;
    enc_config.adaptive_chroma_lap_frac_gt2_threshold =
        config->adaptive_chroma_lap_frac_gt2_threshold;
    enc_config.adaptive_chroma_dct_band_threshold = config->adaptive_chroma_dct_band_threshold;

    auto result = wk::encode(*image, enc_config);
    if (!result) {
        return WK_ERROR_ENCODE_FAIL;
    }

    *out_size = result->size();
    *out_data = static_cast<uint8_t*>(std::malloc(result->size()));
    if (!*out_data) return WK_ERROR_OOM;
    std::memcpy(*out_data, result->data(), result->size());

    return WK_OK;
}

wk_error_t wk_get_info(const uint8_t* data, size_t size, wk_image_info_t* info) {
    if (!data || !info) return WK_ERROR_INVALID_PARAM;

    auto result = wk::get_info({data, size});
    if (!result) return WK_ERROR_INVALID_DATA;

    info->width = result->width;
    info->height = result->height;
    info->bit_depth = static_cast<uint8_t>(result->bit_depth);
    info->cicp_primaries = result->cicp.primaries;
    info->cicp_transfer = result->cicp.transfer;
    info->cicp_matrix = result->cicp.matrix;
    info->flags = 0;
    if (result->is_lossless) info->flags |= wk::FHDR_FLAG_LOSSLESS;
    if (result->is_animated) info->flags |= wk::FHDR_FLAG_ANIMATED;
    if (result->has_alpha) info->flags |= wk::FHDR_FLAG_ALPHA;
    if (result->is_hdr) info->flags |= wk::FHDR_FLAG_HDR;
    if (result->has_wkmeta) info->flags |= wk::FHDR_FLAG_HAS_WKMETA;
    if (result->cicp.full_range) info->flags |= wk::FHDR_FLAG_FULL_RANGE;
    info->tile_size_log2 = static_cast<uint8_t>(std::bit_width(result->tile_size) - 1);
    info->max_cll = result->max_cll;
    info->max_fall = result->max_fall;
    info->has_alpha = result->has_alpha;
    info->is_lossless = result->is_lossless;
    info->is_animated = result->is_animated;
    info->is_hdr = result->is_hdr;
    info->frame_count = result->frame_count;

    return WK_OK;
}

void wk_free(void* ptr) {
    std::free(ptr);
}

const char* wk_version(void) {
    // Single source of truth: the C++ API literal in <wk/wk.hpp>.
    return wk::version().data();
}

}


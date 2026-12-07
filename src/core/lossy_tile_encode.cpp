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

#include "lossy_tile_encode.h"
#include "coeff_span_stream.h"
#include "cclm.h"
#include "superblock_quant.h"
#include "mode_span_rans.h"
#include "mode_stream.h"
#include "true_cost_model.h"
#include <chrono>

namespace wk {

struct BlockData {
    PredMode mode;
    DctBlockI16 quantized;
    // Adaptive quantization (layout V7): index into
    // QuantTable::kQuantScaleFactors. Identity (4) unless the tile's
    // scale policy says otherwise; the V7 scale streams carry only the
    // non-identity entries.
    uint8_t quant_scale_index = QuantTable::kQuantScaleIdentity;
};

static std::vector<DctBlockI16> collect_quantized_blocks(const std::vector<BlockData>& blocks) {
    std::vector<DctBlockI16> quantized_blocks;
    quantized_blocks.reserve(blocks.size());
    for (const auto& block : blocks) {
        quantized_blocks.push_back(block.quantized);
    }
    return quantized_blocks;
}

static void write_quant_scale_stream(ByteWriter& writer, const std::vector<BlockData>& blocks) {
    uint16_t count = 0;
    for (const auto& block : blocks) {
        if (block.quant_scale_index != QuantTable::kQuantScaleIdentity) {
            ++count;
        }
    }
    writer.write_u16(count);
    for (size_t i = 0; i < blocks.size(); ++i) {
        if (blocks[i].quant_scale_index != QuantTable::kQuantScaleIdentity) {
            writer.write_u16(static_cast<uint16_t>(i));
            writer.write_u8(blocks[i].quant_scale_index);
        }
    }
}

static float compute_quality_score(const int16_t* original, const int16_t* reconstructed,
                                    uint32_t width, uint32_t height, int16_t max_val) {
    double mse = 0;
    size_t count = static_cast<size_t>(width) * height;
    for (size_t i = 0; i < count; i++) {
        double d = static_cast<double>(original[i]) - reconstructed[i];
        mse += d * d;
    }
    mse /= count;

    if (mse < 1e-10) return 100.0f;

    double psnr = 10.0 * std::log10(
        static_cast<double>(max_val) * max_val / mse);




    float score = static_cast<float>(std::clamp((psnr - 20.0) * 2.5, 0.0, 100.0));
    return score;
}

struct TileVisualComplexity {
    float mean_chroma_deviation = 0.0f;
    float mean_chroma_gradient = 0.0f;
    float mean_luma_gradient = 0.0f;
    float max_chroma_deviation = 0.0f;
    float mean_luma = 0.0f;
    float bright_fraction = 0.0f;
    float dark_fraction = 0.0f;
    float saturated_fraction = 0.0f;
    float strong_color_edge_fraction = 0.0f;
    float highlight_edge_fraction = 0.0f;
};

static TileVisualComplexity analyze_tile_chroma_complexity(
    const int16_t* y_plane, const int16_t* cb_plane, const int16_t* cr_plane,
    uint32_t image_width, uint32_t image_height,
    uint32_t x0, uint32_t y0, uint32_t tw, uint32_t th,
    ChromaSubsampling subsampling, int16_t max_val) {

    TileVisualComplexity stats;
    const float inv_max = 1.0f / std::max(1, static_cast<int>(max_val));
    const int16_t chroma_mid = static_cast<int16_t>((static_cast<int>(max_val) + 1) / 2);
    const bool is_subsampled = subsampling == ChromaSubsampling::YUV420;
    const uint32_t chroma_step = is_subsampled ? 2u : 1u;

    const uint32_t chroma_w = is_subsampled ? (image_width + 1) / 2 : image_width;
    const uint32_t chroma_h = is_subsampled ? (image_height + 1) / 2 : image_height;
    const uint32_t chroma_x0 = is_subsampled ? x0 / 2 : x0;
    const uint32_t chroma_y0 = is_subsampled ? y0 / 2 : y0;
    const uint32_t chroma_tw = is_subsampled ? (tw + 1) / 2 : tw;
    const uint32_t chroma_th = is_subsampled ? (th + 1) / 2 : th;

    double chroma_dev_sum = 0.0;
    double chroma_grad_sum = 0.0;
    size_t chroma_dev_count = 0;
    size_t chroma_grad_count = 0;
    size_t saturated_count = 0;
    size_t strong_color_edge_count = 0;

    for (uint32_t row = 0; row < chroma_th; ++row) {
        for (uint32_t col = 0; col < chroma_tw; ++col) {
            const uint32_t sx = chroma_x0 + col;
            const uint32_t sy = chroma_y0 + row;
            if (sx >= chroma_w || sy >= chroma_h) {
                continue;
            }

            const size_t idx = static_cast<size_t>(sy) * chroma_w + sx;
            const int cb = cb_plane[idx];
            const int cr = cr_plane[idx];
            const float deviation = 0.5f * (std::abs(cb - chroma_mid) + std::abs(cr - chroma_mid)) * inv_max;
            chroma_dev_sum += deviation;
            stats.max_chroma_deviation = std::max(stats.max_chroma_deviation, deviation);
            if (deviation > 0.18f) {
                ++saturated_count;
            }
            ++chroma_dev_count;

            float local_chroma_edge = 0.0f;
            if (col + 1 < chroma_tw && sx + 1 < chroma_w) {
                const size_t right_idx = idx + 1;
                const float chroma_diff = static_cast<float>(0.5 * (
                    std::abs(cb - static_cast<int>(cb_plane[right_idx])) +
                    std::abs(cr - static_cast<int>(cr_plane[right_idx])))) * inv_max;
                chroma_grad_sum += chroma_diff;
                local_chroma_edge = std::max(local_chroma_edge, chroma_diff);
                ++chroma_grad_count;
            }
            if (row + 1 < chroma_th && sy + 1 < chroma_h) {
                const size_t down_idx = idx + chroma_w;
                const float chroma_diff = static_cast<float>(0.5 * (
                    std::abs(cb - static_cast<int>(cb_plane[down_idx])) +
                    std::abs(cr - static_cast<int>(cr_plane[down_idx])))) * inv_max;
                chroma_grad_sum += chroma_diff;
                local_chroma_edge = std::max(local_chroma_edge, chroma_diff);
                ++chroma_grad_count;
            }

            const uint32_t luma_x = std::min(x0 + col * chroma_step, image_width - 1);
            const uint32_t luma_y = std::min(y0 + row * chroma_step, image_height - 1);
            const size_t luma_idx = static_cast<size_t>(luma_y) * image_width + luma_x;
            float local_luma_edge = 0.0f;
            if (luma_x + chroma_step < image_width && luma_x + chroma_step < x0 + tw) {
                local_luma_edge = std::max(local_luma_edge,
                    std::abs(y_plane[luma_idx] - static_cast<int>(y_plane[luma_idx + chroma_step])) * inv_max);
            }
            if (luma_y + chroma_step < image_height && luma_y + chroma_step < y0 + th) {
                local_luma_edge = std::max(local_luma_edge,
                    std::abs(y_plane[luma_idx] - static_cast<int>(y_plane[luma_idx + static_cast<size_t>(chroma_step) * image_width])) * inv_max);
            }

            if (deviation > 0.14f && local_luma_edge > 0.08f && local_chroma_edge > 0.04f) {
                ++strong_color_edge_count;
            }
        }
    }

    double luma_sum = 0.0;
    double luma_grad_sum = 0.0;
    size_t luma_count = 0;
    size_t luma_grad_count = 0;
    size_t bright_count = 0;
    size_t dark_count = 0;
    size_t highlight_edge_count = 0;

    for (uint32_t row = 0; row < th; ++row) {
        for (uint32_t col = 0; col < tw; ++col) {
            const size_t idx = static_cast<size_t>(y0 + row) * image_width + (x0 + col);
            const int y = y_plane[idx];
            const float normalized_luma = static_cast<float>(y) * inv_max;
            luma_sum += normalized_luma;
            ++luma_count;
            if (normalized_luma >= 0.72f) {
                ++bright_count;
            }
            if (normalized_luma <= 0.18f) {
                ++dark_count;
            }

            float local_luma_edge = 0.0f;
            if (col + 1 < tw) {
                const float diff = std::abs(y - static_cast<int>(y_plane[idx + 1])) * inv_max;
                luma_grad_sum += diff;
                local_luma_edge = std::max(local_luma_edge, diff);
                ++luma_grad_count;
            }
            if (row + 1 < th) {
                const float diff = std::abs(y - static_cast<int>(y_plane[idx + image_width])) * inv_max;
                luma_grad_sum += diff;
                local_luma_edge = std::max(local_luma_edge, diff);
                ++luma_grad_count;
            }
            if (normalized_luma >= 0.62f && local_luma_edge > 0.08f) {
                ++highlight_edge_count;
            }
        }
    }

    if (chroma_dev_count > 0) {
        stats.mean_chroma_deviation = static_cast<float>(chroma_dev_sum / chroma_dev_count);
        stats.saturated_fraction = static_cast<float>(saturated_count) / chroma_dev_count;
        stats.strong_color_edge_fraction = static_cast<float>(strong_color_edge_count) / chroma_dev_count;
    }
    if (chroma_grad_count > 0) {
        stats.mean_chroma_gradient = static_cast<float>(chroma_grad_sum / chroma_grad_count);
    }
    if (luma_count > 0) {
        stats.mean_luma = static_cast<float>(luma_sum / luma_count);
        stats.bright_fraction = static_cast<float>(bright_count) / luma_count;
        stats.dark_fraction = static_cast<float>(dark_count) / luma_count;
        stats.highlight_edge_fraction = static_cast<float>(highlight_edge_count) / luma_count;
    }
    if (luma_grad_count > 0) {
        stats.mean_luma_gradient = static_cast<float>(luma_grad_sum / luma_grad_count);
    }

    return stats;
}

static float adaptive_chroma_quality_for_tile(float base_quality,
                                              const TileVisualComplexity& stats,
                                              ChromaSubsampling subsampling) {
    const float detail_score = std::clamp(
        stats.mean_chroma_deviation * 0.85f +
        stats.max_chroma_deviation * 0.22f +
        stats.mean_chroma_gradient * 1.20f +
        stats.mean_luma_gradient * 0.55f +
        stats.highlight_edge_fraction * 0.40f,
        0.0f, 1.5f);

    const float protection_score = std::clamp(
        stats.mean_chroma_deviation * 0.70f +
        stats.max_chroma_deviation * 0.60f +
        stats.mean_chroma_gradient * 1.00f +
        stats.mean_luma_gradient * 0.40f +
        stats.saturated_fraction * 0.90f +
        stats.strong_color_edge_fraction * 1.10f +
        stats.bright_fraction * 0.55f +
        stats.highlight_edge_fraction * 1.20f,
        0.0f, 2.0f);

    float delta = 0.0f;
    if (detail_score > 0.78f) {
        delta = std::max(delta, 2.5f);
    } else if (detail_score > 0.60f) {
        delta = std::max(delta, 1.5f);
    } else if (detail_score > 0.42f) {
        delta = std::max(delta, 0.75f);
    }

    if (protection_score > 1.05f) {
        delta = std::max(delta, 8.0f);
    } else if (protection_score > 0.82f) {
        delta = std::max(delta, 6.0f);
    } else if (protection_score > 0.60f) {
        delta = std::max(delta, 4.0f);
    } else if (protection_score > 0.42f) {
        delta = std::max(delta, 2.5f);
    } else if (protection_score > 0.30f) {
        delta = std::max(delta, 1.0f);
    }

    if (stats.max_chroma_deviation > 0.32f && stats.mean_luma_gradient > 0.09f) {
        delta = std::max(delta, 4.0f);
    }
    if (stats.saturated_fraction > 0.12f && stats.mean_chroma_gradient > 0.06f) {
        delta = std::max(delta, 3.0f);
    }
    if (stats.strong_color_edge_fraction > 0.05f) {
        delta = std::max(delta, 3.0f);
    }
    if (stats.bright_fraction > 0.30f && stats.mean_chroma_deviation > 0.18f) {
        delta = std::max(delta, 4.5f);
    }
    if (stats.dark_fraction > 0.22f && stats.mean_chroma_deviation > 0.05f &&
        stats.mean_chroma_gradient > 0.02f && stats.mean_luma_gradient > 0.04f) {
        delta = std::max(delta, 2.5f);
    }
    if (stats.mean_chroma_deviation < 0.16f && stats.mean_chroma_gradient > 0.03f &&
        stats.mean_luma_gradient > 0.05f) {
        delta = std::max(delta, 1.75f);
    }
    if (stats.highlight_edge_fraction > 0.05f && stats.mean_chroma_gradient > 0.04f) {
        delta = std::max(delta, 3.5f);
    }

    if (subsampling == ChromaSubsampling::YUV420 && delta > 0.0f) {
        delta *= 1.15f;
    }

    return std::clamp(base_quality + delta, 1.0f, 100.0f);
}

static float adaptive_luma_quality_for_tile(float base_quality,
                                            const TileVisualComplexity& stats,
                                            ChromaSubsampling subsampling) {
    const float highlight_score = std::clamp(
        stats.mean_luma * 0.40f +
        stats.bright_fraction * 0.95f +
        stats.mean_luma_gradient * 1.25f +
        stats.highlight_edge_fraction * 1.10f +
        stats.strong_color_edge_fraction * 0.75f,
        0.0f, 1.8f);

    float delta = 0.0f;
    if (highlight_score > 1.15f) {
        delta = std::max(delta, 4.0f);
    } else if (highlight_score > 0.88f) {
        delta = std::max(delta, 3.0f);
    } else if (highlight_score > 0.68f) {
        delta = std::max(delta, 2.0f);
    } else if (highlight_score > 0.50f) {
        delta = std::max(delta, 1.0f);
    }

    if (stats.bright_fraction > 0.34f && stats.mean_luma_gradient > 0.06f) {
        delta = std::max(delta, 3.5f);
    }
    if (stats.highlight_edge_fraction > 0.08f) {
        delta = std::max(delta, 2.5f);
    }
    if (stats.strong_color_edge_fraction > 0.06f && stats.mean_luma_gradient > 0.05f) {
        delta = std::max(delta, 2.0f);
    }

    if (subsampling == ChromaSubsampling::YUV420 && delta > 0.0f) {
        delta *= 1.10f;
    }

    return std::clamp(base_quality + delta, 1.0f, 100.0f);
}

static bool tile_has_smooth_chroma_ramp(const TileVisualComplexity& stats) {
    return stats.mean_chroma_deviation > 0.10f &&
           stats.max_chroma_deviation > 0.15f &&
           stats.mean_chroma_gradient < 0.003f &&
           stats.mean_luma_gradient < 0.003f &&
           stats.strong_color_edge_fraction < 0.001f;
}

Result<TileEncodeResult> encode_lossy_tile(
    const int16_t* y_plane, const int16_t* cb_plane, const int16_t* cr_plane,
    const int16_t* cb_plane_full, const int16_t* cr_plane_full,
    const int16_t* alpha_plane,
    uint32_t image_width, uint32_t image_height,
    uint32_t tile_x, uint32_t tile_y, uint32_t tile_size,
    float quality, uint8_t bit_depth, bool has_alpha,
    ChromaSubsampling subsampling,
    bool use_control_field,
    bool use_cclm,
    bool adaptive_chroma_subsampling,
    TileStats* stats,
    const uint8_t* skin_drop_mask,
    // #haar: when true every block of this tile is transformed with
    // the Haar wavelet instead of DCT (RDO included), and the tile
    // is written with the V14 (no tilt) or V15 (tilt) layout tag —
    // always merged rANS streams, never a lower layout.
    bool use_haar) {

    if (has_alpha && alpha_plane == nullptr) {
        return std::unexpected(Error{ErrorCode::InvalidParameter, "alpha plane missing"});
    }

    // Verbose phase timings (#verbose): three brackets over the tile's
    // life — analysis (everything before the RDO loops), RDO (the
    // block loops: predict+transform+quant per candidate, fused by
    // design), streams (serialization incl. rANS). Four now() calls
    // per tile; durations are computed only when stats are requested.
    const auto phase_t0 = std::chrono::steady_clock::now();

    int16_t max_val = static_cast<int16_t>((1 << bit_depth) - 1);

    uint32_t x0 = tile_x * tile_size;
    uint32_t y0 = tile_y * tile_size;
    uint32_t tw = std::min(tile_size, image_width - x0);
    uint32_t th = std::min(tile_size, image_height - y0);

    const TileVisualComplexity tile_stats = analyze_tile_chroma_complexity(
        y_plane, cb_plane, cr_plane,
        image_width, image_height,
        x0, y0, tw, th,
        subsampling, max_val);

    float luma_quality = adaptive_luma_quality_for_tile(quality, tile_stats, subsampling);
    float chroma_quality = quality;
    if (subsampling == ChromaSubsampling::YUV444) {
        float chroma_boost = 8.0f;
        if (quality >= 90.0f) {
            chroma_boost = 3.0f;
        } else if (quality >= 85.0f) {
            chroma_boost = 5.0f;
        } else if (quality >= 75.0f) {
            chroma_boost = 6.0f;
        }
        chroma_quality = std::min(100.0f, quality + chroma_boost);
    } else {
        chroma_quality = std::min(100.0f, quality + 4.0f);
    }
    chroma_quality = adaptive_chroma_quality_for_tile(chroma_quality, tile_stats, subsampling);

    const float max_luma_boost = quality >= 85.0f ? 2.5f : 3.0f;
    const float max_chroma_boost = subsampling == ChromaSubsampling::YUV444
        ? (quality >= 85.0f ? 7.0f : 8.5f)
        : (quality >= 85.0f ? 8.0f : 10.0f);
    luma_quality = std::min(luma_quality, quality + max_luma_boost);
    chroma_quality = std::min(chroma_quality, quality + max_chroma_boost);

    int qp = quality_to_qp(luma_quality);
    float lambda = qp_to_lambda(qp, bit_depth);
    const int chroma_qp = quality_to_qp(chroma_quality);
    const float chroma_lambda = qp_to_lambda(chroma_qp, bit_depth);

    uint32_t blocks_x = (tw + 7) / 8;
    uint32_t blocks_y = (th + 7) / 8;

    std::vector<BlockData> y_blocks(blocks_x * blocks_y);
    std::vector<BlockData> cb_blocks, cr_blocks, a_blocks;

    uint32_t chroma_tw = tw;
    uint32_t chroma_th = th;
    uint32_t chroma_blocks_x = blocks_x;
    uint32_t chroma_blocks_y = blocks_y;
    if (subsampling == ChromaSubsampling::YUV420) {
        chroma_tw = (tw + 1) / 2;
        chroma_th = (th + 1) / 2;
        chroma_blocks_x = (chroma_tw + 7) / 8;
        chroma_blocks_y = (chroma_th + 7) / 8;
    }
    cb_blocks.resize(chroma_blocks_x * chroma_blocks_y);
    cr_blocks.resize(chroma_blocks_x * chroma_blocks_y);
    // Set when any chroma block's RDO picks CCLM; drives the V10
    // layout (the mode stream may then contain mode 14).
    bool uses_cclm = false;
    if (has_alpha) {
        a_blocks.resize(blocks_x * blocks_y);
    }

    std::vector<int16_t> tile_y_data(tw * th, 0);
    for (uint32_t r = 0; r < th; ++r) {
        for (uint32_t c = 0; c < tw; ++c) {
            tile_y_data[r * tw + c] = y_plane[(y0 + r) * image_width + (x0 + c)];
        }
    }

    // Phase 2 control field: per-block content analysis of this tile.
    // The chroma planes are passed at full luma resolution (the tile
    // planes above are at the tile's subsampling resolution — half-res
    // for a 420 tile — so the full planes come in separately), and the
    // content-type classes match the measured classification. Phase 3
    // aggregates the field to a per-superblock quant map (V9); the
    // per-block V7 scales proved too expensive to signal for a dense
    // field (see superblock_quant.h), so only the superblock aggregate
    // is used — except the skin policy below, which spends a finer
    // scale on the few Skin blocks only.
    std::vector<int16_t> tile_cb_full, tile_cr_full;
    if (use_control_field) {
        tile_cb_full.resize(tw * th);
        tile_cr_full.resize(tw * th);
        for (uint32_t r = 0; r < th; ++r) {
            for (uint32_t c = 0; c < tw; ++c) {
                tile_cb_full[r * tw + c] = cb_plane_full[(y0 + r) * image_width + (x0 + c)];
                tile_cr_full[r * tw + c] = cr_plane_full[(y0 + r) * image_width + (x0 + c)];
            }
        }
    }
    const std::vector<BlockControl> control_field =
        use_control_field
            ? analyze_control_field(tile_y_data.data(), tw, th,
                                    tile_cb_full.data(), tile_cr_full.data(),
                                    bit_depth)
            : std::vector<BlockControl>{};
    const std::vector<uint8_t> superblock_scales =
        use_control_field
            ? aggregate_superblock_scales(control_field, blocks_x, blocks_y)
            : std::vector<uint8_t>{};
    const bool use_v9_superblock_map =
        use_control_field && superblock_map_is_nontrivial(superblock_scales);

    // The smooth-ramp gate (fix #2) still drives the chroma table
    // refinement. NOTE: a seed boost (first row/column at quant scale
    // 0.5 via layout V7) was tried here and REVERTED 2026-11-13: it did
    // not fix the q50 ramp (distinct 82 -> 83, worst step 4 -> 5, size
    // +27%; luma-only was worse at +73%) because the block-boundary
    // steps come from the within-block flatness concentrating the
    // ramp's rise at boundaries, not from the seed row's step size --
    // and the finer steps flip the RDO layout choices chaotically.
    // V7 stays as the adaptive-quantization foundation (SPEC 3.2);
    // the skin policy below is the first policy to emit a
    // non-identity scale (0.5 on Skin blocks, luma-only).
    const bool smooth_ramp_tile = tile_has_smooth_chroma_ramp(tile_stats);
    // Seed boost, retried under the quantization-aware RDO: on a
    // smooth-ramp tile at low quality, the seed blocks (first row or
    // first column, which have no above/left reference) get quant
    // scale 0.75. The seed is the bottleneck -- the first row's block
    // means sit on a 2-level grid (DC step 16) and every interior
    // block copies the row above, extruding the seed's staircase down
    // the tile. Scaling the seed's step by 0.75 puts its means on a
    // finer grid. (An earlier 0.5 scale was measured and rejected.)
    // This failed under the OLD RDO (which could not value the
    // finer step); the new RDO measures the quantized cost, so it is
    // retried here. The per-block scale is threaded into the RDO
    // calls so the mode decision and the quantize agree.
    const bool seed_boost_tile = smooth_ramp_tile && quality < 75.0f;
    // NOTE: a V7 per-block scale of 0.5 for smooth-ramp tiles at q<75
    // was tried under the quantization-aware RDO and REVERTED
    // 2026-11-13: it raised q50 distinct only 80 -> 85 while the
    // worst step got worse (4 -> 5) and the file grew +275%
    // (2637 -> 9883 B). The RDO's bit estimate undercounts the true
    // rANS cost of the finer coefficients, so the finer step is not
    // worth it on a whole tile. The skin policy below is the first
    // use of a 0.5 scale that pays off: it applies to the few Skin
    // blocks only, not to a whole tile.

    QuantTable quant_y, quant_c, quant_a;
    quant_y.build(luma_quality, false, bit_depth);
    quant_c.build(chroma_quality, true, bit_depth, smooth_ramp_tile);
    if (has_alpha) {
        // #qtab: the alpha plane keeps the unshaped luma table; the
        // measured shape covers luma Y and chroma, not alpha.
        quant_a.build(std::min(100.0f, quality + 10.0f), false, bit_depth,
                      false, false);
    }

    std::vector<int16_t> reconstructed_y(tw * th, 0);

    // Frame block-grid width, for indexing the skin drop mask (the
    // mask is frame-indexed; a tile's blocks start at
    // tile_x * (tile_size / 8)).
    const uint32_t frame_blocks_x = (image_width + 7) / 8;

    // #rdo: the luma RDO loop runs twice — pass 1 with the estimate
    // costing (stock), pass 2 with the true-cost model fitted on the
    // pass-1 blocks. One lambda so both passes share the code.
    auto encode_luma_pass = [&](const TrueCostModel* y_model) {
    for (uint32_t by = 0; by < blocks_y; ++by) {
        for (uint32_t bx = 0; bx < blocks_x; ++bx) {
            int16_t original_block[64] = {};
            uint32_t bx0 = bx * 8;
            uint32_t by0 = by * 8;

            for (int r = 0; r < 8; ++r) {
                for (int c = 0; c < 8; ++c) {
                    uint32_t px = bx0 + c;
                    uint32_t py = by0 + r;
                    if (px < tw && py < th) {
                        original_block[r * 8 + c] = tile_y_data[py * tw + px];
                    }
                }
            }

            int16_t above[8] = {};
            int16_t left[8] = {};
            int16_t above_left = max_val / 2;
            bool has_above = by > 0;
            bool has_left = bx > 0;

            if (has_above) {
                for (int c = 0; c < 8; ++c) {
                    uint32_t px = bx0 + c;
                    if (px < tw) {
                        above[c] = reconstructed_y[(by0 - 1) * tw + px];
                    }
                }
            }
            if (has_left) {
                for (int r = 0; r < 8; ++r) {
                    uint32_t py = by0 + r;
                    if (py < th) {
                        left[r] = reconstructed_y[py * tw + (bx0 - 1)];
                    }
                }
            }
            if (has_above && has_left) {
                above_left = reconstructed_y[(by0 - 1) * tw + (bx0 - 1)];
            }

            // Per-block scale (skin protection, then seed boost).
            // This is what BlockData stores and what the V7/V8
            // per-block stream serializes — it stays sparse and cheap.
            // The superblock scale (V9 map) is applied on top at
            // quantize time but is NOT stored per block; the decoder
            // reconstructs it from the map. Effective scale:
            // per-block wins when non-identity, else the block's
            // superblock scale. A Skin block gets quant scale 0.5
            // (index 0, luma-only); a block that is both skin and
            // seed takes the finer skin scale. The W+C3 drop mask
            // refines this: a Skin block the mask flags as a
            // false positive (wide flat component, or high chroma
            // gradient) keeps the identity scale instead.
            const size_t global_bx =
                static_cast<size_t>(tile_x) * (tile_size / 8) + bx;
            const size_t global_by =
                static_cast<size_t>(tile_y) * (tile_size / 8) + by;
            const bool skin_dropped =
                skin_drop_mask != nullptr &&
                skin_drop_mask[global_by * frame_blocks_x + global_bx] != 0;
            const bool is_skin_block =
                use_control_field && !skin_dropped &&
                control_field[by * blocks_x + bx].content == BlockContent::Skin;
            const uint8_t per_block_scale_index =
                is_skin_block ? 0
                : (seed_boost_tile && (by == 0 || bx == 0))
                    ? 2 : QuantTable::kQuantScaleIdentity;
            const uint8_t sb_scale_index =
                superblock_scale_for(superblock_scales, blocks_x, bx, by);
            const uint8_t block_scale_index =
                per_block_scale_index != QuantTable::kQuantScaleIdentity
                    ? per_block_scale_index : sb_scale_index;
            const float block_scale =
                QuantTable::kQuantScaleFactors[block_scale_index];
            auto rd = select_best_mode(original_block,
                                        has_above ? above : nullptr,
                                        has_left ? left : nullptr,
                                        above_left, lambda, max_val,
                                        quant_y, bit_depth, block_scale, y_model,
                                        use_haar);

            int16_t pred[64];
            predict_8x8(rd.mode, has_above ? above : nullptr,
                        has_left ? left : nullptr, above_left, pred, max_val);

            int16_t residual_block[64];
            for (int i = 0; i < 64; ++i) {
                residual_block[i] = original_block[i] - pred[i];
            }

            DctBlock dct_coeffs;
            for (int i = 0; i < 64; ++i) {
                dct_coeffs[i] = static_cast<float>(residual_block[i]);
            }
            transform_2d_forward(dct_coeffs, use_haar);

            auto& bd = y_blocks[by * blocks_x + bx];
            bd.mode = rd.mode;
            bd.quant_scale_index = per_block_scale_index;
            quant_y.quantize_scaled(dct_coeffs, bd.quantized, block_scale);
            clamp_quantized_to_stream_range(bd.quantized, bit_depth);

            DctBlock recon_dct;
            quant_y.dequantize_scaled(bd.quantized, recon_dct, block_scale);
            transform_2d_inverse(recon_dct, use_haar);

            for (int r = 0; r < 8; ++r) {
                for (int c = 0; c < 8; ++c) {
                    uint32_t px = bx0 + c;
                    uint32_t py = by0 + r;
                    if (px < tw && py < th) {
                        int16_t v = static_cast<int16_t>(
                            std::clamp(static_cast<int>(std::round(recon_dct[r * 8 + c]))
                                       + pred[r * 8 + c],
                                       0, static_cast<int>(max_val)));
                        reconstructed_y[py * tw + px] = v;
                    }
                }
            }
        }
    }
    };
    const auto phase_t1 = std::chrono::steady_clock::now();
    encode_luma_pass(nullptr);

    const int16_t chroma_mid = static_cast<int16_t>((static_cast<int>(max_val) + 1) / 2);
    std::vector<int16_t> tile_cb_data(chroma_tw * chroma_th, chroma_mid);
    std::vector<int16_t> tile_cr_data(chroma_tw * chroma_th, chroma_mid);
    std::vector<int16_t> reconstructed_cb(chroma_tw * chroma_th, chroma_mid);
    std::vector<int16_t> reconstructed_cr(chroma_tw * chroma_th, chroma_mid);

    const uint32_t chroma_src_w = subsampling == ChromaSubsampling::YUV420 ? (image_width + 1) / 2 : image_width;
    const uint32_t chroma_src_h = subsampling == ChromaSubsampling::YUV420 ? (image_height + 1) / 2 : image_height;
    const uint32_t chroma_x0 = subsampling == ChromaSubsampling::YUV420 ? x0 / 2 : x0;
    const uint32_t chroma_y0 = subsampling == ChromaSubsampling::YUV420 ? y0 / 2 : y0;

    for (uint32_t r = 0; r < chroma_th; ++r) {
        for (uint32_t c = 0; c < chroma_tw; ++c) {
            const uint32_t sy = chroma_y0 + r;
            const uint32_t sx = chroma_x0 + c;
            if (sy < chroma_src_h && sx < chroma_src_w) {
                tile_cb_data[r * chroma_tw + c] = cb_plane[sy * chroma_src_w + sx];
                tile_cr_data[r * chroma_tw + c] = cr_plane[sy * chroma_src_w + sx];
            }
        }
    }

    auto select_joint_chroma_mode = [&](const int16_t* cb_original,
                                        const int16_t* cb_above,
                                        const int16_t* cb_left,
                                        int16_t cb_above_left,
                                        const int16_t* cr_original,
                                        const int16_t* cr_above,
                                        const int16_t* cr_left,
                                        int16_t cr_above_left,
                                        float quant_scale = 1.0f,
                                        const int16_t* cb_cclm_pred = nullptr,
                                        const int16_t* cr_cclm_pred = nullptr,
                                        const TrueCostModel* cb_model = nullptr,
                                        const TrueCostModel* cr_model = nullptr) {
        RdResult best{PredMode::DC, 1.0e30f};
        int16_t cb_prediction[64];
        int16_t cr_prediction[64];

        // Quantization-aware, like select_best_mode: each plane's
        // residual is transformed, quantized, clamped, dequantized and
        // added back, so the cost uses the reconstructed block and the
        // quantized coefficients -- what the decoder and the stream
        // will actually see.
        auto plane_rd = [&](const int16_t* original, const int16_t* prediction,
                            float& ssd_out, DctBlockI16& quantized_out,
                            uint8_t& span_out) {
            int16_t residual[64];
            int16_t reconstructed[64];
            for (int i = 0; i < 64; ++i) {
                residual[i] = original[i] - prediction[i];
            }
            DctBlock dct_coeffs;
            for (int i = 0; i < 64; ++i) {
                dct_coeffs[i] = static_cast<float>(residual[i]);
            }
            transform_2d_forward(dct_coeffs, use_haar);
            DctBlockI16 quantized;
            quant_c.quantize_scaled(dct_coeffs, quantized, quant_scale);
            clamp_quantized_to_stream_range(quantized, bit_depth);
            DctBlock recon_dct;
            quant_c.dequantize_scaled(quantized, recon_dct, quant_scale);
            transform_2d_inverse(recon_dct, use_haar);
            for (int i = 0; i < 64; ++i) {
                const int value = static_cast<int>(std::lround(recon_dct[i])) + prediction[i];
                reconstructed[i] = static_cast<int16_t>(std::clamp(value, 0, static_cast<int>(max_val)));
            }
            ssd_out = compute_ssd_8x8(original, reconstructed);
            quantized_out = quantized;
            span_out = compute_coefficient_span(quantized);
        };

        for (int mode_index = 0; mode_index < static_cast<int>(PredMode::NUM_MODES); ++mode_index) {
            const PredMode mode = static_cast<PredMode>(mode_index);
            if (mode == PredMode::CCLM) {
                // CCLM predicts chroma from the co-located
                // reconstructed luma, not from the chroma neighbours,
                // so it uses the precomputed CCLM predictions.
                if (cb_cclm_pred == nullptr || cr_cclm_pred == nullptr) continue;
                std::memcpy(cb_prediction, cb_cclm_pred, sizeof(cb_prediction));
                std::memcpy(cr_prediction, cr_cclm_pred, sizeof(cr_prediction));
            } else {
                predict_8x8(mode, cb_above, cb_left, cb_above_left, cb_prediction, max_val);
                predict_8x8(mode, cr_above, cr_left, cr_above_left, cr_prediction, max_val);
            }

            float cb_ssd = 0, cr_ssd = 0;
            DctBlockI16 q_cb, q_cr;
            uint8_t sp_cb = 0, sp_cr = 0;
            plane_rd(cb_original, cb_prediction, cb_ssd, q_cb, sp_cb);
            plane_rd(cr_original, cr_prediction, cr_ssd, q_cr, sp_cr);

            const float distortion = cb_ssd + cr_ssd;
            float bits = 0.0f;
            if (cb_model != nullptr && cr_model != nullptr) {
                // #rdo: true joint cost — the mode and the joint span
                // are signalled once; each plane pays its own
                // coefficients up to the joint span. This replaces the
                // +6 CCLM patch with the true mode cost (the patch was
                // wrong both ways: horizon over by 4.03 bit/block,
                // ember/solis under by 0.81).
                const uint8_t joint_span = std::max(sp_cb, sp_cr);
                bits = cb_model->mode_cost[static_cast<int>(mode)] +
                       cb_model->span_cost[joint_span] +
                       cb_model->coeff_bits(q_cb, joint_span) +
                       cr_model->coeff_bits(q_cr, joint_span);
            } else {
                bits = estimate_bits_8x8(q_cb.data()) + estimate_bits_8x8(q_cr.data());
                if (mode == PredMode::CCLM) {
                    // The RDO above counts only coefficient bits, not the
                    // mode-stream cost. CCLM is a rarer symbol than the
                    // common intra modes, so signalling it costs more in
                    // the rANS mode stream. Charge ~6 bits so CCLM only
                    // wins when its coefficient saving exceeds the mode
                    // overhead; without this, marginal CCLM picks grew
                    // people photos (+0.6-0.8% at q85) even though the
                    // coefficient saving was real. (2 bits fixed q75 only;
                    // 4 bits fixed q85 but left mira +0.45% at q75.)
                    bits += 6.0f;
                }
            }
            const float cost = distortion + chroma_lambda * bits;
            if (cost < best.cost) {
                best.mode = mode;
                best.cost = cost;
            }
        }

        return best.mode;
    };

    auto encode_chroma_component = [&](const int16_t* original_block,
                                       const int16_t* prediction,
                                       BlockData& block_data,
                                       std::vector<int16_t>& reconstructed_plane,
                                       uint32_t bx0,
                                       uint32_t by0,
                                       float quant_scale) {
        int16_t residual_block[64];
        for (int i = 0; i < 64; ++i) {
            residual_block[i] = original_block[i] - prediction[i];
        }

        DctBlock dct_coeffs;
        for (int i = 0; i < 64; ++i) {
            dct_coeffs[i] = static_cast<float>(residual_block[i]);
        }
        transform_2d_forward(dct_coeffs, use_haar);
        // quant_scale is the EFFECTIVE scale (per-block or superblock);
        // block_data.quant_scale_index stores only the per-block part
        // for the V7/V8 stream, so it is not read here.
        quant_c.quantize_scaled(dct_coeffs, block_data.quantized, quant_scale);
        clamp_quantized_to_stream_range(block_data.quantized, bit_depth);

        DctBlock recon_dct;
        quant_c.dequantize_scaled(block_data.quantized, recon_dct, quant_scale);
        transform_2d_inverse(recon_dct, use_haar);

        for (int r = 0; r < 8; ++r) {
            for (int c = 0; c < 8; ++c) {
                const uint32_t px = bx0 + c;
                const uint32_t py = by0 + r;
                if (px < chroma_tw && py < chroma_th) {
                    const int value = static_cast<int>(std::round(recon_dct[r * 8 + c])) + prediction[r * 8 + c];
                    reconstructed_plane[py * chroma_tw + px] = static_cast<int16_t>(
                        std::clamp(value, 0, static_cast<int>(max_val)));
                }
            }
        }
    };

    // #rdo: same two-pass structure as the luma loop above.
    auto encode_chroma_pass = [&](const TrueCostModel* cb_model,
                                  const TrueCostModel* cr_model) {
    for (uint32_t by = 0; by < chroma_blocks_y; ++by) {
        for (uint32_t bx = 0; bx < chroma_blocks_x; ++bx) {
            int16_t original_cb_block[64] = {};
            int16_t original_cr_block[64] = {};
            const uint32_t bx0 = bx * 8;
            const uint32_t by0 = by * 8;

            for (int r = 0; r < 8; ++r) {
                for (int c = 0; c < 8; ++c) {
                    const uint32_t px = bx0 + c;
                    const uint32_t py = by0 + r;
                    if (px < chroma_tw && py < chroma_th) {
                        original_cb_block[r * 8 + c] = tile_cb_data[py * chroma_tw + px];
                        original_cr_block[r * 8 + c] = tile_cr_data[py * chroma_tw + px];
                    }
                }
            }

            int16_t cb_above[8] = {};
            int16_t cb_left[8] = {};
            int16_t cr_above[8] = {};
            int16_t cr_left[8] = {};
            int16_t cb_above_left = chroma_mid;
            int16_t cr_above_left = chroma_mid;
            const bool has_above = by > 0;
            const bool has_left = bx > 0;

            if (has_above) {
                for (int c = 0; c < 8; ++c) {
                    const uint32_t px = bx0 + c;
                    if (px < chroma_tw) {
                        cb_above[c] = reconstructed_cb[(by0 - 1) * chroma_tw + px];
                        cr_above[c] = reconstructed_cr[(by0 - 1) * chroma_tw + px];
                    }
                }
            }
            if (has_left) {
                for (int r = 0; r < 8; ++r) {
                    const uint32_t py = by0 + r;
                    if (py < chroma_th) {
                        cb_left[r] = reconstructed_cb[py * chroma_tw + (bx0 - 1)];
                        cr_left[r] = reconstructed_cr[py * chroma_tw + (bx0 - 1)];
                    }
                }
            }
            if (has_above && has_left) {
                cb_above_left = reconstructed_cb[(by0 - 1) * chroma_tw + (bx0 - 1)];
                cr_above_left = reconstructed_cr[(by0 - 1) * chroma_tw + (bx0 - 1)];
            }

            // The control field is luma-block indexed. In YUV444 the
            // chroma block (bx,by) is the same block; in YUV420 it
            // covers luma blocks (2bx,2by)..(2bx+1,2by+1), so use the
            // top-left one as representative.
            const uint32_t luma_bx =
                subsampling == ChromaSubsampling::YUV420 ? bx * 2 : bx;
            const uint32_t luma_by =
                subsampling == ChromaSubsampling::YUV420 ? by * 2 : by;
            // Per-block scale (seed boost only) for the stream; the
            // effective scale (per-block or superblock) for quantize.
            const uint8_t c_per_block_scale_index =
                (seed_boost_tile && (by == 0 || bx == 0))
                    ? 2 : QuantTable::kQuantScaleIdentity;
            const uint8_t c_sb_scale_index =
                superblock_scale_for(superblock_scales, blocks_x, luma_bx, luma_by);
            const uint8_t c_block_scale_index =
                c_per_block_scale_index != QuantTable::kQuantScaleIdentity
                    ? c_per_block_scale_index : c_sb_scale_index;
            const float c_block_scale =
                QuantTable::kQuantScaleFactors[c_block_scale_index];
            // CCLM predictions for this chroma block (from the
            // co-located reconstructed luma). Computed here so the
            // RDO can try CCLM alongside the intra modes. Only when
            // CCLM is enabled; otherwise the RDO never sees it and
            // the encoder never emits layout V10.
            int16_t cb_cclm_pred[64];
            int16_t cr_cclm_pred[64];
            const int16_t* cb_cclm_ptr = nullptr;
            const int16_t* cr_cclm_ptr = nullptr;
            if (use_cclm) {
                predict_chroma_block_cclm(reconstructed_y.data(), tw, th,
                                          reconstructed_cb.data(), chroma_tw, chroma_th,
                                          bx, by, subsampling, cb_cclm_pred, max_val);
                predict_chroma_block_cclm(reconstructed_y.data(), tw, th,
                                          reconstructed_cr.data(), chroma_tw, chroma_th,
                                          bx, by, subsampling, cr_cclm_pred, max_val);
                cb_cclm_ptr = cb_cclm_pred;
                cr_cclm_ptr = cr_cclm_pred;
            }
            const PredMode chroma_mode = select_joint_chroma_mode(
                original_cb_block,
                has_above ? cb_above : nullptr,
                has_left ? cb_left : nullptr,
                cb_above_left,
                original_cr_block,
                has_above ? cr_above : nullptr,
                has_left ? cr_left : nullptr,
                cr_above_left,
                c_block_scale,
                cb_cclm_ptr,
                cr_cclm_ptr,
                cb_model,
                cr_model);

            int16_t cb_prediction[64];
            int16_t cr_prediction[64];
            if (chroma_mode == PredMode::CCLM) {
                std::memcpy(cb_prediction, cb_cclm_pred, sizeof(cb_prediction));
                std::memcpy(cr_prediction, cr_cclm_pred, sizeof(cr_prediction));
            } else {
                predict_8x8(chroma_mode, has_above ? cb_above : nullptr,
                            has_left ? cb_left : nullptr, cb_above_left, cb_prediction, max_val);
                predict_8x8(chroma_mode, has_above ? cr_above : nullptr,
                            has_left ? cr_left : nullptr, cr_above_left, cr_prediction, max_val);
            }

            auto& cb_block = cb_blocks[by * chroma_blocks_x + bx];
            auto& cr_block = cr_blocks[by * chroma_blocks_x + bx];
            cb_block.mode = chroma_mode;
            cr_block.mode = chroma_mode;
            if (chroma_mode == PredMode::CCLM) uses_cclm = true;
            cb_block.quant_scale_index = c_per_block_scale_index;
            cr_block.quant_scale_index = c_per_block_scale_index;

            encode_chroma_component(original_cb_block, cb_prediction, cb_block, reconstructed_cb, bx0, by0, c_block_scale);
            encode_chroma_component(original_cr_block, cr_prediction, cr_block, reconstructed_cr, bx0, by0, c_block_scale);
        }
    }
    };
    encode_chroma_pass(nullptr, nullptr);

    // #rdo: pass 2 — fit the true-cost models on the pass-1 blocks,
    // then re-run both RDO loops with true costing. Reconstructions
    // are reset first so pass 2 sees the same starting state as
    // pass 1 (intra prediction reads the reconstructions).
    auto modes_of = [](const std::vector<BlockData>& blocks) {
        std::vector<PredMode> modes;
        modes.reserve(blocks.size());
        for (const auto& b : blocks) modes.push_back(b.mode);
        return modes;
    };
    auto spans_of = [](const std::vector<BlockData>& blocks) {
        std::vector<uint8_t> spans;
        spans.reserve(blocks.size());
        for (const auto& b : blocks) spans.push_back(compute_coefficient_span(b.quantized));
        return spans;
    };
    const std::vector<uint8_t> y_spans_p1 = spans_of(y_blocks);
    std::vector<uint8_t> c_spans_p1;
    c_spans_p1.reserve(cb_blocks.size());
    for (size_t i = 0; i < cb_blocks.size(); ++i) {
        c_spans_p1.push_back(std::max(compute_coefficient_span(cb_blocks[i].quantized),
                                      compute_coefficient_span(cr_blocks[i].quantized)));
    }
    // #rdo (iterasi 1): shrinkage weight for the per-tile true-cost
    // model (TrueCostModel::build): per-position magnitude tables are
    // blended with the per-band pooled prior. 0 = v1 (peaked tables,
    // flattens smooth gradients one level). Value chosen by measurement
    // on the 3 failing gate tests + corpus saving (see the iteration
    // report); the lambda-0.54 variant was measured and rejected, do not
    // re-try it.
    constexpr float kTrueCostShrinkBeta = 0.25f;
    // #rdo (iterasi 1): shrinkage weight for mode/span tables toward
    // the uniform prior. Magnitude shrinkage alone fixed WCG but left
    // the ramp and edge scenes bit-identical, so the binding penalty
    // there is in mode/span.
    constexpr float kTrueCostModeSpanBeta = 0.50f;
    // #rdo (iterasi 1): shrinkage weight for the DC magnitude toward
    // a flat prior over the observed DC range (see TrueCostModel::build).
    constexpr float kTrueCostDcBeta = 0.50f;
    // #rdo (iterasi 1): homogeneous-tile guard — skip pass 2 when the
    // pass-1 luma blocks are almost all near-DC-only (mean span <= 2.0).
    // On such tiles the per-tile model is extremely peaked (mean
    // ~2-5 bits/block vs >=16 on photos) and pass 2 flattens real
    // gradients one level; pass 1 (the stock estimator) passes the
    // gates on them. Measured separation (logs/corpus_debug_iter1.log
    // + gate probe): synthetic ramp/edge/wcg tiles mean span 0.01-1.07;
    // photo/OOC tiles >= 3.86 (textui 10.10-11.29, so a span-0
    // fraction alone would NOT separate it). The threshold sits ~2x
    // from both sides. Guarding only ever restores stock behaviour on
    // that tile — never wrong, at most less gain.
    double y_mean_span_p1 = 0.0;
    for (uint8_t s : y_spans_p1) y_mean_span_p1 += s;
    if (!y_spans_p1.empty()) y_mean_span_p1 /= static_cast<double>(y_spans_p1.size());
    const bool homogeneous_tile = y_mean_span_p1 <= 2.0;
    if (!homogeneous_tile) {
        TrueCostModel y_model, cb_model, cr_model;
        y_model.build(modes_of(y_blocks), y_spans_p1, collect_quantized_blocks(y_blocks),
                      kTrueCostShrinkBeta, kTrueCostModeSpanBeta, kTrueCostDcBeta);
        cb_model.build(modes_of(cb_blocks), c_spans_p1, collect_quantized_blocks(cb_blocks),
                       kTrueCostShrinkBeta, kTrueCostModeSpanBeta, kTrueCostDcBeta);
        cr_model.build(modes_of(cr_blocks), c_spans_p1, collect_quantized_blocks(cr_blocks),
                       kTrueCostShrinkBeta, kTrueCostModeSpanBeta, kTrueCostDcBeta);

        std::fill(reconstructed_y.begin(), reconstructed_y.end(), 0);
        std::fill(reconstructed_cb.begin(), reconstructed_cb.end(), chroma_mid);
        std::fill(reconstructed_cr.begin(), reconstructed_cr.end(), chroma_mid);
        uses_cclm = false;
        encode_luma_pass(&y_model);
        encode_chroma_pass(&cb_model, &cr_model);
    }  // !homogeneous_tile: pass-1 blocks stand (stock behaviour)

    std::vector<int16_t> tile_alpha_data;
    std::vector<int16_t> reconstructed_alpha;
    if (has_alpha) {
        tile_alpha_data.assign(tw * th, max_val);
        reconstructed_alpha.assign(tw * th, max_val);
        for (uint32_t r = 0; r < th; ++r) {
            for (uint32_t c = 0; c < tw; ++c) {
                tile_alpha_data[r * tw + c] = alpha_plane[(y0 + r) * image_width + (x0 + c)];
            }
        }

        for (uint32_t by = 0; by < blocks_y; ++by) {
            for (uint32_t bx = 0; bx < blocks_x; ++bx) {
                int16_t original_block[64] = {};
                uint32_t bx0 = bx * 8;
                uint32_t by0 = by * 8;

                for (int r = 0; r < 8; ++r) {
                    for (int c = 0; c < 8; ++c) {
                        uint32_t px = bx0 + c;
                        uint32_t py = by0 + r;
                        if (px < tw && py < th) {
                            original_block[r * 8 + c] = tile_alpha_data[py * tw + px];
                        }
                    }
                }

                int16_t above[8] = {};
                int16_t left[8] = {};
                int16_t above_left = max_val;
                bool has_above = by > 0;
                bool has_left = bx > 0;

                if (has_above) {
                    for (int c = 0; c < 8; ++c) {
                        uint32_t px = bx0 + c;
                        if (px < tw) {
                            above[c] = reconstructed_alpha[(by0 - 1) * tw + px];
                        }
                    }
                }
                if (has_left) {
                    for (int r = 0; r < 8; ++r) {
                        uint32_t py = by0 + r;
                        if (py < th) {
                            left[r] = reconstructed_alpha[py * tw + (bx0 - 1)];
                        }
                    }
                }
                if (has_above && has_left) {
                    above_left = reconstructed_alpha[(by0 - 1) * tw + (bx0 - 1)];
                }

                auto rd = select_best_mode(original_block,
                                            has_above ? above : nullptr,
                                            has_left ? left : nullptr,
                                            above_left, lambda, max_val,
                                            quant_a, bit_depth, 1.0f, nullptr,
                                            use_haar);

                int16_t pred[64];
                predict_8x8(rd.mode, has_above ? above : nullptr,
                            has_left ? left : nullptr, above_left, pred, max_val);

                int16_t residual_block[64];
                for (int i = 0; i < 64; ++i) {
                    residual_block[i] = original_block[i] - pred[i];
                }

                DctBlock dct_coeffs;
                for (int i = 0; i < 64; ++i) {
                    dct_coeffs[i] = static_cast<float>(residual_block[i]);
                }
                transform_2d_forward(dct_coeffs, use_haar);

                auto& bd = a_blocks[by * blocks_x + bx];
                bd.mode = rd.mode;
                quant_a.quantize(dct_coeffs, bd.quantized);
                clamp_quantized_to_stream_range(bd.quantized, bit_depth);

                DctBlock recon_dct;
                quant_a.dequantize(bd.quantized, recon_dct);
                transform_2d_inverse(recon_dct, use_haar);

                for (int r = 0; r < 8; ++r) {
                    for (int c = 0; c < 8; ++c) {
                        uint32_t px = bx0 + c;
                        uint32_t py = by0 + r;
                        if (px < tw && py < th) {
                            int16_t v = static_cast<int16_t>(
                                std::clamp(static_cast<int>(std::round(recon_dct[r * 8 + c]))
                                           + pred[r * 8 + c],
                                           0, static_cast<int>(max_val)));
                            reconstructed_alpha[py * tw + px] = v;
                        }
                    }
                }
            }
        }
    }

    const auto phase_t2 = std::chrono::steady_clock::now();
    ByteWriter tile_writer;

    // TileStats checkpoints (Phase 1 diagnostic): record the writer size
    // at each section boundary, so the breakdown is exact.
    size_t mark = 0;
    auto mark_bytes = [&]() {
        const size_t now = tile_writer.size();
        const size_t delta = now - mark;
        mark = now;
        return delta;
    };

    for (int i = 0; i < 64; ++i) tile_writer.write_u16(quant_y.step(i));
    for (int i = 0; i < 64; ++i) tile_writer.write_u16(quant_c.step(i));
    const size_t quant_table_bytes = mark_bytes();

    tile_writer.write_u16(static_cast<uint16_t>(blocks_x));
    tile_writer.write_u16(static_cast<uint16_t>(blocks_y));
    tile_writer.write_u16(static_cast<uint16_t>(chroma_blocks_x));
    tile_writer.write_u16(static_cast<uint16_t>(chroma_blocks_y));
    const size_t block_dims_bytes = mark_bytes();

    std::vector<uint8_t> y_spans;
    y_spans.reserve(y_blocks.size());
    for (const auto& block : y_blocks) {
        y_spans.push_back(compute_coefficient_span(block.quantized));
    }

    std::vector<uint8_t> chroma_spans;
    chroma_spans.reserve(cb_blocks.size());
    for (size_t i = 0; i < cb_blocks.size(); ++i) {
        const uint8_t cb_span = compute_coefficient_span(cb_blocks[i].quantized);
        const uint8_t cr_span = compute_coefficient_span(cr_blocks[i].quantized);
        chroma_spans.push_back(std::max(cb_span, cr_span));
    }

    std::vector<uint8_t> alpha_spans;
    if (has_alpha) {
        alpha_spans.reserve(a_blocks.size());
        for (const auto& block : a_blocks) {
            alpha_spans.push_back(compute_coefficient_span(block.quantized));
        }
    }

    const uint8_t y_max_coeff_span = y_spans.empty()
        ? 0
        : *std::max_element(y_spans.begin(), y_spans.end());
    const uint8_t chroma_max_coeff_span = chroma_spans.empty()
        ? 0
        : *std::max_element(chroma_spans.begin(), chroma_spans.end());
    const uint8_t alpha_max_coeff_span = alpha_spans.empty()
        ? 0
        : *std::max_element(alpha_spans.begin(), alpha_spans.end());
    const size_t plane_extent_overhead = 2u + (has_alpha ? 1u : 0u);
    const size_t estimated_plane_extent_savings =
        static_cast<size_t>(64 - y_max_coeff_span) * 7u +
        static_cast<size_t>(64 - chroma_max_coeff_span) * 14u +
        static_cast<size_t>(64 - alpha_max_coeff_span) * (has_alpha ? 7u : 0u);
    const bool use_plane_max_coeff_spans = estimated_plane_extent_savings > plane_extent_overhead;
    const size_t legacy_span_stream_bytes =
        sizeof(uint16_t) + packed_coefficient_span_bytes(y_spans.size()) +
        sizeof(uint16_t) + packed_coefficient_span_bytes(chroma_spans.size()) +
        (has_alpha ? sizeof(uint16_t) + packed_coefficient_span_bytes(alpha_spans.size()) : 0u);
    auto adaptive_y_span_bytes = adaptive_coefficient_span_stream_bytes(y_spans);
    if (!adaptive_y_span_bytes) {
        return std::unexpected(adaptive_y_span_bytes.error());
    }
    auto adaptive_chroma_span_bytes = adaptive_coefficient_span_stream_bytes(chroma_spans);
    if (!adaptive_chroma_span_bytes) {
        return std::unexpected(adaptive_chroma_span_bytes.error());
    }
    size_t adaptive_alpha_span_bytes = 0;
    if (has_alpha) {
        auto encoded_alpha_span_bytes = adaptive_coefficient_span_stream_bytes(alpha_spans);
        if (!encoded_alpha_span_bytes) {
            return std::unexpected(encoded_alpha_span_bytes.error());
        }
        adaptive_alpha_span_bytes = *encoded_alpha_span_bytes;
    }
    const size_t adaptive_span_stream_bytes =
        *adaptive_y_span_bytes + *adaptive_chroma_span_bytes +
        adaptive_alpha_span_bytes;
    const size_t adaptive_span_layout_overhead = 1u;
    const bool use_adaptive_span_streams =
        adaptive_span_stream_bytes + adaptive_span_layout_overhead < legacy_span_stream_bytes;
    const auto y_quantized_blocks = collect_quantized_blocks(y_blocks);
    const auto cb_quantized_blocks = collect_quantized_blocks(cb_blocks);
    const auto cr_quantized_blocks = collect_quantized_blocks(cr_blocks);
    const auto a_quantized_blocks = has_alpha ? collect_quantized_blocks(a_blocks) : std::vector<DctBlockI16>{};

    const LossyCoeffStreamConfig legacy_coeff_config{
        .use_plane_max_coeff_span = use_plane_max_coeff_spans,
        .split_magnitude_signs = false,
        .bit_depth = bit_depth,
    };
    const LossyCoeffStreamConfig split_coeff_config{
        .use_plane_max_coeff_span = use_plane_max_coeff_spans,
        .split_magnitude_signs = true,
        .bit_depth = bit_depth,
    };

    auto y_legacy_coeff_payload = encode_lossy_plane_payload(y_quantized_blocks, y_spans, y_max_coeff_span, legacy_coeff_config);
    if (!y_legacy_coeff_payload) {
        return std::unexpected(y_legacy_coeff_payload.error());
    }
    auto cb_legacy_coeff_payload = encode_lossy_plane_payload(cb_quantized_blocks, chroma_spans, chroma_max_coeff_span, legacy_coeff_config);
    if (!cb_legacy_coeff_payload) {
        return std::unexpected(cb_legacy_coeff_payload.error());
    }
    auto cr_legacy_coeff_payload = encode_lossy_plane_payload(cr_quantized_blocks, chroma_spans, chroma_max_coeff_span, legacy_coeff_config);
    if (!cr_legacy_coeff_payload) {
        return std::unexpected(cr_legacy_coeff_payload.error());
    }
    Result<std::vector<uint8_t>> alpha_legacy_coeff_payload = std::vector<uint8_t>{};
    if (has_alpha) {
        alpha_legacy_coeff_payload = encode_lossy_plane_payload(a_quantized_blocks, alpha_spans, alpha_max_coeff_span, legacy_coeff_config);
        if (!alpha_legacy_coeff_payload) {
            return std::unexpected(alpha_legacy_coeff_payload.error());
        }
    }

    auto y_split_coeff_payload = encode_lossy_plane_payload(y_quantized_blocks, y_spans, y_max_coeff_span, split_coeff_config);
    if (!y_split_coeff_payload) {
        return std::unexpected(y_split_coeff_payload.error());
    }
    auto cb_split_coeff_payload = encode_lossy_plane_payload(cb_quantized_blocks, chroma_spans, chroma_max_coeff_span, split_coeff_config);
    if (!cb_split_coeff_payload) {
        return std::unexpected(cb_split_coeff_payload.error());
    }
    auto cr_split_coeff_payload = encode_lossy_plane_payload(cr_quantized_blocks, chroma_spans, chroma_max_coeff_span, split_coeff_config);
    if (!cr_split_coeff_payload) {
        return std::unexpected(cr_split_coeff_payload.error());
    }
    Result<std::vector<uint8_t>> alpha_split_coeff_payload = std::vector<uint8_t>{};
    if (has_alpha) {
        alpha_split_coeff_payload = encode_lossy_plane_payload(a_quantized_blocks, alpha_spans, alpha_max_coeff_span, split_coeff_config);
        if (!alpha_split_coeff_payload) {
            return std::unexpected(alpha_split_coeff_payload.error());
        }
    }

    const size_t legacy_coeff_payload_bytes =
        y_legacy_coeff_payload->size() +
        cb_legacy_coeff_payload->size() +
        cr_legacy_coeff_payload->size() +
        (has_alpha ? alpha_legacy_coeff_payload->size() : 0u);
    const size_t split_coeff_payload_bytes =
        y_split_coeff_payload->size() +
        cb_split_coeff_payload->size() +
        cr_split_coeff_payload->size() +
        (has_alpha ? alpha_split_coeff_payload->size() : 0u);
    const size_t split_sign_layout_overhead = use_adaptive_span_streams ? 0u : 1u;
    const bool use_split_magnitude_signs =
        split_coeff_payload_bytes + split_sign_layout_overhead < legacy_coeff_payload_bytes;

    const auto& selected_y_coeff_payload = use_split_magnitude_signs ? *y_split_coeff_payload
                                                                     : *y_legacy_coeff_payload;
    const auto& selected_alpha_coeff_payload = use_split_magnitude_signs ? *alpha_split_coeff_payload
                                                                         : *alpha_legacy_coeff_payload;
    const LossyCoeffStreamConfig selected_coeff_config = use_split_magnitude_signs
        ? split_coeff_config
        : legacy_coeff_config;

    auto shared_legacy_chroma_payload = encode_lossy_chroma_payload(
        cb_quantized_blocks, cr_quantized_blocks, chroma_spans, chroma_max_coeff_span, legacy_coeff_config);
    if (!shared_legacy_chroma_payload) {
        return std::unexpected(shared_legacy_chroma_payload.error());
    }
    auto shared_split_chroma_payload = encode_lossy_chroma_payload(
        cb_quantized_blocks, cr_quantized_blocks, chroma_spans, chroma_max_coeff_span, split_coeff_config);
    if (!shared_split_chroma_payload) {
        return std::unexpected(shared_split_chroma_payload.error());
    }
    const auto& selected_independent_cb_payload = use_split_magnitude_signs ? *cb_split_coeff_payload
                                                                            : *cb_legacy_coeff_payload;
    const auto& selected_independent_cr_payload = use_split_magnitude_signs ? *cr_split_coeff_payload
                                                                            : *cr_legacy_coeff_payload;
    const auto& selected_shared_chroma_payload = use_split_magnitude_signs ? *shared_split_chroma_payload
                                                                           : *shared_legacy_chroma_payload;
    const size_t independent_chroma_payload_bytes =
        selected_independent_cb_payload.size() + selected_independent_cr_payload.size();
    const size_t shared_chroma_layout_overhead =
        (use_adaptive_span_streams || use_split_magnitude_signs) ? 0u : 1u;
    const bool base_use_shared_chroma_coeff_tables =
        selected_shared_chroma_payload.size() + shared_chroma_layout_overhead < independent_chroma_payload_bytes;
    const size_t base_chroma_coeff_payload_bytes = base_use_shared_chroma_coeff_tables
        ? selected_shared_chroma_payload.size()
        : independent_chroma_payload_bytes;
    const size_t base_lossy_syntax_bytes =
        (use_adaptive_span_streams || use_split_magnitude_signs || base_use_shared_chroma_coeff_tables) ? 1u : 0u;
    const size_t base_coeff_payload_bytes =
        selected_y_coeff_payload.size() +
        base_chroma_coeff_payload_bytes +
        (has_alpha ? selected_alpha_coeff_payload.size() : 0u) +
        base_lossy_syntax_bytes;

    LossyCoeffStreamConfig bank_coeff_config = selected_coeff_config;
    bank_coeff_config.use_table_bank = true;
    bank_coeff_config.use_table_cluster_selection = true;
    bank_coeff_config.use_parametric_m3_tables = true;  // #m3

    auto y_banked_coeff_payload = encode_lossy_plane_payload(y_quantized_blocks, y_spans, y_max_coeff_span, bank_coeff_config);
    if (!y_banked_coeff_payload) {
        return std::unexpected(y_banked_coeff_payload.error());
    }
    auto cb_banked_coeff_payload = encode_lossy_plane_payload(cb_quantized_blocks, chroma_spans, chroma_max_coeff_span, bank_coeff_config);
    if (!cb_banked_coeff_payload) {
        return std::unexpected(cb_banked_coeff_payload.error());
    }
    auto cr_banked_coeff_payload = encode_lossy_plane_payload(cr_quantized_blocks, chroma_spans, chroma_max_coeff_span, bank_coeff_config);
    if (!cr_banked_coeff_payload) {
        return std::unexpected(cr_banked_coeff_payload.error());
    }
    Result<std::vector<uint8_t>> alpha_banked_coeff_payload = std::vector<uint8_t>{};
    if (has_alpha) {
        alpha_banked_coeff_payload = encode_lossy_plane_payload(a_quantized_blocks, alpha_spans, alpha_max_coeff_span, bank_coeff_config);
        if (!alpha_banked_coeff_payload) {
            return std::unexpected(alpha_banked_coeff_payload.error());
        }
    }
    auto shared_banked_chroma_payload = encode_lossy_chroma_payload(
        cb_quantized_blocks, cr_quantized_blocks, chroma_spans, chroma_max_coeff_span, bank_coeff_config);
    if (!shared_banked_chroma_payload) {
        return std::unexpected(shared_banked_chroma_payload.error());
    }

    const bool banked_use_shared_chroma_coeff_tables =
        shared_banked_chroma_payload->size() <
        cb_banked_coeff_payload->size() + cr_banked_coeff_payload->size();
    const size_t banked_chroma_coeff_payload_bytes = banked_use_shared_chroma_coeff_tables
        ? shared_banked_chroma_payload->size()
        : (cb_banked_coeff_payload->size() + cr_banked_coeff_payload->size());
    const size_t banked_coeff_payload_bytes =
        y_banked_coeff_payload->size() +
        banked_chroma_coeff_payload_bytes +
        (has_alpha ? alpha_banked_coeff_payload->size() : 0u) +
        1u;
    const bool use_coefficient_table_bank = banked_coeff_payload_bytes < base_coeff_payload_bytes;
    const size_t selected_coeff_payload_bytes = use_coefficient_table_bank
        ? banked_coeff_payload_bytes
        : base_coeff_payload_bytes;

    LossyCoeffStreamConfig elided_coeff_config = selected_coeff_config;
    elided_coeff_config.use_table_bank = use_coefficient_table_bank;
    elided_coeff_config.use_table_cluster_selection = use_coefficient_table_bank;
    elided_coeff_config.use_parametric_m3_tables = use_coefficient_table_bank;  // #m3
    elided_coeff_config.elide_single_symbol_streams = true;

    auto y_elided_coeff_payload = encode_lossy_plane_payload(y_quantized_blocks, y_spans, y_max_coeff_span, elided_coeff_config);
    if (!y_elided_coeff_payload) {
        return std::unexpected(y_elided_coeff_payload.error());
    }
    auto cb_elided_coeff_payload = encode_lossy_plane_payload(cb_quantized_blocks, chroma_spans, chroma_max_coeff_span, elided_coeff_config);
    if (!cb_elided_coeff_payload) {
        return std::unexpected(cb_elided_coeff_payload.error());
    }
    auto cr_elided_coeff_payload = encode_lossy_plane_payload(cr_quantized_blocks, chroma_spans, chroma_max_coeff_span, elided_coeff_config);
    if (!cr_elided_coeff_payload) {
        return std::unexpected(cr_elided_coeff_payload.error());
    }
    Result<std::vector<uint8_t>> alpha_elided_coeff_payload = std::vector<uint8_t>{};
    if (has_alpha) {
        alpha_elided_coeff_payload = encode_lossy_plane_payload(a_quantized_blocks, alpha_spans, alpha_max_coeff_span, elided_coeff_config);
        if (!alpha_elided_coeff_payload) {
            return std::unexpected(alpha_elided_coeff_payload.error());
        }
    }
    auto shared_elided_chroma_payload = encode_lossy_chroma_payload(
        cb_quantized_blocks, cr_quantized_blocks, chroma_spans, chroma_max_coeff_span, elided_coeff_config);
    if (!shared_elided_chroma_payload) {
        return std::unexpected(shared_elided_chroma_payload.error());
    }
    const bool elided_use_shared_chroma_coeff_tables =
        shared_elided_chroma_payload->size() <
        cb_elided_coeff_payload->size() + cr_elided_coeff_payload->size();
    const size_t elided_chroma_coeff_payload_bytes = elided_use_shared_chroma_coeff_tables
        ? shared_elided_chroma_payload->size()
        : (cb_elided_coeff_payload->size() + cr_elided_coeff_payload->size());
    const size_t elided_coeff_payload_bytes =
        y_elided_coeff_payload->size() +
        elided_chroma_coeff_payload_bytes +
        (has_alpha ? alpha_elided_coeff_payload->size() : 0u) +
        1u;
    const bool use_elide_single_symbol_streams =
        elided_coeff_payload_bytes < selected_coeff_payload_bytes;

    const bool current_use_shared_chroma_coeff_tables = use_elide_single_symbol_streams
        ? elided_use_shared_chroma_coeff_tables
        : (use_coefficient_table_bank ? banked_use_shared_chroma_coeff_tables
                                      : base_use_shared_chroma_coeff_tables);
    const auto& current_y_coeff_payload = use_elide_single_symbol_streams
        ? *y_elided_coeff_payload
        : (use_coefficient_table_bank ? *y_banked_coeff_payload
                                      : selected_y_coeff_payload);
    const auto& current_alpha_coeff_payload = use_elide_single_symbol_streams
        ? *alpha_elided_coeff_payload
        : (use_coefficient_table_bank ? *alpha_banked_coeff_payload
                                      : selected_alpha_coeff_payload);
    const auto& current_independent_cb_payload = use_elide_single_symbol_streams
        ? *cb_elided_coeff_payload
        : (use_coefficient_table_bank ? *cb_banked_coeff_payload
                                      : selected_independent_cb_payload);
    const auto& current_independent_cr_payload = use_elide_single_symbol_streams
        ? *cr_elided_coeff_payload
        : (use_coefficient_table_bank ? *cr_banked_coeff_payload
                                      : selected_independent_cr_payload);
    const auto& current_shared_chroma_payload = use_elide_single_symbol_streams
        ? *shared_elided_chroma_payload
        : (use_coefficient_table_bank ? *shared_banked_chroma_payload
                                      : selected_shared_chroma_payload);
    const size_t current_coeff_payload_bytes = use_elide_single_symbol_streams
        ? elided_coeff_payload_bytes
        : selected_coeff_payload_bytes;

    LossyCoeffStreamConfig significance_coeff_config = selected_coeff_config;
    significance_coeff_config.use_table_bank = use_coefficient_table_bank;
    significance_coeff_config.use_table_cluster_selection = use_coefficient_table_bank;
    significance_coeff_config.use_parametric_m3_tables = use_coefficient_table_bank;  // #m3
    significance_coeff_config.elide_single_symbol_streams = use_elide_single_symbol_streams;
    significance_coeff_config.use_significance_maps = true;

    auto y_significance_coeff_payload = encode_lossy_plane_payload(
        y_quantized_blocks, y_spans, y_max_coeff_span, significance_coeff_config);
    if (!y_significance_coeff_payload) {
        return std::unexpected(y_significance_coeff_payload.error());
    }
    auto cb_significance_coeff_payload = encode_lossy_plane_payload(
        cb_quantized_blocks, chroma_spans, chroma_max_coeff_span, significance_coeff_config);
    if (!cb_significance_coeff_payload) {
        return std::unexpected(cb_significance_coeff_payload.error());
    }
    auto cr_significance_coeff_payload = encode_lossy_plane_payload(
        cr_quantized_blocks, chroma_spans, chroma_max_coeff_span, significance_coeff_config);
    if (!cr_significance_coeff_payload) {
        return std::unexpected(cr_significance_coeff_payload.error());
    }
    Result<std::vector<uint8_t>> alpha_significance_coeff_payload = std::vector<uint8_t>{};
    if (has_alpha) {
        alpha_significance_coeff_payload = encode_lossy_plane_payload(
            a_quantized_blocks, alpha_spans, alpha_max_coeff_span, significance_coeff_config);
        if (!alpha_significance_coeff_payload) {
            return std::unexpected(alpha_significance_coeff_payload.error());
        }
    }
    auto shared_significance_chroma_payload = encode_lossy_chroma_payload(
        cb_quantized_blocks, cr_quantized_blocks, chroma_spans, chroma_max_coeff_span, significance_coeff_config);
    if (!shared_significance_chroma_payload) {
        return std::unexpected(shared_significance_chroma_payload.error());
    }
    const bool significance_use_shared_chroma_coeff_tables =
        shared_significance_chroma_payload->size() <
        cb_significance_coeff_payload->size() + cr_significance_coeff_payload->size();
    const size_t significance_chroma_coeff_payload_bytes = significance_use_shared_chroma_coeff_tables
        ? shared_significance_chroma_payload->size()
        : (cb_significance_coeff_payload->size() + cr_significance_coeff_payload->size());
    const size_t significance_coeff_payload_bytes =
        y_significance_coeff_payload->size() +
        significance_chroma_coeff_payload_bytes +
        (has_alpha ? alpha_significance_coeff_payload->size() : 0u) +
        1u;
    const bool use_coefficient_significance_maps =
        significance_coeff_payload_bytes < current_coeff_payload_bytes;

    const bool use_shared_chroma_coeff_tables = use_coefficient_significance_maps
        ? significance_use_shared_chroma_coeff_tables
        : current_use_shared_chroma_coeff_tables;
    const auto& final_y_coeff_payload = use_coefficient_significance_maps
        ? *y_significance_coeff_payload
        : current_y_coeff_payload;
    const auto& final_alpha_coeff_payload = use_coefficient_significance_maps
        ? *alpha_significance_coeff_payload
        : current_alpha_coeff_payload;
    const auto& final_independent_cb_payload = use_coefficient_significance_maps
        ? *cb_significance_coeff_payload
        : current_independent_cb_payload;
    const auto& final_independent_cr_payload = use_coefficient_significance_maps
        ? *cr_significance_coeff_payload
        : current_independent_cr_payload;
    const auto& final_shared_chroma_payload = use_coefficient_significance_maps
        ? *shared_significance_chroma_payload
        : current_shared_chroma_payload;
    const size_t significance_selected_coeff_payload_bytes = use_coefficient_significance_maps
        ? significance_coeff_payload_bytes
        : current_coeff_payload_bytes;

    bool use_adaptive_coefficient_signs = false;
    Result<std::vector<uint8_t>> y_sign_mode_coeff_payload = std::vector<uint8_t>{};
    Result<std::vector<uint8_t>> cb_sign_mode_coeff_payload = std::vector<uint8_t>{};
    Result<std::vector<uint8_t>> cr_sign_mode_coeff_payload = std::vector<uint8_t>{};
    Result<std::vector<uint8_t>> alpha_sign_mode_coeff_payload = std::vector<uint8_t>{};
    Result<std::vector<uint8_t>> shared_sign_mode_chroma_payload = std::vector<uint8_t>{};
    bool sign_modes_use_shared_chroma_coeff_tables = use_shared_chroma_coeff_tables;

    if (use_split_magnitude_signs) {
        LossyCoeffStreamConfig sign_mode_coeff_config = selected_coeff_config;
        sign_mode_coeff_config.use_table_bank = use_coefficient_table_bank;
        sign_mode_coeff_config.use_table_cluster_selection = use_coefficient_table_bank;
        sign_mode_coeff_config.use_parametric_m3_tables = use_coefficient_table_bank;  // #m3
        sign_mode_coeff_config.elide_single_symbol_streams = use_elide_single_symbol_streams;
        sign_mode_coeff_config.use_significance_maps = use_coefficient_significance_maps;
        sign_mode_coeff_config.use_adaptive_sign_streams = true;

        y_sign_mode_coeff_payload = encode_lossy_plane_payload(
            y_quantized_blocks, y_spans, y_max_coeff_span, sign_mode_coeff_config);
        if (!y_sign_mode_coeff_payload) {
            return std::unexpected(y_sign_mode_coeff_payload.error());
        }
        cb_sign_mode_coeff_payload = encode_lossy_plane_payload(
            cb_quantized_blocks, chroma_spans, chroma_max_coeff_span, sign_mode_coeff_config);
        if (!cb_sign_mode_coeff_payload) {
            return std::unexpected(cb_sign_mode_coeff_payload.error());
        }
        cr_sign_mode_coeff_payload = encode_lossy_plane_payload(
            cr_quantized_blocks, chroma_spans, chroma_max_coeff_span, sign_mode_coeff_config);
        if (!cr_sign_mode_coeff_payload) {
            return std::unexpected(cr_sign_mode_coeff_payload.error());
        }
        if (has_alpha) {
            alpha_sign_mode_coeff_payload = encode_lossy_plane_payload(
                a_quantized_blocks, alpha_spans, alpha_max_coeff_span, sign_mode_coeff_config);
            if (!alpha_sign_mode_coeff_payload) {
                return std::unexpected(alpha_sign_mode_coeff_payload.error());
            }
        }
        shared_sign_mode_chroma_payload = encode_lossy_chroma_payload(
            cb_quantized_blocks, cr_quantized_blocks, chroma_spans, chroma_max_coeff_span,
            sign_mode_coeff_config);
        if (!shared_sign_mode_chroma_payload) {
            return std::unexpected(shared_sign_mode_chroma_payload.error());
        }

        sign_modes_use_shared_chroma_coeff_tables =
            shared_sign_mode_chroma_payload->size() <
            cb_sign_mode_coeff_payload->size() + cr_sign_mode_coeff_payload->size();
        const size_t sign_mode_chroma_coeff_payload_bytes = sign_modes_use_shared_chroma_coeff_tables
            ? shared_sign_mode_chroma_payload->size()
            : (cb_sign_mode_coeff_payload->size() + cr_sign_mode_coeff_payload->size());
        const size_t sign_mode_coeff_payload_bytes =
            y_sign_mode_coeff_payload->size() +
            sign_mode_chroma_coeff_payload_bytes +
            (has_alpha ? alpha_sign_mode_coeff_payload->size() : 0u) +
            1u;
        use_adaptive_coefficient_signs =
            sign_mode_coeff_payload_bytes < significance_selected_coeff_payload_bytes;
    }

    const bool final_use_shared_chroma_coeff_tables = use_adaptive_coefficient_signs
        ? sign_modes_use_shared_chroma_coeff_tables
        : use_shared_chroma_coeff_tables;
    const auto& final_y_payload = use_adaptive_coefficient_signs
        ? *y_sign_mode_coeff_payload
        : final_y_coeff_payload;
    const auto& final_alpha_payload = use_adaptive_coefficient_signs
        ? *alpha_sign_mode_coeff_payload
        : final_alpha_coeff_payload;
    const auto& final_independent_cb_coeff_payload = use_adaptive_coefficient_signs
        ? *cb_sign_mode_coeff_payload
        : final_independent_cb_payload;
    const auto& final_independent_cr_coeff_payload = use_adaptive_coefficient_signs
        ? *cr_sign_mode_coeff_payload
        : final_independent_cr_payload;
    const auto& final_shared_chroma_coeff_payload = use_adaptive_coefficient_signs
        ? *shared_sign_mode_chroma_payload
        : final_shared_chroma_payload;

    // Layout V7 (adaptive quantization): emitted when any luma or chroma
    // block uses a non-identity quant scale. The scale streams follow
    // the syntax-flags byte, before the mode streams; the chroma stream
    // is written once (Cb and Cr share one scale per block position).
    // V7 is also required when any block uses the PLANAR prediction
    // mode (13): the decoder rejects planar in V1-V6.
    auto uses_non_identity_scale = [](const std::vector<BlockData>& blocks) {
        for (const auto& block : blocks) {
            if (block.quant_scale_index != QuantTable::kQuantScaleIdentity) {
                return true;
            }
        }
        return false;
    };
    auto uses_planar_mode = [](const std::vector<BlockData>& blocks) {
        for (const auto& block : blocks) {
            if (block.mode == PredMode::PLANAR) {
                return true;
            }
        }
        return false;
    };
    const bool use_v7 = uses_non_identity_scale(y_blocks) ||
                        uses_non_identity_scale(cb_blocks) ||
                        uses_non_identity_scale(cr_blocks) ||
                        uses_planar_mode(y_blocks) ||
                        uses_planar_mode(cb_blocks) ||
                        uses_planar_mode(cr_blocks) ||
                        (has_alpha && uses_planar_mode(a_blocks));

    // Layout V8 (Phase 1): rANS-coded modes and spans. Encode both the
    // packed and the rANS variants into temp buffers and keep the smaller
    // one. The rANS table overhead is included in the rANS size, so the
    // race is honest. Modes and spans are decided together because they
    // share the layout tag.
    auto collect_modes = [](const std::vector<BlockData>& blocks) {
        std::vector<PredMode> modes;
        modes.reserve(blocks.size());
        for (const auto& block : blocks) {
            modes.push_back(block.mode);
        }
        return modes;
    };
    const auto y_modes = collect_modes(y_blocks);
    const auto chroma_modes = collect_modes(cb_blocks);
    const auto alpha_modes = has_alpha ? collect_modes(a_blocks) : std::vector<PredMode>{};

    auto rans_stream_bytes = [](auto&& write_fn) -> Result<size_t> {
        ByteWriter w;
        auto r = write_fn(w);
        if (!r) {
            return std::unexpected(r.error());
        }
        return w.finish().size();
    };
    // Packed mode bytes: u16 length + packed nibbles (see
    // write_packed_prediction_modes).
    const size_t packed_mode_bytes =
        (sizeof(uint16_t) + packed_prediction_mode_bytes(y_modes.size())) +
        (sizeof(uint16_t) + packed_prediction_mode_bytes(chroma_modes.size())) +
        (has_alpha ? sizeof(uint16_t) + packed_prediction_mode_bytes(alpha_modes.size()) : 0u);
    auto rans_y_mode_bytes = rans_stream_bytes(
        [&](ByteWriter& w) { return write_rans_prediction_modes(w, y_modes); });
    if (!rans_y_mode_bytes) {
        return std::unexpected(rans_y_mode_bytes.error());
    }
    auto rans_chroma_mode_bytes = rans_stream_bytes(
        [&](ByteWriter& w) { return write_rans_prediction_modes(w, chroma_modes); });
    if (!rans_chroma_mode_bytes) {
        return std::unexpected(rans_chroma_mode_bytes.error());
    }
    size_t rans_alpha_mode_bytes = 0;
    if (has_alpha) {
        auto r = rans_stream_bytes(
            [&](ByteWriter& w) { return write_rans_prediction_modes(w, alpha_modes); });
        if (!r) {
            return std::unexpected(r.error());
        }
        rans_alpha_mode_bytes = *r;
    }
    // Current span bytes (the adaptive/packed choice already made above).
    // Adaptive: per-plane adaptive sizes. Packed: legacy_span_stream_bytes
    // already covers Y + chroma + alpha.
    const size_t current_span_bytes = use_adaptive_span_streams
        ? (*adaptive_y_span_bytes + *adaptive_chroma_span_bytes +
           (has_alpha ? adaptive_alpha_span_bytes : 0u))
        : legacy_span_stream_bytes;
    auto rans_y_span_bytes = rans_stream_bytes(
        [&](ByteWriter& w) { return write_rans_coefficient_spans(w, y_spans); });
    if (!rans_y_span_bytes) {
        return std::unexpected(rans_y_span_bytes.error());
    }
    auto rans_chroma_span_bytes = rans_stream_bytes(
        [&](ByteWriter& w) { return write_rans_coefficient_spans(w, chroma_spans); });
    if (!rans_chroma_span_bytes) {
        return std::unexpected(rans_chroma_span_bytes.error());
    }
    size_t rans_alpha_span_bytes = 0;
    if (has_alpha) {
        auto r = rans_stream_bytes(
            [&](ByteWriter& w) { return write_rans_coefficient_spans(w, alpha_spans); });
        if (!r) {
            return std::unexpected(r.error());
        }
        rans_alpha_span_bytes = *r;
    }
    const size_t rans_mode_span_bytes = *rans_y_mode_bytes + *rans_chroma_mode_bytes +
                                        rans_alpha_mode_bytes + *rans_y_span_bytes +
                                        *rans_chroma_span_bytes + rans_alpha_span_bytes;
    // V11: a tile whose chroma is subsampled, or whose chroma block
    // dimensions are ambiguous (tw and th both <= 8px, where the 444
    // and 420 block counts coincide), is written with the V11 layout
    // tag, so the decoder reads the subsampling from the tile header
    // flag instead of inferring it from the block counts. V11 is V10
    // in every other respect, so it takes the V10 branch below.
    const bool write_v11 = adaptive_chroma_subsampling &&
        (subsampling == ChromaSubsampling::YUV420 || (tw <= 8 && th <= 8));
    // V9 implies rANS modes/spans (it is V8 plus the superblock map),
    // so a tile that uses the superblock map always takes the rANS
    // path even when packed would have been marginally smaller.
    // V10 (CCLM) likewise implies rANS, because the mode alphabet
    // grows to 15 (mode 14 = CCLM) and the rANS stream carries it.
    // V11 likewise implies rANS, because it is V10 plus the header
    // subsampling flag. #haar: V14/V15 likewise imply rANS, because
    // they are V12/V13 with the Haar transform and carry the same
    // merged coefficient streams.
    const bool use_rans_modes_spans =
        use_v9_superblock_map || uses_cclm || write_v11 || use_haar ||
        rans_mode_span_bytes < packed_mode_bytes + current_span_bytes;

    uint8_t syntax_flags = 0;
    if (use_adaptive_span_streams) {
        syntax_flags |= kLossyTileSyntaxFlagAdaptiveSpanStreams;
    }
    if (use_plane_max_coeff_spans) {
        syntax_flags |= kLossyTileSyntaxFlagPlaneCoeffExtents;
    }
    if (use_split_magnitude_signs) {
        syntax_flags |= kLossyTileSyntaxFlagSplitMagnitudeSigns;
    }
    if (final_use_shared_chroma_coeff_tables) {
        syntax_flags |= kLossyTileSyntaxFlagSharedChromaCoeffTables;
    }
    if (use_coefficient_table_bank) {
        syntax_flags |= kLossyTileSyntaxFlagCoefficientTableBank;
    }
    if (use_elide_single_symbol_streams) {
        syntax_flags |= kLossyTileSyntaxFlagElideSingleSymbolStreams;
    }
    if (use_coefficient_significance_maps) {
        syntax_flags |= kLossyTileSyntaxFlagCoefficientSignificanceMaps;
    }
    if (use_adaptive_coefficient_signs) {
        syntax_flags |= kLossyTileSyntaxFlagAdaptiveCoefficientSigns;
    }

    // Layout V12 (merged rANS streams): re-encode the coefficient
    // payloads with one rANS stream per payload and keep them only
    // when the whole tile is strictly smaller. The comparison is on
    // the tile total, including the sections V12 adds when the tile
    // would otherwise take a lower layout (empty superblock map,
    // quant-scale streams, syntax-flags byte, rANS modes/spans) — so
    // no tile can regress, including pathological ones (empty
    // payload, single segment).
    bool use_merged_rans_streams = false;
    Result<std::vector<uint8_t>> y_merged_coeff_payload = std::vector<uint8_t>{};
    Result<std::vector<uint8_t>> cb_merged_coeff_payload = std::vector<uint8_t>{};
    Result<std::vector<uint8_t>> cr_merged_coeff_payload = std::vector<uint8_t>{};
    Result<std::vector<uint8_t>> alpha_merged_coeff_payload = std::vector<uint8_t>{};
    Result<std::vector<uint8_t>> shared_merged_chroma_payload = std::vector<uint8_t>{};
    bool merged_use_shared_chroma_coeff_tables = final_use_shared_chroma_coeff_tables;
    // #tilt: V13 re-encodes the Y and chroma payloads with tilted
    // tables (alpha stays merged-only); declared here so the payload
    // aliases below can pick them.
    bool use_tilted_tables = false;
    Result<std::vector<uint8_t>> y_tilted_coeff_payload = std::vector<uint8_t>{};
    Result<std::vector<uint8_t>> cb_tilted_coeff_payload = std::vector<uint8_t>{};
    Result<std::vector<uint8_t>> cr_tilted_coeff_payload = std::vector<uint8_t>{};
    Result<std::vector<uint8_t>> shared_tilted_chroma_payload = std::vector<uint8_t>{};
    bool tilted_use_shared_chroma_coeff_tables = merged_use_shared_chroma_coeff_tables;
    {
        LossyCoeffStreamConfig merged_coeff_config = selected_coeff_config;
        merged_coeff_config.use_table_bank = use_coefficient_table_bank;
        merged_coeff_config.use_table_cluster_selection = use_coefficient_table_bank;
        merged_coeff_config.use_parametric_m3_tables = use_coefficient_table_bank;  // #m3
        merged_coeff_config.elide_single_symbol_streams = use_elide_single_symbol_streams;
        merged_coeff_config.use_significance_maps = use_coefficient_significance_maps;
        merged_coeff_config.use_adaptive_sign_streams = use_adaptive_coefficient_signs;
        merged_coeff_config.use_merged_rans_streams = true;

        y_merged_coeff_payload = encode_lossy_plane_payload(
            y_quantized_blocks, y_spans, y_max_coeff_span, merged_coeff_config);
        if (!y_merged_coeff_payload) {
            return std::unexpected(y_merged_coeff_payload.error());
        }
        cb_merged_coeff_payload = encode_lossy_plane_payload(
            cb_quantized_blocks, chroma_spans, chroma_max_coeff_span, merged_coeff_config);
        if (!cb_merged_coeff_payload) {
            return std::unexpected(cb_merged_coeff_payload.error());
        }
        cr_merged_coeff_payload = encode_lossy_plane_payload(
            cr_quantized_blocks, chroma_spans, chroma_max_coeff_span, merged_coeff_config);
        if (!cr_merged_coeff_payload) {
            return std::unexpected(cr_merged_coeff_payload.error());
        }
        if (has_alpha) {
            alpha_merged_coeff_payload = encode_lossy_plane_payload(
                a_quantized_blocks, alpha_spans, alpha_max_coeff_span, merged_coeff_config);
            if (!alpha_merged_coeff_payload) {
                return std::unexpected(alpha_merged_coeff_payload.error());
            }
        }
        shared_merged_chroma_payload = encode_lossy_chroma_payload(
            cb_quantized_blocks, cr_quantized_blocks, chroma_spans, chroma_max_coeff_span,
            merged_coeff_config);
        if (!shared_merged_chroma_payload) {
            return std::unexpected(shared_merged_chroma_payload.error());
        }

        merged_use_shared_chroma_coeff_tables =
            shared_merged_chroma_payload->size() <
            cb_merged_coeff_payload->size() + cr_merged_coeff_payload->size();
        const size_t merged_chroma_coeff_payload_bytes = merged_use_shared_chroma_coeff_tables
            ? shared_merged_chroma_payload->size()
            : (cb_merged_coeff_payload->size() + cr_merged_coeff_payload->size());
        const size_t current_chroma_coeff_payload_bytes = final_use_shared_chroma_coeff_tables
            ? final_shared_chroma_coeff_payload.size()
            : (final_independent_cb_coeff_payload.size() +
               final_independent_cr_coeff_payload.size());
        // Promotion cost: sections V12 always carries that the
        // would-be layout may not. The superblock map is empty here
        // when the tile does not use it (2 B count); the scale
        // streams are empty too when the tile does not write them
        // (measured, not assumed); the flags byte is missing only on
        // V5/V4 tiles. V12 requires rANS modes/spans (it is V11 in
        // every respect except the coefficient streams, and V11
        // always carries them), so a tile with packed modes/spans
        // can never take V12 — the merged win is gated on
        // use_rans_modes_spans below, and no mode/span delta is
        // owed here.
        const bool map_present = use_v9_superblock_map || write_v11 || uses_cclm;
        const bool scales_present = use_v7 || use_rans_modes_spans || map_present;
        // The would-be layout writes a flags byte on every branch
        // except V5/V4; V9/V10/V11 imply rANS modes/spans, so the
        // map term below is subsumed by use_rans_modes_spans and is
        // kept only to mirror the ladder's branch conditions.
        const bool flags_present =
            use_adaptive_span_streams || use_split_magnitude_signs ||
            final_use_shared_chroma_coeff_tables || use_coefficient_table_bank ||
            use_elide_single_symbol_streams || use_coefficient_significance_maps ||
            use_adaptive_coefficient_signs || use_v7 || use_rans_modes_spans;
        size_t scale_stream_bytes = 0;
        if (!scales_present) {
            ByteWriter scale_writer;
            write_quant_scale_stream(scale_writer, y_blocks);
            write_quant_scale_stream(scale_writer, cb_blocks);
            scale_stream_bytes = scale_writer.finish().size();
        }
        const int64_t promotion_bytes =
            (map_present ? 0 : 2) +
            (scales_present ? 0 : static_cast<int64_t>(scale_stream_bytes));
        const int64_t merged_total =
            static_cast<int64_t>(y_merged_coeff_payload->size() +
                                 merged_chroma_coeff_payload_bytes +
                                 (has_alpha ? alpha_merged_coeff_payload->size() : 0u) + 1u) +
            promotion_bytes;
        const int64_t current_total =
            static_cast<int64_t>(final_y_payload.size() + current_chroma_coeff_payload_bytes +
                                 (has_alpha ? final_alpha_payload.size() : 0u) +
                                 (flags_present ? 1u : 0u));
        // #haar: a Haar tile has no unmerged layout (V14/V15 are the
        // only Haar tags, both merged), so the merged rung is forced
        // regardless of the unmerged comparison; the file-level
        // winning-only choice against the DCT tile still guards the
        // total (see encoder.cpp).
        use_merged_rans_streams =
            use_rans_modes_spans && (use_haar || merged_total < current_total);

        // #tilt: V13 — same promotion accounting as V12, but the Y
        // and chroma payloads use prefix-energy tilted tables
        // (alpha stays merged-only: tilt is luma+chroma only).
        // The multipliers were trained on 8-bit magnitudes; the
        // Slice 4 probe measured the transfer to 10/12-bit
        // (ΔPSNR 0.00, q75 −0.65%/−0.86%). Take V13 only when its
        // total is strictly smaller than the best layout so far
        // (V12 when taken, else the would-be layout).
        if (use_rans_modes_spans) {
            LossyCoeffStreamConfig tilted_coeff_config = merged_coeff_config;
            tilted_coeff_config.use_tilted_tables = true;
            tilted_coeff_config.tilt_plane_group = 0;
            y_tilted_coeff_payload = encode_lossy_plane_payload(
                y_quantized_blocks, y_spans, y_max_coeff_span, tilted_coeff_config);
            if (!y_tilted_coeff_payload) {
                return std::unexpected(y_tilted_coeff_payload.error());
            }
            tilted_coeff_config.tilt_plane_group = 1;
            cb_tilted_coeff_payload = encode_lossy_plane_payload(
                cb_quantized_blocks, chroma_spans, chroma_max_coeff_span, tilted_coeff_config);
            if (!cb_tilted_coeff_payload) {
                return std::unexpected(cb_tilted_coeff_payload.error());
            }
            cr_tilted_coeff_payload = encode_lossy_plane_payload(
                cr_quantized_blocks, chroma_spans, chroma_max_coeff_span, tilted_coeff_config);
            if (!cr_tilted_coeff_payload) {
                return std::unexpected(cr_tilted_coeff_payload.error());
            }
            shared_tilted_chroma_payload = encode_lossy_chroma_payload(
                cb_quantized_blocks, cr_quantized_blocks, chroma_spans, chroma_max_coeff_span,
                tilted_coeff_config);
            if (!shared_tilted_chroma_payload) {
                return std::unexpected(shared_tilted_chroma_payload.error());
            }
            tilted_use_shared_chroma_coeff_tables =
                shared_tilted_chroma_payload->size() <
                cb_tilted_coeff_payload->size() + cr_tilted_coeff_payload->size();
            const size_t tilted_chroma_coeff_payload_bytes =
                tilted_use_shared_chroma_coeff_tables
                    ? shared_tilted_chroma_payload->size()
                    : (cb_tilted_coeff_payload->size() + cr_tilted_coeff_payload->size());
            const int64_t tilted_total =
                static_cast<int64_t>(y_tilted_coeff_payload->size() +
                                     tilted_chroma_coeff_payload_bytes +
                                     (has_alpha ? alpha_merged_coeff_payload->size() : 0u) + 1u) +
                promotion_bytes;
            const int64_t best_total = use_merged_rans_streams ? merged_total : current_total;
            use_tilted_tables = tilted_total < best_total;
        }
    }

    // #tilt: when V13 is taken, the tilted payloads replace the V12
    // ones (alpha is the merged payload in both cases); the names
    // below keep the write section and stats re-encode unchanged.
    const auto& v12_y_payload = use_tilted_tables ? *y_tilted_coeff_payload
        : use_merged_rans_streams ? *y_merged_coeff_payload : final_y_payload;
    const auto& v12_alpha_payload =
        use_merged_rans_streams ? *alpha_merged_coeff_payload : final_alpha_payload;
    const auto& v12_independent_cb_payload = use_tilted_tables ? *cb_tilted_coeff_payload
        : use_merged_rans_streams ? *cb_merged_coeff_payload : final_independent_cb_coeff_payload;
    const auto& v12_independent_cr_payload = use_tilted_tables ? *cr_tilted_coeff_payload
        : use_merged_rans_streams ? *cr_merged_coeff_payload : final_independent_cr_coeff_payload;
    const auto& v12_shared_chroma_payload = use_tilted_tables ? *shared_tilted_chroma_payload
        : use_merged_rans_streams ? *shared_merged_chroma_payload : final_shared_chroma_coeff_payload;
    const bool v12_use_shared_chroma_coeff_tables =
        use_tilted_tables ? tilted_use_shared_chroma_coeff_tables
        : use_merged_rans_streams ? merged_use_shared_chroma_coeff_tables
                                  : final_use_shared_chroma_coeff_tables;

    // #rans: the syntax-flags byte is written from the tile's actual
    // chroma layout, and the merged rung may choose shared chroma
    // tables where the would-be layout chose independent ones (or
    // vice versa). The flag must follow the V12/V13 choice, or the
    // decoder reads one shared payload as two plane payloads (or the
    // reverse) and fails on garbage tables.
    if (use_merged_rans_streams || use_tilted_tables) {
        if (v12_use_shared_chroma_coeff_tables) {
            syntax_flags |= kLossyTileSyntaxFlagSharedChromaCoeffTables;
        } else {
            syntax_flags &= static_cast<uint8_t>(~kLossyTileSyntaxFlagSharedChromaCoeffTables);
        }
    }

    // TileStats checkpoints: layout tag + flags (+ block dims) and the
    // V7 scale streams, measured as writer-size deltas.
    size_t layout_bytes = 0;
    size_t v7_scale_bytes = 0;
    // #verbose: the tag actually written, for the verbose report (the
    // stats sink reads it at the end of this function).
    uint32_t written_layout_tag = 0;
    if (use_merged_rans_streams || use_tilted_tables) {
        // Layout V13: like V12, plus each coefficient payload's
        // magnitude tables are tilted by prefix energy (SPEC
        // v0.2.13). Layout V12: like V11 (flags byte + scale streams
        // + superblock map + rANS modes and spans), plus each
        // coefficient payload carries one merged rANS stream instead
        // of one per coefficient position.
        // #haar: V15 is V13 with the Haar transform, V14 is V12
        // with it (SPEC v0.2.15).
        tile_writer.write_u32(use_haar ? (use_tilted_tables ? kLossyTileLayoutTagV15
                                                            : kLossyTileLayoutTagV14)
                                       : (use_tilted_tables ? kLossyTileLayoutTagV13
                                                            : kLossyTileLayoutTagV12));
        written_layout_tag = use_haar ? (use_tilted_tables ? kLossyTileLayoutTagV15
                                                           : kLossyTileLayoutTagV14)
                                      : (use_tilted_tables ? kLossyTileLayoutTagV13
                                                           : kLossyTileLayoutTagV12);
        tile_writer.write_u8(syntax_flags);
        layout_bytes = block_dims_bytes + mark_bytes();
        write_quant_scale_stream(tile_writer, y_blocks);
        write_quant_scale_stream(tile_writer, cb_blocks);
        v7_scale_bytes = mark_bytes();
        auto map_result = write_superblock_quant_map(tile_writer, superblock_scales);
        if (!map_result) {
            return std::unexpected(map_result.error());
        }
    } else if (write_v11 || uses_cclm) {
        // Layout V11: like V10 (flags byte + scale streams + superblock
        // map + rANS modes and spans), plus the tile's chroma
        // subsampling is signalled by the TILE_CHROMA_420 bit in the
        // tile header. Layout V10: like V9, plus the chroma mode stream
        // may contain mode 14 (CCLM). The superblock map section is
        // always written (it may be empty, count 0) so the decoder
        // always reads it in V10/V11, keeping the layout fixed.
        tile_writer.write_u32(write_v11 ? kLossyTileLayoutTagV11 : kLossyTileLayoutTagV10);
        written_layout_tag = write_v11 ? kLossyTileLayoutTagV11 : kLossyTileLayoutTagV10;
        tile_writer.write_u8(syntax_flags);
        layout_bytes = block_dims_bytes + mark_bytes();
        write_quant_scale_stream(tile_writer, y_blocks);
        write_quant_scale_stream(tile_writer, cb_blocks);
        v7_scale_bytes = mark_bytes();
        auto map_result = write_superblock_quant_map(tile_writer, superblock_scales);
        if (!map_result) {
            return std::unexpected(map_result.error());
        }
    } else if (use_v9_superblock_map) {
        // Layout V9: like V8 (flags byte + scale streams + rANS modes
        // and spans), plus the superblock quant map after the scale
        // streams. The map is sparse and tiny (one entry per
        // non-identity superblock); the per-block streams stay sparse
        // because they only carry the seed boost, never the
        // superblock-driven scales.
        tile_writer.write_u32(kLossyTileLayoutTagV9);
        written_layout_tag = kLossyTileLayoutTagV9;
        tile_writer.write_u8(syntax_flags);
        layout_bytes = block_dims_bytes + mark_bytes();
        write_quant_scale_stream(tile_writer, y_blocks);
        write_quant_scale_stream(tile_writer, cb_blocks);
        v7_scale_bytes = mark_bytes();
        auto map_result = write_superblock_quant_map(tile_writer, superblock_scales);
        if (!map_result) {
            return std::unexpected(map_result.error());
        }
    } else if (use_rans_modes_spans) {
        // Layout V8: like V7 (flags byte + scale streams), but modes and
        // spans are rANS-coded. The scale streams are written even when
        // use_v7 is false; they are empty (count 0) then.
        tile_writer.write_u32(kLossyTileLayoutTagV8);
        written_layout_tag = kLossyTileLayoutTagV8;
        tile_writer.write_u8(syntax_flags);
        layout_bytes = block_dims_bytes + mark_bytes();
        write_quant_scale_stream(tile_writer, y_blocks);
        write_quant_scale_stream(tile_writer, cb_blocks);
        v7_scale_bytes = mark_bytes();
    } else if (use_v7) {
        tile_writer.write_u32(kLossyTileLayoutTagV7);
        written_layout_tag = kLossyTileLayoutTagV7;
        tile_writer.write_u8(syntax_flags);
        layout_bytes = block_dims_bytes + mark_bytes();
        write_quant_scale_stream(tile_writer, y_blocks);
        write_quant_scale_stream(tile_writer, cb_blocks);
        v7_scale_bytes = mark_bytes();
    } else if (use_adaptive_span_streams || use_split_magnitude_signs || final_use_shared_chroma_coeff_tables ||
        use_coefficient_table_bank || use_elide_single_symbol_streams ||
        use_coefficient_significance_maps || use_adaptive_coefficient_signs) {
        tile_writer.write_u32(kLossyTileLayoutTagV6);
        written_layout_tag = kLossyTileLayoutTagV6;
        tile_writer.write_u8(syntax_flags);
        layout_bytes = block_dims_bytes + mark_bytes();
    } else if (use_plane_max_coeff_spans) {
        tile_writer.write_u32(kLossyTileLayoutTagV5);
        written_layout_tag = kLossyTileLayoutTagV5;
        layout_bytes = block_dims_bytes + mark_bytes();
    } else {
        tile_writer.write_u32(kLossyTileLayoutTagV4);
        written_layout_tag = kLossyTileLayoutTagV4;
        layout_bytes = block_dims_bytes + mark_bytes();
    }

    auto write_block_modes = [&](const std::vector<BlockData>& blocks) -> Result<void> {
        std::vector<PredMode> modes;
        modes.reserve(blocks.size());
        for (const auto& block : blocks) {
            modes.push_back(block.mode);
        }
        if (use_rans_modes_spans) {
            return write_rans_prediction_modes(tile_writer, modes);
        }
        return write_packed_prediction_modes(tile_writer, modes);
    };

    auto y_mode_result = write_block_modes(y_blocks);
    if (!y_mode_result) {
        return std::unexpected(y_mode_result.error());
    }

    auto chroma_mode_result = write_block_modes(cb_blocks);
    if (!chroma_mode_result) {
        return std::unexpected(chroma_mode_result.error());
    }
    const size_t mode_bytes = mark_bytes();

    auto write_spans = [&](std::span<const uint8_t> spans) -> Result<void> {
        if (use_rans_modes_spans) {
            return write_rans_coefficient_spans(tile_writer, spans);
        }
        return use_adaptive_span_streams
            ? write_adaptive_coefficient_spans(tile_writer, spans)
            : write_packed_coefficient_spans(tile_writer, spans);
    };

    auto y_span_result = write_spans(y_spans);
    if (!y_span_result) {
        return std::unexpected(y_span_result.error());
    }

    auto chroma_span_result = write_spans(chroma_spans);
    if (!chroma_span_result) {
        return std::unexpected(chroma_span_result.error());
    }
    const size_t span_bytes = mark_bytes();

    if (use_plane_max_coeff_spans) {
        tile_writer.write_u8(y_max_coeff_span);
        tile_writer.write_u8(chroma_max_coeff_span);
    }
    const size_t max_span_bytes = mark_bytes();

    tile_writer.write_bytes(v12_y_payload);
    if (v12_use_shared_chroma_coeff_tables) {
        tile_writer.write_bytes(v12_shared_chroma_payload);
    } else {
        tile_writer.write_bytes(v12_independent_cb_payload);
        tile_writer.write_bytes(v12_independent_cr_payload);
    }

    if (has_alpha) {
        for (int i = 0; i < 64; ++i) tile_writer.write_u16(quant_a.step(i));
        auto alpha_mode_result = write_block_modes(a_blocks);
        if (!alpha_mode_result) {
            return std::unexpected(alpha_mode_result.error());
        }
        auto alpha_span_result = write_spans(alpha_spans);
        if (!alpha_span_result) {
            return std::unexpected(alpha_span_result.error());
        }
        if (use_plane_max_coeff_spans) {
            tile_writer.write_u8(alpha_max_coeff_span);
        }
        tile_writer.write_bytes(v12_alpha_payload);
    }

    float score = compute_quality_score(tile_y_data.data(), reconstructed_y.data(), tw, th, max_val);

    TileEncodeResult result;
    result.tile_x = static_cast<uint16_t>(tile_x);
    result.tile_y = static_cast<uint16_t>(tile_y);
    result.subsampling = subsampling;
    result.is_v11 = write_v11 && !use_haar;
    result.is_v12 = use_merged_rans_streams && !use_tilted_tables && !use_haar;
    result.is_v13 = use_tilted_tables && !use_haar;
    result.is_v14 = use_haar && use_merged_rans_streams && !use_tilted_tables;
    result.is_v15 = use_haar && use_tilted_tables;
    result.compressed = tile_writer.finish();
    const auto phase_t3 = std::chrono::steady_clock::now();
    result.quality_score = score;
    if (stats != nullptr) {
        // Coefficient-payload split (tables vs coded data): re-encode the
        // final payloads with the winning config. Deterministic, so the
        // re-encoded bytes match the payloads written above; the stats
        // out-param of the encode calls reports the split. Only done
        // when stats are requested, so normal encodes pay nothing.
        LossyCoeffStreamConfig final_coeff_config = selected_coeff_config;
        final_coeff_config.use_table_bank = use_coefficient_table_bank;
        final_coeff_config.use_table_cluster_selection = use_coefficient_table_bank;
        final_coeff_config.use_parametric_m3_tables = use_coefficient_table_bank;  // #m3
        final_coeff_config.elide_single_symbol_streams = use_elide_single_symbol_streams;
        final_coeff_config.use_significance_maps = use_coefficient_significance_maps;
        final_coeff_config.use_adaptive_sign_streams = use_adaptive_coefficient_signs;
        final_coeff_config.use_merged_rans_streams = use_merged_rans_streams || use_tilted_tables;
        // #tilt: the stats re-encode must use the winning config —
        // tilted luma (pg 0), tilted chroma (pg 1), untilted alpha —
        // or the size check below zeroes the stats.
        final_coeff_config.use_tilted_tables = use_tilted_tables;
        final_coeff_config.tilt_plane_group = 0;
        LossyCoeffStreamConfig chroma_final_coeff_config = final_coeff_config;
        chroma_final_coeff_config.tilt_plane_group = 1;
        LossyCoeffStreamConfig alpha_final_coeff_config = final_coeff_config;
        alpha_final_coeff_config.use_tilted_tables = false;

        LossyCoeffPayloadStats y_stats{};
        auto y_re = encode_lossy_plane_payload(y_quantized_blocks, y_spans, y_max_coeff_span,
                                               final_coeff_config, &y_stats);
        LossyCoeffPayloadStats chroma_stats{};
        LossyCoeffPayloadStats alpha_stats{};
        if (y_re && y_re->size() == v12_y_payload.size()) {
            if (v12_use_shared_chroma_coeff_tables) {
                auto c_re = encode_lossy_chroma_payload(cb_quantized_blocks, cr_quantized_blocks,
                                                        chroma_spans, chroma_max_coeff_span,
                                                        chroma_final_coeff_config, &chroma_stats);
                if (!c_re || c_re->size() != v12_shared_chroma_payload.size()) {
                    chroma_stats = {};
                }
            } else {
                LossyCoeffPayloadStats cb_stats{};
                LossyCoeffPayloadStats cr_stats{};
                auto cb_re = encode_lossy_plane_payload(cb_quantized_blocks, chroma_spans,
                                                        chroma_max_coeff_span, chroma_final_coeff_config, &cb_stats);
                auto cr_re = encode_lossy_plane_payload(cr_quantized_blocks, chroma_spans,
                                                        chroma_max_coeff_span, chroma_final_coeff_config, &cr_stats);
                if (cb_re && cr_re &&
                    cb_re->size() == v12_independent_cb_payload.size() &&
                    cr_re->size() == v12_independent_cr_payload.size()) {
                    chroma_stats.flag_bytes = cb_stats.flag_bytes + cr_stats.flag_bytes;
                    chroma_stats.table_bytes = cb_stats.table_bytes + cr_stats.table_bytes;
                    chroma_stats.stream_bytes = cb_stats.stream_bytes + cr_stats.stream_bytes;
                    chroma_stats.total_bytes = cb_stats.total_bytes + cr_stats.total_bytes;
                    chroma_stats.sign_bytes = cb_stats.sign_bytes + cr_stats.sign_bytes;
                    for (size_t i = 0; i < 64; ++i) {
                        chroma_stats.position_stream_bytes[i] =
                            cb_stats.position_stream_bytes[i] + cr_stats.position_stream_bytes[i];
                    }
                } else {
                    chroma_stats = {};
                }
            }
            if (has_alpha) {
                auto a_re = encode_lossy_plane_payload(a_quantized_blocks, alpha_spans,
                                                       alpha_max_coeff_span, alpha_final_coeff_config, &alpha_stats);
                if (!a_re || a_re->size() != v12_alpha_payload.size()) {
                    alpha_stats = {};
                }
            }
        } else {
            y_stats = {};
        }

        stats->quant_table_bytes = quant_table_bytes + (has_alpha ? 128u : 0u);
        stats->layout_bytes = layout_bytes;
        stats->v7_scale_bytes = v7_scale_bytes;
        stats->mode_bytes = mode_bytes;
        stats->span_bytes = span_bytes;
        stats->max_span_bytes = max_span_bytes;
        stats->y_coeff_table_bytes = y_stats.table_bytes;
        stats->y_coeff_stream_bytes = y_stats.stream_bytes;
        stats->y_coeff_flag_bytes = y_stats.flag_bytes;
        stats->chroma_coeff_table_bytes = chroma_stats.table_bytes;
        stats->chroma_coeff_stream_bytes = chroma_stats.stream_bytes;
        stats->chroma_coeff_flag_bytes = chroma_stats.flag_bytes;
        stats->alpha_coeff_table_bytes = alpha_stats.table_bytes;
        stats->alpha_coeff_stream_bytes = alpha_stats.stream_bytes;
        stats->alpha_coeff_flag_bytes = alpha_stats.flag_bytes;
        stats->y_position_stream_bytes = y_stats.position_stream_bytes;
        stats->chroma_position_stream_bytes = chroma_stats.position_stream_bytes;
        stats->y_sign_bytes = y_stats.sign_bytes;
        stats->chroma_sign_bytes = chroma_stats.sign_bytes;
        stats->total_bytes = result.compressed.size();
        // #verbose: layout, symbol counts, quant-table fingerprint,
        // and phase timings for the verbose report (see TileStats).
        stats->layout_tag = written_layout_tag;
        stats->mode_symbol_count = y_blocks.size() + cb_blocks.size();
        stats->span_symbol_count = y_spans.size() + chroma_spans.size();
        stats->quant_y_dc_step = quant_y.step(0);
        stats->quant_c_dc_step = quant_c.step(0);
        stats->analysis_ms =
            std::chrono::duration<double, std::milli>(phase_t1 - phase_t0).count();
        stats->rdo_ms =
            std::chrono::duration<double, std::milli>(phase_t2 - phase_t1).count();
        stats->stream_ms =
            std::chrono::duration<double, std::milli>(phase_t3 - phase_t2).count();
        result.stats = *stats;
    }
    return result;
}

}  // namespace wk

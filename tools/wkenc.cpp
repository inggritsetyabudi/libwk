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

#include "../src/core/container.h"
#include "../src/core/exif_import.h"
#include "../src/core/image_io.h"
#include "../src/core/metrics.h"
#include <chrono>
#include <filesystem>
#include "tool_common.h"
#include "tool_log.h"
#include "tool_verbose.h"

namespace {

std::string default_output_path(std::string_view input_path) {
    std::filesystem::path path{std::string(input_path)};
    path.replace_extension(".wk");
    return path.string();
}

bool is_power_of_two(uint32_t value) {
    return value != 0 && (value & (value - 1)) == 0;
}

wk::Result<uint8_t> parse_tile_size(std::string_view text) {
    uint32_t value = 0;
    try {
        value = static_cast<uint32_t>(std::stoul(std::string(text)));
    } catch (...) {
        return std::unexpected(wk::Error{wk::ErrorCode::InvalidParameter, "tile size must be an integer"});
    }

    if (value < 64 || value > 1024 || !is_power_of_two(value)) {
        return std::unexpected(wk::Error{wk::ErrorCode::InvalidParameter,
            "tile size must be a power of two between 64 and 1024"});
    }

    uint8_t log2 = 0;
    while ((1u << log2) < value) {
        ++log2;
    }
    return log2;
}

// Maps a validated --bit-depth flag value (8/10/12; main() rejects
// anything else) to the encoder's BitDepth. Both the still and the
// animation paths use it, so the flag means the same thing in both.
// #bitdepth
wk::BitDepth bit_depth_from_flag(uint8_t value) {
    if (value == 10) return wk::BitDepth::Bits10;
    if (value == 12) return wk::BitDepth::Bits12;
    return wk::BitDepth::Bits8;
}

// MaxCLL/MaxFALL in nits: a uint16, so the CLI range is 0..65535
// (0 = unspecified, the default). Follows the parse_tile_size
// conventions: stoul with a clean error, never a raw exception.
wk::Result<uint16_t> parse_max_luminance(std::string_view text, const char* flag) {
    uint32_t value = 0;
    try {
        value = static_cast<uint32_t>(std::stoul(std::string(text)));
    } catch (...) {
        return std::unexpected(wk::Error{wk::ErrorCode::InvalidParameter,
            std::string(flag) + " must be an integer"});
    }
    if (value > 65535) {
        return std::unexpected(wk::Error{wk::ErrorCode::InvalidParameter,
            std::string(flag) + " must be 0..65535"});
    }
    return static_cast<uint16_t>(value);
}

// "P/T/M", e.g. 9/16/9 for BT.2020/PQ. The encoder validates matrix,
// transfer, and primaries (H.273 Table 2); this parser only checks
// the 0..255 range.
wk::Result<wk::CICP> parse_cicp(std::string_view text) {
    auto parse_part = [](std::string_view part) -> wk::Result<uint8_t> {
        if (part.empty()) {
            return std::unexpected(wk::Error{wk::ErrorCode::InvalidParameter, "CICP value is empty"});
        }
        uint32_t value = 0;
        try {
            value = static_cast<uint32_t>(std::stoul(std::string(part)));
        } catch (...) {
            return std::unexpected(wk::Error{wk::ErrorCode::InvalidParameter, "CICP value must be an integer"});
        }
        if (value > 255) {
            return std::unexpected(wk::Error{wk::ErrorCode::InvalidParameter, "CICP value must be 0..255"});
        }
        return static_cast<uint8_t>(value);
    };

    const size_t slash1 = text.find('/');
    const size_t slash2 = slash1 == std::string_view::npos
        ? std::string_view::npos : text.find('/', slash1 + 1);
    if (slash1 == std::string_view::npos || slash2 == std::string_view::npos ||
        text.find('/', slash2 + 1) != std::string_view::npos) {
        return std::unexpected(wk::Error{wk::ErrorCode::InvalidParameter,
            "--cicp expects P/T/M, e.g. 9/16/9"});
    }
    auto primaries = parse_part(text.substr(0, slash1));
    if (!primaries) return std::unexpected(primaries.error());
    auto transfer = parse_part(text.substr(slash1 + 1, slash2 - slash1 - 1));
    if (!transfer) return std::unexpected(transfer.error());
    auto matrix = parse_part(text.substr(slash2 + 1));
    if (!matrix) return std::unexpected(matrix.error());
    return wk::CICP{*primaries, *transfer, *matrix, true};
}

void merge_metadata(wk::meta::MetaBlock& destination, const wk::meta::MetaBlock& source) {
    for (const auto& entry : source.entries) {
        if (entry.is_opaque) {
            destination.remove(entry.ns, entry.tag);
            destination.entries.push_back(entry);
            continue;
        }

        auto set_result = destination.set(entry.ns, entry.tag, entry.value);
        if (!set_result) {
            destination.remove(entry.ns, entry.tag);
            destination.entries.push_back(entry);
        }
    }
}

wk::Result<std::vector<uint8_t>> apply_exif_metadata(std::span<const uint8_t> encoded,
                                                     std::string_view exif_source_path) {
    auto donor_bytes = wk::tool::read_file_bytes(exif_source_path);
    if (!donor_bytes) {
        return std::unexpected(donor_bytes.error());
    }

    auto exif_blob = wk::meta::extract_exif_blob_from_bytes(*donor_bytes);
    if (!exif_blob) {
        return std::unexpected(wk::Error{wk::ErrorCode::MetaParseError, exif_blob.error().message});
    }

    auto imported = wk::meta::MetaBlock::from_exif(*exif_blob);
    if (!imported) {
        return std::unexpected(wk::Error{wk::ErrorCode::MetaParseError, imported.error().message});
    }

    auto parsed = wk::parse_container(encoded);
    if (!parsed) {
        return std::unexpected(parsed.error());
    }

    if (!parsed->metadata) {
        parsed->metadata = wk::meta::MetaBlock{};
    }
    merge_metadata(*parsed->metadata, *imported);

    if (parsed->metadata && !parsed->metadata->entries.empty()) {
        parsed->header.flags |= wk::FHDR_FLAG_HAS_WKMETA;
    }

    auto rewritten = wk::write_container(*parsed);
    if (!rewritten) {
        return std::unexpected(rewritten.error());
    }
    return *rewritten;
}

void print_usage() {
    std::cerr
        << "Usage: wkenc [options] <input.{jpg,jpeg,png,ppm,webp,avif}> [output.wk]\n\n"
        << "Options:\n"
        << "  --quality N             Lossy quality 0..100 (default: 75)\n"
        << "  --lossless              Encode losslessly\n"
        << "  --bit-depth N           Encode bit depth: 8, 10 or 12 (default: input image's bit depth)\n"
        << "  --cicp P/T/M            CICP primaries/transfer/matrix, e.g. 9/16/9 for BT.2020/PQ\n"
        << "                          (default: the input file's embedded CICP when present,\n"
        << "                          e.g. AVIF, else 1/1/1)\n"
        << "  --max-cll N             MaxCLL in nits, 0..65535 (default: 0 = unspecified)\n"
        << "  --max-fall N            MaxFALL in nits, 0..65535 (default: 0 = unspecified)\n"
        << "  --tile-size N           Explicit tile size in pixels (64..1024, power of two)\n"
        << "  --threads N             Thread count (0 = auto)\n"
        << "  --yuv444                Use 4:4:4 chroma base (adaptive still applies)\n"
        << "  --yuv420                Use 4:2:0 chroma\n"
        << "  --tile-stats            Print a per-tile byte breakdown (tables vs coded data)\n"
        << "  --coeff-stats           Print per-coefficient-position stream sizes\n"
        << "  --control-field         Enable the Phase 2 perceptual control field (off by default)\n"
        << "  --no-control-field      Disable the perceptual control field\n"
        << "  --saturated-tile-drop   Enable the P2 saturated-tile drop (q85, 8-bit only; on by default)\n"
        << "  --no-saturated-tile-drop\n"
        << "                          Disable the P2 saturated-tile drop\n"
        << "  --cclm                  Enable CCLM chroma prediction (on by default)\n"
        << "  --no-cclm               Disable CCLM chroma prediction\n"
        << "  --adaptive-chroma-subsampling\n"
        << "                          Per-tile 4:2:0/4:4:4 from the source chroma Laplacian (V11, default)\n"
        << "  --no-adaptive-chroma-subsampling\n"
        << "                          Disable adaptive chroma subsampling\n"
        << "  --chroma-lap-threshold F\n"
        << "                          Laplacian threshold for adaptive subsampling (default: 2.1)\n"
        << "  --chroma-lap-p999-threshold F\n"
        << "                          Force 444 when a tile's p99.9 |Laplacian| reaches F (0: off)\n"
        << "  --chroma-lap-sat-p999-threshold F\n"
        << "                          Force 444 when a tile's saturated p99.9 |Laplacian| reaches F (0: off)\n"
        << "  --chroma-lap-frac-gt2-threshold F\n"
        << "                          Force 444 when a tile's fraction of |Laplacian| > 2 reaches F (0: off)\n"
        << "  --chroma-dct-band-threshold F\n"
        << "                          Force 444 when a tile's DCT 1..3 band energy fraction reaches F (0: off)\n"
        << "  --import-exif FILE      Import EXIF from JPEG/TIFF donor file\n"
        << "  --import-icc FILE       Embed an ICC profile (ICCP chunk)\n"
        << "  --import-prov FILE      Embed a C2PA manifest (PROV chunk)\n"
        << "  --no-quality-score      Do not write RATING.QUALITY_SCORE into META\n"
        << "  --metrics               Decode the output and report PSNR/SSIM vs the source\n"
        << "Animation (Fase 9 Slice 3):\n"
        << "  wkenc [options] <frame1> <frame2> ... <output.wk>\n"
        << "                          Encode an animation (3+ positional arguments: all but the\n"
        << "                          last are frames, the last is the output). All frames must\n"
        << "                          share the first frame's dimensions and bit depth; frames\n"
        << "                          are full-canvas, OVER blend, keep disposal.\n"
        << "  --loop N                Loop count, 0 = infinite (default: 0)\n"
        << "  --delay-ms N            Frame delay in ms, same for all frames (default: 100)\n"
        << "  --background RRGGBBAA   Canvas background as 8 hex digits (default: 00000000)\n"
        << "  -v, --verbose           Show debug logs (per-step detail)\n"
        << "  -q, --quiet             Only warnings and errors\n"
        << "  --color                 Force colored log output\n"
        << "  --no-color              Disable colored log output\n"
        << "  --version               Print version\n"
        << "  -h, --help              Show this help\n\n"
        << "Defaults:\n"
        << "  Lossy encode uses 1024px tiles unless --tile-size is set\n"
        << "  Lossless encode uses 256px tiles unless --tile-size is set\n";
}

}

void print_tile_stats(const wk::EncodeStats& stats) {
    // Per-tile byte breakdown, with the coefficient-payload split that
    // decides Phase 1 priorities (tables vs coded data).
    for (size_t i = 0; i < stats.tiles.size(); ++i) {
        const auto& t = stats.tiles[i];
        const auto pct = [&](size_t n) {
            return t.total_bytes == 0 ? 0.0 : 100.0 * static_cast<double>(n) / t.total_bytes;
        };
        std::cerr << "tile " << i << ": " << t.total_bytes << " B\n"
                  << "  quant tables : " << t.quant_table_bytes << " B (" << pct(t.quant_table_bytes) << "%)\n"
                  << "  layout       : " << t.layout_bytes << " B (" << pct(t.layout_bytes) << "%)\n"
                  << "  V7 scales    : " << t.v7_scale_bytes << " B (" << pct(t.v7_scale_bytes) << "%)\n"
                  << "  modes        : " << t.mode_bytes << " B (" << pct(t.mode_bytes) << "%)\n"
                  << "  spans        : " << t.span_bytes << " B (" << pct(t.span_bytes) << "%)\n"
                  << "  max spans    : " << t.max_span_bytes << " B (" << pct(t.max_span_bytes) << "%)\n"
                  << "  Y coeff tbl  : " << t.y_coeff_table_bytes << " B (" << pct(t.y_coeff_table_bytes) << "%)\n"
                  << "  Y coeff data : " << t.y_coeff_stream_bytes << " B (" << pct(t.y_coeff_stream_bytes) << "%)\n"
                  << "  Y coeff flag : " << t.y_coeff_flag_bytes << " B (" << pct(t.y_coeff_flag_bytes) << "%)\n"
                  << "  C coeff tbl  : " << t.chroma_coeff_table_bytes << " B (" << pct(t.chroma_coeff_table_bytes) << "%)\n"
                  << "  C coeff data : " << t.chroma_coeff_stream_bytes << " B (" << pct(t.chroma_coeff_stream_bytes) << "%)\n"
                  << "  C coeff flag : " << t.chroma_coeff_flag_bytes << " B (" << pct(t.chroma_coeff_flag_bytes) << "%)\n";
        if (t.alpha_coeff_table_bytes + t.alpha_coeff_stream_bytes + t.alpha_coeff_flag_bytes > 0) {
            std::cerr << "  A coeff tbl  : " << t.alpha_coeff_table_bytes << " B (" << pct(t.alpha_coeff_table_bytes) << "%)\n"
                      << "  A coeff data : " << t.alpha_coeff_stream_bytes << " B (" << pct(t.alpha_coeff_stream_bytes) << "%)\n"
                      << "  A coeff flag : " << t.alpha_coeff_flag_bytes << " B (" << pct(t.alpha_coeff_flag_bytes) << "%)\n";
        }
    }
}

// Per-coefficient-position stream sizes, aggregated across tiles, for
// the coeff-squeezing work: shows which zigzag positions eat the bits
// (0 = DC, 63 = highest frequency).
void print_coeff_stats(const wk::EncodeStats& stats) {
    std::array<size_t, 64> y{};
    std::array<size_t, 64> c{};
    size_t y_total = 0;
    size_t c_total = 0;
    for (const auto& t : stats.tiles) {
        for (size_t i = 0; i < 64; ++i) {
            y[i] += t.y_position_stream_bytes[i];
            c[i] += t.chroma_position_stream_bytes[i];
        }
        y_total += t.y_coeff_stream_bytes;
        c_total += t.chroma_coeff_stream_bytes;
    }
    const size_t total = y_total + c_total;
    size_t sign_total = 0;
    for (const auto& t : stats.tiles) sign_total += t.y_sign_bytes + t.chroma_sign_bytes;
    std::cerr << "coeff position stream bytes (Y + chroma, all tiles):\n";
    std::cerr << " sign bits total: " << sign_total << " B ("
              << (total == 0 ? 0.0 : 100.0 * static_cast<double>(sign_total) / total)
              << "% of coeff stream)\n";
    std::cerr << " pos      Y B    C B  total B   share\n";
    for (size_t i = 0; i < 64; ++i) {
        const size_t s = y[i] + c[i];
        if (s == 0) continue;
        std::cerr << " " << i << "  " << y[i] << "  " << c[i] << "  " << s << "  "
                  << (total == 0 ? 0.0 : 100.0 * static_cast<double>(s) / total) << "%\n";
    }
    std::cerr << " Y total " << y_total << " B, chroma total " << c_total << " B\n";
}


// Verbose encode report (#verbose): one line per tile — layout, byte
// split, symbol counts, quant-table fingerprint, per-phase timings —
// plus a totals line. Printed only with -v/--verbose, to stderr
// (stdout stays clean); the encode itself is unchanged:
// encode_with_stats returns the same bytes as encode().
// Lossless has no TileStats, so it falls back to the container tile
// listing (layout -> transform flags) shared with the animation path.
void print_verbose_encode_report(const wk::EncodeStats& stats,
                                 const wk::Image& image,
                                 const wk::EncoderConfig& config,
                                 std::span<const uint8_t> output_bytes,
                                 double encode_ms) {
    const bool color = wk::tool::log_color_enabled();
    const std::string tag_cyan = "\033[1;36m";
    const std::string num_green = "\033[1;32m";

    auto parsed = wk::parse_container(output_bytes);
    const uint32_t tile_size = parsed ? parsed->header.tile_size() : 0;
    const uint32_t tiles_x = parsed ? parsed->header.tiles_x() : 0;
    const uint32_t tiles_y = parsed ? parsed->header.tiles_y() : 0;
    const double raw_bytes = static_cast<double>(image.pixels().size());
    const double ratio = output_bytes.empty() ? 0.0 : raw_bytes / static_cast<double>(output_bytes.size());
    char ratio_buf[32];
    std::snprintf(ratio_buf, sizeof(ratio_buf), "%.2f", ratio);

    std::cerr << "verbose encode: " << image.width() << "x" << image.height() << ", "
              << (config.lossless ? "lossless" : "lossy")
              << (config.lossless ? "" : " q" + std::to_string(static_cast<int>(config.quality)))
              << ", " << static_cast<unsigned>(config.bit_depth) << "-bit"
              << ", CICP " << static_cast<unsigned>(config.cicp.primaries) << "/"
              << static_cast<unsigned>(config.cicp.transfer) << "/"
              << static_cast<unsigned>(config.cicp.matrix);
    if (parsed) {
        std::cerr << ", " << parsed->header.tile_count() << " tiles ("
                  << tiles_x << "x" << tiles_y << " @ " << tile_size << "px)";
    }
    std::cerr << '\n';

    if (stats.tiles.empty()) {
        // Lossless (or any path without TileStats): container listing.
        wk::tool::print_verbose_tiles(output_bytes, config.lossless);
        std::cerr << "verbose totals: file " << output_bytes.size() << " B, ratio "
                  << ratio_buf << "x, encode " << encode_ms << " ms\n";
        return;
    }

    size_t tiles_total = 0;
    double analysis_sum = 0, rdo_sum = 0, stream_sum = 0;
    size_t p2_dropped = 0;
    for (const auto& t : stats.tiles) {
        tiles_total += t.total_bytes;
        analysis_sum += t.analysis_ms;
        rdo_sum += t.rdo_ms;
        stream_sum += t.stream_ms;
        if (t.p2_dropped) ++p2_dropped;
    }
    const size_t overhead = output_bytes.size() > tiles_total
                                ? output_bytes.size() - tiles_total : 0;
    for (size_t i = 0; i < stats.tiles.size(); ++i) {
        const auto& t = stats.tiles[i];
        const uint32_t tx = tiles_x == 0 ? 0 : static_cast<uint32_t>(i % tiles_x);
        const uint32_t ty = tiles_x == 0 ? 0 : static_cast<uint32_t>(i / tiles_x);
        const uint32_t tw = tile_size == 0 ? 0
            : std::min(tile_size, image.width() - tx * tile_size);
        const uint32_t th = tile_size == 0 ? 0
            : std::min(tile_size, image.height() - ty * tile_size);
        // rANS-coded stream bytes: coefficient streams always are;
        // mode/span streams join them from layout V8 (rANS modes and
        // spans); older layouts pack modes/spans raw.
        size_t rans_bytes = t.y_coeff_stream_bytes + t.chroma_coeff_stream_bytes +
                            t.alpha_coeff_stream_bytes;
        if (t.layout_tag >= wk::kLossyTileLayoutTagV8) {
            rans_bytes += t.mode_bytes + t.span_bytes;
        }
        const double share = tiles_total == 0 ? 0.0
            : 100.0 * static_cast<double>(t.total_bytes) / tiles_total;
        char share_buf[16];
        std::snprintf(share_buf, sizeof(share_buf), "%.1f", share);
        std::cerr << "tile " << i << " (" << tx << "," << ty << ") " << tw << "x" << th
                  << ": layout " << wk::tool::colorize(wk::tool::lossy_layout_name(t.layout_tag), tag_cyan.c_str(), color)
                  << " | " << t.total_bytes << " B (" << share_buf << "%)"
                  << (t.p2_dropped ? " [P2 drop]" : "")
                  << " | quant " << t.quant_table_bytes << " B (Y[0]=" << t.quant_y_dc_step
                  << " C[0]=" << t.quant_c_dc_step << ")"
                  << " | modes " << t.mode_bytes << " B (" << t.mode_symbol_count << " symbols)"
                  << " | spans " << t.span_bytes << " B (" << t.span_symbol_count << " symbols)"
                  << " | coeff Y tbl " << t.y_coeff_table_bytes << "/stream "
                  << t.y_coeff_stream_bytes << "/flag " << t.y_coeff_flag_bytes
                  << " B, C tbl " << t.chroma_coeff_table_bytes << "/stream "
                  << t.chroma_coeff_stream_bytes << "/flag " << t.chroma_coeff_flag_bytes << " B"
                  << " | rANS streams " << rans_bytes << " B"
                  << " | analysis " << t.analysis_ms << " ms, RDO " << t.rdo_ms
                  << " ms, streams " << t.stream_ms << " ms\n";
    }
    std::cerr << "verbose totals: tiles " << tiles_total << " B, container overhead "
              << overhead << " B, file "
              << wk::tool::colorize(std::to_string(output_bytes.size()), num_green.c_str(), color)
              << " B, ratio " << ratio_buf << "x, encode " << encode_ms
              << " ms (analysis " << analysis_sum << " ms + RDO " << rdo_sum
              << " ms + streams " << stream_sum << " ms summed over tiles)\n";
    if (config.use_saturated_tile_drop && config.quality == 85.0f && !config.lossless &&
        config.bit_depth == wk::BitDepth::Bits8) {
        std::cerr << "P2: " << p2_dropped << " tile dijatuhkan ke q75 (dari "
                  << stats.tiles.size() << " tile)\n";
    }
}


// Animation CLI path (Fase 9 Slice 3): load the frame files, build
// config.animation (full-canvas frames, OVER blend, keep disposal,
// uniform delay), encode, and write the .wk. All frames must share
// the first frame's dimensions and bit depth. #anim #fase9
int encode_animation_cli(const std::vector<std::string>& frame_paths,
                         const std::string& output_path, wk::EncoderConfig config,
                         uint16_t loop_count, uint16_t delay_ms, uint32_t background_rgba,
                         bool metrics, bool tile_stats, const std::string& exif_source_path,
                         const std::string& icc_source_path, const std::string& prov_source_path,
                         std::optional<uint8_t> bit_depth_flag, std::optional<wk::CICP> cicp_flag,
                         bool verbose) {
    if (tile_stats) {
        wk::tool::log_warn("tile stats are not supported for animation; ignoring --tile-stats");
    }

    std::vector<wk::Image> frames;
    for (const auto& path : frame_paths) {
        auto image = wk::io::load_image_file(path);
        if (!image) {
            wk::tool::log_error("failed to load frame image: " + image.error().message);
            return 1;
        }
        wk::tool::log_info("loaded frame " + path + " (" + std::to_string(image->width()) + "x" +
                           std::to_string(image->height()) + ", " +
                           (image->has_alpha() ? "RGBA" : "RGB") + ")");
        frames.push_back(std::move(*image));
    }

    const wk::Image& first = frames[0];
    for (size_t k = 1; k < frames.size(); ++k) {
        if (frames[k].width() != first.width() || frames[k].height() != first.height()) {
            wk::tool::log_error("all animation frames must share the first frame's dimensions");
            return 1;
        }
        if (frames[k].bit_depth() != first.bit_depth()) {
            wk::tool::log_error("all animation frames must share the first frame's bit depth");
            return 1;
        }
    }

    // Bit depth comes from the first frame unless --bit-depth says
    // otherwise; a flag that disagrees with the input is an error,
    // not an upscale (the encoder reads samples at the config's
    // depth, so a mismatch would misread the pixels).
    if (bit_depth_flag.has_value()) {
        const auto flag_depth = bit_depth_from_flag(*bit_depth_flag);
        if (flag_depth != first.bit_depth()) {
            wk::tool::log_error("--bit-depth " + std::to_string(*bit_depth_flag) +
                                " does not match the frame images' bit depth (" +
                                std::to_string(static_cast<unsigned>(first.bit_depth())) + ")");
            return 1;
        }
        config.bit_depth = flag_depth;
    } else {
        config.bit_depth = first.bit_depth();
    }
    // P2 (CAPCF): the flag is 8-bit only; the encoder would be inert
    // at 10/12-bit, so the CLI rejects the combination outright.
    if (config.use_saturated_tile_drop && config.bit_depth != wk::BitDepth::Bits8) {
        wk::tool::log_error("--saturated-tile-drop requires 8-bit input");
        return 1;
    }
    if (cicp_flag.has_value()) {
        config.cicp = *cicp_flag;
    } else {
        config.cicp = first.info().cicp;
    }
    if (!icc_source_path.empty()) {
        auto icc_bytes = wk::tool::read_file_bytes(icc_source_path);
        if (!icc_bytes) {
            wk::tool::log_error("failed to read ICC profile: " + icc_bytes.error().message);
            return 1;
        }
        config.icc_profile = std::move(*icc_bytes);
    }
    if (!prov_source_path.empty()) {
        auto prov_bytes = wk::tool::read_file_bytes(prov_source_path);
        if (!prov_bytes) {
            wk::tool::log_error("failed to read provenance manifest: " + prov_bytes.error().message);
            return 1;
        }
        config.c2pa_manifest = std::move(*prov_bytes);
    }

    // Copy the first frame before the move loop below: the frames are
    // moved into config.animation there, so afterwards only a copy
    // still has pixels (for --metrics, which compares frame 0).
    const wk::Image first_copy = first;
    const uint32_t first_w = first.width();
    const uint32_t first_h = first.height();

    for (auto& image : frames) {
        wk::AnimFrameInput frame;
        frame.image = std::move(image);
        frame.delay_ms = delay_ms;
        frame.blend_mode = 0;  // OVER
        frame.disposal = 0;    // keep
        frame.rect_x = 0;
        frame.rect_y = 0;
        config.animation.frames.push_back(std::move(frame));
    }
    config.animation.loop_count = loop_count;
    config.animation.background_rgba = background_rgba;

    wk::tool::log_debug(std::string("encoding animation: ") + std::to_string(frames.size()) +
                        " frames, " + (config.lossless ? "lossless" : "lossy") +
                        (config.lossless ? "" : " q" + std::to_string(static_cast<int>(config.quality))) +
                        ", loop " + std::to_string(loop_count) +
                        ", delay " + std::to_string(delay_ms) + " ms");

    // #verbose: time the animation encode for the totals line below.
    const auto anim_encode_start = std::chrono::steady_clock::now();
    auto encoded = wk::encode_animation(config);
    const double anim_encode_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - anim_encode_start).count();
    if (!encoded) {
        wk::tool::log_error("encode failed: " + encoded.error().message);
        return 1;
    }
    std::vector<uint8_t> output_bytes = std::move(*encoded);
    wk::tool::log_debug("encoded to " + std::to_string(output_bytes.size()) + " B in memory");

    if (!exif_source_path.empty()) {
        auto with_exif = apply_exif_metadata(output_bytes, exif_source_path);
        if (!with_exif) {
            wk::tool::log_error("EXIF import failed: " + with_exif.error().message);
            return 1;
        }
        output_bytes = std::move(*with_exif);
    }

    std::ofstream output(output_path, std::ios::binary);
    if (!output) {
        wk::tool::log_error("failed to open output file " + output_path);
        return 1;
    }
    output.write(reinterpret_cast<const char*>(output_bytes.data()), static_cast<std::streamsize>(output_bytes.size()));
    if (!output) {
        wk::tool::log_error("failed to write output file " + output_path);
        return 1;
    }

    if (verbose) {
        // No TileStats on the animation path, so the report is the
        // container tile listing (layout/flags + sizes); per-stage
        // timings stay a still-only feature.
        wk::tool::log_debug("verbose encode: " + std::to_string(frames.size()) +
                            " frames, " + std::to_string(first_w) + "x" +
                            std::to_string(first_h) + ", " +
                            (config.lossless ? "lossless" : "lossy"));
        wk::tool::print_verbose_tiles(output_bytes, config.lossless);
        std::cerr << "verbose totals: file " << output_bytes.size()
                  << " B, encode " << anim_encode_ms << " ms\n";
    }

    wk::tool::log_ok("encoded " + std::to_string(config.animation.frames.size()) + " frames -> " +
                     output_path + " (" + std::to_string(first_w) + "x" +
                     std::to_string(first_h) + ", " +
                     (config.lossless ? "lossless" : "lossy") + ", " +
                     std::to_string(output_bytes.size()) + " B)");

    if (metrics) {
        // decode() returns frame 0 of an animated file, so metrics
        // compare the first frame only.
        auto decoded = wk::decode(output_bytes);
        if (!decoded) {
            wk::tool::log_warn("metrics skipped: could not decode output: " + decoded.error().message);
            return 0;
        }
        auto m = wk::metrics::compare_images(first_copy, *decoded);
        if (!m) {
            wk::tool::log_warn("metrics skipped: compare failed: " + m.error().message);
            return 0;
        }
        wk::tool::log_info("metrics (frame 0): PSNR " + wk::tool::color_psnr(m->psnr, wk::tool::log_color_enabled()) +
                           " dB, SSIM " + wk::tool::color_ssim(m->ssim, wk::tool::log_color_enabled()));
    }
    return 0;
}

int main(int argc, char* argv[]) {
    wk::EncoderConfig config;
    std::vector<std::string> positional;
    std::string input_path;
    std::string output_path;
    std::string exif_source_path;
    std::string icc_source_path;
    std::string prov_source_path;
    std::optional<uint8_t> bit_depth_flag;
    std::optional<wk::CICP> cicp_flag;
    bool tile_stats = false;
    bool coeff_stats = false;
    bool metrics = false;
    bool verbose = false;
    // P2 (CAPCF): --quality must be given explicitly as 85 for the
    // flag to be accepted (the default quality is 75, which is inert).
    bool quality_explicit = false;
    // P2 default is ON since 2026-12-11, so the fail-fast checks below
    // must only fire when the user passed --saturated-tile-drop
    // explicitly; a plain default encode must never error for being
    // q75, lossless, or 10/12-bit (the encoder is inert there).
    bool p2_flag_explicit = false;
    // Animation flags (Fase 9 Slice 3): uniform delay for all frames,
    // loop count, and the canvas background. #anim #fase9
    uint16_t anim_loop_count = 0;
    uint16_t anim_delay_ms = 100;
    uint32_t anim_background_rgba = 0x00000000u;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];

        if (arg == "--quality") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --quality requires a value\n";
                return 1;
            }
            try {
                config.quality = std::stof(argv[++i]);
            } catch (...) {
                std::cerr << "Error: invalid quality value\n";
                return 1;
            }
            quality_explicit = true;
            if (config.quality < 0.0f || config.quality > 100.0f) {
                std::cerr << "Error: quality must be in the range 0..100\n";
                return 1;
            }
        } else if (arg == "--lossless") {
            config.lossless = true;
        } else if (arg == "--bit-depth") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --bit-depth requires a value\n";
                return 1;
            }
            uint32_t value = 0;
            try {
                value = static_cast<uint32_t>(std::stoul(argv[++i]));
            } catch (...) {
                std::cerr << "Error: invalid bit depth\n";
                return 1;
            }
            if (value != 8 && value != 10 && value != 12) {
                std::cerr << "Error: --bit-depth accepts 8, 10 or 12\n";
                return 1;
            }
            bit_depth_flag = static_cast<uint8_t>(value);
        } else if (arg == "--cicp") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --cicp requires a value\n";
                return 1;
            }
            auto cicp = parse_cicp(argv[++i]);
            if (!cicp) {
                std::cerr << "Error: " << cicp.error().message << '\n';
                return 1;
            }
            cicp_flag = *cicp;
        } else if (arg == "--max-cll") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --max-cll requires a value\n";
                return 1;
            }
            auto max_cll = parse_max_luminance(argv[++i], "--max-cll");
            if (!max_cll) {
                std::cerr << "Error: " << max_cll.error().message << '\n';
                return 1;
            }
            config.max_cll = *max_cll;
        } else if (arg == "--max-fall") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --max-fall requires a value\n";
                return 1;
            }
            auto max_fall = parse_max_luminance(argv[++i], "--max-fall");
            if (!max_fall) {
                std::cerr << "Error: " << max_fall.error().message << '\n';
                return 1;
            }
            config.max_fall = *max_fall;
        } else if (arg == "--tile-size") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --tile-size requires a value\n";
                return 1;
            }
            auto tile_size = parse_tile_size(argv[++i]);
            if (!tile_size) {
                std::cerr << "Error: " << tile_size.error().message << '\n';
                return 1;
            }
            config.tile_size_log2 = *tile_size;
        } else if (arg == "--threads") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --threads requires a value\n";
                return 1;
            }
            try {
                config.threads = static_cast<uint32_t>(std::stoul(argv[++i]));
            } catch (...) {
                std::cerr << "Error: invalid thread count\n";
                return 1;
            }
        } else if (arg == "--yuv444") {
            config.subsampling = wk::Subsampling::YUV444;
        } else if (arg == "--yuv420") {
            config.subsampling = wk::Subsampling::YUV420;
        } else if (arg == "--tile-stats") {
            tile_stats = true;
        } else if (arg == "--coeff-stats") {
            coeff_stats = true;
            tile_stats = true;  // coeff stats ride on the same EncodeStats
        } else if (arg == "--control-field") {
            config.use_control_field = true;
        } else if (arg == "--no-control-field") {
            config.use_control_field = false;
        } else if (arg == "--saturated-tile-drop") {
            config.use_saturated_tile_drop = true;
            p2_flag_explicit = true;
        } else if (arg == "--no-saturated-tile-drop") {
            config.use_saturated_tile_drop = false;
        } else if (arg == "--cclm") {
            config.use_cclm = true;
        } else if (arg == "--no-cclm") {
            config.use_cclm = false;
        } else if (arg == "--adaptive-chroma-subsampling") {
            config.adaptive_chroma_subsampling = true;
        } else if (arg == "--no-adaptive-chroma-subsampling") {
            config.adaptive_chroma_subsampling = false;
        } else if (arg == "--chroma-lap-threshold") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --chroma-lap-threshold requires a value\n";
                return 1;
            }
            try {
                config.adaptive_chroma_laplacian_threshold = std::stof(argv[++i]);
            } catch (...) {
                std::cerr << "Error: invalid Laplacian threshold\n";
                return 1;
            }
        } else if (arg == "--chroma-lap-p999-threshold") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --chroma-lap-p999-threshold requires a value\n";
                return 1;
            }
            try {
                config.adaptive_chroma_lap_p999_threshold = std::stof(argv[++i]);
            } catch (...) {
                std::cerr << "Error: invalid p999 threshold\n";
                return 1;
            }
        } else if (arg == "--chroma-lap-sat-p999-threshold") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --chroma-lap-sat-p999-threshold requires a value\n";
                return 1;
            }
            try {
                config.adaptive_chroma_lap_sat_p999_threshold = std::stof(argv[++i]);
            } catch (...) {
                std::cerr << "Error: invalid saturated p999 threshold\n";
                return 1;
            }
        } else if (arg == "--chroma-lap-frac-gt2-threshold") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --chroma-lap-frac-gt2-threshold requires a value\n";
                return 1;
            }
            try {
                config.adaptive_chroma_lap_frac_gt2_threshold = std::stof(argv[++i]);
            } catch (...) {
                std::cerr << "Error: invalid frac_gt2 threshold\n";
                return 1;
            }
        } else if (arg == "--chroma-dct-band-threshold") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --chroma-dct-band-threshold requires a value\n";
                return 1;
            }
            try {
                config.adaptive_chroma_dct_band_threshold = std::stof(argv[++i]);
            } catch (...) {
                std::cerr << "Error: invalid dct_band threshold\n";
                return 1;
            }
        } else if (arg == "--import-exif") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --import-exif requires a donor file\n";
                return 1;
            }
            exif_source_path = argv[++i];
        } else if (arg == "--import-icc") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --import-icc requires a profile file\n";
                return 1;
            }
            icc_source_path = argv[++i];
        } else if (arg == "--import-prov") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --import-prov requires a manifest file\n";
                return 1;
            }
            prov_source_path = argv[++i];
        } else if (arg == "--no-quality-score") {
            config.write_quality_score = false;
        } else if (arg == "--metrics") {
            metrics = true;
        } else if (arg == "--loop") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --loop requires a value\n";
                return 1;
            }
            uint32_t value = 0;
            try {
                value = static_cast<uint32_t>(std::stoul(argv[++i]));
            } catch (...) {
                std::cerr << "Error: invalid loop count\n";
                return 1;
            }
            if (value > 65535) {
                std::cerr << "Error: --loop must be 0..65535 (0 = infinite)\n";
                return 1;
            }
            anim_loop_count = static_cast<uint16_t>(value);
        } else if (arg == "--delay-ms") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --delay-ms requires a value\n";
                return 1;
            }
            uint32_t value = 0;
            try {
                value = static_cast<uint32_t>(std::stoul(argv[++i]));
            } catch (...) {
                std::cerr << "Error: invalid delay\n";
                return 1;
            }
            if (value > 65535) {
                std::cerr << "Error: --delay-ms must be 0..65535\n";
                return 1;
            }
            anim_delay_ms = static_cast<uint16_t>(value);
        } else if (arg == "--background") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --background requires a value\n";
                return 1;
            }
            const std::string text = argv[++i];
            if (text.size() != 8 ||
                text.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) {
                std::cerr << "Error: --background expects 8 hex digits RRGGBBAA, e.g. 00000000\n";
                return 1;
            }
            anim_background_rgba = static_cast<uint32_t>(std::stoul(text, nullptr, 16));
        } else if (arg == "-v" || arg == "--verbose") {
            wk::tool::set_log_level(wk::tool::LogLevel::Debug);
            verbose = true;
        } else if (arg == "-q" || arg == "--quiet") {
            wk::tool::set_log_level(wk::tool::LogLevel::Warn);
            verbose = false;
        } else if (arg == "--color") {
            wk::tool::set_log_color(true);
        } else if (arg == "--no-color") {
            wk::tool::set_log_color(false);
        } else if (arg == "--version") {
            std::cout << wk::version() << '\n';
            return 0;
        } else if (arg == "-h" || arg == "--help") {
            print_usage();
            return 0;
        } else if (!arg.empty() && arg[0] == '-') {
            std::cerr << "Error: unknown option " << arg << '\n';
            print_usage();
            return 1;
        } else {
            positional.push_back(arg);
        }
    }

    if (positional.empty()) {
        print_usage();
        return 1;
    }
    // Three or more positionals mean animation: all but the last are
    // frames, the last is the output. One or two positionals stay the
    // still-image form (input, optional output). #anim #fase9
    const bool animation_mode = positional.size() >= 3;
    // P2 (CAPCF) fail-fast: the flag only works at --quality 85 lossy.
    // The bit-depth check needs the input, so it lives in each path.
    // Only the explicit flag is fail-fast; the default-ON path skips
    // this (the encoder gates P2 on q85/8-bit/lossy itself).
    if (p2_flag_explicit) {
        if (!quality_explicit || config.quality != 85.0f) {
            wk::tool::log_error(
                "--saturated-tile-drop requires --quality 85");
            return 1;
        }
        if (config.lossless) {
            wk::tool::log_error(
                "--saturated-tile-drop cannot be used with --lossless");
            return 1;
        }
    }
    if (animation_mode) {
        output_path = positional.back();
        positional.pop_back();
    } else {
        input_path = positional[0];
        output_path = positional.size() == 2 ? positional[1] : default_output_path(input_path);
    }

    if (animation_mode) {
        // P2 is inert on the animation path anyway (the encoder never
        // drops there); clear the default so the animation bit-depth
        // check below only ever sees an explicit flag.
        if (!p2_flag_explicit) config.use_saturated_tile_drop = false;
        return encode_animation_cli(positional, output_path, config, anim_loop_count,
                                    anim_delay_ms, anim_background_rgba, metrics,
                                    tile_stats, exif_source_path, icc_source_path,
                                    prov_source_path, bit_depth_flag, cicp_flag, verbose);
    }

    auto image = wk::io::load_image_file(input_path);
    if (!image) {
        wk::tool::log_error("failed to load input image: " + image.error().message);
        return 1;
    }
    wk::tool::log_info("loaded " + input_path + " (" + std::to_string(image->width()) + "x" +
                       std::to_string(image->height()) + ", " +
                       (image->has_alpha() ? "RGBA" : "RGB") + ")");
    // Bit depth comes from the input unless --bit-depth says
    // otherwise; a flag that disagrees with the input is an error,
    // not an upscale (the encoder reads samples at the config's
    // depth, so a mismatch would misread the pixels).
    if (bit_depth_flag.has_value()) {
        const auto flag_depth = bit_depth_from_flag(*bit_depth_flag);
        if (flag_depth != image->bit_depth()) {
            wk::tool::log_error("--bit-depth " + std::to_string(*bit_depth_flag) +
                                " does not match the input image's bit depth (" +
                                std::to_string(static_cast<unsigned>(image->bit_depth())) + ")");
            return 1;
        }
        config.bit_depth = flag_depth;
    } else {
        config.bit_depth = image->bit_depth();
    }
    // P2 (CAPCF): the flag is 8-bit only; the encoder would be inert
    // at 10/12-bit, so the CLI rejects the combination outright.
    // Only the explicit flag is rejected; the default-ON path is inert
    // at 10/12-bit and must not error.
    if (p2_flag_explicit && config.bit_depth != wk::BitDepth::Bits8) {
        wk::tool::log_error("--saturated-tile-drop requires 8-bit input");
        return 1;
    }
    if (cicp_flag.has_value()) {
        config.cicp = *cicp_flag;
    } else {
        // The input file's embedded CICP (AVIF) wins over the 1/1/1
        // default; formats without embedded CICP (PPM, JPEG, ...) carry
        // the default, so their behaviour is unchanged. An explicit
        // --cicp flag always wins over the embedded value.
        config.cicp = image->info().cicp;
    }
    if (!icc_source_path.empty()) {
        auto icc_bytes = wk::tool::read_file_bytes(icc_source_path);
        if (!icc_bytes) {
            wk::tool::log_error("failed to read ICC profile: " + icc_bytes.error().message);
            return 1;
        }
        config.icc_profile = std::move(*icc_bytes);
    }
    if (!prov_source_path.empty()) {
        auto prov_bytes = wk::tool::read_file_bytes(prov_source_path);
        if (!prov_bytes) {
            wk::tool::log_error("failed to read provenance manifest: " + prov_bytes.error().message);
            return 1;
        }
        config.c2pa_manifest = std::move(*prov_bytes);
    }
    wk::tool::log_debug(std::string("encoding: ") + (config.lossless ? "lossless" : "lossy") +
                        (config.lossless ? "" : " q" + std::to_string(static_cast<int>(config.quality))) +
                        ", " + std::to_string(static_cast<unsigned>(config.bit_depth)) + "-bit" +
                        ", CICP " + std::to_string(config.cicp.primaries) + "/" +
                        std::to_string(config.cicp.transfer) + "/" +
                        std::to_string(config.cicp.matrix) +
                        ", tile " + (config.tile_size_log2 == 0
                                         ? std::string("auto")
                                         : std::to_string(1u << config.tile_size_log2) + "px") +
                        ", adaptive chroma " + (config.adaptive_chroma_subsampling ? "on" : "off") +
                        ", CCLM " + (config.use_cclm ? "on" : "off"));

    std::vector<uint8_t> output_bytes;
    wk::EncodeStats stats;
    // #verbose: -v collects EncodeStats (same bytes as encode() — the
    // stats re-encode only measures the payload split) and times the call.
    const auto encode_start = std::chrono::steady_clock::now();
    if (tile_stats || verbose) {
        auto encoded = wk::encode_with_stats(*image, config, stats);
        if (!encoded) {
            wk::tool::log_error("encode failed: " + encoded.error().message);
            return 1;
        }
        output_bytes = std::move(*encoded);
        if (tile_stats) {
            print_tile_stats(stats);
            if (coeff_stats) print_coeff_stats(stats);
        }
    } else {
        auto encoded = wk::encode(*image, config);
        if (!encoded) {
            wk::tool::log_error("encode failed: " + encoded.error().message);
            return 1;
        }
        output_bytes = std::move(*encoded);
    }
    const double encode_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - encode_start).count();
    wk::tool::log_debug("encoded to " + std::to_string(output_bytes.size()) + " B in memory");

    if (!exif_source_path.empty()) {
        auto with_exif = apply_exif_metadata(output_bytes, exif_source_path);
        if (!with_exif) {
            wk::tool::log_error("EXIF import failed: " + with_exif.error().message);
            return 1;
        }
        output_bytes = std::move(*with_exif);
    }

    std::ofstream output(output_path, std::ios::binary);
    if (!output) {
        wk::tool::log_error("failed to open output file " + output_path);
        return 1;
    }
    output.write(reinterpret_cast<const char*>(output_bytes.data()), static_cast<std::streamsize>(output_bytes.size()));
    if (!output) {
        wk::tool::log_error("failed to write output file " + output_path);
        return 1;
    }

    if (verbose) {
        print_verbose_encode_report(stats, *image, config, output_bytes, encode_ms);
    }

    const double raw_bytes = static_cast<double>(image->pixels().size());
    const double ratio = output_bytes.empty() ? 0.0 : raw_bytes / static_cast<double>(output_bytes.size());
    char ratio_buf[32];
    std::snprintf(ratio_buf, sizeof(ratio_buf), "%.2f", ratio);
    wk::tool::log_ok("encoded " + input_path + " -> " + output_path + " (" +
                     std::to_string(image->width()) + "x" + std::to_string(image->height()) + ", " +
                     (config.lossless ? "lossless" : "lossy") + ", " +
                     std::to_string(output_bytes.size()) + " B, ratio " + ratio_buf + "x)");

    if (metrics) {
        // Decode the just-written bytes and compare against the source:
        // encode + metrics in one run, so a bad encode is visible at once.
        auto decoded = wk::decode(output_bytes);
        if (!decoded) {
            wk::tool::log_warn("metrics skipped: could not decode output: " + decoded.error().message);
            return 0;
        }
        auto m = wk::metrics::compare_images(*image, *decoded);
        if (!m) {
            wk::tool::log_warn("metrics skipped: compare failed: " + m.error().message);
            return 0;
        }
        wk::tool::log_info("metrics: PSNR " + wk::tool::color_psnr(m->psnr, wk::tool::log_color_enabled()) +
                           " dB, SSIM " + wk::tool::color_ssim(m->ssim, wk::tool::log_color_enabled()));
    }
    return 0;
}

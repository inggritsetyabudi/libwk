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

// Fase 10 Slice 1 (G0): group = tile — no format change. The group API
// (list_groups / decode_group / decode_roi) documents the
// tile-independence contract in code and proves it by test: every
// group decodes standalone pixel-identical to the full decode, and a
// corrupt or missing group never affects another group.
// #gc1 #fase10

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include <wk/wk.hpp>

#include "../src/core/common.h"
#include "golden_sha256.h"
#include "../src/core/container.h"
#include "../src/core/decoder_internal.h"
#include "../src/core/mode_stream.h"
#include "../src/core/tile_util.h"

using namespace wk;

namespace {

// Deterministic photo-like pattern: gradient + high-frequency chroma
// detail, so tile edges actually exercise the 420 upsample.
Image make_photo_like(uint32_t width, uint32_t height) {
    Image image(width, height, BitDepth::Bits8, false);
    for (uint32_t y = 0; y < height; ++y) {
        uint8_t* row = image.row(y);
        for (uint32_t x = 0; x < width; ++x) {
            const uint32_t v = (x * 7u + y * 13u) & 0xffu;
            const uint32_t checker = (((x / 4) + (y / 4)) % 2 == 0) ? 200u : 40u;
            row[x * 3 + 0] = static_cast<uint8_t>((x * 255u) / std::max(width - 1, 1u));
            row[x * 3 + 1] = static_cast<uint8_t>(checker);
            row[x * 3 + 2] = static_cast<uint8_t>(v);
        }
    }
    return image;
}

// Smooth sine texture: tilt (V13) wins on smooth content — the
// 4 px checker in make_photo_like never tilts (measured: 0/48 V13
// tiles at 2048x1536), while this pattern tilts on every tile.
Image make_sine_like(uint32_t width, uint32_t height) {
    Image image(width, height, BitDepth::Bits8, false);
    for (uint32_t y = 0; y < height; ++y) {
        uint8_t* row = image.row(y);
        for (uint32_t x = 0; x < width; ++x) {
            const double r = 128.0 + 100.0 * std::sin(x * 0.05) * std::cos(y * 0.04);
            const double g = 128.0 + 90.0 * std::sin((x + y) * 0.03);
            const double b = 128.0 + 80.0 * std::sin(x * 0.02 + y * 0.06);
            row[x * 3 + 0] = static_cast<uint8_t>(std::clamp(static_cast<int>(r), 0, 255));
            row[x * 3 + 1] = static_cast<uint8_t>(std::clamp(static_cast<int>(g), 0, 255));
            row[x * 3 + 2] = static_cast<uint8_t>(std::clamp(static_cast<int>(b), 0, 255));
        }
    }
    return image;
}

Image make_solid_rgb(uint32_t width, uint32_t height, uint8_t r, uint8_t g, uint8_t b) {
    Image image(width, height, BitDepth::Bits8, false);
    for (uint32_t y = 0; y < height; ++y) {
        uint8_t* row = image.row(y);
        for (uint32_t x = 0; x < width; ++x) {
            row[x * 3 + 0] = r;
            row[x * 3 + 1] = g;
            row[x * 3 + 2] = b;
        }
    }
    return image;
}

Image make_solid_rgba(uint32_t width, uint32_t height, uint8_t r, uint8_t g, uint8_t b,
                      uint8_t a) {
    Image image(width, height, BitDepth::Bits8, true);
    for (uint32_t y = 0; y < height; ++y) {
        uint8_t* row = image.row(y);
        for (uint32_t x = 0; x < width; ++x) {
            row[x * 4 + 0] = r;
            row[x * 4 + 1] = g;
            row[x * 4 + 2] = b;
            row[x * 4 + 3] = a;
        }
    }
    return image;
}

// Two-colour image: the lossless encoder picks the palette path.
Image make_two_colour(uint32_t width, uint32_t height) {
    Image image(width, height, BitDepth::Bits8, false);
    for (uint32_t y = 0; y < height; ++y) {
        uint8_t* row = image.row(y);
        for (uint32_t x = 0; x < width; ++x) {
            const bool on = ((x / 16) + (y / 16)) % 2 == 0;
            row[x * 3 + 0] = on ? 255 : 0;
            row[x * 3 + 1] = on ? 0 : 255;
            row[x * 3 + 2] = 30;
        }
    }
    return image;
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

void expect_images_equal(const Image& got, const Image& want) {
    ASSERT_EQ(got.width(), want.width());
    ASSERT_EQ(got.height(), want.height());
    ASSERT_EQ(got.bit_depth(), want.bit_depth());
    ASSERT_EQ(got.has_alpha(), want.has_alpha());
    ASSERT_EQ(got.pixels().size(), want.pixels().size());
    EXPECT_EQ(std::memcmp(got.pixels().data(), want.pixels().data(), got.pixels().size()), 0);
}

std::vector<uint8_t> read_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(in),
                                std::istreambuf_iterator<char>());
}

// Fresh corpus encodes (new main) live under the worktree logs dir;
// fall back to the design-phase corpus (0bd9b3c-era encodes).
std::filesystem::path corpus_dir() {
    const std::filesystem::path here = __FILE__;
    const auto fresh = here.parent_path().parent_path() / "logs_g0" / "corpus";
    if (std::filesystem::exists(fresh)) return fresh;
    return std::filesystem::path("/home/hatch/workspace/libwk-exp-n1/fase10_slice1/corpus");
}

struct RoiRect {
    const char* name;
    uint32_t x, y, w, h;
};

// The design's four standard rects (measure_groups.py), clamped to
// the canvas by the test before comparing.
std::vector<RoiRect> standard_rois(uint32_t width, uint32_t height) {
    return {
        {"center_half_area", width / 4, height / 4, width / 2, height / 2},
        {"top_left_quarter", 0, 0, width / 2, height / 2},
        {"center_512", static_cast<uint32_t>(std::max(0, static_cast<int>(width / 2 - 256))),
         static_cast<uint32_t>(std::max(0, static_cast<int>(height / 2 - 256))), 512, 512},
        {"face_like_25pct", width / 3, height / 6, width / 3, height / 3},
    };
}

// Clamp a rect to the canvas; false when the intersection is empty.
bool clamp_rect(uint32_t& x, uint32_t& y, uint32_t& w, uint32_t& h,
                uint32_t width, uint32_t height) {
    if (x >= width || y >= height) return false;
    if (x + w > width) w = width - x;
    if (y + h > height) h = height - y;
    return w > 0 && h > 0;
}

}  // namespace

TEST(GroupRoiTest, ListGroupsStill) {
    EncoderConfig config;
    config.quality = 75.0f;
    config.tile_size_log2 = 8;  // 256 px tiles -> 3x2 grid on 600x400
    auto encoded = encode(make_photo_like(600, 400), config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;

    auto groups = list_groups(*encoded);
    ASSERT_TRUE(groups.has_value()) << groups.error().message;
    ASSERT_EQ(groups->size(), 6u);
    for (uint32_t i = 0; i < 6; ++i) {
        const auto& g = (*groups)[i];
        EXPECT_EQ(g.group_index, i);
        EXPECT_EQ(g.tile_x, i % 3);
        EXPECT_EQ(g.tile_y, i / 3);
        EXPECT_EQ(g.x, (i % 3) * 256u);
        EXPECT_EQ(g.y, (i / 3) * 256u);
        EXPECT_GT(g.tile_bytes, 0u);
    }
    // Edge tiles are clipped to the canvas.
    EXPECT_EQ((*groups)[2].w, 88u);   // 600 - 2*256
    EXPECT_EQ((*groups)[3].h, 144u);  // 400 - 256
    EXPECT_EQ((*groups)[5].w, 88u);
    EXPECT_EQ((*groups)[5].h, 144u);
}

TEST(GroupRoiTest, DecodeGroupIdenticalToFullDecode) {
    EncoderConfig config;
    config.quality = 75.0f;
    config.tile_size_log2 = 8;
    auto encoded = encode(make_photo_like(600, 400), config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto full = decode(*encoded);
    ASSERT_TRUE(full.has_value()) << full.error().message;

    auto groups = list_groups(*encoded);
    ASSERT_TRUE(groups.has_value());
    for (const auto& g : *groups) {
        auto tile = decode_group(*encoded, g.group_index);
        ASSERT_TRUE(tile.has_value()) << tile.error().message;
        expect_images_equal(*tile, crop_image(*full, g.x, g.y, g.w, g.h));
    }
}

// #bitdepth Slice 4: group + ROI decode on lossy 10/12-bit files.
// Same contract as DecodeGroupIdenticalToFullDecode, at both depths:
// every group and a tile-crossing ROI decode pixel-identical to the
// same region of the full decode (same tiles, same decode path).
Image make_gradient_16bit(uint32_t w, uint32_t h, BitDepth bd) {
    Image img(w, h, bd, false);
    const uint16_t maxv = static_cast<uint16_t>((1u << static_cast<unsigned>(bd)) - 1u);
    auto* px = reinterpret_cast<uint16_t*>(img.pixels().data());
    uint32_t state = 12345;
    auto rnd = [&]() {
        state = state * 1664525u + 1013904223u;
        return (state >> 16) & 0x7fff;
    };
    const int scale = (bd == BitDepth::Bits12) ? 16 : 4;
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const size_t i = (static_cast<size_t>(y) * w + x) * 3;
            uint16_t r = static_cast<uint16_t>((static_cast<uint32_t>(x) * maxv) / (w - 1));
            uint16_t g = static_cast<uint16_t>((static_cast<uint32_t>(y) * maxv) / (h - 1));
            uint16_t b = static_cast<uint16_t>(maxv / 2);
            if (x >= w / 2) {
                // Full-amplitude 2 px checkerboard + noise +-32*scale
                // (hard D14 fixture, restored after Slice 6; previously
                // quarter-amplitude period 8 px + light noise because
                // the Slice 0 tail_magnitude O(limit^2) hotspot made
                // the 12-bit encode take >14 min CPU). Golden hash in
                // the test locks the exact encode bytes.
                const uint16_t chk = ((x / 2 + y / 2) % 2 == 0) ? maxv : 0;
                const int amp = 32 * scale;
                const int noise = static_cast<int>(rnd() % (2 * amp)) - amp;
                r = static_cast<uint16_t>(std::clamp(static_cast<int>(chk) + noise, 0,
                                                     static_cast<int>(maxv)));
                g = static_cast<uint16_t>(std::clamp(static_cast<int>(b) + noise, 0,
                                                     static_cast<int>(maxv)));
                b = static_cast<uint16_t>(std::clamp(static_cast<int>(g) + noise / 2, 0,
                                                     static_cast<int>(maxv)));
            }
            px[i + 0] = r;
            px[i + 1] = g;
            px[i + 2] = b;
        }
    }
    return img;
}

TEST(GroupRoiTest, DecodeGroupAndRoiIdenticalToFullDecode10And12Bit) {
    for (BitDepth bd : {BitDepth::Bits10, BitDepth::Bits12}) {
        EncoderConfig config;
        config.quality = 75.0f;
        config.bit_depth = bd;
        config.tile_size_log2 = 8;  // 256 px tiles -> 3x2 grid on 600x400
        auto encoded = encode(make_gradient_16bit(600, 400, bd), config);
        ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
        // Golden encode hash (D14), afbf8ab4 reference; see
        // animation_encoder_test.cpp expect_golden rationale.
        if (bd == BitDepth::Bits10) {
            EXPECT_EQ(encoded->size(), 106635u) << "group10 actual sha256="
                                           << wk_test::sha256_hex(*encoded);
            EXPECT_EQ(wk_test::sha256_hex(*encoded), "948a1fe2ae64dc7ff4be8837f1f98ca9a0156f786eeeaaa36e40a9d13bcb0cec")
                << "group10 actual size=" << encoded->size();
        } else {
            EXPECT_EQ(encoded->size(), 106490u) << "group12 actual sha256="
                                           << wk_test::sha256_hex(*encoded);
            EXPECT_EQ(wk_test::sha256_hex(*encoded), "f0295f6c1031e63bc8b824d1426305b379672022a0290a51dddb4001caccc520")
                << "group12 actual size=" << encoded->size();
        }
        auto full = decode(*encoded);
        ASSERT_TRUE(full.has_value()) << full.error().message;
        ASSERT_EQ(full->bit_depth(), bd);

        auto groups = list_groups(*encoded);
        ASSERT_TRUE(groups.has_value());
        ASSERT_EQ(groups->size(), 6u);
        for (const auto& g : *groups) {
            auto tile = decode_group(*encoded, g.group_index);
            ASSERT_TRUE(tile.has_value()) << tile.error().message;
            ASSERT_EQ(tile->bit_depth(), bd);
            expect_images_equal(*tile, crop_image(*full, g.x, g.y, g.w, g.h));
        }

        // ROI crossing tile boundaries (x=128..428, y=100..300 spans
        // tiles (0..1, 0..1)); must equal the full decode's crop.
        auto roi = decode_roi(*encoded, 128, 100, 300, 200);
        ASSERT_TRUE(roi.has_value()) << roi.error().message;
        ASSERT_EQ(roi->bit_depth(), bd);
        expect_images_equal(*roi, crop_image(*full, 128, 100, 300, 200));
    }
}

TEST(GroupRoiTest, DecodeGroupOutOfRange) {
    EncoderConfig config;
    config.quality = 75.0f;
    config.tile_size_log2 = 8;
    auto encoded = encode(make_photo_like(600, 400), config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    EXPECT_FALSE(decode_group(*encoded, 6).has_value());
    EXPECT_FALSE(decode_group(*encoded, 100).has_value());
}

// Independence contract, part 1: a corrupt group fails on its own but
// every other group still decodes pixel-identical.
TEST(GroupRoiTest, CorruptGroupDoesNotAffectOtherGroups) {
    EncoderConfig config;
    config.quality = 75.0f;
    config.tile_size_log2 = 8;
    auto encoded = encode(make_photo_like(600, 400), config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto full = decode(*encoded);
    ASSERT_TRUE(full.has_value()) << full.error().message;

    // Corrupt tile 2's layout tag (chunk payload offset 273: 9 B tile
    // header + 256 B quant tables + 8 B block dims + 4 B tag) so its
    // decode fails deterministically on an unknown layout.
    auto file = parse_container(*encoded);
    ASSERT_TRUE(file.has_value()) << file.error().message;
    ASSERT_EQ(file->tile_chunks.size(), 6u);
    // Find the chunk at tile (2, 0).
    size_t corrupt_idx = 0;
    bool found = false;
    for (size_t i = 0; i < file->tile_chunks.size(); ++i) {
        TileHeader header;
        auto view = tile_payload_view(file->tile_chunks[i], header);
        ASSERT_TRUE(view.has_value());
        if (header.tile_x == 2 && header.tile_y == 0) {
            corrupt_idx = i;
            found = true;
            break;
        }
    }
    ASSERT_TRUE(found);
    ASSERT_GT(file->tile_chunks[corrupt_idx].payload.size(), 277u);
    auto& payload = file->tile_chunks[corrupt_idx].payload;
    payload[273] = 0xff;
    payload[274] = 0xff;
    payload[275] = 0xff;
    payload[276] = 0xff;
    auto rewritten = write_container(*file);
    ASSERT_TRUE(rewritten.has_value()) << rewritten.error().message;

    // The corrupt group fails, the full decode fails, but every other
    // group is pixel-identical to before.
    EXPECT_FALSE(decode_group(*rewritten, 2).has_value());
    EXPECT_FALSE(decode(*rewritten).has_value());
    auto groups = list_groups(*rewritten);
    ASSERT_TRUE(groups.has_value());
    for (const auto& g : *groups) {
        if (g.group_index == 2) continue;
        auto tile = decode_group(*rewritten, g.group_index);
        ASSERT_TRUE(tile.has_value()) << tile.error().message;
        expect_images_equal(*tile, crop_image(*full, g.x, g.y, g.w, g.h));
    }
}

// Independence contract, part 2: a file missing a tile fails the full
// decode (coverage) but every present group still decodes.
TEST(GroupRoiTest, MissingTileDoesNotAffectOtherGroups) {
    EncoderConfig config;
    config.quality = 75.0f;
    config.tile_size_log2 = 8;
    auto encoded = encode(make_photo_like(600, 400), config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto full = decode(*encoded);
    ASSERT_TRUE(full.has_value()) << full.error().message;

    auto file = parse_container(*encoded);
    ASSERT_TRUE(file.has_value()) << file.error().message;
    ASSERT_EQ(file->tile_chunks.size(), 6u);
    // Drop the chunk at tile (1, 1).
    for (size_t i = 0; i < file->tile_chunks.size(); ++i) {
        TileHeader header;
        auto view = tile_payload_view(file->tile_chunks[i], header);
        ASSERT_TRUE(view.has_value());
        if (header.tile_x == 1 && header.tile_y == 1) {
            file->tile_chunks.erase(file->tile_chunks.begin() + static_cast<long>(i));
            break;
        }
    }
    ASSERT_EQ(file->tile_chunks.size(), 5u);
    auto rewritten = write_container(*file);
    ASSERT_TRUE(rewritten.has_value()) << rewritten.error().message;

    EXPECT_FALSE(decode(*rewritten).has_value());
    // list_groups enumerates the grid, so the missing tile still has
    // a group (stable position-derived index) — it just fails to
    // decode, while every other group decodes pixel-identical.
    auto groups = list_groups(*rewritten);
    ASSERT_TRUE(groups.has_value());
    ASSERT_EQ(groups->size(), 6u);
    for (const auto& g : *groups) {
        auto tile = decode_group(*rewritten, g.group_index);
        if (g.x == 256 && g.y == 256) {
            EXPECT_FALSE(tile.has_value()) << "missing tile decoded?!";
            continue;
        }
        ASSERT_TRUE(tile.has_value()) << tile.error().message;
        expect_images_equal(*tile, crop_image(*full, g.x, g.y, g.w, g.h));
    }
}

// Gate 1b: ROI decode pixel-identical to the full decode on all 18
// corpus files x 4 standard rects (design Section 3.2).
TEST(GroupRoiTest, RoiIdenticalCorpus) {
    const std::filesystem::path dir = corpus_dir();
    const std::vector<const char*> photos = {"ember", "horizon", "meadow", "mira", "noctis", "solis"};
    const std::vector<const char*> cfgs = {"q75_t1024", "q75_t256", "lossless"};
    int files = 0;
    for (const char* photo : photos) {
        for (const char* cfg : cfgs) {
            const auto bytes = read_file(dir / photo / cfg / "img.wk");
            ASSERT_FALSE(bytes.empty()) << "missing corpus file " << photo << "/" << cfg;
            auto full = decode(bytes);
            ASSERT_TRUE(full.has_value()) << full.error().message << " at " << photo << "/" << cfg;
            for (const auto& roi : standard_rois(full->width(), full->height())) {
                uint32_t x = roi.x, y = roi.y, w = roi.w, h = roi.h;
                ASSERT_TRUE(clamp_rect(x, y, w, h, full->width(), full->height()));
                auto got = decode_roi(bytes, x, y, w, h);
                ASSERT_TRUE(got.has_value())
                    << got.error().message << " at " << photo << "/" << cfg << "/" << roi.name;
                expect_images_equal(*got, crop_image(*full, x, y, w, h));
            }
            ++files;
        }
    }
    EXPECT_EQ(files, 18);
}

// Gate 1b (skip realization): on fresh V12 files the ROI decodes
// exactly the intersecting tiles — no halo — so the byte skip equals
// the design ceiling; noctis t256 center_half skips most bytes.
TEST(GroupRoiTest, RoiSkipsNonIntersectingTiles) {
    const std::filesystem::path dir = corpus_dir();
    const auto bytes = read_file(dir / "noctis" / "q75_t256" / "img.wk");
    ASSERT_FALSE(bytes.empty());
    auto full = decode(bytes);
    ASSERT_TRUE(full.has_value()) << full.error().message;

    const uint32_t x = full->width() / 4, y = full->height() / 4;
    const uint32_t w = full->width() / 2, h = full->height() / 2;
    RoiStats stats;
    auto roi = decode_roi_with_stats(bytes, x, y, w, h, stats);
    ASSERT_TRUE(roi.has_value()) << roi.error().message;
    expect_images_equal(*roi, crop_image(*full, x, y, w, h));

    // Fresh V12 files take the per-tile chroma path: no halo, no
    // fallback.
    EXPECT_EQ(stats.halo_tiles, 0u);
    EXPECT_FALSE(stats.full_decode_fallback);
    // The ROI decodes exactly the intersecting tiles: count them from
    // the group list (noctis t256 is a 12x8 grid; the center half
    // rect is not tile-aligned, so the count comes from geometry).
    auto groups = list_groups(bytes);
    ASSERT_TRUE(groups.has_value());
    uint32_t intersecting = 0;
    uint64_t total = 0;
    for (const auto& g : *groups) {
        total += g.tile_bytes;
        if (g.x < x + w && g.x + g.w > x && g.y < y + h && g.y + g.h > y) ++intersecting;
    }
    EXPECT_EQ(stats.tiles_decoded, intersecting);
    // Design ceiling byte share is 0.422; the ROI must skip most bytes.
    ASSERT_GT(total, 0u);
    EXPECT_LT(static_cast<double>(stats.tile_bytes_decoded) / static_cast<double>(total), 0.5);
}

// Legacy 420 (image-wide subsampling, pre-V11 layout): the ROI takes
// the full-decode fallback — pixel-identical by construction — because
// no tile halo can fix the region-scoped upsample clamp (see
// RoiLegacy420TileOnlyDiffers). A legacy file needs small tiles +
// CCLM/adaptive off: on the new main the merged-rANS V12 tag wins on
// every 256 px tile, so a YUV420 encode alone is NOT legacy (measured:
// all tiles V12). With 64 px tiles, packed modes/spans win and the
// tiles take pre-V11 layouts (V7/V6 measured on horizon). The image
// must be smooth: the 4 px checker in make_photo_like is I90-dense
// (every 8x8 block fires max_grad >= 150), so since the Haar slice
// (#haar) it encodes as V14 — per-tile 420 signalling, no fallback —
// and the legacy premise collapses. make_sine_like stays DCT.
TEST(GroupRoiTest, RoiLegacy420Fallback) {
    EncoderConfig config;
    config.quality = 75.0f;
    config.tile_size_log2 = 6;  // 64 px tiles -> 8x6 grid on 512x384
    config.subsampling = Subsampling::YUV420;  // image-wide 420: legacy layout
    config.use_cclm = false;
    config.adaptive_chroma_subsampling = false;
    auto encoded = encode(make_sine_like(512, 384), config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto full = decode(*encoded);
    ASSERT_TRUE(full.has_value()) << full.error().message;

    // Rect starting exactly on a tile boundary (x=128): the edge band
    // is where the legacy upsample needs the neighbour tile's chroma.
    RoiStats stats;
    auto roi = decode_roi_with_stats(*encoded, 128, 100, 100, 75, stats);
    ASSERT_TRUE(roi.has_value()) << roi.error().message;
    expect_images_equal(*roi, crop_image(*full, 128, 100, 100, 75));
    // The fallback path was taken (legacy 420), not the tile path:
    // every tile decoded, no halo.
    EXPECT_TRUE(stats.full_decode_fallback);
    EXPECT_EQ(stats.halo_tiles, 0u);
    auto groups = list_groups(*encoded);
    ASSERT_TRUE(groups.has_value());
    EXPECT_EQ(stats.tiles_decoded, static_cast<uint32_t>(groups->size()));
    uint64_t total = 0;
    for (const auto& g : *groups) total += g.tile_bytes;
    EXPECT_EQ(stats.tile_bytes_decoded, total);
    // The same image as V12/V13 takes the tile path: no fallback, no halo.
    EncoderConfig config_v12;
    config_v12.quality = 75.0f;
    config_v12.tile_size_log2 = 8;
    auto encoded_v12 = encode(make_sine_like(512, 384), config_v12);
    ASSERT_TRUE(encoded_v12.has_value()) << encoded_v12.error().message;
    RoiStats stats_v12;
    auto roi_v12 = decode_roi_with_stats(*encoded_v12, 128, 100, 100, 75, stats_v12);
    ASSERT_TRUE(roi_v12.has_value()) << roi_v12.error().message;
    EXPECT_EQ(stats_v12.halo_tiles, 0u);
    EXPECT_FALSE(stats_v12.full_decode_fallback);
}

// V13 tiles (tilted tables, SPEC v0.2.13) take the per-tile chroma
// path exactly like V12: the legacy detector must recognize the V13
// layout tag, or a fresh V13 file would take the full-decode fallback
// (pixels still right, ROI skip lost). Encode a smooth sine texture
// so tilt wins on at least one tile; assert a V13 tile exists, then
// ROI-decode and assert the tile path was taken.
TEST(GroupRoiTest, RoiV13TakesTilePath) {
    EncoderConfig config;
    config.quality = 75.0f;
    config.tile_size_log2 = 8;  // 256 px tiles -> 4x3 grid on 1024x768
    auto encoded = encode(make_sine_like(1024, 768), config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    // Prove at least one tile carries the V13 layout tag.
    auto parsed = parse_container(*encoded);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    uint32_t v13 = 0;
    for (const auto& chunk : parsed->tile_chunks) {
        TileHeader header;
        auto view = tile_payload_view(chunk, header);
        ASSERT_TRUE(view.has_value()) << view.error().message;
        const auto tag = peek_lossy_layout_tag(*view);
        if (tag && *tag == kLossyTileLayoutTagV13) ++v13;
    }
    ASSERT_GT(v13, 0u) << "no V13 tile in encode; tilt did not win";
    auto full = decode(*encoded);
    ASSERT_TRUE(full.has_value()) << full.error().message;
    RoiStats stats;
    auto roi = decode_roi_with_stats(*encoded, 256, 192, 512, 384, stats);
    ASSERT_TRUE(roi.has_value()) << roi.error().message;
    expect_images_equal(*roi, crop_image(*full, 256, 192, 512, 384));
    EXPECT_EQ(stats.halo_tiles, 0u);
    EXPECT_FALSE(stats.full_decode_fallback);
}

// Decoding the same ROI tiles WITHOUT the full decode gives
// different pixels on the legacy-420 file (edge band + interior
// clamp): that is why the fallback exists.
TEST(GroupRoiTest, RoiLegacy420TileOnlyDiffers) {
    EncoderConfig config;
    config.quality = 75.0f;
    config.tile_size_log2 = 6;  // 64 px tiles, legacy layout (see above)
    config.subsampling = Subsampling::YUV420;
    config.use_cclm = false;
    config.adaptive_chroma_subsampling = false;
    auto encoded = encode(make_sine_like(512, 384), config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto full = decode(*encoded);
    ASSERT_TRUE(full.has_value()) << full.error().message;

    // Decode the intersecting tiles only, no halo, through the
    // internal region decoder: tiles (2..3, 1..2) cover the rect
    // (128,100,100,75); the region is their bounding box
    // (128,64,128,128), so the ROI starts at (0,36) inside it.
    auto file = parse_container(*encoded);
    ASSERT_TRUE(file.has_value()) << file.error().message;
    // Build a filtered file holding only the intersecting tiles.
    WkFile filtered = *file;
    filtered.tile_chunks.clear();
    for (const auto& chunk : file->tile_chunks) {
        TileHeader header;
        auto view = tile_payload_view(chunk, header);
        ASSERT_TRUE(view.has_value());
        const uint32_t x0 = static_cast<uint32_t>(header.tile_x) * 64;
        const uint32_t y0 = static_cast<uint32_t>(header.tile_y) * 64;
        if (x0 < 228 && x0 + 64 > 128 && y0 < 175 && y0 + 64 > 100) {
            filtered.tile_chunks.push_back(chunk);
        }
    }
    ASSERT_EQ(filtered.tile_chunks.size(), 4u);
    auto region = decode_lossy_region(filtered, 0, filtered.tile_chunks.size(), 128, 64, 128, 128);
    ASSERT_TRUE(region.has_value()) << region.error().message;
    auto no_halo = crop_image(*region, 0, 36, 100, 75);
    EXPECT_NE(std::memcmp(no_halo.pixels().data(),
                          crop_image(*full, 128, 100, 100, 75).pixels().data(),
                          no_halo.pixels().size()),
              0)
        << "tile-only decode matches full decode: the fallback would be vestigial";
}

// Lossless palette (one tile holds the whole frame): ROI = full
// decode + crop, documented, no saving — but still pixel-identical.
// A 256x256 image at tile 256 is exactly one tile.
TEST(GroupRoiTest, RoiPaletteLossless) {
    EncoderConfig config;
    config.lossless = true;
    config.tile_size_log2 = 8;
    auto encoded = encode(make_two_colour(256, 256), config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto full = decode(*encoded);
    ASSERT_TRUE(full.has_value()) << full.error().message;
    auto groups = list_groups(*encoded);
    ASSERT_TRUE(groups.has_value());
    ASSERT_EQ(groups->size(), 1u);  // whole frame in one tile

    RoiStats stats;
    auto roi = decode_roi_with_stats(*encoded, 100, 100, 100, 100, stats);
    ASSERT_TRUE(roi.has_value()) << roi.error().message;
    expect_images_equal(*roi, crop_image(*full, 100, 100, 100, 100));
    EXPECT_EQ(stats.tiles_decoded, 1u);
}

TEST(GroupRoiTest, RoiNonAlignedRectAndDeterminism) {
    EncoderConfig config;
    config.quality = 75.0f;
    config.tile_size_log2 = 8;
    auto encoded = encode(make_photo_like(600, 400), config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto full = decode(*encoded);
    ASSERT_TRUE(full.has_value()) << full.error().message;

    auto a = decode_roi(*encoded, 37, 53, 200, 150);
    auto b = decode_roi(*encoded, 37, 53, 200, 150);
    ASSERT_TRUE(a.has_value()) << a.error().message;
    ASSERT_TRUE(b.has_value()) << b.error().message;
    expect_images_equal(*a, crop_image(*full, 37, 53, 200, 150));
    expect_images_equal(*a, *b);  // deterministic
}

TEST(GroupRoiTest, RoiOutOfRange) {
    EncoderConfig config;
    config.quality = 75.0f;
    config.tile_size_log2 = 8;
    auto encoded = encode(make_photo_like(600, 400), config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    EXPECT_FALSE(decode_roi(*encoded, 700, 0, 10, 10).has_value());
    EXPECT_FALSE(decode_roi(*encoded, 0, 0, 0, 10).has_value());
    EXPECT_FALSE(decode_roi(*encoded, 0, 0, 10, 0).has_value());
    // Partially outside clamps to the canvas instead of failing.
    auto clamped = decode_roi(*encoded, 500, 300, 200, 200);
    ASSERT_TRUE(clamped.has_value()) << clamped.error().message;
    EXPECT_EQ(clamped->width(), 100u);
    EXPECT_EQ(clamped->height(), 100u);
}

namespace {

AnimFrameInput frame(Image image, uint16_t delay_ms = 100, uint8_t blend_mode = 0,
                     uint8_t disposal = 0, uint16_t rect_x = 0, uint16_t rect_y = 0) {
    AnimFrameInput input;
    input.image = std::move(image);
    input.delay_ms = delay_ms;
    input.blend_mode = blend_mode;
    input.disposal = disposal;
    input.rect_x = rect_x;
    input.rect_y = rect_y;
    return input;
}

EncoderConfig anim_config(std::vector<AnimFrameInput> frames, bool lossless = false) {
    EncoderConfig config;
    config.lossless = lossless;
    config.tile_size_log2 = 6;  // 64 px tiles -> 2x2 grid on 128x128
    config.animation.frames = std::move(frames);
    config.animation.loop_count = 0;
    config.animation.background_rgba = 0x00000000u;
    return config;
}

}  // namespace

// Animation without references: ROI of frame 1 decodes only its own
// tiles and matches the composited frame crop.
TEST(GroupRoiTest, RoiAnimationNoRefr) {
    auto config = anim_config({frame(make_solid_rgb(128, 128, 200, 30, 30)),
                               frame(make_solid_rgb(128, 128, 30, 30, 200), 100, 1)});
    auto encoded = encode_animation(config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto full = decode_frame(*encoded, 1);
    ASSERT_TRUE(full.has_value()) << full.error().message;

    auto roi = decode_roi(*encoded, 32, 32, 64, 64, 1);
    ASSERT_TRUE(roi.has_value()) << roi.error().message;
    expect_images_equal(*roi, crop_image(*full, 32, 32, 64, 64));
}

// Animation with inter-frame references: frame 1 reuses frame 0's
// tiles, so its ROI must resolve references against the canvas.
TEST(GroupRoiTest, RoiAnimationRefr) {
    const Image red = make_solid_rgb(128, 128, 200, 30, 30);
    auto config = anim_config({frame(red), frame(red), frame(red)});
    auto encoded = encode_animation(config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto parsed = parse_container(*encoded);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    ASSERT_TRUE(parsed->refr.has_value());
    ASSERT_EQ(parsed->refr->frames[1].size(), 4u);  // frame 1 fully referenced

    auto full = decode_frame(*encoded, 1);
    ASSERT_TRUE(full.has_value()) << full.error().message;
    auto roi = decode_roi(*encoded, 32, 32, 64, 64, 1);
    ASSERT_TRUE(roi.has_value()) << roi.error().message;
    expect_images_equal(*roi, crop_image(*full, 32, 32, 64, 64));

    auto full2 = decode_frame(*encoded, 2);
    ASSERT_TRUE(full2.has_value()) << full2.error().message;
    auto roi2 = decode_roi(*encoded, 0, 0, 64, 64, 2);
    ASSERT_TRUE(roi2.has_value()) << roi2.error().message;
    expect_images_equal(*roi2, crop_image(*full2, 0, 0, 64, 64));

    // Referenced groups resolve against the canvas: frame 1's groups
    // are all references (tile_bytes 0) yet decode to the red tiles.
    auto groups = list_groups(*encoded, 1);
    ASSERT_TRUE(groups.has_value());
    ASSERT_EQ(groups->size(), 4u);
    for (const auto& g : *groups) {
        EXPECT_EQ(g.tile_bytes, 0u);
        auto tile = decode_group(*encoded, g.group_index, 1);
        ASSERT_TRUE(tile.has_value()) << tile.error().message;
        expect_images_equal(*tile, crop_image(*full, g.x, g.y, g.w, g.h));
    }
}

TEST(GroupRoiTest, DecodeGroupAnimationFrame) {
    auto config = anim_config({frame(make_solid_rgb(128, 128, 200, 30, 30)),
                               frame(make_solid_rgb(128, 128, 30, 30, 200), 100, 1)});
    auto encoded = encode_animation(config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto full = decode_frame(*encoded, 1);
    ASSERT_TRUE(full.has_value()) << full.error().message;

    auto groups = list_groups(*encoded, 1);
    ASSERT_TRUE(groups.has_value());
    ASSERT_EQ(groups->size(), 4u);
    for (const auto& g : *groups) {
        auto tile = decode_group(*encoded, g.group_index, 1);
        ASSERT_TRUE(tile.has_value()) << tile.error().message;
        expect_images_equal(*tile, crop_image(*full, g.x, g.y, g.w, g.h));
    }
}

// Semi-transparent OVER frame as an intermediate frame: ROI decode
// of a later frame must blend it over the running canvas exactly
// like the full decode. A plain copy would leave raw alpha-128
// pixels instead of the blended colour. Lossless isolates the blend
// logic from lossy tile error.
TEST(GroupRoiTest, RoiAnimationAlphaBlend) {
    auto config = anim_config(
        {frame(make_solid_rgba(128, 128, 30, 30, 200, 255)),
         frame(make_solid_rgba(64, 128, 200, 30, 30, 128), 100, 0, 0, 0, 0),
         frame(make_solid_rgba(64, 128, 30, 200, 30, 255), 100, 0, 0, 64, 0)},
        true);
    auto encoded = encode_animation(config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto full = decode_frame(*encoded, 2);
    ASSERT_TRUE(full.has_value()) << full.error().message;
    ASSERT_TRUE(full->has_alpha());

    auto roi = decode_roi(*encoded, 0, 0, 128, 128, 2);
    ASSERT_TRUE(roi.has_value()) << roi.error().message;
    expect_images_equal(*roi, *full);

    auto roi_left = decode_roi(*encoded, 0, 0, 64, 64, 2);
    ASSERT_TRUE(roi_left.has_value()) << roi_left.error().message;
    expect_images_equal(*roi_left, crop_image(*full, 0, 0, 64, 64));
}

// Legacy-420 animation: the ROI of a later frame takes the same
// full-decode fallback as a legacy still (the frame's tiles are
// pre-V11 layouts, so the region-scoped upsample clamp would break
// pixel-identity). Frame 1 is the vertical flip of frame 0, so its
// tiles are owned, not references.
TEST(GroupRoiTest, RoiAnimationLegacy420Fallback) {
    const Image photo = make_sine_like(128, 128);
    Image flipped(128, 128, BitDepth::Bits8, false);
    for (uint32_t y = 0; y < 128; ++y) {
        std::memcpy(flipped.row(y), photo.row(127 - y), 128 * 3);
    }
    auto config = anim_config({frame(photo), frame(flipped)});
    config.subsampling = Subsampling::YUV420;  // image-wide 420: legacy layout
    config.use_cclm = false;
    config.adaptive_chroma_subsampling = false;
    auto encoded = encode_animation(config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;

    auto full = decode_frame(*encoded, 1);
    ASSERT_TRUE(full.has_value()) << full.error().message;
    RoiStats stats;
    auto roi = decode_roi_with_stats(*encoded, 32, 32, 64, 64, stats, 1);
    ASSERT_TRUE(roi.has_value()) << roi.error().message;
    expect_images_equal(*roi, crop_image(*full, 32, 32, 64, 64));
    EXPECT_TRUE(stats.full_decode_fallback);
    EXPECT_EQ(stats.halo_tiles, 0u);
}

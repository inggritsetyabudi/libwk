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

// Fase 9 Slice 4.2 — encoder tile reuse (SPEC Section 4.5, canvas
// definition): a frame tile whose RECONSTRUCTED pixels are
// bit-identical to a canvas tile position becomes a REFR entry
// instead of an owned TILE chunk. Slice 4.3 wires the resolver into
// the public decode path, so pixel equality here is checked through
// decode_frame — the exact path a player uses — with
// animation_canvas_before as the cross-check oracle.
// #anim #refr #fase9

#include <gtest/gtest.h>

#include <array>
#include <cstring>
#include <vector>
#include <wk/wk.hpp>

#include "../src/core/common.h"
#include "../src/core/container.h"
#include "../src/core/decoder_internal.h"

using namespace wk;

namespace {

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

// A 128x128 image of four distinct 64x64 solid tiles in row-major
// order: (0,0)=a, (1,0)=b, (0,1)=c, (1,1)=d. Each tile is one
// 64px grid cell, so a tile's reuse is visible per quadrant.
Image make_quadrants(std::array<uint8_t, 3> a, std::array<uint8_t, 3> b,
                     std::array<uint8_t, 3> c, std::array<uint8_t, 3> d) {
    Image image(128, 128, BitDepth::Bits8, false);
    const std::array<std::array<uint8_t, 3>, 4> tiles = {a, b, c, d};
    for (uint32_t ty = 0; ty < 2; ++ty) {
        for (uint32_t tx = 0; tx < 2; ++tx) {
            const auto& col = tiles[ty * 2 + tx];
            for (uint32_t y = 0; y < 64; ++y) {
                uint8_t* row = image.row(ty * 64 + y);
                for (uint32_t x = 0; x < 64; ++x) {
                    row[(tx * 64 + x) * 3 + 0] = col[0];
                    row[(tx * 64 + x) * 3 + 1] = col[1];
                    row[(tx * 64 + x) * 3 + 2] = col[2];
                }
            }
        }
    }
    return image;
}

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

EncoderConfig anim_config(std::vector<AnimFrameInput> frames, bool lossless = false,
                          uint8_t tile_size_log2 = 6, bool disable_reuse = false,
                          float quality = 75.0f) {
    EncoderConfig config;
    config.lossless = lossless;
    config.quality = quality;
    config.tile_size_log2 = tile_size_log2;
    config.animation.frames = std::move(frames);
    config.animation.loop_count = 0;
    config.animation.background_rgba = 0x00000000u;
    config.animation.disable_interframe_reuse = disable_reuse;
    return config;
}

void expect_images_equal(const Image& got, const Image& want) {
    ASSERT_EQ(got.width(), want.width());
    ASSERT_EQ(got.height(), want.height());
    ASSERT_EQ(got.bit_depth(), want.bit_depth());
    ASSERT_EQ(got.has_alpha(), want.has_alpha());
    ASSERT_EQ(got.pixels().size(), want.pixels().size());
    EXPECT_EQ(std::memcmp(got.pixels().data(), want.pixels().data(), got.pixels().size()), 0);
}

// The decoder canvas before frame k of a parsed file: the exact
// canvas a REFR entry in frame k resolves against.
Image canvas_before(const WkFile& file, uint32_t k) {
    auto canvas = animation_canvas_before(file, k);
    EXPECT_TRUE(canvas.has_value()) << canvas.error().message;
    return *canvas;
}

std::array<uint8_t, 4> pixel_rgba(const Image& image, uint32_t x, uint32_t y) {
    const uint8_t* p = image.row(y) + static_cast<size_t>(x) * image.bytes_per_pixel();
    if (image.has_alpha()) return {p[0], p[1], p[2], p[3]};
    return {p[0], p[1], p[2], 255};
}

}  // namespace

TEST(AnimationEncoderReuseTest, StaticLosslessFrameFullyReused) {
    auto red = make_solid_rgba(128, 128, 200, 30, 30, 255);
    auto config = anim_config({frame(red), frame(red), frame(red)}, true);
    auto encoded = encode_animation(config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;

    auto parsed = parse_container(*encoded);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    EXPECT_TRUE(parsed->header.has_interframe_ref());
    ASSERT_TRUE(parsed->refr.has_value());
    ASSERT_EQ(parsed->refr->frames.size(), 3u);
    EXPECT_TRUE(parsed->refr->frames[0].empty());
    ASSERT_EQ(parsed->refr->frames[1].size(), 4u);
    ASSERT_EQ(parsed->refr->frames[2].size(), 4u);
    // Frame 1 and 2 own zero chunks: only frame 0's 4 tiles exist.
    EXPECT_EQ(parsed->tile_chunks.size(), 4u);
    EXPECT_EQ(parsed->animation->frames[1].tile_offset, 4u);
    EXPECT_EQ(parsed->animation->frames[2].tile_offset, 4u);
    // The canvas after the all-reference frames is still the frame 0 image.
    expect_images_equal(canvas_before(*parsed, 1), red);
    expect_images_equal(canvas_before(*parsed, 2), red);
    expect_images_equal(canvas_before(*parsed, 3), red);
}

TEST(AnimationEncoderReuseTest, StaticLossyFramePixelIdenticalToV1) {
    auto red = make_solid_rgb(128, 128, 200, 30, 30);
    auto reuse = encode_animation(anim_config({frame(red), frame(red), frame(red)}));
    ASSERT_TRUE(reuse.has_value()) << reuse.error().message;
    auto v1 = encode_animation(
        anim_config({frame(red), frame(red), frame(red)}, false, 6, true));
    ASSERT_TRUE(v1.has_value()) << v1.error().message;
    EXPECT_LT(reuse->size(), v1->size());

    auto parsed_reuse = parse_container(*reuse);
    ASSERT_TRUE(parsed_reuse.has_value()) << parsed_reuse.error().message;
    auto parsed_v1 = parse_container(*v1);
    ASSERT_TRUE(parsed_v1.has_value()) << parsed_v1.error().message;
    EXPECT_FALSE(parsed_v1->refr.has_value());
    EXPECT_FALSE(parsed_v1->header.has_interframe_ref());
    // Bit-exact quality: the reuse canvas is pixel-identical to the
    // v1 canvas after every frame (the lossy gate's dPSNR = 0.00).
    for (uint32_t k = 1; k <= 3; ++k) {
        expect_images_equal(canvas_before(*parsed_reuse, k), canvas_before(*parsed_v1, k));
    }
}

TEST(AnimationEncoderReuseTest, OverBlendAlphaReuse) {
    // Frame 1 is semi-transparent blue OVER opaque red; frame 2 is
    // the blended canvas itself, so it must fully reuse.
    auto red = make_solid_rgba(128, 128, 200, 30, 30, 255);
    auto blue_half = make_solid_rgba(128, 128, 30, 30, 200, 128);
    auto two = encode_animation(
        anim_config({frame(red), frame(blue_half, 100, 0)}, true));
    ASSERT_TRUE(two.has_value()) << two.error().message;
    auto parsed_two = parse_container(*two);
    ASSERT_TRUE(parsed_two.has_value()) << parsed_two.error().message;
    Image blended = canvas_before(*parsed_two, 2);

    auto three = encode_animation(
        anim_config({frame(red), frame(blue_half, 100, 0), frame(blended)}, true));
    ASSERT_TRUE(three.has_value()) << three.error().message;
    auto parsed = parse_container(*three);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    ASSERT_TRUE(parsed->refr.has_value());
    ASSERT_EQ(parsed->refr->frames[2].size(), 4u);
    EXPECT_EQ(parsed->tile_chunks.size(), 8u);  // frame 0 + frame 1 only
    expect_images_equal(canvas_before(*parsed, 3), blended);
}

TEST(AnimationEncoderReuseTest, SourceBlendReuse) {
    auto red = make_solid_rgba(128, 128, 200, 30, 30, 255);
    auto blue = make_solid_rgba(128, 128, 30, 30, 200, 255);
    auto config = anim_config({frame(red), frame(blue, 100, 1), frame(blue, 100, 1)}, true);
    auto encoded = encode_animation(config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto parsed = parse_container(*encoded);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    ASSERT_TRUE(parsed->refr.has_value());
    // Frame 1 (SOURCE blue) is new content, frame 2 reuses it fully.
    EXPECT_TRUE(parsed->refr->frames[1].empty());
    ASSERT_EQ(parsed->refr->frames[2].size(), 4u);
    expect_images_equal(canvas_before(*parsed, 3), blue);
}

TEST(AnimationEncoderReuseTest, RestoreBgDisposalBlocksReuse) {
    // Frame 0: top red, bottom-left blue, bottom-right yellow (the
    // two bottom tiles are DIFFERENT, so the disposed tile has no
    // identical twin to cross-reuse from). Frame 1: a green 64x64
    // sub-rect at tile (1,1) with disposal restore-bg. Frame 2 is
    // frame 0 again — but the canvas tile (1,1) was reset to
    // background, so only 3 of its 4 tiles reuse.
    Image top_bottom(128, 128, BitDepth::Bits8, true);
    for (uint32_t y = 0; y < 128; ++y) {
        uint8_t* row = top_bottom.row(y);
        for (uint32_t x = 0; x < 128; ++x) {
            const bool top = y < 64;
            const bool left = x < 64;
            row[x * 4 + 0] = top ? 200 : (left ? 30 : 200);
            row[x * 4 + 1] = top ? 30 : (left ? 30 : 200);
            row[x * 4 + 2] = top ? 30 : (left ? 200 : 30);
            row[x * 4 + 3] = 255;
        }
    }
    auto green_box = make_solid_rgba(64, 64, 30, 200, 30, 255);
    auto config = anim_config({frame(top_bottom),
                               frame(green_box, 100, 0, 1, 64, 64),
                               frame(top_bottom)},
                              true);
    auto encoded = encode_animation(config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto parsed = parse_container(*encoded);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    ASSERT_TRUE(parsed->refr.has_value());
    // Frame 1's own tile is new (green vs blue canvas), frame 2
    // reuses everything except the disposed tile (1,1).
    EXPECT_TRUE(parsed->refr->frames[1].empty());
    ASSERT_EQ(parsed->refr->frames[2].size(), 3u);
    EXPECT_EQ(parsed->refr->frames[2][0].tile_index, 0u);
    EXPECT_EQ(parsed->refr->frames[2][1].tile_index, 1u);
    EXPECT_EQ(parsed->refr->frames[2][2].tile_index, 2u);
    // The canvas before frame 2 really is background at (1,1).
    Image before2 = canvas_before(*parsed, 2);
    EXPECT_EQ(pixel_rgba(before2, 96, 96), (std::array<uint8_t, 4>{0, 0, 0, 0}));
    EXPECT_EQ(pixel_rgba(before2, 32, 32), (std::array<uint8_t, 4>{200, 30, 30, 255}));
}

TEST(AnimationEncoderReuseTest, CrossPositionPanReuse) {
    // Frame 1 swaps the left and right tile columns: every tile
    // reuses from a DIFFERENT canvas position.
    const std::array<uint8_t, 3> a{200, 30, 30};
    const std::array<uint8_t, 3> b{30, 200, 30};
    const std::array<uint8_t, 3> c{30, 30, 200};
    const std::array<uint8_t, 3> d{200, 200, 30};
    auto config = anim_config({frame(make_quadrants(a, b, c, d)),
                               frame(make_quadrants(b, a, d, c))},
                              true);
    auto encoded = encode_animation(config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto parsed = parse_container(*encoded);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    ASSERT_TRUE(parsed->refr.has_value());
    ASSERT_EQ(parsed->refr->frames[1].size(), 4u);
    EXPECT_EQ(parsed->tile_chunks.size(), 4u);  // frame 0 only
    const auto& refs = parsed->refr->frames[1];
    EXPECT_EQ(refs[0].tile_index, 0u);
    EXPECT_EQ(refs[0].src_tx, 1u);
    EXPECT_EQ(refs[0].src_ty, 0u);
    EXPECT_EQ(refs[1].tile_index, 1u);
    EXPECT_EQ(refs[1].src_tx, 0u);
    EXPECT_EQ(refs[1].src_ty, 0u);
    EXPECT_EQ(refs[2].tile_index, 2u);
    EXPECT_EQ(refs[2].src_tx, 1u);
    EXPECT_EQ(refs[2].src_ty, 1u);
    EXPECT_EQ(refs[3].tile_index, 3u);
    EXPECT_EQ(refs[3].src_tx, 0u);
    EXPECT_EQ(refs[3].src_ty, 1u);
}

TEST(AnimationEncoderReuseTest, NoReuseFileIdenticalToV1) {
    // Two fully different frames: nothing reuses, so the reuse file
    // must be byte-identical to the v1 file (no REFR chunk, no flag).
    auto red = make_solid_rgb(128, 128, 200, 30, 30);
    auto blue = make_solid_rgb(128, 128, 30, 30, 200);
    auto reuse = encode_animation(anim_config({frame(red), frame(blue)}));
    ASSERT_TRUE(reuse.has_value()) << reuse.error().message;
    auto v1 = encode_animation(anim_config({frame(red), frame(blue)}, false, 6, true));
    ASSERT_TRUE(v1.has_value()) << v1.error().message;
    EXPECT_EQ(reuse->size(), v1->size());
    EXPECT_EQ(std::memcmp(reuse->data(), v1->data(), reuse->size()), 0);
    auto parsed = parse_container(*reuse);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    EXPECT_FALSE(parsed->refr.has_value());
    EXPECT_FALSE(parsed->header.has_interframe_ref());
}

TEST(AnimationEncoderReuseTest, LosslessSingleTileGuardKeepsTwoOwned) {
    // Frame 1 differs from frame 0 only in tile (0,0): naive reuse
    // would leave exactly one owned tile at canvas (0,0) plus refs,
    // which validation rejects (SPEC Section 4.4) — the encoder must
    // drop one reference instead, keeping two tiles owned.
    const std::array<uint8_t, 3> a{200, 30, 30};
    const std::array<uint8_t, 3> b{30, 200, 30};
    const std::array<uint8_t, 3> c{30, 30, 200};
    const std::array<uint8_t, 3> d{200, 200, 30};
    const std::array<uint8_t, 3> e{200, 30, 200};
    auto config = anim_config({frame(make_quadrants(a, b, c, d)),
                               frame(make_quadrants(e, b, c, d))},
                              true);
    auto encoded = encode_animation(config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto parsed = parse_container(*encoded);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    ASSERT_TRUE(parsed->refr.has_value());
    // Two references (tiles 2,3); tiles 0 and 1 stay owned.
    ASSERT_EQ(parsed->refr->frames[1].size(), 2u);
    EXPECT_EQ(parsed->refr->frames[1][0].tile_index, 2u);
    EXPECT_EQ(parsed->refr->frames[1][1].tile_index, 3u);
    EXPECT_EQ(parsed->tile_chunks.size(), 6u);
}

TEST(AnimationEncoderReuseTest, SubRectLosslessFrameReuse) {
    // Frame 1 is a 64x64 sub-rect at (64,0) whose content is frame
    // 0's tile (1,0): one reference, zero owned chunks.
    const std::array<uint8_t, 3> a{200, 30, 30};
    const std::array<uint8_t, 3> b{30, 200, 30};
    const std::array<uint8_t, 3> c{30, 30, 200};
    const std::array<uint8_t, 3> d{200, 200, 30};
    auto config = anim_config({frame(make_quadrants(a, b, c, d)),
                               frame(make_solid_rgb(64, 64, 30, 200, 30), 100, 0, 0, 64, 0)},
                              true);
    auto encoded = encode_animation(config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto parsed = parse_container(*encoded);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    ASSERT_TRUE(parsed->refr.has_value());
    ASSERT_EQ(parsed->refr->frames[1].size(), 1u);
    EXPECT_EQ(parsed->refr->frames[1][0].tile_index, 0u);
    EXPECT_EQ(parsed->refr->frames[1][0].src_tx, 1u);
    EXPECT_EQ(parsed->refr->frames[1][0].src_ty, 0u);
    EXPECT_EQ(parsed->tile_chunks.size(), 4u);  // frame 0 only
    // The resolved frame 1 is exactly the green tile.
    Image resolved = canvas_before(*parsed, 2);
    EXPECT_EQ(pixel_rgba(resolved, 96, 32), (std::array<uint8_t, 4>{30, 200, 30, 255}));
}

TEST(AnimationEncoderReuseTest, ReuseChainAcrossFrames) {
    // Frame 1 changes only tile (1,1) to E; frame 2 is frame 0 again.
    // The canvas before frame 2 carries E at (1,1), so frame 2 reuses
    // tiles 0,1,2 and owns tile 3 — reuse through a frame that itself
    // used references.
    const std::array<uint8_t, 3> a{200, 30, 30};
    const std::array<uint8_t, 3> b{30, 200, 30};
    const std::array<uint8_t, 3> c{30, 30, 200};
    const std::array<uint8_t, 3> d{200, 200, 30};
    const std::array<uint8_t, 3> e{200, 30, 200};
    auto config = anim_config({frame(make_quadrants(a, b, c, d)),
                               frame(make_quadrants(a, b, c, e)),
                               frame(make_quadrants(a, b, c, d))},
                              true);
    auto encoded = encode_animation(config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto parsed = parse_container(*encoded);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    ASSERT_TRUE(parsed->refr.has_value());
    ASSERT_EQ(parsed->refr->frames[1].size(), 3u);
    ASSERT_EQ(parsed->refr->frames[2].size(), 3u);
    EXPECT_EQ(parsed->refr->frames[2][2].tile_index, 2u);
    EXPECT_EQ(parsed->tile_chunks.size(), 6u);  // 4 + 1 + 1
    Image before2 = canvas_before(*parsed, 2);
    EXPECT_EQ(pixel_rgba(before2, 96, 96), (std::array<uint8_t, 4>{200, 30, 200, 255}));
    expect_images_equal(canvas_before(*parsed, 3), make_quadrants(a, b, c, d));
}

TEST(AnimationEncoderReuseTest, TileSizeAutoPicksSmaller) {
    // A 512x512 animation with real per-block cost (deterministic
    // noise: a solid colour would make blocks nearly free and the
    // per-tile overhead would dominate instead) where only a 64x64
    // corner changes: at 256 the changed frame owns one 256px tile,
    // at 1024 one 512px tile, so auto must pick 256 and match the
    // explicit-256 file exactly.
    auto make_noisy = [](uint32_t seed) {
        Image image(512, 512, BitDepth::Bits8, false);
        for (uint32_t y = 0; y < 512; ++y) {
            uint8_t* row = image.row(y);
            for (uint32_t x = 0; x < 512; ++x) {
                uint32_t s = (x * 2654435761u) ^ (y * 40503u) ^ seed;
                s = s * 1664525u + 1013904223u;
                row[x * 3 + 0] = static_cast<uint8_t>(s >> 24);
                row[x * 3 + 1] = static_cast<uint8_t>(s >> 16);
                row[x * 3 + 2] = static_cast<uint8_t>(s >> 8);
            }
        }
        return image;
    };
    Image base = make_noisy(12345u);
    Image changed = make_noisy(12345u);
    for (uint32_t y = 0; y < 64; ++y) {
        uint8_t* row = changed.row(y);
        for (uint32_t x = 0; x < 64; ++x) {
            row[x * 3 + 0] = 255 - row[x * 3 + 0];
            row[x * 3 + 1] = 255 - row[x * 3 + 1];
            row[x * 3 + 2] = 255 - row[x * 3 + 2];
        }
    }
    EncoderConfig auto_config;
    auto_config.tile_size_log2 = 0;
    auto_config.animation.frames = {frame(base), frame(changed)};
    auto_config.animation.background_rgba = 0x00000000u;
    auto encoded_auto = encode_animation(auto_config);
    ASSERT_TRUE(encoded_auto.has_value()) << encoded_auto.error().message;

    auto config256 = auto_config;
    config256.tile_size_log2 = 8;
    auto encoded256 = encode_animation(config256);
    ASSERT_TRUE(encoded256.has_value()) << encoded256.error().message;

    auto config1024 = auto_config;
    config1024.tile_size_log2 = 10;
    auto encoded1024 = encode_animation(config1024);
    ASSERT_TRUE(encoded1024.has_value()) << encoded1024.error().message;

    EXPECT_LT(encoded256->size(), encoded1024->size());
    EXPECT_EQ(encoded_auto->size(), encoded256->size());
    EXPECT_EQ(std::memcmp(encoded_auto->data(), encoded256->data(), encoded_auto->size()), 0);
    auto parsed = parse_container(*encoded_auto);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    EXPECT_EQ(parsed->header.tile_size_log2, 8u);
}

TEST(AnimationEncoderReuseTest, RefrFrameDecodesViaPublicApi) {
    // Slice 4.3: the 4.1 guard is gone — decode_frame resolves a
    // referenced frame from the canvas instead of refusing it.
    auto red = make_solid_rgba(128, 128, 200, 30, 30, 255);
    auto config = anim_config({frame(red), frame(red)}, true);
    auto encoded = encode_animation(config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto frame0 = decode_frame(*encoded, 0);
    ASSERT_TRUE(frame0.has_value()) << frame0.error().message;
    expect_images_equal(*frame0, red);
    auto frame1 = decode_frame(*encoded, 1);
    ASSERT_TRUE(frame1.has_value()) << frame1.error().message;
    expect_images_equal(*frame1, red);
}

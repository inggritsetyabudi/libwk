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

// Fase 9 Slice 4.3 — decoder tile reuse (SPEC Section 4.5, canvas
// definition). The 4.2 encoder writes REFR entries; here the PUBLIC
// decode path (decode_frame / decode_frame_pixels) resolves them
// from the canvas. Every test encodes with the 4.2 encoder and
// decodes through the public API — no animation_canvas_before
// shortcut — so a wiring mistake (guard left in, resolve not
// connected, disposal order wrong) fails here even when the encoder
// simulation is right. Expected canvases are absolute images or
// v1-baseline decodes of the same frames, never the reuse file's
// own simulation. #anim #refr #fase9

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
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
// order: (0,0)=a, (1,0)=b, (0,1)=c, (1,1)=d.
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

std::array<uint8_t, 4> pixel_rgba(const Image& image, uint32_t x, uint32_t y) {
    const uint8_t* p = image.row(y) + static_cast<size_t>(x) * image.bytes_per_pixel();
    if (image.has_alpha()) return {p[0], p[1], p[2], p[3]};
    return {p[0], p[1], p[2], 255};
}

// Decode every frame of an encoded animation through the public API
// and compare against the same frames decoded from a v1 baseline
// (reuse disabled, same tile size): bit-exact quality means the
// reuse file must decode to the identical canvases.
void expect_decodes_match_v1(const std::vector<uint8_t>& reuse,
                             const std::vector<uint8_t>& v1, uint32_t frames) {
    for (uint32_t k = 0; k < frames; ++k) {
        auto got = decode_frame(reuse, k);
        ASSERT_TRUE(got.has_value()) << "reuse frame " << k << ": " << got.error().message;
        auto want = decode_frame(v1, k);
        ASSERT_TRUE(want.has_value()) << "v1 frame " << k << ": " << want.error().message;
        expect_images_equal(*got, *want);
    }
}

// Walk the container chunks and return the file offset of the REFR
// chunk's payload (count field). -1 when the file carries no REFR.
int64_t find_refr_payload(const std::vector<uint8_t>& data) {
    if (data.size() < 7 || std::memcmp(data.data(), "WKIMG", 5) != 0) return -1;
    size_t off = 7;
    while (off + 9 <= data.size()) {
        const uint32_t size = static_cast<uint32_t>(data[off + 5]) |
                              (static_cast<uint32_t>(data[off + 6]) << 8) |
                              (static_cast<uint32_t>(data[off + 7]) << 16) |
                              (static_cast<uint32_t>(data[off + 8]) << 24);
        if (std::memcmp(data.data() + off, "REFR", 4) == 0) {
            return static_cast<int64_t>(off + 9);
        }
        off += 9 + size;
    }
    return -1;
}

}  // namespace

TEST(AnimationDecoderReuseTest, StaticLosslessFramesDecode) {
    // Frames 1-2 own zero chunks (fully reused); the public decode
    // must still return the solid frame for every index.
    auto red = make_solid_rgba(128, 128, 200, 30, 30, 255);
    auto config = anim_config({frame(red), frame(red), frame(red)}, true);
    auto encoded = encode_animation(config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    for (uint32_t k = 0; k < 3; ++k) {
        auto decoded = decode_frame(*encoded, k);
        ASSERT_TRUE(decoded.has_value()) << "frame " << k << ": " << decoded.error().message;
        expect_images_equal(*decoded, red);
    }
}

TEST(AnimationDecoderReuseTest, StaticLossyFramesMatchV1) {
    auto red = make_solid_rgb(128, 128, 200, 30, 30);
    auto reuse = encode_animation(anim_config({frame(red), frame(red), frame(red)}));
    ASSERT_TRUE(reuse.has_value()) << reuse.error().message;
    auto v1 = encode_animation(
        anim_config({frame(red), frame(red), frame(red)}, false, 6, true));
    ASSERT_TRUE(v1.has_value()) << v1.error().message;
    expect_decodes_match_v1(*reuse, *v1, 3);
}

TEST(AnimationDecoderReuseTest, OverBlendAlphaFrameDecodes) {
    // Frame 1 is semi-transparent blue OVER opaque red; frame 2 is
    // the blended canvas itself and fully reuses. The reuse file's
    // frame 2 must equal the 2-frame file's frame 1, whose tiles are
    // all owned (no reuse involved in that decode).
    auto red = make_solid_rgba(128, 128, 200, 30, 30, 255);
    auto blue_half = make_solid_rgba(128, 128, 30, 30, 200, 128);
    auto two = encode_animation(
        anim_config({frame(red), frame(blue_half, 100, 0)}, true));
    ASSERT_TRUE(two.has_value()) << two.error().message;
    auto frame1 = decode_frame(*two, 1);
    ASSERT_TRUE(frame1.has_value()) << frame1.error().message;

    auto three = encode_animation(
        anim_config({frame(red), frame(blue_half, 100, 0), frame(*frame1)}, true));
    ASSERT_TRUE(three.has_value()) << three.error().message;
    auto frame2 = decode_frame(*three, 2);
    ASSERT_TRUE(frame2.has_value()) << frame2.error().message;
    expect_images_equal(*frame2, *frame1);
}

TEST(AnimationDecoderReuseTest, SourceBlendFrameDecodes) {
    auto red = make_solid_rgba(128, 128, 200, 30, 30, 255);
    auto blue = make_solid_rgba(128, 128, 30, 30, 200, 255);
    auto config = anim_config({frame(red), frame(blue, 100, 1), frame(blue, 100, 1)}, true);
    auto encoded = encode_animation(config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    // Frame 1 (SOURCE blue) is new content; frame 2 reuses it fully.
    auto decoded1 = decode_frame(*encoded, 1);
    ASSERT_TRUE(decoded1.has_value()) << decoded1.error().message;
    expect_images_equal(*decoded1, blue);
    auto decoded2 = decode_frame(*encoded, 2);
    ASSERT_TRUE(decoded2.has_value()) << decoded2.error().message;
    expect_images_equal(*decoded2, blue);
}

TEST(AnimationDecoderReuseTest, RestoreBgDisposalFrameDecodes) {
    // Frame 0: top red, bottom-left blue, bottom-right yellow. Frame
    // 1: green 64x64 sub-rect at tile (1,1) with disposal restore-bg.
    // Frame 2 is frame 0 again — the canvas tile (1,1) was reset to
    // background, so that tile is owned again; the rest reuses.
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
    auto decoded1 = decode_frame(*encoded, 1);
    ASSERT_TRUE(decoded1.has_value()) << decoded1.error().message;
    EXPECT_EQ(pixel_rgba(*decoded1, 96, 96), (std::array<uint8_t, 4>{30, 200, 30, 255}));
    EXPECT_EQ(pixel_rgba(*decoded1, 32, 32), (std::array<uint8_t, 4>{200, 30, 30, 255}));
    auto decoded2 = decode_frame(*encoded, 2);
    ASSERT_TRUE(decoded2.has_value()) << decoded2.error().message;
    expect_images_equal(*decoded2, top_bottom);
}

TEST(AnimationDecoderReuseTest, CrossPositionPanFrameDecodes) {
    // Frame 1 swaps the left and right tile columns: every tile
    // reuses from a DIFFERENT canvas position.
    const std::array<uint8_t, 3> a{200, 30, 30};
    const std::array<uint8_t, 3> b{30, 200, 30};
    const std::array<uint8_t, 3> c{30, 30, 200};
    const std::array<uint8_t, 3> d{200, 200, 30};
    auto swapped = make_quadrants(b, a, d, c);
    auto config = anim_config({frame(make_quadrants(a, b, c, d)), frame(swapped)}, true);
    auto encoded = encode_animation(config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto decoded = decode_frame(*encoded, 1);
    ASSERT_TRUE(decoded.has_value()) << decoded.error().message;
    expect_images_equal(*decoded, swapped);
}

TEST(AnimationDecoderReuseTest, SubRectFrameDecodes) {
    // Frame 1 is a 64x64 sub-rect at (64,0) whose content is frame
    // 0's tile (1,0): one reference, zero owned chunks. The canvas
    // after frame 1 is frame 0 unchanged (green over green).
    const std::array<uint8_t, 3> a{200, 30, 30};
    const std::array<uint8_t, 3> b{30, 200, 30};
    const std::array<uint8_t, 3> c{30, 30, 200};
    const std::array<uint8_t, 3> d{200, 200, 30};
    auto first = make_quadrants(a, b, c, d);
    auto config = anim_config({frame(first),
                               frame(make_solid_rgb(64, 64, 30, 200, 30), 100, 0, 0, 64, 0)},
                              true);
    auto encoded = encode_animation(config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto decoded = decode_frame(*encoded, 1);
    ASSERT_TRUE(decoded.has_value()) << decoded.error().message;
    expect_images_equal(*decoded, first);
    // The frame's own pixels (rect-sized) resolve to the green tile.
    auto parsed = parse_container(*encoded);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    auto own = decode_frame_pixels(*parsed, 1);
    ASSERT_TRUE(own.has_value()) << own.error().message;
    expect_images_equal(*own, make_solid_rgb(64, 64, 30, 200, 30));
}

TEST(AnimationDecoderReuseTest, ReuseChainFrameDecodes) {
    // Frame 1 changes only tile (1,1) to E; frame 2 is frame 0
    // again, reusing through a frame that itself used references.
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
    auto decoded1 = decode_frame(*encoded, 1);
    ASSERT_TRUE(decoded1.has_value()) << decoded1.error().message;
    expect_images_equal(*decoded1, make_quadrants(a, b, c, e));
    auto decoded2 = decode_frame(*encoded, 2);
    ASSERT_TRUE(decoded2.has_value()) << decoded2.error().message;
    expect_images_equal(*decoded2, make_quadrants(a, b, c, d));
}

TEST(AnimationDecoderReuseTest, LosslessSingleTileSubRectAtOriginRejected) {
    // A lossless 64x64 sub-rect at (0,0) is a single ORDINARY tile
    // at (0,0) — indistinguishable on disk from a whole-frame
    // payload. The encoder refuses to write it (SPEC Section 4.4
    // trap), which is what makes the decoder's single-tile rule
    // sound: a 1-tile run at (0,0) with no refs and a full-canvas
    // rect is always a whole-frame payload. This pins that
    // guarantee at the API level.
    const std::array<uint8_t, 3> a{200, 30, 30};
    const std::array<uint8_t, 3> b{30, 200, 30};
    const std::array<uint8_t, 3> c{30, 30, 200};
    const std::array<uint8_t, 3> d{200, 200, 30};
    auto first = make_quadrants(a, b, c, d);
    auto config = anim_config({frame(first),
                               frame(make_solid_rgb(64, 64, 30, 200, 30), 100, 0, 0, 0, 0)},
                              true);
    auto encoded = encode_animation(config);
    ASSERT_FALSE(encoded.has_value());
    EXPECT_NE(encoded.error().message.find("would be read as the whole frame"),
              std::string::npos);
}

TEST(AnimationDecoderReuseTest, DecodeFramePixelsResolvesRefs) {
    // decode_frame_pixels on a referenced frame returns the frame's
    // own (rect-sized) pixels with references resolved from the
    // canvas — not the guard error, and not zeros at ref positions.
    auto red = make_solid_rgba(128, 128, 200, 30, 30, 255);
    auto config = anim_config({frame(red), frame(red)}, true);
    auto encoded = encode_animation(config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto parsed = parse_container(*encoded);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    auto own0 = decode_frame_pixels(*parsed, 0);
    ASSERT_TRUE(own0.has_value()) << own0.error().message;
    expect_images_equal(*own0, red);
    auto own1 = decode_frame_pixels(*parsed, 1);
    ASSERT_TRUE(own1.has_value()) << own1.error().message;
    expect_images_equal(*own1, red);
}

TEST(AnimationDecoderReuseTest, MalformedRefrDecodeRejected) {
    // A REFR entry pointing outside the canvas grid must fail the
    // public decode (validation rule 1) — never decode as pixels.
    auto red = make_solid_rgba(128, 128, 200, 30, 30, 255);
    auto config = anim_config({frame(red), frame(red)}, true);
    auto encoded = encode_animation(config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    int64_t refr = find_refr_payload(*encoded);
    ASSERT_GE(refr, 0);
    // First entry: count u16, then (tile_index, src_tx, src_ty).
    // Corrupt src_tx to 99 (grid is 2x2).
    std::vector<uint8_t> corrupted = *encoded;
    corrupted[static_cast<size_t>(refr) + 4] = 99;
    corrupted[static_cast<size_t>(refr) + 5] = 0;
    auto decoded = decode_frame(corrupted, 1);
    ASSERT_FALSE(decoded.has_value());
}

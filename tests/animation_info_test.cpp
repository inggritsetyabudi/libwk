// Copyright 2026 Inggrit Setya Budi
// SPDX-License-Identifier: Apache-2.0
//
// Fase 9 Slice 5 — get_animation_info: the animation timing the
// viewer needs for playback (per-frame delay_ms, loop_count,
// background_rgba), read back from a real encoded file. Still files
// have no animation info; truncated input must fail, not crash.
// #anim #wkview
#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include <wk/wk.hpp>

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

AnimFrameInput frame(Image image, uint16_t delay_ms = 100) {
    AnimFrameInput input;
    input.image = std::move(image);
    input.delay_ms = delay_ms;
    return input;
}

std::vector<uint8_t> encode_three_frame_animation() {
    EncoderConfig config;
    config.lossless = true;
    config.tile_size_log2 = 6;
    config.animation.frames = {frame(make_solid_rgb(64, 64, 200, 30, 30), 120),
                               frame(make_solid_rgb(64, 64, 30, 200, 30), 50),
                               frame(make_solid_rgb(64, 64, 30, 30, 200), 200)};
    config.animation.loop_count = 3;
    config.animation.background_rgba = 0x11223344u;
    auto encoded = encode_animation(config);
    EXPECT_TRUE(encoded.has_value()) << encoded.error().message;
    return encoded.value_or(std::vector<uint8_t>{});
}

}  // namespace

TEST(AnimationInfoTest, ReadsDelaysLoopAndBackgroundBack) {
    const auto bytes = encode_three_frame_animation();
    ASSERT_FALSE(bytes.empty());

    auto info = get_animation_info(bytes);
    ASSERT_TRUE(info.has_value()) << info.error().message;
    EXPECT_EQ(info->loop_count, 3u);
    EXPECT_EQ(info->background_rgba, 0x11223344u);
    ASSERT_EQ(info->frame_delays_ms.size(), 3u);
    EXPECT_EQ(info->frame_delays_ms[0], 120u);
    EXPECT_EQ(info->frame_delays_ms[1], 50u);
    EXPECT_EQ(info->frame_delays_ms[2], 200u);

    // The delay list agrees with the frame count get_info reports.
    auto header = get_info(bytes);
    ASSERT_TRUE(header.has_value());
    EXPECT_EQ(header->frame_count, info->frame_delays_ms.size());
    EXPECT_TRUE(header->is_animated);
}

TEST(AnimationInfoTest, LoopZeroMeansInfinite) {
    EncoderConfig config;
    config.lossless = true;
    config.tile_size_log2 = 6;
    config.animation.frames = {frame(make_solid_rgb(64, 64, 200, 30, 30), 100),
                               frame(make_solid_rgb(64, 64, 30, 30, 200), 100)};
    config.animation.loop_count = 0;
    auto encoded = encode_animation(config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;

    auto info = get_animation_info(*encoded);
    ASSERT_TRUE(info.has_value()) << info.error().message;
    EXPECT_EQ(info->loop_count, 0u);
    ASSERT_EQ(info->frame_delays_ms.size(), 2u);
}

TEST(AnimationInfoTest, StillFileHasNoAnimationInfo) {
    EncoderConfig config;
    config.lossless = true;
    auto encoded = encode(make_solid_rgb(64, 64, 200, 30, 30), config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;

    auto info = get_animation_info(*encoded);
    ASSERT_FALSE(info.has_value());
    EXPECT_EQ(info.error().code, ErrorCode::InvalidParameter);
}

TEST(AnimationInfoTest, TruncatedInputFailsWithoutCrash) {
    const auto bytes = encode_three_frame_animation();
    ASSERT_FALSE(bytes.empty());

    // Only the file header + start of FHDR: no ANIM chunk to read.
    auto short_info = get_animation_info(std::span<const uint8_t>(bytes.data(), 20));
    EXPECT_FALSE(short_info.has_value());

    // Empty input.
    auto empty_info = get_animation_info(std::span<const uint8_t>{});
    EXPECT_FALSE(empty_info.has_value());
}

TEST(AnimationInfoTest, GarbageInputFailsWithoutCrash) {
    const std::vector<uint8_t> garbage = {'W', 'K', 'I', 'M', 'G', 0x01, 0x00, 0x00,
                                          0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    auto info = get_animation_info(garbage);
    EXPECT_FALSE(info.has_value());
}

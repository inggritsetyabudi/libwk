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

// Fase 10 Slice 1 (G1) — format + validation for the GRUP chunk
// (design tools/fase10_slice1_design_2026-11-29.md Bagian 2.2/5.1/5.3,
// sub-slice 1a): one required GRUP chunk after REFR (when present)
// and before the first TILE, uniform groups of group_tiles_x by
// group_tiles_y tiles, FHDR bit 9 HAS_GROUPS as a marker. No API
// change in this slice: list_groups keeps its G0 contract (group =
// tile) and the encoder writes 1x1 groups, so the declared groups
// and the API agree on every file the encoder writes; honouring
// non-1x1 declared groups in list_groups is a named follow-up.
// #g1 #fase10

#include <gtest/gtest.h>

#include <cstring>
#include <vector>
#include <wk/wk.hpp>

#include "../src/core/common.h"
#include "../src/core/container.h"

using namespace wk;

namespace {

// 128x128 canvas, 64 px tiles: a 2x2 tile grid, small enough that
// every case below is a handful of tiles.
FrameHeader make_grup_test_header(bool animated = false) {
    FrameHeader hdr;
    hdr.width = 128;
    hdr.height = 128;
    hdr.bit_depth = 8;
    hdr.cicp_primaries = 1;
    hdr.cicp_transfer = 1;
    hdr.cicp_matrix = 1;
    hdr.flags = FHDR_FLAG_TILED | FHDR_FLAG_FULL_RANGE;
    if (animated) hdr.flags |= FHDR_FLAG_ANIMATED;
    hdr.tile_size_log2 = 6;
    return hdr;
}

// A TILE chunk with a dummy payload: parse_container only reads the
// 9-byte tile header, so the payload bytes are never decoded here;
// the compressed_size must match the payload length.
Chunk make_grup_tile_chunk(uint16_t tile_x, uint16_t tile_y, uint32_t payload_size = 4) {
    Chunk tile_chunk;
    std::memcpy(tile_chunk.type, CHUNK_TILE, 4);
    TileHeader header;
    header.tile_x = tile_x;
    header.tile_y = tile_y;
    header.layer_flags = TILE_HAS_BASE;
    header.compressed_size = payload_size;
    tile_chunk.payload = serialize_tile_header(header);
    for (uint32_t i = 0; i < payload_size; ++i) {
        tile_chunk.payload.push_back(static_cast<uint8_t>(i + 1));
    }
    return tile_chunk;
}

// Canonical valid grouped still: 2x2 tiles, one 1x1 group section.
WkFile make_valid_grup_file() {
    WkFile file;
    file.header = make_grup_test_header();
    file.header.flags |= FHDR_FLAG_HAS_GROUPS;
    file.tile_chunks.push_back(make_grup_tile_chunk(0, 0));
    file.tile_chunks.push_back(make_grup_tile_chunk(1, 0));
    file.tile_chunks.push_back(make_grup_tile_chunk(0, 1));
    file.tile_chunks.push_back(make_grup_tile_chunk(1, 1));
    file.groups = GroupMap{};
    file.groups->sections.push_back(GroupSection{1, 1});
    return file;
}

AnimFrame make_grup_frame(uint16_t rect_x, uint16_t rect_y, uint16_t rect_w, uint16_t rect_h,
                          uint32_t tile_offset) {
    AnimFrame frame;
    frame.delay_ms = 100;
    frame.blend_mode = 0;
    frame.disposal = 0;
    frame.rect_x = rect_x;
    frame.rect_y = rect_y;
    frame.rect_w = rect_w;
    frame.rect_h = rect_h;
    frame.tile_offset = tile_offset;
    return frame;
}

// Canonical valid grouped animation: 2 frames, frame 0 full canvas
// (4 tiles), frame 1 a 64x64 sub-rect at the origin (1 tile).
// Section 0 is 1x1, section 1 is 2x2 over frame 1's 1x1 grid
// (edge groups smaller — one group either way).
WkFile make_valid_grup_anim_file() {
    WkFile file;
    file.header = make_grup_test_header(true);
    file.header.flags |= FHDR_FLAG_HAS_GROUPS;
    file.animation = AnimHeader{};
    file.animation->frame_count = 2;
    file.animation->loop_count = 0;
    file.animation->background_rgba = 0xFF000000;
    file.animation->frames.push_back(make_grup_frame(0, 0, 128, 128, 0));
    file.animation->frames.push_back(make_grup_frame(0, 0, 64, 64, 4));
    file.tile_chunks.push_back(make_grup_tile_chunk(0, 0));
    file.tile_chunks.push_back(make_grup_tile_chunk(1, 0));
    file.tile_chunks.push_back(make_grup_tile_chunk(0, 1));
    file.tile_chunks.push_back(make_grup_tile_chunk(1, 1));
    file.tile_chunks.push_back(make_grup_tile_chunk(0, 0));
    file.groups = GroupMap{};
    file.groups->sections.push_back(GroupSection{1, 1});
    file.groups->sections.push_back(GroupSection{2, 2});
    return file;
}

// Serializes a hand-built file and parses it back: the round-trip
// every validation test below goes through.
Result<WkFile> roundtrip_grup_file(const WkFile& file) {
    auto written = write_container(file);
    if (!written) return std::unexpected(written.error());
    return parse_container(*written);
}

void expect_rejected(const WkFile& file, ErrorCode code) {
    auto parsed = roundtrip_grup_file(file);
    ASSERT_FALSE(parsed.has_value()) << "file should have been rejected";
    EXPECT_EQ(parsed.error().code, code)
        << "wrong rejection code, got: " << parsed.error().message;
}

void append_raw_chunk(ByteWriter& writer, const char type[4], uint8_t flags,
                      std::span<const uint8_t> payload) {
    writer.write_bytes({reinterpret_cast<const uint8_t*>(type), 4});
    writer.write_u8(flags);
    writer.write_u32(static_cast<uint32_t>(payload.size()));
    writer.write_bytes(payload);
}

// Raw bytes of a file whose chunk order the caller controls
// (used for the order/duplication tests, which write_container
// cannot express).
std::vector<uint8_t> build_raw_grup_bytes(
    const std::vector<std::pair<std::string, std::vector<uint8_t>>>& chunks) {
    ByteWriter w;
    w.write_bytes({WK_MAGIC, 5});
    w.write_u16(WK_VERSION);
    for (const auto& [type, payload] : chunks) {
        uint8_t flags = 0;
        if (type == "TILE") flags = CHUNK_FLAG_REPEATABLE;
        append_raw_chunk(w, type.data(), flags, payload);
    }
    append_raw_chunk(w, CHUNK_FEND, 0, {});
    return w.finish();
}

std::vector<uint8_t> grup_payload_1x1() { return serialize_grup(GroupMap{{{1, 1}}}); }

Image make_gradient_image(uint32_t width, uint32_t height) {
    Image image(width, height, BitDepth::Bits8, false);
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            uint8_t* px = image.row(y) + static_cast<size_t>(x) * 3;
            px[0] = static_cast<uint8_t>((x * 255) / width);
            px[1] = static_cast<uint8_t>((y * 255) / height);
            px[2] = 128;
        }
    }
    return image;
}

}  // namespace

TEST(GroupTest, StillRoundTrip) {
    auto parsed = roundtrip_grup_file(make_valid_grup_file());
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    ASSERT_TRUE(parsed->groups.has_value());
    ASSERT_EQ(parsed->groups->sections.size(), 1u);
    EXPECT_EQ(parsed->groups->sections[0].group_tiles_x, 1u);
    EXPECT_EQ(parsed->groups->sections[0].group_tiles_y, 1u);
    EXPECT_TRUE(parsed->header.has_groups());
}

TEST(GroupTest, NonUnitSizesParse) {
    // Any uniform size validates: 2x2 and 3x2 over the 2x2 grid.
    WkFile two = make_valid_grup_file();
    two.groups->sections[0] = GroupSection{2, 2};
    auto parsed_two = roundtrip_grup_file(two);
    ASSERT_TRUE(parsed_two.has_value()) << parsed_two.error().message;
    EXPECT_EQ(parsed_two->groups->sections[0].group_tiles_x, 2u);
    EXPECT_EQ(parsed_two->groups->sections[0].group_tiles_y, 2u);

    WkFile three = make_valid_grup_file();
    three.groups->sections[0] = GroupSection{3, 2};
    auto parsed_three = roundtrip_grup_file(three);
    ASSERT_TRUE(parsed_three.has_value()) << parsed_three.error().message;
    EXPECT_EQ(parsed_three->groups->sections[0].group_tiles_x, 3u);
}

TEST(GroupTest, AnimRoundTrip) {
    auto parsed = roundtrip_grup_file(make_valid_grup_anim_file());
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    ASSERT_TRUE(parsed->groups.has_value());
    ASSERT_EQ(parsed->groups->sections.size(), 2u);
    EXPECT_EQ(parsed->groups->sections[0].group_tiles_x, 1u);
    EXPECT_EQ(parsed->groups->sections[0].group_tiles_y, 1u);
    EXPECT_EQ(parsed->groups->sections[1].group_tiles_x, 2u);
    EXPECT_EQ(parsed->groups->sections[1].group_tiles_y, 2u);
}

TEST(GroupTest, WritePreservesBytes) {
    // parse -> write -> parse is byte-identical: GRUP survives a
    // container round-trip (wkmeta-edit / EXIF import rewrite paths).
    auto file = make_valid_grup_file();
    auto first = write_container(file);
    ASSERT_TRUE(first.has_value());
    auto parsed = parse_container(*first);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    auto second = write_container(*parsed);
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(*first, *second);
}

TEST(GroupTest, RejectDuplicateGrup) {
    WkFile file = make_valid_grup_file();
    std::vector<std::pair<std::string, std::vector<uint8_t>>> chunks;
    chunks.emplace_back("FHDR", serialize_fhdr(file.header));
    chunks.emplace_back("GRUP", grup_payload_1x1());
    chunks.emplace_back("GRUP", grup_payload_1x1());
    for (const auto& tile : file.tile_chunks) {
        chunks.emplace_back("TILE", tile.payload);
    }
    auto parsed = parse_container(build_raw_grup_bytes(chunks));
    ASSERT_FALSE(parsed.has_value()) << "duplicate GRUP must be rejected";
    EXPECT_EQ(parsed.error().code, ErrorCode::InvalidChunkType);
}

TEST(GroupTest, RejectGrupAfterTile) {
    WkFile file = make_valid_grup_file();
    std::vector<std::pair<std::string, std::vector<uint8_t>>> chunks;
    chunks.emplace_back("FHDR", serialize_fhdr(file.header));
    chunks.emplace_back("TILE", file.tile_chunks[0].payload);
    chunks.emplace_back("GRUP", grup_payload_1x1());
    for (size_t i = 1; i < file.tile_chunks.size(); ++i) {
        chunks.emplace_back("TILE", file.tile_chunks[i].payload);
    }
    auto parsed = parse_container(build_raw_grup_bytes(chunks));
    ASSERT_FALSE(parsed.has_value()) << "GRUP after TILE must be rejected";
    EXPECT_EQ(parsed.error().code, ErrorCode::InvalidChunkType);
}

TEST(GroupTest, RejectGrupBeforeAnim) {
    WkFile file = make_valid_grup_anim_file();
    std::vector<std::pair<std::string, std::vector<uint8_t>>> chunks;
    chunks.emplace_back("FHDR", serialize_fhdr(file.header));
    chunks.emplace_back("GRUP", grup_payload_1x1());
    chunks.emplace_back("ANIM", serialize_anim(*file.animation));
    for (const auto& tile : file.tile_chunks) {
        chunks.emplace_back("TILE", tile.payload);
    }
    auto parsed = parse_container(build_raw_grup_bytes(chunks));
    ASSERT_FALSE(parsed.has_value()) << "GRUP before ANIM must be rejected";
    EXPECT_EQ(parsed.error().code, ErrorCode::InvalidChunkType);
}

TEST(GroupTest, RejectRefrAfterGrup) {
    // Order is ANIM, REFR, GRUP: a REFR chunk after GRUP is misplaced.
    WkFile file = make_valid_grup_anim_file();
    RefrMap refr;
    refr.frames.resize(2);
    std::vector<std::pair<std::string, std::vector<uint8_t>>> chunks;
    chunks.emplace_back("FHDR", serialize_fhdr(file.header));
    chunks.emplace_back("ANIM", serialize_anim(*file.animation));
    chunks.emplace_back("GRUP", serialize_grup(*file.groups));
    chunks.emplace_back("REFR", serialize_refr(refr));
    for (const auto& tile : file.tile_chunks) {
        chunks.emplace_back("TILE", tile.payload);
    }
    auto parsed = parse_container(build_raw_grup_bytes(chunks));
    ASSERT_FALSE(parsed.has_value()) << "REFR after GRUP must be rejected";
    EXPECT_EQ(parsed.error().code, ErrorCode::InvalidChunkType);
}

TEST(GroupTest, RejectFlagClearWithGrup) {
    WkFile file = make_valid_grup_file();
    file.header.flags &= static_cast<uint16_t>(~FHDR_FLAG_HAS_GROUPS);
    expect_rejected(file, ErrorCode::InvalidHeader);
}

TEST(GroupTest, RejectFlagSetWithoutGrup) {
    WkFile file = make_valid_grup_file();
    file.groups = std::nullopt;
    expect_rejected(file, ErrorCode::InvalidHeader);
}

TEST(GroupTest, RejectZeroTilesX) {
    auto bad = serialize_grup(GroupMap{{{0, 1}}});
    WkFile file = make_valid_grup_file();
    std::vector<std::pair<std::string, std::vector<uint8_t>>> chunks;
    chunks.emplace_back("FHDR", serialize_fhdr(file.header));
    chunks.emplace_back("GRUP", bad);
    for (const auto& tile : file.tile_chunks) {
        chunks.emplace_back("TILE", tile.payload);
    }
    auto parsed = parse_container(build_raw_grup_bytes(chunks));
    ASSERT_FALSE(parsed.has_value()) << "group_tiles_x == 0 must be rejected";
    EXPECT_EQ(parsed.error().code, ErrorCode::InvalidHeader);
}

TEST(GroupTest, RejectZeroTilesY) {
    auto bad = serialize_grup(GroupMap{{{1, 0}}});
    WkFile file = make_valid_grup_file();
    std::vector<std::pair<std::string, std::vector<uint8_t>>> chunks;
    chunks.emplace_back("FHDR", serialize_fhdr(file.header));
    chunks.emplace_back("GRUP", bad);
    for (const auto& tile : file.tile_chunks) {
        chunks.emplace_back("TILE", tile.payload);
    }
    auto parsed = parse_container(build_raw_grup_bytes(chunks));
    ASSERT_FALSE(parsed.has_value()) << "group_tiles_y == 0 must be rejected";
    EXPECT_EQ(parsed.error().code, ErrorCode::InvalidHeader);
}

TEST(GroupTest, RejectTruncatedPayload) {
    WkFile file = make_valid_grup_file();
    std::vector<std::pair<std::string, std::vector<uint8_t>>> chunks;
    chunks.emplace_back("FHDR", serialize_fhdr(file.header));
    chunks.emplace_back("GRUP", std::vector<uint8_t>{1, 0, 1});
    for (const auto& tile : file.tile_chunks) {
        chunks.emplace_back("TILE", tile.payload);
    }
    auto parsed = parse_container(build_raw_grup_bytes(chunks));
    ASSERT_FALSE(parsed.has_value()) << "3-byte GRUP payload must be rejected";
    EXPECT_EQ(parsed.error().code, ErrorCode::InvalidChunkSize);
}

TEST(GroupTest, RejectTrailingPayload) {
    WkFile file = make_valid_grup_file();
    std::vector<std::pair<std::string, std::vector<uint8_t>>> chunks;
    chunks.emplace_back("FHDR", serialize_fhdr(file.header));
    chunks.emplace_back("GRUP", std::vector<uint8_t>{1, 0, 1, 0, 0});
    for (const auto& tile : file.tile_chunks) {
        chunks.emplace_back("TILE", tile.payload);
    }
    auto parsed = parse_container(build_raw_grup_bytes(chunks));
    ASSERT_FALSE(parsed.has_value()) << "5-byte GRUP payload must be rejected";
    EXPECT_EQ(parsed.error().code, ErrorCode::InvalidChunkSize);
}

TEST(GroupTest, RejectAnimSectionCountMismatch) {
    // Two frames need exactly two sections.
    WkFile one = make_valid_grup_anim_file();
    one.groups->sections.resize(1);
    expect_rejected(one, ErrorCode::InvalidChunkSize);
    WkFile three = make_valid_grup_anim_file();
    three.groups->sections.push_back(GroupSection{1, 1});
    expect_rejected(three, ErrorCode::InvalidChunkSize);
}

TEST(GroupTest, AbsentGrupParses) {
    // A file without GRUP (old encoder) decodes identically:
    // no groups, flag clear, tiles untouched.
    WkFile file = make_valid_grup_file();
    file.groups = std::nullopt;
    file.header.flags &= static_cast<uint16_t>(~FHDR_FLAG_HAS_GROUPS);
    auto parsed = roundtrip_grup_file(file);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    EXPECT_FALSE(parsed->groups.has_value());
    EXPECT_FALSE(parsed->header.has_groups());
    EXPECT_EQ(parsed->tile_chunks.size(), 4u);
}

TEST(GroupTest, EncoderWritesStill) {
    EncoderConfig config;
    config.quality = 75;
    config.tile_size_log2 = 6;
    auto encoded = encode(make_gradient_image(128, 128), config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto parsed = parse_container(*encoded);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    ASSERT_TRUE(parsed->groups.has_value());
    ASSERT_EQ(parsed->groups->sections.size(), 1u);
    EXPECT_EQ(parsed->groups->sections[0].group_tiles_x, 1u);
    EXPECT_EQ(parsed->groups->sections[0].group_tiles_y, 1u);
    EXPECT_TRUE(parsed->header.has_groups());
    auto decoded = decode(*encoded);
    ASSERT_TRUE(decoded.has_value()) << decoded.error().message;
    EXPECT_EQ(decoded->width(), 128u);
    EXPECT_EQ(decoded->height(), 128u);
}

TEST(GroupTest, EncoderWritesAnim) {
    EncoderConfig config;
    config.quality = 75;
    config.tile_size_log2 = 6;
    config.animation.loop_count = 0;
    config.animation.background_rgba = 0x00000000u;
    AnimFrameInput f0;
    f0.image = make_gradient_image(128, 128);
    f0.delay_ms = 100;
    AnimFrameInput f1;
    f1.image = make_gradient_image(128, 128);
    f1.delay_ms = 100;
    config.animation.frames = {std::move(f0), std::move(f1)};
    auto encoded = encode_animation(config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto parsed = parse_container(*encoded);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    ASSERT_TRUE(parsed->groups.has_value());
    ASSERT_EQ(parsed->groups->sections.size(), 2u);
    EXPECT_EQ(parsed->groups->sections[0].group_tiles_x, 1u);
    EXPECT_EQ(parsed->groups->sections[1].group_tiles_x, 1u);
    EXPECT_TRUE(parsed->header.has_groups());
}

TEST(GroupTest, EncoderWritesLossless) {
    EncoderConfig config;
    config.lossless = true;
    config.tile_size_log2 = 6;
    auto encoded = encode(make_gradient_image(128, 128), config);
    ASSERT_TRUE(encoded.has_value()) << encoded.error().message;
    auto parsed = parse_container(*encoded);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    ASSERT_TRUE(parsed->groups.has_value());
    EXPECT_EQ(parsed->groups->sections[0].group_tiles_x, 1u);
    EXPECT_TRUE(parsed->header.has_groups());
    auto decoded = decode(*encoded);
    ASSERT_TRUE(decoded.has_value()) << decoded.error().message;
    EXPECT_EQ(decoded->width(), 128u);
    EXPECT_EQ(decoded->height(), 128u);
}

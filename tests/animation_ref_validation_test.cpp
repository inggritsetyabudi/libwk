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

// Fase 9 Slice 4.1 (revised 29 Nov 2026) + Slice 4.2 — SPEC + validasi
// untuk mekanisme (a) tile reuse via chunk REFR (desain
// tools/fase9_slice4_design_2026-11-28.md Bagian 5.1/5.3, DENGAN
// definisi sumber reuse yang diputuskan Setya 29 Nov 00:10 WIB:
// KANVAS COMPOSITING — sumber reuse adalah piksel kanvas setelah
// compositing frame 0..N-1 dan setelah disposal frame N-1 diterapkan,
// BUKAN piksel tile chunk sumber. Revisi ini menimpa definisi 4.1
// (piksel TILE di bawah compositing): entri REFR kini
// (tile_index, src_tx, src_ty) — posisi tile kanvas sumber — dan
// aturan validasi diturunkan ulang dari definisi kanvas.
//
// Semua file di sini dibuat dengan tangan (tanpa encoder): encoder
// reuse adalah 4.2, penyelesaian reuse di decoder adalah 4.3.
// Satu-satunya decode di sini adalah guard sementara: frame yang
// memakai referensi ditolak decode sampai 4.3 mendarat, supaya file
// REFR tidak pernah menjadi piksel yang salah.
// #anim #refr #fase9

#include <gtest/gtest.h>

#include <cstring>
#include <vector>
#include <wk/wk.hpp>

#include "../src/core/common.h"
#include "../src/core/container.h"

using namespace wk;

namespace {

// 128x128 canvas, 64 px tiles: a 2x2 tile grid, small enough that
// every rect/tile case below is a handful of tiles.
FrameHeader make_refr_test_header(bool lossless = false) {
    FrameHeader hdr;
    hdr.width = 128;
    hdr.height = 128;
    hdr.bit_depth = 8;
    hdr.cicp_primaries = 1;
    hdr.cicp_transfer = 1;
    hdr.cicp_matrix = 1;
    hdr.flags = FHDR_FLAG_ANIMATED | FHDR_FLAG_TILED | FHDR_FLAG_FULL_RANGE;
    if (lossless) hdr.flags |= FHDR_FLAG_LOSSLESS;
    hdr.tile_size_log2 = 6;
    return hdr;
}

AnimFrame make_refr_frame(uint16_t rect_x, uint16_t rect_y, uint16_t rect_w, uint16_t rect_h,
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

// A TILE chunk with a dummy payload: parse_container only reads the
// 9-byte tile header, so the payload bytes are never decoded here;
// the compressed_size must match the payload length.
Chunk make_refr_tile_chunk(uint16_t tile_x, uint16_t tile_y, uint32_t payload_size = 4) {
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

// A REFR entry under the canvas definition (SPEC Section 4.5): the
// tile at tile_index in the frame's rect grid reuses the canvas
// pixels at the canvas tile-grid position (src_tx, src_ty).
RefrEntry ref(uint16_t tile_index, uint16_t src_tx, uint16_t src_ty) {
    RefrEntry entry;
    entry.tile_index = tile_index;
    entry.src_tx = src_tx;
    entry.src_ty = src_ty;
    return entry;
}

// Canonical valid REFR file (3 frames, 2x2 grid):
//   frame 0: full canvas, owns chunks 0-3.
//   frame 1: full canvas, owns chunk 4 at (1,1), refers tiles
//     0,1,2 to canvas positions (0,0),(1,0),(0,1) (mixed owned +
//     referenced).
//   frame 2: 64x64 sub-rect at the origin, owns nothing, refers
//     tile 0 to canvas (0,0) (zero-owned frame; offset == tile count).
WkFile make_valid_refr_file() {
    WkFile file;
    file.header = make_refr_test_header();
    file.header.flags |= FHDR_FLAG_HAS_INTERFRAME_REF;
    file.animation = AnimHeader{};
    file.animation->frame_count = 3;
    file.animation->loop_count = 0;
    file.animation->background_rgba = 0xFF000000;
    file.animation->frames.push_back(make_refr_frame(0, 0, 128, 128, 0));
    file.animation->frames.push_back(make_refr_frame(0, 0, 128, 128, 4));
    file.animation->frames.push_back(make_refr_frame(0, 0, 64, 64, 5));
    file.tile_chunks.push_back(make_refr_tile_chunk(0, 0));
    file.tile_chunks.push_back(make_refr_tile_chunk(1, 0));
    file.tile_chunks.push_back(make_refr_tile_chunk(0, 1));
    file.tile_chunks.push_back(make_refr_tile_chunk(1, 1));
    file.tile_chunks.push_back(make_refr_tile_chunk(1, 1));
    file.refr = RefrMap{};
    file.refr->frames.resize(3);
    file.refr->frames[1] = {ref(0, 0, 0), ref(1, 1, 0), ref(2, 0, 1)};
    file.refr->frames[2] = {ref(0, 0, 0)};
    return file;
}

// A valid Slice 3 file (no REFR, no flag): frame 0 full canvas
// (4 tiles), frame 1 one-tile sub-rect (1 tile).
WkFile make_valid_v1_anim_file() {
    WkFile file;
    file.header = make_refr_test_header();
    file.animation = AnimHeader{};
    file.animation->frame_count = 2;
    file.animation->loop_count = 0;
    file.animation->background_rgba = 0xFF000000;
    file.animation->frames.push_back(make_refr_frame(0, 0, 128, 128, 0));
    file.animation->frames.push_back(make_refr_frame(0, 0, 64, 64, 4));
    file.tile_chunks.push_back(make_refr_tile_chunk(0, 0));
    file.tile_chunks.push_back(make_refr_tile_chunk(1, 0));
    file.tile_chunks.push_back(make_refr_tile_chunk(0, 1));
    file.tile_chunks.push_back(make_refr_tile_chunk(1, 1));
    file.tile_chunks.push_back(make_refr_tile_chunk(0, 0));
    return file;
}

// Serializes a hand-built file and parses it back: the round-trip
// every validation test below goes through.
Result<WkFile> roundtrip_refr_file(const WkFile& file) {
    auto written = write_container(file);
    if (!written) return std::unexpected(written.error());
    return parse_container(*written);
}

void expect_rejected(const WkFile& file) {
    auto parsed = roundtrip_refr_file(file);
    ASSERT_FALSE(parsed.has_value()) << "file should have been rejected";
    EXPECT_EQ(parsed.error().code, ErrorCode::AnimationError)
        << "rejection must be AnimationError, got: " << parsed.error().message;
}

void append_raw_chunk(ByteWriter& writer, const char type[4], uint8_t flags,
                      std::span<const uint8_t> payload) {
    writer.write_bytes({reinterpret_cast<const uint8_t*>(type), 4});
    writer.write_u8(flags);
    writer.write_u32(static_cast<uint32_t>(payload.size()));
    writer.write_bytes(payload);
}

// Raw bytes of a 2-frame animated file with a REFR chunk placed by
// the caller (used for the order/duplication tests, which
// write_container cannot express).
std::vector<uint8_t> build_raw_anim_bytes(bool with_refr_before_tiles, bool duplicate_refr) {
    WkFile file = make_valid_v1_anim_file();
    ByteWriter w;
    w.write_bytes({WK_MAGIC, 5});
    w.write_u16(WK_VERSION);
    append_raw_chunk(w, CHUNK_FHDR, 0, serialize_fhdr(file.header));
    append_raw_chunk(w, CHUNK_ANIM, 0, serialize_anim(*file.animation));
    auto refr_payload = serialize_refr(RefrMap{{{ }, {ref(0, 0, 0)}}});
    if (with_refr_before_tiles) append_raw_chunk(w, CHUNK_REFR, 0, refr_payload);
    if (duplicate_refr) append_raw_chunk(w, CHUNK_REFR, 0, refr_payload);
    for (const auto& tile : file.tile_chunks) {
        append_raw_chunk(w, CHUNK_TILE, CHUNK_FLAG_REPEATABLE, tile.payload);
    }
    if (!with_refr_before_tiles && !duplicate_refr) {
        // REFR after the TILE chunks: wrong position.
        append_raw_chunk(w, CHUNK_REFR, 0, refr_payload);
    }
    append_raw_chunk(w, CHUNK_FEND, 0, {});
    return w.finish();
}

TEST(RefrValidation, ValidRefrFileParses) {
    auto parsed = roundtrip_refr_file(make_valid_refr_file());
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    ASSERT_TRUE(parsed->refr.has_value());
    ASSERT_EQ(parsed->refr->frames.size(), 3u);
    EXPECT_TRUE(parsed->refr->frames[0].empty());
    ASSERT_EQ(parsed->refr->frames[1].size(), 3u);
    EXPECT_EQ(parsed->refr->frames[1][0].tile_index, 0u);
    EXPECT_EQ(parsed->refr->frames[1][0].src_tx, 0u);
    EXPECT_EQ(parsed->refr->frames[1][0].src_ty, 0u);
    EXPECT_EQ(parsed->refr->frames[1][2].tile_index, 2u);
    EXPECT_EQ(parsed->refr->frames[1][2].src_tx, 0u);
    EXPECT_EQ(parsed->refr->frames[1][2].src_ty, 1u);
    ASSERT_EQ(parsed->refr->frames[2].size(), 1u);
    EXPECT_EQ(parsed->refr->frames[2][0].tile_index, 0u);
    EXPECT_EQ(parsed->refr->frames[2][0].src_tx, 0u);
    EXPECT_EQ(parsed->refr->frames[2][0].src_ty, 0u);
}

TEST(RefrValidation, ZeroOwnedMiddleFrameParses) {
    // Frame 1 owns nothing (offset == frame 2's offset), frame 2
    // owns one tile: equal offsets mid-file are legal when the
    // grid is covered by references (SPEC Section 4.1).
    WkFile file = make_valid_refr_file();
    file.animation->frames[1] = make_refr_frame(0, 0, 64, 64, 4);
    file.animation->frames[2] = make_refr_frame(0, 0, 64, 64, 4);
    file.tile_chunks.resize(4);
    file.refr->frames[1] = {ref(0, 0, 0)};
    file.refr->frames[2] = {ref(0, 1, 0)};
    auto parsed = roundtrip_refr_file(file);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
}

TEST(RefrValidation, OldSlice3FileStillValid) {
    auto parsed = roundtrip_refr_file(make_valid_v1_anim_file());
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    EXPECT_FALSE(parsed->refr.has_value());
}

TEST(RefrValidation, SameCanvasPositionReusableAcrossFrames) {
    // Under the canvas definition there is no reference chain to
    // follow: the source is always the canvas before the frame, so
    // frame 2 may refer to the same canvas position (0,0) that
    // frame 1 already referred to. The canvas is cumulative state,
    // not a chunk, so reusing its position twice is well-defined.
    WkFile file = make_valid_refr_file();
    file.animation->frames[2] = make_refr_frame(0, 0, 64, 64, 5);
    file.refr->frames[2] = {ref(0, 0, 0)};
    auto parsed = roundtrip_refr_file(file);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
}

TEST(RefrValidation, EdgeSourcePositionValid) {
    // A target edge tile may refer to an edge canvas tile of the
    // same dimensions: canvas 160x128, tile 64 — the third column
    // is 32 px wide. Frame 1 is the 32x64 sub-rect at (128,0) and
    // refers tile 0 to canvas position (2,0), also 32x64.
    WkFile file;
    file.header = make_refr_test_header();
    file.header.width = 160;
    file.header.flags |= FHDR_FLAG_HAS_INTERFRAME_REF;
    file.animation = AnimHeader{};
    file.animation->frame_count = 2;
    file.animation->loop_count = 0;
    file.animation->background_rgba = 0xFF000000;
    file.animation->frames.push_back(make_refr_frame(0, 0, 160, 128, 0));
    file.animation->frames.push_back(make_refr_frame(128, 0, 32, 64, 6));
    for (uint16_t ty = 0; ty < 2; ++ty)
        for (uint16_t tx = 0; tx < 3; ++tx)
            file.tile_chunks.push_back(make_refr_tile_chunk(tx, ty));
    file.refr = RefrMap{};
    file.refr->frames.resize(2);
    file.refr->frames[1] = {ref(0, 2, 0)};
    auto parsed = roundtrip_refr_file(file);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
}

TEST(RefrValidation, RejectSourceOutsideCanvasGrid) {
    // SPEC Section 4.5 rule 1 (canvas): the source canvas tile
    // position must lie inside the canvas grid. Canvas 128, tile
    // 64: the grid is 2x2, so src_tx == 2 is out of range.
    WkFile file = make_valid_refr_file();
    file.refr->frames[1][0].src_tx = 2;
    expect_rejected(file);
}

TEST(RefrValidation, RejectSourceDimensionMismatch) {
    // SPEC Section 4.5 rule 2 (canvas): source tile 32 px wide
    // (canvas edge) referred to an interior 64 px target. Canvas
    // 160x128, tile 64: the third column is 32 px wide.
    WkFile file;
    file.header = make_refr_test_header();
    file.header.width = 160;
    file.header.flags |= FHDR_FLAG_HAS_INTERFRAME_REF;
    file.animation = AnimHeader{};
    file.animation->frame_count = 2;
    file.animation->loop_count = 0;
    file.animation->background_rgba = 0xFF000000;
    file.animation->frames.push_back(make_refr_frame(0, 0, 160, 128, 0));
    file.animation->frames.push_back(make_refr_frame(0, 0, 64, 64, 6));
    for (uint16_t ty = 0; ty < 2; ++ty)
        for (uint16_t tx = 0; tx < 3; ++tx)
            file.tile_chunks.push_back(make_refr_tile_chunk(tx, ty));
    file.refr = RefrMap{};
    file.refr->frames.resize(2);
    file.refr->frames[1] = {ref(0, 2, 0)};  // canvas (2,0) is the 32x64 edge tile
    expect_rejected(file);
}

TEST(RefrValidation, RejectTargetOutsideRect) {
    // SPEC Section 4.5 rule 3: tile_index beyond the frame's rect grid.
    WkFile file = make_valid_refr_file();
    file.refr->frames[2] = {ref(5, 0, 0)};  // frame 2 grid has 1 tile
    expect_rejected(file);
}

TEST(RefrValidation, RejectDoubleCoverOwnedPlusRef) {
    // SPEC Section 4.5 rule 3: owned chunk and reference cover (0,0) twice.
    WkFile file = make_valid_refr_file();
    file.refr->frames[1].push_back(ref(3, 0, 0));  // tile 3 is owned by chunk 4
    expect_rejected(file);
}

TEST(RefrValidation, RejectDoubleCoverRefPlusRef) {
    // SPEC Section 4.5 rule 3: two references cover the same target.
    WkFile file = make_valid_refr_file();
    file.refr->frames[1].push_back(ref(0, 1, 0));
    expect_rejected(file);
}

TEST(RefrValidation, RejectFrameWithNothing) {
    // SPEC Section 4.5 rule 4: a frame with zero owned chunks and zero
    // references but a non-empty rect.
    WkFile file = make_valid_refr_file();
    file.refr->frames[2] = {};
    expect_rejected(file);
}

TEST(RefrValidation, RejectDuplicateRefrChunk) {
    // SPEC Section 4.5 rule 5: two REFR chunks in one file.
    auto bytes = build_raw_anim_bytes(true, true);
    auto parsed = parse_container(bytes);
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error().code, ErrorCode::InvalidChunkType);
}

TEST(RefrValidation, RejectRefrAfterTiles) {
    // SPEC Section 4.5 rule 5: REFR must come after ANIM, before the first TILE.
    auto bytes = build_raw_anim_bytes(false, false);
    auto parsed = parse_container(bytes);
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error().code, ErrorCode::InvalidChunkType);
}

TEST(RefrValidation, RejectRefrCountExceedsGrid) {
    // SPEC Section 4.5 rule 5: count larger than the frame's rect grid.
    WkFile file = make_valid_refr_file();
    file.refr->frames[2] = {ref(0, 0, 0), ref(0, 0, 1)};  // grid has 1 tile
    expect_rejected(file);
}

TEST(RefrValidation, RejectRefrOnSingleFrameFile) {
    // SPEC Section 4.5 rule 5: REFR on a file with frame_count == 1.
    WkFile file = make_valid_v1_anim_file();
    file.animation->frame_count = 1;
    file.animation->frames.resize(1);
    file.header.flags |= FHDR_FLAG_HAS_INTERFRAME_REF;
    file.refr = RefrMap{};
    file.refr->frames.resize(1);
    expect_rejected(file);
}

TEST(RefrValidation, RejectRefrBeforeAnim) {
    // SPEC Section 4.5 rule 5: REFR before ANIM (REFR requires ANIM first).
    WkFile file = make_valid_v1_anim_file();
    ByteWriter w;
    w.write_bytes({WK_MAGIC, 5});
    w.write_u16(WK_VERSION);
    append_raw_chunk(w, CHUNK_FHDR, 0, serialize_fhdr(file.header));
    append_raw_chunk(w, CHUNK_REFR, 0, serialize_refr(RefrMap{{{ }, {ref(0, 0, 0)}}}));
    append_raw_chunk(w, CHUNK_ANIM, 0, serialize_anim(*file.animation));
    for (const auto& tile : file.tile_chunks) {
        append_raw_chunk(w, CHUNK_TILE, CHUNK_FLAG_REPEATABLE, tile.payload);
    }
    append_raw_chunk(w, CHUNK_FEND, 0, {});
    auto parsed = parse_container(w.finish());
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error().code, ErrorCode::InvalidChunkType);
}

TEST(RefrValidation, RejectFlagSetWithoutRefr) {
    // SPEC Section 4.5 rule 6: HAS_INTERFRAME_REF set but no REFR chunk.
    WkFile file = make_valid_v1_anim_file();
    file.header.flags |= FHDR_FLAG_HAS_INTERFRAME_REF;
    auto parsed = roundtrip_refr_file(file);
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error().code, ErrorCode::InvalidHeader);
}

TEST(RefrValidation, RejectRefrWithoutFlag) {
    // SPEC Section 4.5 rule 6: REFR chunk present but the flag is clear.
    WkFile file = make_valid_refr_file();
    file.header.flags &= ~FHDR_FLAG_HAS_INTERFRAME_REF;
    auto parsed = roundtrip_refr_file(file);
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error().code, ErrorCode::InvalidHeader);
}

TEST(RefrValidation, RefrChunkIsRequired) {
    // The old decoder rejects a REFR file on sight because REFR
    // is a required chunk: the unknown-required-chunk mechanism
    // itself is tested in container_test.cpp
    // (UnknownRequiredChunkRejected); this test proves REFR is
    // actually written with the required flag (flags 0).
    auto written = write_container(make_valid_refr_file());
    ASSERT_TRUE(written.has_value());
    const auto& bytes = *written;
    bool found = false;
    for (size_t i = 0; i + 9 <= bytes.size(); ++i) {
        if (std::memcmp(bytes.data() + i, "REFR", 4) == 0) {
            EXPECT_EQ(bytes[i + 4], 0u) << "REFR chunk flags must be 0 (required)";
            found = true;
            break;
        }
    }
    EXPECT_TRUE(found) << "no REFR chunk in serialized file";
}

TEST(RefrValidation, StrippedRefrFileFailsCoverage) {
    // The old decoder's second rejection path: take the valid REFR
    // file, remove the references (what an old decoder would see),
    // and the old coverage rule rejects it — fewer owned chunks
    // than the grid.
    WkFile file = make_valid_refr_file();
    file.refr.reset();
    file.header.flags &= ~FHDR_FLAG_HAS_INTERFRAME_REF;
    auto parsed = roundtrip_refr_file(file);
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error().code, ErrorCode::AnimationError);
}

}  // namespace

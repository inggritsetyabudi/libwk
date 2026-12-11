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
#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <functional>

namespace wk
{

    // ErrorCode and Error are defined here, in the public header, so that
    // <wk/wk.hpp> is self-contained: a translation unit that includes only
    // this header must be able to name the error type of the Result it
    // gets back from encode()/decode()/get_info(). They used to be only
    // forward-declared here and fully defined in the internal
    // src/common.h, which made any such use fail to compile with
    // "invalid use of incomplete type 'wk::Error'".
    enum class ErrorCode : uint32_t
    {
        Ok = 0,
        InvalidMagic,
        InvalidVersion,
        InvalidChunkType,
        InvalidChunkSize,
        TruncatedInput,
        InvalidHeader,
        InvalidTileCoord,
        InvalidBitDepth,
        InvalidCICP,
        UnsupportedFeature,
        EncodeFailed,
        DecodeFailed,
        RansError,
        DctError,
        PredictionError,
        QuantizeError,
        MetaParseError,
        MetaSerializeError,
        MetaTagNotFound,
        MetaTypeMismatch,
        InvalidParameter,
        IoError,
        OutOfMemory,
        ThreadingError,
        AnimationError,
        ColorSpaceError,
        LosslessError,
        ChecksumMismatch,
    };

    struct Error
    {
        ErrorCode code;
        std::string message;

        Error() = default;
        Error(ErrorCode c, std::string msg = {})
            : code(c), message(std::move(msg)) {}
        Error(const Error&) = default;
        Error(Error&&) = default;
        Error& operator=(const Error&) = default;
        Error& operator=(Error&&) = default;
        bool operator==(const Error& other) const {
            return code == other.code && message == other.message;
        }
    };

    template <typename T>
    using Result = std::expected<T, Error>;

    enum class BitDepth : uint8_t
    {
        Bits8 = 8,
        Bits10 = 10,
        Bits12 = 12
    };

    enum class Subsampling : uint8_t
    {
        YUV444 = 0,
        YUV420 = 1
    };

    struct CICP
    {
        uint8_t primaries = 1;
        uint8_t transfer = 1;
        uint8_t matrix = 1;
        bool full_range = true;
    };

    struct ImageInfo
    {
        uint32_t width = 0;
        uint32_t height = 0;
        BitDepth bit_depth = BitDepth::Bits8;
        CICP cicp = {};
        bool has_alpha = false;
        bool is_lossless = false;
        bool is_animated = false;
        bool is_hdr = false;
        bool has_wkmeta = false;
        uint32_t tile_size = 512;
        uint16_t max_cll = 0;
        uint16_t max_fall = 0;
        uint32_t frame_count = 1;
    };

    class Image
    {
    public:
        Image() = default;
        Image(uint32_t w, uint32_t h, BitDepth bd = BitDepth::Bits8, bool alpha = true);

        [[nodiscard]] uint32_t width() const { return info_.width; }
        [[nodiscard]] uint32_t height() const { return info_.height; }
        [[nodiscard]] BitDepth bit_depth() const { return info_.bit_depth; }
        [[nodiscard]] bool has_alpha() const { return info_.has_alpha; }
        [[nodiscard]] const ImageInfo &info() const { return info_; }

        // Set the embedded CICP (used by decoders for formats that
        // carry colour info, e.g. AVIF); the default is 1/1/1.
        void set_cicp(CICP cicp) { info_.cicp = cicp; }

        [[nodiscard]] std::span<uint8_t> pixels() { return pixels_; }
        [[nodiscard]] std::span<const uint8_t> pixels() const { return pixels_; }

        [[nodiscard]] uint8_t *row(uint32_t y);
        [[nodiscard]] const uint8_t *row(uint32_t y) const;

        [[nodiscard]] uint32_t bytes_per_pixel() const;

        [[nodiscard]] size_t stride() const;

    private:
        ImageInfo info_;
        std::vector<uint8_t> pixels_;
    };

    // One animation frame (SPEC Section 4): the frame's own pixels
    // (its rectangle), composited onto the canvas at (rect_x, rect_y)
    // per blend_mode, then disposed per disposal. rect_w/rect_h are the
    // image's dimensions; frame 0 defines the canvas and must sit at
    // the origin. #anim #fase9
    struct AnimFrameInput
    {
        Image image;
        uint16_t delay_ms = 100;
        uint8_t blend_mode = 0;  // 0=OVER, 1=SOURCE
        uint8_t disposal = 0;    // 0=keep, 1=restore-bg
        uint16_t rect_x = 0;
        uint16_t rect_y = 0;
    };

    // Animation-level settings (SPEC Section 4): loop_count 0 means
    // infinite; background_rgba is 0xRRGGBBAA, the canvas fill before
    // frame 0 and the restore-bg target. #anim #fase9
    struct AnimationConfig
    {
        std::vector<AnimFrameInput> frames;
        uint16_t loop_count = 0;
        uint32_t background_rgba = 0x00000000u;
        // Inter-frame tile reuse (SPEC Section 4.5): when false, the
        // encoder may replace a frame's tile with a REFR entry pointing
        // at an RGBA-identical tile position on the canvas before that
        // frame. Set true to force the Slice 3 (v1) behaviour — no
        // REFR chunk, no HAS_INTERFRAME_REF flag — as the comparison
        // baseline for the 4.2 quality/size gates. #anim #refr #fase9
        bool disable_interframe_reuse = false;
    };

    struct EncoderConfig
    {
        float quality = 75.0f;
        bool lossless = false;
        BitDepth bit_depth = BitDepth::Bits8;
        Subsampling subsampling = Subsampling::YUV444;
        CICP cicp = {};
        // HDR mastering metadata (#hdr): MaxCLL/MaxFALL in nits,
        // written to FHDR as-is (0 = unspecified, the default).
        // Metadata only -- the values never touch pixels.
        uint16_t max_cll = 0;
        uint16_t max_fall = 0;
        // Embedded ICC profile and C2PA provenance manifest (#meta):
        // raw bytes written verbatim to the ICCP / PROV chunks.
        // Empty (the default) means no chunk is written.
        std::vector<uint8_t> icc_profile;
        std::vector<uint8_t> c2pa_manifest;
        // Write the encoder's RATING.QUALITY_SCORE entry (the mean
        // per-tile quality score) into META on lossy encodes.
        // Default on; set false to drop the 24 B META chunk when no
        // other metadata is present.
        bool write_quality_score = true;
        uint8_t tile_size_log2 = 0;
        uint32_t threads = 0;
        // Phase 2 perceptual control field: when true, the encoder
        // analyzes each tile into a per-block content field (luma
        // classes plus, from the tile's chroma, content-type classes
        // such as Skin) and applies the skin policy: quant scale 0.5
        // on Skin blocks only, luma-only, via the V7 scale stream
        // (measured: +1.92% file at equal SSIM for a visible gain on
        // skin). The W+C3 false-positive rule drops Skin blocks in
        // wide flat components or with high chroma gradient (+0.76%
        // file at equal SSIM). The superblock quant policy stays disabled: since
        // 2026-11-14 every superblock is identity (the >=75%
        // textured -> 1.25 boost cost meadow -0.97 dB).
        // Default off.
        bool use_control_field = false;
        // P2 (CAPCF): saturated-tile quality drop. When true and quality is
        // exactly 85 at 8-bit lossy, a tile whose q85 SSIM vs source is
        // >= 0.997 is re-encoded at quality 75 (see desain P2 2026-12-10).
        // Default on since 2026-12-11 (blind A/B 34/34 no visible
        // difference, Gate C 12/12 on the real encoder; PR #75 merged,
        // default flipped by PR #76).
        bool use_saturated_tile_drop = true;
        // Cross-component linear model (CCLM) chroma prediction (V10):
        // predict each chroma block from its co-located reconstructed
        // luma as a*luma + b, with (a, b) derived from the neighbours.
        // Default on since 2026-11-14 (measured: chroma residual
        // energy -41% to -59% across the 6 benchmark photos, upper
        // bound from the per-block optimal fit). Set false to disable
        // CCLM (the encoder then never emits layout V10).
        bool use_cclm = true;
        // Adaptive chroma subsampling (V11): when true and subsampling
        // is YUV444, each tile is encoded YUV420 or YUV444 from its
        // source chroma Laplacian (see adaptive_chroma.h). A tile whose
        // chroma is subsampled is written with layout V11 and flagged
        // in the tile header. Default on since 2026-11-14 (measured:
        // -13.3% @ -0.59 dB q75, visually clean; set false for pure 444).
        bool adaptive_chroma_subsampling = true;
        // Laplacian threshold for the adaptive decision above: a tile
        // with c_lap below this is subsampled. Measured 2026-11-14:
        // 2.1 selects exactly the oracle tile set at 1024px tiles
        // (2.0 on the float reference; 2.1 compensates the small
        // positive bias of the encoder's int16 measurement).
        float adaptive_chroma_laplacian_threshold = 2.1f;
        // Second conditions for the adaptive decision above: when > 0, a
        // tile is forced to YUV444 when its 99.9th percentile |Laplacian|
        // (p999) or its saturated p999 reaches the threshold, even when
        // c_lap is below the threshold above. 0 disables the condition
        // (the V11 behaviour). The plain p999 catches long sharp edges
        // the mean drowns (step edge: p999 79, mean 0.15); the saturated
        // p999 catches small saturated features (lips: sat_p999 116,
        // plain p999 34).
        float adaptive_chroma_lap_p999_threshold = 79.0f;
        float adaptive_chroma_lap_sat_p999_threshold = 100.0f;
        // Third/fourth conditions for the adaptive decision above:
        // both are fractions, so they do not scale with bit depth.
        // frac_gt2 is the fraction of |Laplacian| values above 2
        // (the cut scales 2 << (bit_depth - 8)); dct_band is the
        // fraction of detrended chroma AC energy in the DCT 1..3 band.
        // 0 disables the condition. Measured 2026-11-21 (hole #9,
        // b3_a3): 0.28 / 0.50 catch the period-8 sinusoid family
        // (frac_gt2 0.30, dct_band 0.95 at amplitude 3.0) with zero
        // false positives on the 23-image corpus.
        float adaptive_chroma_lap_frac_gt2_threshold = 0.28f;
        float adaptive_chroma_dct_band_threshold = 0.50f;
        // Reserved: accepted but currently ignored -- no
        // SSIMULACRA2-targeted mode exists yet (the wkenc flag was
        // removed rather than advertise a no-op).
        float target_ssimulacra2 = 0.0f;
        // Animation input (Fase 9 Slice 3): when frames is non-empty,
        // encode_animation() writes an animated file (SPEC Section 4)
        // instead of a still. Ignored by encode(). #anim #fase9
        AnimationConfig animation;
    };

    [[nodiscard]] Result<std::vector<uint8_t>> encode(const Image &image, const EncoderConfig &config = {});

    // Byte breakdown of one encoded lossy tile, for syntax-efficiency
    // diagnostics. mode/span bytes cover the luma+chroma streams; an
    // alpha tile's small mode/span streams are not split out (they are
    // in total_bytes). The coefficient-payload split (tables vs coded
    // data) is measured by re-encoding the final payloads with the
    // winning config, so it stays correct no matter which candidate
    // the encoder's size race picks.
    //
    // The verbose fields (layout_tag, symbol counts, quant DC steps,
    // phase timings) are the same tile's story in words: which layout
    // the size race picked, how many mode/span symbols the streams
    // carry, which quant table (the DC steps are its fingerprint —
    // tables are written inline per tile, so the steps ARE the id),
    // and where the time went. The RDO phase fuses predict, transform,
    // and quant per candidate mode by design (each candidate is scored
    // by predicting, transforming, and quantizing), so the honest split
    // is analysis / RDO / streams, not a per-call split of the fused
    // loop. Filled only when the caller passes a stats sink, like the
    // byte fields. #verbose
    struct TileStats
    {
        size_t quant_table_bytes = 0;
        size_t layout_bytes = 0;  // layout tag + flags + block dims
        size_t v7_scale_bytes = 0;
        size_t mode_bytes = 0;    // luma + chroma mode streams
        size_t span_bytes = 0;    // luma + chroma span streams
        size_t max_span_bytes = 0;
        size_t y_coeff_table_bytes = 0;
        size_t y_coeff_stream_bytes = 0;
        size_t y_coeff_flag_bytes = 0;
        size_t chroma_coeff_table_bytes = 0;
        size_t chroma_coeff_stream_bytes = 0;
        size_t chroma_coeff_flag_bytes = 0;
        size_t alpha_coeff_table_bytes = 0;
        size_t alpha_coeff_stream_bytes = 0;
        size_t alpha_coeff_flag_bytes = 0;
        size_t total_bytes = 0;  // whole tile payload (excl. 9B header)
        // Serialized coeff-stream bytes per coefficient position in
        // zigzag order (0 = DC), for the coeff-squeezing work.
        std::array<size_t, 64> y_position_stream_bytes{};
        std::array<size_t, 64> chroma_position_stream_bytes{};
        size_t y_sign_bytes = 0;      // packed sign bits, luma
        size_t chroma_sign_bytes = 0; // packed sign bits, chroma
        // Verbose detail (see the struct comment): the layout tag the
        // size race wrote (kLossyTileLayoutTagV4..V15; 0 = unset), the
        // mode/span symbol counts behind mode_bytes/span_bytes (luma +
        // chroma; alpha's small streams stay in total_bytes), the quant
        // table's DC steps, and the per-phase encode time in ms.
        uint32_t layout_tag = 0;
        size_t mode_symbol_count = 0;
        size_t span_symbol_count = 0;
        uint16_t quant_y_dc_step = 0;
        uint16_t quant_c_dc_step = 0;
        // P2 (CAPCF): true when this tile was dropped to q75.
        bool p2_dropped = false;
        double analysis_ms = 0;  // tile analysis + quant setup, before RDO
        double rdo_ms = 0;       // block RDO: predict+transform+quant
        double stream_ms = 0;    // stream serialization incl. rANS
    };

    struct EncodeStats
    {
        std::vector<TileStats> tiles;  // one entry per tile, row-major
    };

    // Like encode(), but also fills `stats` with a per-tile byte
    // breakdown. Costs one extra re-encode of the final coefficient
    // payloads per tile, so use it for diagnostics, not production.
    [[nodiscard]] Result<std::vector<uint8_t>> encode_with_stats(
        const Image &image, const EncoderConfig &config, EncodeStats &stats);

    // Encodes an animation (SPEC Section 4) from config.animation:
    // frame 0 defines the canvas, later frames may be sub-rectangles.
    // v1 has no inter-frame reference: every frame's tiles are encoded
    // independently, exactly as if the frame's rectangle were a still
    // (a lossy frame decodes pixel-identically to that still), and a
    // lossless frame always uses per-tile encoding (never the
    // whole-frame palette tile), so each frame owns exactly its
    // rectangle's tile grid. Frames must share the canvas bit depth
    // and alpha; a lossless frame whose rectangle is a single tile at
    // (0, 0) is rejected, because the decoder reads such a tile as
    // the whole frame (SPEC 4.4). Empty frames, or an empty
    // config.animation, -> InvalidParameter.
    // #anim #fase9
    [[nodiscard]] Result<std::vector<uint8_t>> encode_animation(const EncoderConfig &config);

    struct DecoderConfig
    {
        uint32_t threads = 0;
        bool info_only = false;
        bool dc_only = false;
    };

    [[nodiscard]] Result<ImageInfo> get_info(std::span<const uint8_t> data);

    [[nodiscard]] Result<Image> decode(std::span<const uint8_t> data, const DecoderConfig &config = {});

    // Decodes one frame of an animated file (SPEC Section 4.3): the
    // composited canvas of frame frame_index — frames 0..frame_index
    // composited in order onto a canvas filled with background_rgba,
    // with the disposals of frames 0..frame_index-1 applied between
    // frames. A still image has exactly one frame, so frame_index must
    // be 0 (identical to decode()). Out of range -> InvalidParameter.
    // #anim #fase9
    [[nodiscard]] Result<Image> decode_frame(std::span<const uint8_t> data, uint32_t frame_index,
                                             const DecoderConfig &config = {});

    // Fase 10 Slice 1 (G0): a group IS one tile — no format change, no
    // new chunk, no new FHDR bit, 0 B overhead. A group is the formal
    // unit of independent decode: one tile, decoded standalone. The
    // contract, in code and tested: a group's pixels depend only on
    // that tile's payload (legacy-420 files fall back to a full decode
    // + crop instead, since the image-wide chroma upsample clamps to
    // the region and no tile halo can make their ROI pixel-identical),
    // so a corrupt or missing group never affects another group, and a
    // group decodes pixel-identical to the same region of the full
    // decode. Groups do NOT create
    // parallelism — tile size does (SPEC-adjacent design doc
    // tools/fase10_slice1_design_2026-11-29.md, Section 3.1).
    // #gc1 #fase10
    struct GroupInfo {
        uint32_t group_index = 0;  // raster index over the frame's tile grid
        uint32_t tile_x = 0;
        uint32_t tile_y = 0;
        uint32_t x = 0;  // pixel rect of the tile, edge-clipped to the frame
        uint32_t y = 0;
        uint32_t w = 0;
        uint32_t h = 0;
        uint64_t tile_bytes = 0;  // TILE chunk payload bytes (excl. 9 B header)
    };

    // ROI decode diagnostics: which tiles were actually decoded.
    // tiles_decoded counts every tile decoded.
    // halo_tiles is always 0 (the halo path was removed with the
    // fallback); the field is kept so existing callers keep compiling.
    // full_decode_fallback is true when the ROI was produced by a
    // full decode + crop instead of the tile path: legacy-420 files
    // (no V11/V12 tile, image-wide 420 subsampling) take this path,
    // because the image-wide chroma upsample clamps to the region and
    // no tile halo can make their ROI pixel-identical. On that path
    // tiles_decoded counts every tile in the file (stills) or in
    // frames 0..frame_index (animations), and halo_tiles is 0.
    struct RoiStats {
        uint32_t tiles_decoded = 0;
        uint32_t halo_tiles = 0;
        uint64_t tile_bytes_decoded = 0;
        bool full_decode_fallback = false;
    };

    // Lists the groups of frame frame_index (0 for stills) in raster
    // order. A still image has one frame; an animated frame's groups
    // are its rect grid. Out-of-range frame -> InvalidParameter.
    [[nodiscard]] Result<std::vector<GroupInfo>> list_groups(std::span<const uint8_t> data,
                                                             uint32_t frame_index = 0);

    // Decodes one group standalone: the tile's pixels, edge-clipped
    // to the frame. Pixel-identical to the same region of the full
    // decode (decode() / decode_frame()). For a frame that reuses a
    // tile by reference (REFR), the group resolves against the canvas
    // before that frame. Out-of-range group or frame -> InvalidParameter.
    [[nodiscard]] Result<Image> decode_group(std::span<const uint8_t> data, uint32_t group_index,
                                             uint32_t frame_index = 0);

    // Decodes a region of interest: the composited frame frame_index
    // (0 for stills) cropped to the canvas rect (x, y, w, h). Only the
    // tiles intersecting the rect are decoded — except legacy-420
    // files, which are decoded whole and cropped (a full decode +
    // crop), because the image-wide chroma upsample clamps to the
    // region and no tile halo can make their ROI pixel-identical
    // (design doc Section 2.5). Pixel-identical to cropping
    // decode() / decode_frame() to the same rect. A lossless
    // whole-frame tile (palette / pre-0.2.8) holds the entire frame in
    // one tile, so its ROI is a full decode + crop (documented, no
    // saving). The rect is clamped to the canvas; an empty
    // intersection or a zero-sized rect -> InvalidParameter.
    [[nodiscard]] Result<Image> decode_roi(std::span<const uint8_t> data, uint32_t x, uint32_t y,
                                           uint32_t w, uint32_t h, uint32_t frame_index = 0);

    // Like decode_roi(), but also fills `stats` with the tiles
    // actually decoded (see RoiStats).
    [[nodiscard]] Result<Image> decode_roi_with_stats(std::span<const uint8_t> data, uint32_t x,
                                                      uint32_t y, uint32_t w, uint32_t h,
                                                      RoiStats& stats, uint32_t frame_index = 0);

    // Animation timing (SPEC Section 4): the per-frame delay_ms list,
    // the loop_count (0 = infinite) and the background_rgba the viewer
    // needs for playback. A still image has no ANIM chunk, so this
    // returns InvalidParameter for stills. #anim #wkview #fase9
    struct AnimationInfo {
        uint16_t loop_count = 0;
        uint32_t background_rgba = 0;
        std::vector<uint16_t> frame_delays_ms;
    };

    [[nodiscard]] Result<AnimationInfo> get_animation_info(std::span<const uint8_t> data);

    constexpr std::string_view version() { return "0.2.17"; }

}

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
#include "lossy_coeff_stream.h"

#include "coeff_presence_stream.h"
#include "coeff_table_bank_stream.h"
#include "coeff_sign_stream.h"
#include "coeff_table_stream.h"
#include "parametric_table.h"
#include "rans.h"
#include "tilt.h"
#include <algorithm>
#include <optional>

namespace wk {

namespace {

constexpr size_t kTableClusterCandidateLimit = 8;
constexpr size_t kTableClusterMaxPasses = 2;

// Log-frequency band bounds for pooled coefficient tables: positions
// sharing a band pool their counts into one table, so a tile's bank
// holds ~6 tables instead of up to 64. Bounds match the research
// coder (var_transform 2026-11-16 Section 7): {0}, {1..3}, {4..7}, {8..15},
// {16..31}, {32..63}, ... — each band spans one octave of positions.
constexpr int kCoeffBandBounds[] = {0, 1, 4, 8, 16, 32, 64, 128, 256, 512, 1024};

[[nodiscard]] int coeff_band_of(int coeff_index) {
    int band = 0;
    while (band + 1 < static_cast<int>(std::size(kCoeffBandBounds)) &&
           kCoeffBandBounds[band + 1] <= coeff_index) {
        ++band;
    }
    return band;
}

[[nodiscard]] int coeff_band_count(int coeff_limit) {
    return coeff_limit > 0 ? coeff_band_of(coeff_limit - 1) + 1 : 0;
}

struct SymbolCoding {
    int offset = 1024;
    int num_symbols = 2049;
    bool split_magnitude_signs = false;

    [[nodiscard]] int encode(int value) const {
        if (split_magnitude_signs) {
            return std::clamp(std::abs(value), 0, offset);
        }
        return std::clamp(value + offset, 0, num_symbols - 1);
    }

    [[nodiscard]] int16_t decode(int symbol) const {
        if (split_magnitude_signs) {
            return static_cast<int16_t>(symbol);
        }
        return static_cast<int16_t>(symbol - offset);
    }
};

struct EncodedCoeffContextStream {
    bool use_significance_map = false;
    std::vector<uint8_t> presence_bytes;
    std::vector<uint8_t> rans_bytes;
    std::vector<uint8_t> sign_bits;
    uint8_t sign_mode = kCoefficientSignModeRawPacked;
    size_t active_blocks = 0;
    size_t nonzero_count = 0;
};

struct CoeffContextAnalysis {
    std::vector<uint8_t> presence;
    size_t active_blocks = 0;
    size_t nonzero_count = 0;
};

[[nodiscard]] Result<void> write_lossy_coeff_table(ByteWriter& writer,
                                                   const LossyCoeffTable& table,
                                                   int num_symbols,
                                                   const LossyCoeffStreamConfig& config,
                                                   const LossyCoeffTable* previous_table = nullptr);
[[nodiscard]] Result<void> write_coeff_context_stream(ByteWriter& writer,
                                                      const EncodedCoeffContextStream& stream,
                                                      const LossyCoeffTable& table,
                                                      const SymbolCoding& coding,
                                                      const LossyCoeffStreamConfig& config);

[[nodiscard]] SymbolCoding make_symbol_coding(const LossyCoeffStreamConfig& config) {
    SymbolCoding coding;
    coding.split_magnitude_signs = config.split_magnitude_signs;
    coding.offset = coeff_symbol_offset(config.bit_depth);
    coding.num_symbols = config.split_magnitude_signs ? coding.offset + 1
                                                       : 2 * coding.offset + 1;
    return coding;
}

[[nodiscard]] int coefficient_limit(uint8_t max_coeff_span, const LossyCoeffStreamConfig& config) {
    return config.use_plane_max_coeff_span ? max_coeff_span : 64;
}

[[nodiscard]] size_t count_active_blocks(std::span<const uint8_t> spans, int coeff_index) {
    size_t active = 0;
    for (uint8_t span_value : spans) {
        active += span_value > coeff_index ? 1u : 0u;
    }
    return active;
}

[[nodiscard]] CoeffContextAnalysis analyze_coeff_context(std::span<const DctBlockI16> blocks,
                                                         std::span<const uint8_t> spans,
                                                         int coeff_index,
                                                         bool keep_presence) {
    CoeffContextAnalysis analysis;
    if (keep_presence) {
        analysis.presence.reserve(blocks.size());
    }

    for (size_t block_index = 0; block_index < blocks.size(); ++block_index) {
        if (spans[block_index] <= coeff_index) {
            continue;
        }
        const bool nonzero = blocks[block_index][coeff_index] != 0;
        if (keep_presence) {
            analysis.presence.push_back(static_cast<uint8_t>(nonzero));
        }
        ++analysis.active_blocks;
        analysis.nonzero_count += nonzero ? 1u : 0u;
    }

    return analysis;
}

[[nodiscard]] Result<void> write_significance_mode_flags(ByteWriter& writer,
                                                         std::span<const uint8_t> flags) {
    auto packed = pack_coefficient_presence(flags);
    if (!packed) {
        return std::unexpected(packed.error());
    }
    writer.write_bytes(*packed);
    return {};
}

[[nodiscard]] Result<std::vector<uint8_t>> read_significance_mode_flags(ByteReader& reader,
                                                                        size_t count) {
    const size_t packed_size = packed_coefficient_presence_bytes(count);
    auto packed = reader.read_bytes(packed_size);
    if (!packed) {
        return std::unexpected(packed.error());
    }
    return unpack_coefficient_presence(*packed, count, "lossy significance mode");
}

[[nodiscard]] Result<void> write_sign_mode_flags(ByteWriter& writer,
                                                 std::span<const uint8_t> flags) {
    auto packed = pack_coefficient_sign_modes(flags);
    if (!packed) {
        return std::unexpected(packed.error());
    }
    writer.write_bytes(*packed);
    return {};
}

[[nodiscard]] Result<std::vector<uint8_t>> read_sign_mode_flags(ByteReader& reader, size_t count) {
    const size_t packed_size = packed_coefficient_sign_mode_bytes(count);
    auto packed = reader.read_bytes(packed_size);
    if (!packed) {
        return std::unexpected(packed.error());
    }
    return unpack_coefficient_sign_modes(*packed, count, "lossy coefficient sign mode");
}

[[nodiscard]] uint8_t select_sign_mode(std::span<const uint8_t> signs,
                                       bool use_adaptive_sign_streams) {
    if (!use_adaptive_sign_streams || signs.empty()) {
        return kCoefficientSignModeRawPacked;
    }
    if (std::all_of(signs.begin(), signs.end(),
                    [](uint8_t sign) { return sign == 0; })) {
        return kCoefficientSignModeAllPositive;
    }
    if (std::all_of(signs.begin(), signs.end(),
                    [](uint8_t sign) { return sign == 1; })) {
        return kCoefficientSignModeAllNegative;
    }
    return kCoefficientSignModeRawPacked;
}

[[nodiscard]] std::optional<int> single_symbol_from_table(const LossyCoeffTable& table,
                                                          int num_symbols) {
    int symbol_index = -1;
    for (int symbol = 0; symbol < num_symbols; ++symbol) {
        const uint16_t freq = table.symbol(symbol).freq;
        if (freq == 0) {
            continue;
        }
        if (freq != LossyCoeffTable::TABLE_SIZE || symbol_index >= 0) {
            return std::nullopt;
        }
        symbol_index = symbol;
    }
    if (symbol_index < 0) {
        return std::nullopt;
    }
    return symbol_index;
}

// #sa: serialized stream size computed arithmetically; mirrors
// write_coeff_context_stream byte for byte.
[[nodiscard]] size_t coeff_context_stream_size(const EncodedCoeffContextStream& stream,
                                               const LossyCoeffTable& table,
                                               const SymbolCoding& coding,
                                               const LossyCoeffStreamConfig& config) {
    size_t size = 0;
    if (stream.use_significance_map && stream.active_blocks > 0) {
        size += stream.presence_bytes.size();
    }
    if (stream.nonzero_count == 0) {
        if (!stream.use_significance_map) {
            size += sizeof(uint32_t);
        }
        return size;
    }
    const bool elide_rans_stream = config.elide_single_symbol_streams &&
        single_symbol_from_table(table, coding.num_symbols).has_value();
    if (!elide_rans_stream) {
        size += sizeof(uint32_t) + stream.rans_bytes.size();
    }
    size += stream.sign_bits.size();
    return size;
}

[[nodiscard]] Result<size_t> serialized_lossy_coeff_table_size(const LossyCoeffTable& table,
                                                               int num_symbols,
                                                               const LossyCoeffStreamConfig& config,
                                                               const LossyCoeffTable* previous_table) {
    if (config.adaptive_coefficient_tables) {
        return serialized_coefficient_table_size(table, num_symbols, previous_table);
    }
    // Legacy dense u16 range (write_legacy_coeff_table).
    int first_nonzero = -1;
    int last_nonzero = -1;
    for (int symbol = 0; symbol < num_symbols; ++symbol) {
        if (table.symbol(symbol).freq == 0) {
            continue;
        }
        if (first_nonzero < 0) {
            first_nonzero = symbol;
        }
        last_nonzero = symbol;
    }
    if (first_nonzero < 0) {
        return std::unexpected(
            Error{ErrorCode::InvalidParameter, "coefficient table must contain at least one symbol"});
    }
    return 2u * sizeof(uint16_t) +
           static_cast<size_t>(last_nonzero - first_nonzero + 1) * sizeof(uint16_t);
}

[[nodiscard]] LossyCoeffTable make_single_symbol_table(const SymbolCoding& coding) {
    std::vector<uint32_t> counts(static_cast<size_t>(coding.num_symbols), 0);
    counts[static_cast<size_t>(coding.split_magnitude_signs ? 0 : coding.offset)] = 1;
    LossyCoeffTable table;
    table.build_from_counts(counts.data(), coding.num_symbols);
    return table;
}

[[nodiscard]] Result<void> write_legacy_coeff_table(ByteWriter& writer,
                                                    const LossyCoeffTable& table,
                                                    int num_symbols) {
    int first_nonzero = -1;
    int last_nonzero = -1;
    for (int symbol = 0; symbol < num_symbols; ++symbol) {
        if (table.symbol(symbol).freq == 0) {
            continue;
        }
        if (first_nonzero < 0) {
            first_nonzero = symbol;
        }
        last_nonzero = symbol;
    }

    if (first_nonzero < 0) {
        return std::unexpected(
            Error{ErrorCode::InvalidParameter, "coefficient table must contain at least one symbol"});
    }

    writer.write_u16(static_cast<uint16_t>(first_nonzero));
    writer.write_u16(static_cast<uint16_t>(last_nonzero));
    for (int symbol = first_nonzero; symbol <= last_nonzero; ++symbol) {
        writer.write_u16(table.symbol(symbol).freq);
    }
    return {};
}

[[nodiscard]] Result<void> write_lossy_coeff_table(ByteWriter& writer,
                                                   const LossyCoeffTable& table,
                                                   int num_symbols,
                                                   const LossyCoeffStreamConfig& config,
                                                   const LossyCoeffTable* previous_table) {
    if (config.adaptive_coefficient_tables) {
        return write_coefficient_table(writer, table, num_symbols, previous_table);
    }
    return write_legacy_coeff_table(writer, table, num_symbols);
}

[[nodiscard]] Result<EncodedCoeffContextStream> encode_coeff_context_stream(
    std::span<const DctBlockI16> blocks,
    std::span<const uint8_t> spans,
    int coeff_index,
    const CoeffContextAnalysis& analysis,
    const LossyCoeffTable& table,
    const SymbolCoding& coding,
    const LossyCoeffStreamConfig& config,
    bool use_significance_map) {
    EncodedCoeffContextStream stream;
    stream.use_significance_map = use_significance_map;
    stream.active_blocks = analysis.active_blocks;
    stream.nonzero_count = use_significance_map ? analysis.nonzero_count : analysis.active_blocks;

    if (use_significance_map && analysis.active_blocks > 0) {
        ByteWriter presence_writer;
        auto written = write_adaptive_coefficient_presence(presence_writer, analysis.presence);
        if (!written) {
            return std::unexpected(written.error());
        }
        stream.presence_bytes = presence_writer.finish();
    }

    if (stream.nonzero_count == 0) {
        return stream;
    }

    const bool elide_rans_stream = config.elide_single_symbol_streams &&
        single_symbol_from_table(table, coding.num_symbols).has_value();

    if (!elide_rans_stream) {
        RansEncoder<RANS_PRECISION_BITS> encoder;
        encoder.init();

        for (size_t reverse_index = blocks.size(); reverse_index > 0; --reverse_index) {
            const size_t block_index = reverse_index - 1;
            if (spans[block_index] <= coeff_index) {
                continue;
            }
            const int value = static_cast<int>(blocks[block_index][coeff_index]);
            if (use_significance_map && value == 0) {
                continue;
            }
            encoder.encode(table, coding.encode(value));
        }
        stream.rans_bytes = encoder.finish();
    }

    if (coding.split_magnitude_signs) {
        std::vector<uint8_t> signs;
        signs.reserve(analysis.nonzero_count);
        for (size_t block_index = 0; block_index < blocks.size(); ++block_index) {
            if (spans[block_index] <= coeff_index) {
                continue;
            }
            const int value = static_cast<int>(blocks[block_index][coeff_index]);
            if (value != 0) {
                signs.push_back(static_cast<uint8_t>(value < 0));
            }
        }
        stream.sign_mode = select_sign_mode(signs, config.use_adaptive_sign_streams);
        if (stream.sign_mode == kCoefficientSignModeRawPacked) {
            auto packed_signs = pack_coefficient_signs(signs);
            if (!packed_signs) {
                return std::unexpected(packed_signs.error());
            }
            stream.sign_bits = std::move(*packed_signs);
        }
    }

    return stream;
}

[[nodiscard]] Result<void> write_coeff_context_stream(
    ByteWriter& writer,
    const EncodedCoeffContextStream& stream,
    const LossyCoeffTable& table,
    const SymbolCoding& coding,
    const LossyCoeffStreamConfig& config) {
    if (stream.use_significance_map && stream.active_blocks > 0) {
        writer.write_bytes(stream.presence_bytes);
    }
    if (stream.nonzero_count == 0) {
        if (!stream.use_significance_map) {
            writer.write_u32(0);
        }
        return {};
    }

    const bool elide_rans_stream = config.elide_single_symbol_streams &&
        stream.nonzero_count > 0 &&
        single_symbol_from_table(table, coding.num_symbols).has_value();
    if (!elide_rans_stream) {
        writer.write_u32(static_cast<uint32_t>(stream.rans_bytes.size()));
        writer.write_bytes(stream.rans_bytes);
    }
    writer.write_bytes(stream.sign_bits);
    return {};
}

// #tilt: build the tilted-table cache for a merged payload, or
// nullopt when the config does not tilt. The cache borrows `tables`,
// so the caller must keep the tables alive while it is used.
[[nodiscard]] std::optional<TiltTableCache> tilt_cache_for(
    const LossyCoeffStreamConfig& config, std::span<const LossyCoeffTable> tables,
    const SymbolCoding& coding) {
    if (!config.use_tilted_tables) {
        return std::nullopt;
    }
    return TiltTableCache(tables, config.tilt_plane_group, coding.num_symbols,
                          coding.split_magnitude_signs);
}

// #rans: encode one coefficient position's magnitude symbols into a
// shared RansEncoder (V12 merged stream). The order is the same as
// encode_coeff_context_stream's: blocks in reverse order, skipping
// blocks whose span ends at or before this position and (with a
// significance map) zero values. The decoder derives the segment
// length from spans + presence, so no count is signalled.
// #tilt: when tilt is non-null (V13), each symbol is encoded with the
// tilted table for its block's prefix-energy bucket (the block's own
// coefficients at positions below this one, known at encode time);
// position 0 uses the base table.
void encode_merged_coeff_segment(RansEncoder<RANS_PRECISION_BITS>& encoder,
                                 std::span<const DctBlockI16> blocks,
                                 std::span<const uint8_t> spans,
                                 int coeff_index,
                                 const LossyCoeffTable& table,
                                 const SymbolCoding& coding,
                                 bool use_significance_map,
                                 const TiltTableCache* tilt = nullptr) {
    for (size_t reverse_index = blocks.size(); reverse_index > 0; --reverse_index) {
        const size_t block_index = reverse_index - 1;
        if (spans[block_index] <= coeff_index) {
            continue;
        }
        const int value = static_cast<int>(blocks[block_index][coeff_index]);
        if (use_significance_map && value == 0) {
            continue;
        }
        const LossyCoeffTable& table_for_symbol =
            tilt == nullptr
                ? table
                : tilt->table_for(
                      coeff_index,
                      tilt_energy_bucket(tilt_prefix_energy(blocks[block_index], coeff_index)));
        encoder.encode(table_for_symbol, coding.encode(value));
    }
}

// #rans: write one plane payload's coefficient streams as a single
// merged rANS stream (V12). Layout: presence bytes per position in
// order, then one u32 size + the merged stream, then sign bits per
// position in order. The tables are written by the caller (bank or
// sequential), exactly as in the per-position layout; only the stream
// section changes. Single-symbol elision does NOT apply here: an
// elided position's symbols code at ~0 bits in the merged stream
// (its table frequency is 4096/4096), which is what the prototype
// measured.
[[nodiscard]] Result<void> write_merged_plane_payload_streams(
    ByteWriter& writer,
    std::span<const DctBlockI16> blocks,
    std::span<const uint8_t> spans,
    std::span<const LossyCoeffTable> tables,
    std::span<const EncodedCoeffContextStream> streams,
    const SymbolCoding& coding,
    const TiltTableCache* tilt = nullptr) {
    for (size_t pos = 0; pos < streams.size(); ++pos) {
        if (streams[pos].use_significance_map && streams[pos].active_blocks > 0) {
            writer.write_bytes(streams[pos].presence_bytes);
        }
    }
    RansEncoder<RANS_PRECISION_BITS> encoder;
    encoder.init();
    for (size_t reverse_pos = streams.size(); reverse_pos > 0; --reverse_pos) {
        const size_t pos = reverse_pos - 1;
        encode_merged_coeff_segment(encoder, blocks, spans, static_cast<int>(pos),
                                    tables[pos], coding, streams[pos].use_significance_map, tilt);
    }
    const std::vector<uint8_t> merged = encoder.finish();
    writer.write_u32(static_cast<uint32_t>(merged.size()));
    writer.write_bytes(merged);
    for (size_t pos = 0; pos < streams.size(); ++pos) {
        writer.write_bytes(streams[pos].sign_bits);
    }
    return {};
}

// #rans: the shared-chroma form of the merged section. One segment
// per position holds the Cb symbols followed by the Cr symbols, both
// with the position's shared table (the prototype's segment order).
// Presence and sign bytes are written per position, Cb then Cr, the
// same relative order as the per-position layout.
[[nodiscard]] Result<void> write_merged_chroma_payload_streams(
    ByteWriter& writer,
    std::span<const DctBlockI16> cb_blocks,
    std::span<const DctBlockI16> cr_blocks,
    std::span<const uint8_t> spans,
    std::span<const LossyCoeffTable> tables,
    std::span<const EncodedCoeffContextStream> cb_streams,
    std::span<const EncodedCoeffContextStream> cr_streams,
    const SymbolCoding& coding,
    const TiltTableCache* tilt = nullptr) {
    for (size_t pos = 0; pos < tables.size(); ++pos) {
        if (cb_streams[pos].use_significance_map && cb_streams[pos].active_blocks > 0) {
            writer.write_bytes(cb_streams[pos].presence_bytes);
        }
        if (cr_streams[pos].use_significance_map && cr_streams[pos].active_blocks > 0) {
            writer.write_bytes(cr_streams[pos].presence_bytes);
        }
    }
    RansEncoder<RANS_PRECISION_BITS> encoder;
    encoder.init();
    for (size_t reverse_pos = tables.size(); reverse_pos > 0; --reverse_pos) {
        const size_t pos = reverse_pos - 1;
        encode_merged_coeff_segment(encoder, cb_blocks, spans, static_cast<int>(pos),
                                    tables[pos], coding, cb_streams[pos].use_significance_map,
                                    tilt);
        encode_merged_coeff_segment(encoder, cr_blocks, spans, static_cast<int>(pos),
                                    tables[pos], coding, cr_streams[pos].use_significance_map,
                                    tilt);
    }
    const std::vector<uint8_t> merged = encoder.finish();
    writer.write_u32(static_cast<uint32_t>(merged.size()));
    writer.write_bytes(merged);
    for (size_t pos = 0; pos < tables.size(); ++pos) {
        writer.write_bytes(cb_streams[pos].sign_bits);
        writer.write_bytes(cr_streams[pos].sign_bits);
    }
    return {};
}

[[nodiscard]] Result<size_t> decode_elided_single_symbol_stream(
    ByteReader& reader,
    std::span<const uint8_t> spans,
    int coeff_index,
    const SymbolCoding& coding,
    int symbol,
    std::span<const uint8_t> presence,
    uint8_t sign_mode,
    std::span<DctBlockI16> blocks,
    std::string_view label) {
    const int16_t value = coding.decode(symbol);
    size_t present_blocks = 0;
    size_t presence_index = 0;
    for (size_t block_index = 0; block_index < blocks.size(); ++block_index) {
        if (spans[block_index] <= coeff_index) {
            continue;
        }
        const bool is_present = presence.empty() || presence[presence_index++] != 0;
        if (!is_present) {
            blocks[block_index][coeff_index] = 0;
            continue;
        }
        blocks[block_index][coeff_index] = value;
        ++present_blocks;
    }

    if (coding.split_magnitude_signs && value != 0) {
        if (sign_mode == kCoefficientSignModeAllPositive) {
            return present_blocks;
        }
        if (sign_mode == kCoefficientSignModeAllNegative) {
            presence_index = 0;
            for (size_t block_index = 0; block_index < blocks.size(); ++block_index) {
                if (spans[block_index] <= coeff_index) {
                    continue;
                }
                const bool is_present = presence.empty() || presence[presence_index++] != 0;
                if (!is_present) {
                    continue;
                }
                blocks[block_index][coeff_index] = static_cast<int16_t>(-value);
            }
            return present_blocks;
        }
        if (sign_mode != kCoefficientSignModeRawPacked) {
            return std::unexpected(Error{ErrorCode::DecodeFailed,
                                         "lossy coefficient sign mode is invalid"});
        }

        auto sign_bits = read_packed_coefficient_signs(reader, present_blocks, label);
        if (!sign_bits) {
            return std::unexpected(sign_bits.error());
        }

        size_t sign_index = 0;
        presence_index = 0;
        for (size_t block_index = 0; block_index < blocks.size(); ++block_index) {
            if (spans[block_index] <= coeff_index) {
                continue;
            }
            const bool is_present = presence.empty() || presence[presence_index++] != 0;
            if (!is_present) {
                continue;
            }
            if ((*sign_bits)[sign_index++] != 0) {
                blocks[block_index][coeff_index] = static_cast<int16_t>(-value);
            }
        }
    }

    return present_blocks;
}

[[nodiscard]] Result<EncodedCoeffContextStream> read_coeff_context_stream(
    ByteReader& reader,
    std::span<const uint8_t> spans,
    int coeff_index,
    const LossyCoeffTable& table,
    const SymbolCoding& coding,
    std::span<DctBlockI16> blocks,
    std::string_view label,
    const LossyCoeffStreamConfig& config,
    bool use_significance_map,
    uint8_t sign_mode) {
    EncodedCoeffContextStream stream;
    const size_t active_blocks = count_active_blocks(spans, coeff_index);
    stream.active_blocks = active_blocks;
    stream.use_significance_map = use_significance_map;

    if (active_blocks == 0) {
        if (!use_significance_map) {
            auto encoded_size = reader.read_u32();
            if (!encoded_size) {
                return std::unexpected(encoded_size.error());
            }
            if (*encoded_size != 0) {
                return std::unexpected(Error{ErrorCode::RansError,
                                             "unexpected data for empty coefficient stream"});
            }
        }
        return stream;
    }

    std::vector<uint8_t> presence;
    if (use_significance_map) {
        auto presence_read = read_adaptive_coefficient_presence(reader, active_blocks, label);
        if (!presence_read) {
            return std::unexpected(presence_read.error());
        }
        presence = std::move(*presence_read);
        stream.nonzero_count = std::count(presence.begin(), presence.end(), static_cast<uint8_t>(1));
        if (stream.nonzero_count == 0) {
            return stream;
        }
    } else {
        stream.nonzero_count = active_blocks;
    }

    if (config.elide_single_symbol_streams) {
        auto symbol = single_symbol_from_table(table, coding.num_symbols);
        if (symbol) {
            auto decoded = decode_elided_single_symbol_stream(reader, spans, coeff_index, coding,
                                                              *symbol, presence, sign_mode, blocks,
                                                              label);
            if (!decoded) {
                return std::unexpected(decoded.error());
            }
            stream.nonzero_count = *decoded;
            return stream;
        }
    }

    auto encoded_size = reader.read_u32();
    if (!encoded_size) {
        return std::unexpected(encoded_size.error());
    }
    auto encoded = reader.read_bytes(*encoded_size);
    if (!encoded) {
        return std::unexpected(encoded.error());
    }

    RansDecoder<RANS_PRECISION_BITS> decoder;
    decoder.init(encoded->data(), encoded->size());
    if (!decoder.ok()) {
        return std::unexpected(Error{ErrorCode::RansError, "invalid rANS stream header"});
    }

    size_t nonzero_count = 0;
    size_t presence_index = 0;
    for (size_t block_index = 0; block_index < blocks.size(); ++block_index) {
        if (spans[block_index] <= coeff_index) {
            continue;
        }
        if (!presence.empty() && presence[presence_index++] == 0) {
            blocks[block_index][coeff_index] = 0;
            continue;
        }
        const int symbol = decoder.decode(table);
        if (!decoder.ok()) {
            return std::unexpected(Error{ErrorCode::RansError, "corrupt rANS stream"});
        }
        blocks[block_index][coeff_index] = coding.decode(symbol);
        nonzero_count += blocks[block_index][coeff_index] != 0 ? 1u : 0u;
    }

    if (coding.split_magnitude_signs) {
        if (sign_mode == kCoefficientSignModeRawPacked) {
            auto sign_bits = read_packed_coefficient_signs(reader, nonzero_count, label);
            if (!sign_bits) {
                return std::unexpected(sign_bits.error());
            }

            size_t sign_index = 0;
            presence_index = 0;
            for (size_t block_index = 0; block_index < blocks.size(); ++block_index) {
                if (spans[block_index] <= coeff_index) {
                    continue;
                }
                if (!presence.empty() && presence[presence_index++] == 0) {
                    continue;
                }
                auto& value = blocks[block_index][coeff_index];
                if (value == 0) {
                    continue;
                }
                if ((*sign_bits)[sign_index++] != 0) {
                    value = static_cast<int16_t>(-value);
                }
            }
        } else if (sign_mode == kCoefficientSignModeAllNegative) {
            for (size_t block_index = 0; block_index < blocks.size(); ++block_index) {
                auto& value = blocks[block_index][coeff_index];
                if (value > 0) {
                    value = static_cast<int16_t>(-value);
                }
            }
        } else if (sign_mode != kCoefficientSignModeAllPositive) {
            return std::unexpected(Error{ErrorCode::DecodeFailed,
                                         "lossy coefficient sign mode is invalid"});
        }
    }

    return stream;
}

// #rans: decode one position's magnitudes from a shared merged rANS
// decoder (V12). Presence (empty when no significance map) and the
// spans determine how many symbols this segment holds; the caller
// reads all presence bytes before the merged stream. Returns the
// nonzero count, which sizes the packed sign read that follows.
// #tilt: when tilt is non-null (V13), each symbol is decoded with
// the tilted table for its block's prefix-energy bucket (positions
// below this one were decoded in earlier segments, so the bucket
// matches the encoder's); position 0 uses the base table.
[[nodiscard]] Result<size_t> decode_merged_coeff_segment(
    RansDecoder<RANS_PRECISION_BITS>& decoder,
    std::span<const uint8_t> spans,
    int coeff_index,
    const LossyCoeffTable& table,
    const SymbolCoding& coding,
    std::span<const uint8_t> presence,
    std::span<DctBlockI16> blocks,
    const TiltTableCache* tilt = nullptr) {
    size_t nonzero_count = 0;
    size_t presence_index = 0;
    for (size_t block_index = 0; block_index < blocks.size(); ++block_index) {
        if (spans[block_index] <= coeff_index) {
            continue;
        }
        if (!presence.empty() && presence[presence_index++] == 0) {
            blocks[block_index][coeff_index] = 0;
            continue;
        }
        const LossyCoeffTable& table_for_symbol =
            tilt == nullptr
                ? table
                : tilt->table_for(
                      coeff_index,
                      tilt_energy_bucket(tilt_prefix_energy(blocks[block_index], coeff_index)));
        const int symbol = decoder.decode(table_for_symbol);
        if (!decoder.ok()) {
            return std::unexpected(Error{ErrorCode::RansError, "corrupt merged rANS stream"});
        }
        blocks[block_index][coeff_index] = coding.decode(symbol);
        nonzero_count += blocks[block_index][coeff_index] != 0 ? 1u : 0u;
    }
    return nonzero_count;
}

// #rans: read and apply one position's packed sign bits after its
// magnitudes were decoded from the merged stream (V12). Mirrors the
// split-sign handling of read_coeff_context_stream, minus the elided
// single-symbol path (V12 never elides).
[[nodiscard]] Result<void> apply_merged_coeff_signs(
    ByteReader& reader,
    std::span<const uint8_t> spans,
    int coeff_index,
    const SymbolCoding& coding,
    std::span<const uint8_t> presence,
    size_t nonzero_count,
    uint8_t sign_mode,
    std::span<DctBlockI16> blocks,
    std::string_view label) {
    if (!coding.split_magnitude_signs) {
        return {};
    }
    if (sign_mode == kCoefficientSignModeRawPacked) {
        auto sign_bits = read_packed_coefficient_signs(reader, nonzero_count, label);
        if (!sign_bits) {
            return std::unexpected(sign_bits.error());
        }
        size_t sign_index = 0;
        size_t presence_index = 0;
        for (size_t block_index = 0; block_index < blocks.size(); ++block_index) {
            if (spans[block_index] <= coeff_index) {
                continue;
            }
            if (!presence.empty() && presence[presence_index++] == 0) {
                continue;
            }
            auto& value = blocks[block_index][coeff_index];
            if (value == 0) {
                continue;
            }
            if ((*sign_bits)[sign_index++] != 0) {
                value = static_cast<int16_t>(-value);
            }
        }
        return {};
    }
    if (sign_mode == kCoefficientSignModeAllNegative) {
        for (size_t block_index = 0; block_index < blocks.size(); ++block_index) {
            auto& value = blocks[block_index][coeff_index];
            if (value > 0) {
                value = static_cast<int16_t>(-value);
            }
        }
        return {};
    }
    if (sign_mode != kCoefficientSignModeAllPositive) {
        return std::unexpected(Error{ErrorCode::DecodeFailed,
                                     "lossy coefficient sign mode is invalid"});
    }
    return {};
}

// #rans: read one plane payload's merged stream section (V12):
// presence bytes per position in order, then one u32 size + the
// merged rANS stream, then sign bits per position in order. All
// presence bytes precede the stream because the segment lengths
// derive from them.
[[nodiscard]] Result<void> read_merged_plane_payload_streams(
    ByteReader& reader,
    std::span<const uint8_t> spans,
    std::span<const LossyCoeffTable> tables,
    const SymbolCoding& coding,
    std::span<const uint8_t> significance_flags,
    std::span<const uint8_t> sign_modes,
    std::span<DctBlockI16> blocks,
    const TiltTableCache* tilt = nullptr) {
    const int coeff_limit = static_cast<int>(tables.size());
    std::vector<std::vector<uint8_t>> presences(static_cast<size_t>(coeff_limit));
    for (int pos = 0; pos < coeff_limit; ++pos) {
        const size_t active = count_active_blocks(spans, pos);
        if (significance_flags[static_cast<size_t>(pos)] != 0 && active > 0) {
            auto presence = read_adaptive_coefficient_presence(reader, active, "lossy");
            if (!presence) {
                return std::unexpected(presence.error());
            }
            presences[static_cast<size_t>(pos)] = std::move(*presence);
        }
    }
    auto encoded_size = reader.read_u32();
    if (!encoded_size) {
        return std::unexpected(encoded_size.error());
    }
    auto encoded = reader.read_bytes(*encoded_size);
    if (!encoded) {
        return std::unexpected(encoded.error());
    }
    RansDecoder<RANS_PRECISION_BITS> decoder;
    decoder.init(encoded->data(), encoded->size());
    if (!decoder.ok()) {
        return std::unexpected(Error{ErrorCode::RansError, "invalid merged rANS stream header"});
    }
    for (int pos = 0; pos < coeff_limit; ++pos) {
        auto nonzero = decode_merged_coeff_segment(
            decoder, spans, pos, tables[static_cast<size_t>(pos)], coding,
            presences[static_cast<size_t>(pos)], blocks, tilt);
        if (!nonzero) {
            return std::unexpected(nonzero.error());
        }
        auto applied = apply_merged_coeff_signs(
            reader, spans, pos, coding, presences[static_cast<size_t>(pos)], *nonzero,
            sign_modes[static_cast<size_t>(pos)], blocks, "lossy");
        if (!applied) {
            return std::unexpected(applied.error());
        }
    }
    if (!decoder.ok()) {
        return std::unexpected(Error{ErrorCode::RansError, "corrupt merged rANS stream"});
    }
    return {};
}

// #rans: the shared-chroma form of the merged section reader. One
// segment per position holds the Cb symbols followed by the Cr
// symbols; presence and sign bytes are read per position, Cb then
// Cr, the same relative order as the writer.
[[nodiscard]] Result<void> read_merged_chroma_payload_streams(
    ByteReader& reader,
    std::span<const uint8_t> spans,
    std::span<const LossyCoeffTable> tables,
    const SymbolCoding& coding,
    std::span<const uint8_t> significance_flags,
    std::span<const uint8_t> cb_sign_modes,
    std::span<const uint8_t> cr_sign_modes,
    std::span<DctBlockI16> cb_blocks,
    std::span<DctBlockI16> cr_blocks,
    const TiltTableCache* tilt = nullptr) {
    const int coeff_limit = static_cast<int>(tables.size());
    std::vector<std::vector<uint8_t>> cb_presences(static_cast<size_t>(coeff_limit));
    std::vector<std::vector<uint8_t>> cr_presences(static_cast<size_t>(coeff_limit));
    for (int pos = 0; pos < coeff_limit; ++pos) {
        const size_t active = count_active_blocks(spans, pos);
        if (significance_flags[static_cast<size_t>(pos)] != 0 && active > 0) {
            auto cb_presence = read_adaptive_coefficient_presence(reader, active, "lossy");
            if (!cb_presence) {
                return std::unexpected(cb_presence.error());
            }
            cb_presences[static_cast<size_t>(pos)] = std::move(*cb_presence);
            auto cr_presence = read_adaptive_coefficient_presence(reader, active, "lossy");
            if (!cr_presence) {
                return std::unexpected(cr_presence.error());
            }
            cr_presences[static_cast<size_t>(pos)] = std::move(*cr_presence);
        }
    }
    auto encoded_size = reader.read_u32();
    if (!encoded_size) {
        return std::unexpected(encoded_size.error());
    }
    auto encoded = reader.read_bytes(*encoded_size);
    if (!encoded) {
        return std::unexpected(encoded.error());
    }
    RansDecoder<RANS_PRECISION_BITS> decoder;
    decoder.init(encoded->data(), encoded->size());
    if (!decoder.ok()) {
        return std::unexpected(Error{ErrorCode::RansError, "invalid merged rANS stream header"});
    }
    for (int pos = 0; pos < coeff_limit; ++pos) {
        // rANS is LIFO: the encoder pushes the Cb segment then the
        // Cr segment, so the decoder pops Cr first, then Cb. The
        // sign payloads are byte-reader data (not rANS), so they
        // still apply Cb then Cr in layout order below.
        auto cr_nonzero = decode_merged_coeff_segment(
            decoder, spans, pos, tables[static_cast<size_t>(pos)], coding,
            cr_presences[static_cast<size_t>(pos)], cr_blocks, tilt);
        if (!cr_nonzero) {
            return std::unexpected(cr_nonzero.error());
        }
        auto cb_nonzero = decode_merged_coeff_segment(
            decoder, spans, pos, tables[static_cast<size_t>(pos)], coding,
            cb_presences[static_cast<size_t>(pos)], cb_blocks, tilt);
        if (!cb_nonzero) {
            return std::unexpected(cb_nonzero.error());
        }
        auto cb_applied = apply_merged_coeff_signs(
            reader, spans, pos, coding, cb_presences[static_cast<size_t>(pos)], *cb_nonzero,
            cb_sign_modes[static_cast<size_t>(pos)], cb_blocks, "lossy");
        if (!cb_applied) {
            return std::unexpected(cb_applied.error());
        }
        auto cr_applied = apply_merged_coeff_signs(
            reader, spans, pos, coding, cr_presences[static_cast<size_t>(pos)], *cr_nonzero,
            cr_sign_modes[static_cast<size_t>(pos)], cr_blocks, "lossy");
        if (!cr_applied) {
            return std::unexpected(cr_applied.error());
        }
    }
    if (!decoder.ok()) {
        return std::unexpected(Error{ErrorCode::RansError, "corrupt merged rANS stream"});
    }
    return {};
}

[[nodiscard]] Result<LossyCoeffTable> read_lossy_coeff_table(
    ByteReader& reader,
    const SymbolCoding& coding,
    const LossyCoeffStreamConfig& config,
    const LossyCoeffTable* previous_table) {
    if (config.adaptive_coefficient_tables) {
        return read_coefficient_table(reader, coding.num_symbols, "lossy", coding.offset,
                                      coding.split_magnitude_signs, previous_table);
    }

    auto first_read = reader.read_u16();
    auto last_read = reader.read_u16();
    if (!first_read || !last_read) {
        return std::unexpected(Error{ErrorCode::TruncatedInput, "missing rANS symbol range"});
    }

    const int first = *first_read;
    const int last = *last_read;
    if (first > last || first < 0 || last >= coding.num_symbols) {
        return std::unexpected(Error{ErrorCode::RansError, "invalid rANS symbol range"});
    }

    std::vector<uint32_t> counts(static_cast<size_t>(coding.num_symbols), 0);
    for (int symbol = first; symbol <= last; ++symbol) {
        auto freq = reader.read_u16();
        if (!freq) {
            return std::unexpected(freq.error());
        }
        counts[static_cast<size_t>(symbol)] = *freq;
    }

    LossyCoeffTable table;
    table.build_from_counts(counts.data(), coding.num_symbols);
    return table;
}

[[nodiscard]] std::vector<uint32_t> build_plane_counts(
    std::span<const DctBlockI16> blocks,
    std::span<const uint8_t> spans,
    int coeff_index,
    const SymbolCoding& coding,
    bool skip_zeros) {
    std::vector<uint32_t> counts(static_cast<size_t>(coding.num_symbols), 0);
    for (size_t block_index = 0; block_index < blocks.size(); ++block_index) {
        if (spans[block_index] <= coeff_index) {
            continue;
        }
        const int value = static_cast<int>(blocks[block_index][coeff_index]);
        if (skip_zeros && value == 0) {
            continue;
        }
        counts[static_cast<size_t>(coding.encode(value))]++;
    }
    return counts;
}

[[nodiscard]] std::vector<uint32_t> build_chroma_counts(
    std::span<const DctBlockI16> cb_blocks,
    std::span<const DctBlockI16> cr_blocks,
    std::span<const uint8_t> spans,
    int coeff_index,
    const SymbolCoding& coding,
    bool skip_zeros) {
    std::vector<uint32_t> counts(static_cast<size_t>(coding.num_symbols), 0);
    for (size_t block_index = 0; block_index < cb_blocks.size(); ++block_index) {
        if (spans[block_index] <= coeff_index) {
            continue;
        }
        const int cb_value = static_cast<int>(cb_blocks[block_index][coeff_index]);
        const int cr_value = static_cast<int>(cr_blocks[block_index][coeff_index]);
        if (!skip_zeros || cb_value != 0) {
            counts[static_cast<size_t>(coding.encode(cb_value))]++;
        }
        if (!skip_zeros || cr_value != 0) {
            counts[static_cast<size_t>(coding.encode(cr_value))]++;
        }
    }
    return counts;
}

[[nodiscard]] std::vector<LossyCoeffTable> build_plane_band_tables(
    std::span<const DctBlockI16> blocks,
    std::span<const uint8_t> spans,
    std::span<const EncodedCoeffContextStream> streams,
    const SymbolCoding& coding) {
    const int coeff_limit = static_cast<int>(streams.size());
    const int band_count = coeff_band_count(coeff_limit);
    std::vector<std::vector<uint32_t>> band_counts(
        static_cast<size_t>(band_count),
        std::vector<uint32_t>(static_cast<size_t>(coding.num_symbols), 0));
    for (int pos = 0; pos < coeff_limit; ++pos) {
        if (streams[static_cast<size_t>(pos)].active_blocks == 0) {
            continue;
        }
        const std::vector<uint32_t> counts = build_plane_counts(
            blocks, spans, pos, coding, streams[static_cast<size_t>(pos)].use_significance_map);
        std::vector<uint32_t>& pooled =
            band_counts[static_cast<size_t>(coeff_band_of(pos))];
        for (size_t symbol = 0; symbol < pooled.size(); ++symbol) {
            pooled[symbol] += counts[symbol];
        }
    }
    std::vector<LossyCoeffTable> band_tables;
    band_tables.reserve(static_cast<size_t>(band_count));
    for (int band = 0; band < band_count; ++band) {
        uint64_t total = 0;
        for (const uint32_t count : band_counts[static_cast<size_t>(band)]) {
            total += count;
        }
        LossyCoeffTable table;
        if (total == 0) {
            // Band with no data (all positions inactive or all-zero in
            // sparse mode): a single-symbol table, as the per-position
            // path uses — never a uniform table, which would serialize
            // thousands of symbols into the bank.
            table = make_single_symbol_table(coding);
        } else {
            table.build_from_counts(band_counts[static_cast<size_t>(band)].data(),
                                    coding.num_symbols);
        }
        band_tables.push_back(std::move(table));
    }
    return band_tables;
}

[[nodiscard]] std::vector<LossyCoeffTable> build_chroma_band_tables(
    std::span<const DctBlockI16> cb_blocks,
    std::span<const DctBlockI16> cr_blocks,
    std::span<const uint8_t> spans,
    std::span<const EncodedCoeffContextStream> cb_streams,
    const SymbolCoding& coding) {
    const int coeff_limit = static_cast<int>(cb_streams.size());
    const int band_count = coeff_band_count(coeff_limit);
    std::vector<std::vector<uint32_t>> band_counts(
        static_cast<size_t>(band_count),
        std::vector<uint32_t>(static_cast<size_t>(coding.num_symbols), 0));
    for (int pos = 0; pos < coeff_limit; ++pos) {
        if (cb_streams[static_cast<size_t>(pos)].active_blocks == 0) {
            continue;
        }
        const std::vector<uint32_t> counts = build_chroma_counts(
            cb_blocks, cr_blocks, spans, pos, coding,
            cb_streams[static_cast<size_t>(pos)].use_significance_map);
        std::vector<uint32_t>& pooled =
            band_counts[static_cast<size_t>(coeff_band_of(pos))];
        for (size_t symbol = 0; symbol < pooled.size(); ++symbol) {
            pooled[symbol] += counts[symbol];
        }
    }
    std::vector<LossyCoeffTable> band_tables;
    band_tables.reserve(static_cast<size_t>(band_count));
    for (int band = 0; band < band_count; ++band) {
        uint64_t total = 0;
        for (const uint32_t count : band_counts[static_cast<size_t>(band)]) {
            total += count;
        }
        LossyCoeffTable table;
        if (total == 0) {
            table = make_single_symbol_table(coding);
        } else {
            table.build_from_counts(band_counts[static_cast<size_t>(band)].data(),
                                    coding.num_symbols);
        }
        band_tables.push_back(std::move(table));
    }
    return band_tables;
}

[[nodiscard]] bool same_coeff_table(const LossyCoeffTable& lhs,
                                    const LossyCoeffTable& rhs,
                                    int num_symbols) {
    for (int symbol = 0; symbol < num_symbols; ++symbol) {
        if (lhs.symbol(symbol).freq != rhs.symbol(symbol).freq) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] uint64_t coeff_table_distance(const LossyCoeffTable& lhs,
                                            const LossyCoeffTable& rhs,
                                            int num_symbols) {
    uint64_t distance = 0;
    for (int symbol = 0; symbol < num_symbols; ++symbol) {
        const int lhs_freq = lhs.symbol(symbol).freq;
        const int rhs_freq = rhs.symbol(symbol).freq;
        distance += static_cast<uint64_t>(std::abs(lhs_freq - rhs_freq));
    }
    return distance;
}

[[nodiscard]] uint64_t coeff_table_hash(const LossyCoeffTable& table, int num_symbols) {
    uint64_t hash = 1469598103934665603ull ^ static_cast<uint64_t>(num_symbols);
    for (int symbol = 0; symbol < num_symbols; ++symbol) {
        hash ^= table.symbol(symbol).freq;
        hash *= 1099511628211ull;
    }
    return hash;
}

// #sa: per-position table hash + pairwise distance cache for cluster
// candidate collection. Equality is hash-gated but verified exactly;
// distances are exact and cached until a position's table changes.
// Candidate order and tie-breaking match the uncached collection.
struct TableCandidateCache {
    int num_symbols = 0;
    std::vector<uint64_t> hashes;
    std::vector<uint64_t> distances;
    std::vector<char> distance_valid;

    void init(std::span<const LossyCoeffTable> tables, int symbols) {
        num_symbols = symbols;
        hashes.clear();
        hashes.reserve(tables.size());
        for (const auto& table : tables) {
            hashes.push_back(coeff_table_hash(table, num_symbols));
        }
        distances.assign(tables.size() * tables.size(), 0);
        distance_valid.assign(tables.size() * tables.size(), 0);
    }

    void invalidate(size_t pos) {
        const size_t n = hashes.size();
        for (size_t i = 0; i < n; ++i) {
            distance_valid[pos * n + i] = 0;
            distance_valid[i * n + pos] = 0;
        }
    }

    // Position pos now holds the same table as source_pos.
    void set_from(size_t pos, size_t source_pos) {
        if (pos == source_pos) {
            return;
        }
        hashes[pos] = hashes[source_pos];
        invalidate(pos);
    }

    [[nodiscard]] bool same_table(std::span<const LossyCoeffTable> tables,
                                  size_t lhs,
                                  size_t rhs) const {
        return hashes[lhs] == hashes[rhs] &&
               same_coeff_table(tables[lhs], tables[rhs], num_symbols);
    }

    [[nodiscard]] uint64_t distance(std::span<const LossyCoeffTable> tables,
                                    size_t lhs,
                                    size_t rhs) {
        const size_t n = hashes.size();
        const size_t key = lhs * n + rhs;
        if (!distance_valid[key]) {
            const uint64_t value =
                coeff_table_distance(tables[lhs], tables[rhs], num_symbols);
            distances[key] = value;
            distances[rhs * n + lhs] = value;
            distance_valid[key] = 1;
            distance_valid[rhs * n + lhs] = 1;
        }
        return distances[key];
    }

    [[nodiscard]] std::vector<size_t> candidates(std::span<const LossyCoeffTable> tables,
                                                 size_t current_index) {
        struct Candidate {
            size_t index = 0;
            uint64_t distance = 0;
        };
        std::vector<Candidate> found;
        found.reserve(tables.size());
        for (size_t candidate_index = 0; candidate_index < tables.size(); ++candidate_index) {
            if (candidate_index == current_index ||
                same_table(tables, current_index, candidate_index)) {
                continue;
            }
            bool already_listed = false;
            for (const Candidate& candidate : found) {
                if (same_table(tables, candidate.index, candidate_index)) {
                    already_listed = true;
                    break;
                }
            }
            if (already_listed) {
                continue;
            }
            found.push_back(Candidate{
                .index = candidate_index,
                .distance = distance(tables, current_index, candidate_index),
            });
        }
        std::sort(found.begin(), found.end(),
                  [](const Candidate& lhs, const Candidate& rhs) {
                      if (lhs.distance != rhs.distance) {
                          return lhs.distance < rhs.distance;
                      }
                      return lhs.index < rhs.index;
                  });
        if (found.size() > kTableClusterCandidateLimit) {
            found.resize(kTableClusterCandidateLimit);
        }
        std::vector<size_t> indices;
        indices.reserve(found.size());
        for (const Candidate& candidate : found) {
            indices.push_back(candidate.index);
        }
        return indices;
    }
};

[[nodiscard]] bool table_supports_counts(const LossyCoeffTable& table,
                                         std::span<const uint32_t> counts) {
    for (size_t symbol = 0; symbol < counts.size(); ++symbol) {
        if (counts[symbol] == 0) {
            continue;
        }
        if (table.symbol(static_cast<int>(symbol)).freq == 0) {
            return false;
        }
    }
    return true;
}

// #sa: cached serialized bank payload size. Holds each position's
// serialized table bytes and stream size once; a trial (cluster
// candidate, pooled band, parametric group) overrides only the
// positions it changes instead of re-serializing the whole bank and
// copying every stream per candidate.
struct PayloadOverride {
    size_t pos = 0;
    std::vector<uint8_t> table_bytes;
    size_t stream_size = 0;
};

struct BankPayloadCache {
    std::vector<std::vector<uint8_t>> table_bytes;
    std::vector<size_t> stream_sizes;
    size_t stream_total = 0;

    [[nodiscard]] size_t total() const {
        return serialized_coefficient_table_bank_size(table_bytes) + stream_total;
    }

    void set_stream_size(size_t pos, size_t size) {
        stream_total = stream_total - stream_sizes[pos] + size;
        stream_sizes[pos] = size;
    }

    [[nodiscard]] size_t trial_total(std::span<const PayloadOverride> overrides) const {
        std::vector<std::vector<uint8_t>> trial_bytes = table_bytes;
        size_t trial_stream_total = stream_total;
        for (const auto& override_entry : overrides) {
            trial_bytes[override_entry.pos] = override_entry.table_bytes;
            trial_stream_total = trial_stream_total - stream_sizes[override_entry.pos] +
                                 override_entry.stream_size;
        }
        return serialized_coefficient_table_bank_size(trial_bytes) + trial_stream_total;
    }

    void apply(std::span<PayloadOverride> overrides) {
        for (auto& override_entry : overrides) {
            table_bytes[override_entry.pos] = std::move(override_entry.table_bytes);
            set_stream_size(override_entry.pos, override_entry.stream_size);
        }
    }
};

[[nodiscard]] Result<BankPayloadCache> make_plane_bank_cache(
    std::span<const LossyCoeffTable> tables,
    std::span<const EncodedCoeffContextStream> streams,
    const SymbolCoding& coding,
    const LossyCoeffStreamConfig& config,
    std::span<const std::optional<ParametricM3>> params = {}) {
    BankPayloadCache cache;
    cache.table_bytes.reserve(tables.size());
    cache.stream_sizes.reserve(tables.size());
    for (size_t pos = 0; pos < tables.size(); ++pos) {
        const std::optional<ParametricM3> param =
            pos < params.size() ? params[pos] : std::nullopt;
        auto bytes = serialize_coefficient_table(tables[pos], coding.num_symbols, param);
        if (!bytes) {
            return std::unexpected(bytes.error());
        }
        cache.table_bytes.push_back(std::move(*bytes));
        const size_t size = coeff_context_stream_size(streams[pos], tables[pos], coding, config);
        cache.stream_sizes.push_back(size);
        cache.stream_total += size;
    }
    return cache;
}

[[nodiscard]] Result<BankPayloadCache> make_chroma_bank_cache(
    std::span<const LossyCoeffTable> tables,
    std::span<const EncodedCoeffContextStream> cb_streams,
    std::span<const EncodedCoeffContextStream> cr_streams,
    const SymbolCoding& coding,
    const LossyCoeffStreamConfig& config,
    std::span<const std::optional<ParametricM3>> params = {}) {
    BankPayloadCache cache;
    cache.table_bytes.reserve(tables.size());
    cache.stream_sizes.reserve(tables.size());
    for (size_t pos = 0; pos < tables.size(); ++pos) {
        const std::optional<ParametricM3> param =
            pos < params.size() ? params[pos] : std::nullopt;
        auto bytes = serialize_coefficient_table(tables[pos], coding.num_symbols, param);
        if (!bytes) {
            return std::unexpected(bytes.error());
        }
        cache.table_bytes.push_back(std::move(*bytes));
        const size_t size =
            coeff_context_stream_size(cb_streams[pos], tables[pos], coding, config) +
            coeff_context_stream_size(cr_streams[pos], tables[pos], coding, config);
        cache.stream_sizes.push_back(size);
        cache.stream_total += size;
    }
    return cache;
}

// Pooled-band variant (plane): re-encode every active position with its
// log-band pooled table and keep the whole variant only if the total
// serialized payload (bank + streams) is strictly smaller than the
// current best. Evaluated wholesale — a greedy per-position swap cannot
// see the win, because the saving comes from bank dedup once many
// positions share one table. Each position keeps its own
// significance-map mode; the pooled counts contain that position's
// counts in its own mode, so the band table supports them (checked
// explicitly anyway).
[[nodiscard]] Result<bool> try_pooled_plane_band_tables(
    std::span<const DctBlockI16> blocks,
    std::span<const uint8_t> spans,
    std::span<LossyCoeffTable> tables,
    std::span<EncodedCoeffContextStream> streams,
    const SymbolCoding& coding,
    const LossyCoeffStreamConfig& config,
    BankPayloadCache& cache,
    size_t& best_payload_size) {
    const std::vector<LossyCoeffTable> band_tables =
        build_plane_band_tables(blocks, spans, streams, coding);
    std::vector<std::optional<std::vector<uint8_t>>> band_bytes(band_tables.size());
    std::vector<PayloadOverride> overrides;
    std::vector<std::pair<size_t, EncodedCoeffContextStream>> new_streams;
    for (size_t pos = 0; pos < tables.size(); ++pos) {
        if (streams[pos].active_blocks == 0) {
            continue;
        }
        const size_t band = static_cast<size_t>(coeff_band_of(static_cast<int>(pos)));
        const LossyCoeffTable& band_table = band_tables[band];
        if (same_coeff_table(tables[pos], band_table, coding.num_symbols)) {
            continue;
        }
        const std::vector<uint32_t> counts = build_plane_counts(
            blocks, spans, static_cast<int>(pos), coding, streams[pos].use_significance_map);
        if (!table_supports_counts(band_table, counts)) {
            continue;
        }
        const CoeffContextAnalysis analysis = analyze_coeff_context(
            blocks, spans, static_cast<int>(pos), streams[pos].use_significance_map);
        auto trial_stream = encode_coeff_context_stream(
            blocks, spans, static_cast<int>(pos), analysis, band_table, coding, config,
            streams[pos].use_significance_map);
        if (!trial_stream) {
            return std::unexpected(trial_stream.error());
        }
        if (!band_bytes[band]) {
            auto bytes = serialize_coefficient_table(band_table, coding.num_symbols);
            if (!bytes) {
                return std::unexpected(bytes.error());
            }
            band_bytes[band] = std::move(*bytes);
        }
        overrides.push_back(PayloadOverride{
            .pos = pos,
            .table_bytes = *band_bytes[band],
            .stream_size = coeff_context_stream_size(*trial_stream, band_table, coding, config),
        });
        new_streams.emplace_back(pos, std::move(*trial_stream));
    }
    const size_t trial_size = cache.trial_total(overrides);
    if (trial_size < best_payload_size) {
        for (auto& [pos, stream] : new_streams) {
            tables[pos] =
                band_tables[static_cast<size_t>(coeff_band_of(static_cast<int>(pos)))];
            streams[pos] = std::move(stream);
        }
        cache.apply(overrides);
        best_payload_size = trial_size;
        return true;
    }
    return false;
}

// Pooled-band variant (chroma): same wholesale evaluation, one band
// table per position shared by the Cb and Cr streams of that position.
[[nodiscard]] Result<bool> try_pooled_chroma_band_tables(
    std::span<const DctBlockI16> cb_blocks,
    std::span<const DctBlockI16> cr_blocks,
    std::span<const uint8_t> spans,
    std::span<LossyCoeffTable> tables,
    std::span<EncodedCoeffContextStream> cb_streams,
    std::span<EncodedCoeffContextStream> cr_streams,
    const SymbolCoding& coding,
    const LossyCoeffStreamConfig& config,
    BankPayloadCache& cache,
    size_t& best_payload_size) {
    const std::vector<LossyCoeffTable> band_tables =
        build_chroma_band_tables(cb_blocks, cr_blocks, spans, cb_streams, coding);
    std::vector<std::optional<std::vector<uint8_t>>> band_bytes(band_tables.size());
    std::vector<PayloadOverride> overrides;
    struct NewStreams {
        size_t pos;
        EncodedCoeffContextStream cb;
        EncodedCoeffContextStream cr;
    };
    std::vector<NewStreams> new_streams;
    for (size_t pos = 0; pos < tables.size(); ++pos) {
        if (cb_streams[pos].active_blocks == 0) {
            continue;
        }
        const size_t band = static_cast<size_t>(coeff_band_of(static_cast<int>(pos)));
        const LossyCoeffTable& band_table = band_tables[band];
        if (same_coeff_table(tables[pos], band_table, coding.num_symbols)) {
            continue;
        }
        const std::vector<uint32_t> counts = build_chroma_counts(
            cb_blocks, cr_blocks, spans, static_cast<int>(pos), coding,
            cb_streams[pos].use_significance_map);
        if (!table_supports_counts(band_table, counts)) {
            continue;
        }
        const CoeffContextAnalysis cb_analysis = analyze_coeff_context(
            cb_blocks, spans, static_cast<int>(pos), cb_streams[pos].use_significance_map);
        const CoeffContextAnalysis cr_analysis = analyze_coeff_context(
            cr_blocks, spans, static_cast<int>(pos), cb_streams[pos].use_significance_map);
        auto trial_cb_stream = encode_coeff_context_stream(
            cb_blocks, spans, static_cast<int>(pos), cb_analysis, band_table, coding, config,
            cb_streams[pos].use_significance_map);
        if (!trial_cb_stream) {
            return std::unexpected(trial_cb_stream.error());
        }
        auto trial_cr_stream = encode_coeff_context_stream(
            cr_blocks, spans, static_cast<int>(pos), cr_analysis, band_table, coding, config,
            cb_streams[pos].use_significance_map);
        if (!trial_cr_stream) {
            return std::unexpected(trial_cr_stream.error());
        }
        if (!band_bytes[band]) {
            auto bytes = serialize_coefficient_table(band_table, coding.num_symbols);
            if (!bytes) {
                return std::unexpected(bytes.error());
            }
            band_bytes[band] = std::move(*bytes);
        }
        overrides.push_back(PayloadOverride{
            .pos = pos,
            .table_bytes = *band_bytes[band],
            .stream_size = coeff_context_stream_size(*trial_cb_stream, band_table, coding, config) +
                           coeff_context_stream_size(*trial_cr_stream, band_table, coding, config),
        });
        new_streams.push_back(NewStreams{pos, std::move(*trial_cb_stream),
                                         std::move(*trial_cr_stream)});
    }
    const size_t trial_size = cache.trial_total(overrides);
    if (trial_size < best_payload_size) {
        for (auto& entry : new_streams) {
            tables[entry.pos] =
                band_tables[static_cast<size_t>(coeff_band_of(static_cast<int>(entry.pos)))];
            cb_streams[entry.pos] = std::move(entry.cb);
            cr_streams[entry.pos] = std::move(entry.cr);
        }
        cache.apply(overrides);
        best_payload_size = trial_size;
        return true;
    }
    return false;
}

// #m3: group positions by the serialized bytes of their current table
// (the bank's dedup key), then try one fitted parametric entry per
// group. Positions in a group share one bank entry, so they convert or
// stay together. The fit pools each position's own counts in its own
// significance-map mode; the fitted table must support the pooled
// counts, and the group converts only if the total serialized payload
// (bank + streams, measured with true rANS-coded sizes) is strictly
// smaller. Winning-only per group: a bad fit stays a regular table.
[[nodiscard]] Result<bool> try_parametric_m3_plane_tables(
    std::span<const DctBlockI16> blocks,
    std::span<const uint8_t> spans,
    std::span<LossyCoeffTable> tables,
    std::span<EncodedCoeffContextStream> streams,
    std::span<std::optional<ParametricM3>> params,
    const SymbolCoding& coding,
    const LossyCoeffStreamConfig& config,
    BankPayloadCache& cache,
    size_t& best_payload_size) {
    // Group keys are the cached serialized bytes of the current
    // tables (params are all unset on entry).
    std::vector<std::vector<size_t>> groups;
    std::vector<std::vector<uint8_t>> group_keys;
    for (size_t pos = 0; pos < tables.size(); ++pos) {
        if (streams[pos].active_blocks == 0) {
            continue;
        }
        const std::vector<uint8_t>& key = cache.table_bytes[pos];
        size_t group_index = 0;
        while (group_index < groups.size() && group_keys[group_index] != key) {
            ++group_index;
        }
        if (group_index == groups.size()) {
            groups.push_back({});
            group_keys.push_back(key);
        }
        groups[group_index].push_back(pos);
    }

    bool changed = false;
    for (const auto& group : groups) {
        std::vector<uint32_t> pooled(static_cast<size_t>(coding.num_symbols), 0);
        for (size_t pos : group) {
            const std::vector<uint32_t> counts = build_plane_counts(
                blocks, spans, static_cast<int>(pos), coding, streams[pos].use_significance_map);
            for (size_t symbol = 0; symbol < counts.size(); ++symbol) {
                pooled[symbol] += counts[symbol];
            }
        }
        auto fitted_params =
            fit_parametric_m3(pooled, coding.offset, coding.split_magnitude_signs);
        if (!fitted_params) {
            continue;
        }
        const LossyCoeffTable fitted = reconstruct_parametric_m3(
            *fitted_params, coding.offset, coding.split_magnitude_signs);
        if (!table_supports_counts(fitted, pooled)) {
            continue;
        }
        auto fitted_bytes =
            serialize_coefficient_table(fitted, coding.num_symbols, *fitted_params);
        if (!fitted_bytes) {
            return std::unexpected(fitted_bytes.error());
        }

        std::vector<PayloadOverride> overrides;
        std::vector<std::pair<size_t, EncodedCoeffContextStream>> new_streams;
        for (size_t pos : group) {
            const CoeffContextAnalysis analysis = analyze_coeff_context(
                blocks, spans, static_cast<int>(pos), streams[pos].use_significance_map);
            auto trial_stream = encode_coeff_context_stream(
                blocks, spans, static_cast<int>(pos), analysis, fitted, coding, config,
                streams[pos].use_significance_map);
            if (!trial_stream) {
                return std::unexpected(trial_stream.error());
            }
            overrides.push_back(PayloadOverride{
                .pos = pos,
                .table_bytes = *fitted_bytes,
                .stream_size = coeff_context_stream_size(*trial_stream, fitted, coding, config),
            });
            new_streams.emplace_back(pos, std::move(*trial_stream));
        }
        const size_t trial_size = cache.trial_total(overrides);
        if (trial_size < best_payload_size) {
            for (auto& [pos, stream] : new_streams) {
                tables[pos] = fitted;
                streams[pos] = std::move(stream);
                params[pos] = *fitted_params;
            }
            cache.apply(overrides);
            best_payload_size = trial_size;
            changed = true;
        }
    }
    return changed;
}

[[nodiscard]] Result<bool> try_parametric_m3_chroma_tables(
    std::span<const DctBlockI16> cb_blocks,
    std::span<const DctBlockI16> cr_blocks,
    std::span<const uint8_t> spans,
    std::span<LossyCoeffTable> tables,
    std::span<EncodedCoeffContextStream> cb_streams,
    std::span<EncodedCoeffContextStream> cr_streams,
    std::span<std::optional<ParametricM3>> params,
    const SymbolCoding& coding,
    const LossyCoeffStreamConfig& config,
    BankPayloadCache& cache,
    size_t& best_payload_size) {
    std::vector<std::vector<size_t>> groups;
    std::vector<std::vector<uint8_t>> group_keys;
    for (size_t pos = 0; pos < tables.size(); ++pos) {
        if (cb_streams[pos].active_blocks == 0 && cr_streams[pos].active_blocks == 0) {
            continue;
        }
        const std::vector<uint8_t>& key = cache.table_bytes[pos];
        size_t group_index = 0;
        while (group_index < groups.size() && group_keys[group_index] != key) {
            ++group_index;
        }
        if (group_index == groups.size()) {
            groups.push_back({});
            group_keys.push_back(key);
        }
        groups[group_index].push_back(pos);
    }

    bool changed = false;
    for (const auto& group : groups) {
        // Shared chroma: one pooled fit over Cb+Cr magnitudes.
        std::vector<uint32_t> pooled(static_cast<size_t>(coding.num_symbols), 0);
        for (size_t pos : group) {
            const std::vector<uint32_t> counts = build_chroma_counts(
                cb_blocks, cr_blocks, spans, static_cast<int>(pos), coding,
                cb_streams[pos].use_significance_map);
            for (size_t symbol = 0; symbol < counts.size(); ++symbol) {
                pooled[symbol] += counts[symbol];
            }
        }
        auto fitted_params =
            fit_parametric_m3(pooled, coding.offset, coding.split_magnitude_signs);
        if (!fitted_params) {
            continue;
        }
        const LossyCoeffTable fitted = reconstruct_parametric_m3(
            *fitted_params, coding.offset, coding.split_magnitude_signs);
        if (!table_supports_counts(fitted, pooled)) {
            continue;
        }
        auto fitted_bytes =
            serialize_coefficient_table(fitted, coding.num_symbols, *fitted_params);
        if (!fitted_bytes) {
            return std::unexpected(fitted_bytes.error());
        }

        std::vector<PayloadOverride> overrides;
        struct NewStreams {
            size_t pos;
            EncodedCoeffContextStream cb;
            EncodedCoeffContextStream cr;
        };
        std::vector<NewStreams> new_streams;
        for (size_t pos : group) {
            const CoeffContextAnalysis cb_analysis = analyze_coeff_context(
                cb_blocks, spans, static_cast<int>(pos), cb_streams[pos].use_significance_map);
            const CoeffContextAnalysis cr_analysis = analyze_coeff_context(
                cr_blocks, spans, static_cast<int>(pos), cb_streams[pos].use_significance_map);
            auto trial_cb_stream = encode_coeff_context_stream(
                cb_blocks, spans, static_cast<int>(pos), cb_analysis, fitted, coding, config,
                cb_streams[pos].use_significance_map);
            if (!trial_cb_stream) {
                return std::unexpected(trial_cb_stream.error());
            }
            auto trial_cr_stream = encode_coeff_context_stream(
                cr_blocks, spans, static_cast<int>(pos), cr_analysis, fitted, coding, config,
                cb_streams[pos].use_significance_map);
            if (!trial_cr_stream) {
                return std::unexpected(trial_cr_stream.error());
            }
            overrides.push_back(PayloadOverride{
                .pos = pos,
                .table_bytes = *fitted_bytes,
                .stream_size =
                    coeff_context_stream_size(*trial_cb_stream, fitted, coding, config) +
                    coeff_context_stream_size(*trial_cr_stream, fitted, coding, config),
            });
            new_streams.push_back(NewStreams{pos, std::move(*trial_cb_stream),
                                             std::move(*trial_cr_stream)});
        }
        const size_t trial_size = cache.trial_total(overrides);
        if (trial_size < best_payload_size) {
            for (auto& entry : new_streams) {
                tables[entry.pos] = fitted;
                cb_streams[entry.pos] = std::move(entry.cb);
                cr_streams[entry.pos] = std::move(entry.cr);
                params[entry.pos] = *fitted_params;
            }
            cache.apply(overrides);
            best_payload_size = trial_size;
            changed = true;
        }
    }
    return changed;
}

[[nodiscard]] Result<void> optimize_plane_table_clusters(
    std::span<const DctBlockI16> blocks,
    std::span<const uint8_t> spans,
    std::span<LossyCoeffTable> tables,
    std::span<EncodedCoeffContextStream> streams,
    const SymbolCoding& coding,
    const LossyCoeffStreamConfig& config) {
    if (!config.use_table_bank || !config.use_table_cluster_selection || tables.size() < 2) {
        return {};
    }

    auto cache_result = make_plane_bank_cache(tables, streams, coding, config);
    if (!cache_result) {
        return std::unexpected(cache_result.error());
    }
    BankPayloadCache cache = std::move(*cache_result);
    TableCandidateCache candidate_cache;
    candidate_cache.init(tables, coding.num_symbols);
    size_t best_payload_size = cache.total();

    for (size_t pass = 0; pass < kTableClusterMaxPasses; ++pass) {
        bool changed = false;
        for (size_t context_index = 0; context_index < tables.size(); ++context_index) {
            const std::vector<size_t> candidate_indices =
                candidate_cache.candidates(tables, context_index);
            if (candidate_indices.empty()) {
                continue;
            }

            const bool use_significance_map = streams[context_index].use_significance_map;
            const CoeffContextAnalysis analysis =
                analyze_coeff_context(blocks, spans, static_cast<int>(context_index),
                                      use_significance_map);
            if (analysis.active_blocks == 0) {
                continue;
            }
            const std::vector<uint32_t> counts = build_plane_counts(
                blocks, spans, static_cast<int>(context_index), coding, use_significance_map);

            // Trial state lives in the cache; tables[context_index]
            // itself is only overwritten once the winner is known.
            std::vector<uint8_t> best_table_bytes = cache.table_bytes[context_index];
            size_t best_stream_size = cache.stream_sizes[context_index];
            size_t best_candidate = tables.size();  // original table
            EncodedCoeffContextStream best_stream = std::move(streams[context_index]);

            for (size_t candidate_index : candidate_indices) {
                if (!table_supports_counts(tables[candidate_index], counts)) {
                    continue;
                }
                auto candidate_stream = encode_coeff_context_stream(
                    blocks, spans, static_cast<int>(context_index), analysis,
                    tables[candidate_index], coding, config, use_significance_map);
                if (!candidate_stream) {
                    return std::unexpected(candidate_stream.error());
                }
                const size_t candidate_stream_size = coeff_context_stream_size(
                    *candidate_stream, tables[candidate_index], coding, config);
                cache.table_bytes[context_index] = cache.table_bytes[candidate_index];
                cache.set_stream_size(context_index, candidate_stream_size);
                const size_t trial_payload_size = cache.total();
                if (trial_payload_size < best_payload_size) {
                    best_payload_size = trial_payload_size;
                    best_candidate = candidate_index;
                    best_table_bytes = cache.table_bytes[context_index];
                    best_stream_size = candidate_stream_size;
                    best_stream = std::move(*candidate_stream);
                    changed = true;
                }
            }

            cache.table_bytes[context_index] = std::move(best_table_bytes);
            cache.set_stream_size(context_index, best_stream_size);
            if (best_candidate < tables.size()) {
                tables[context_index] = tables[best_candidate];
                candidate_cache.set_from(context_index, best_candidate);
            }
            streams[context_index] = std::move(best_stream);
        }

        if (!changed) {
            break;
        }
    }

    // Extra candidate alongside cluster reuse: the pooled-band variant
    // wins exactly where cluster reuse cannot (positions whose supports
    // differ, so no single position's table supports another's counts).
    auto pooled = try_pooled_plane_band_tables(blocks, spans, tables, streams, coding, config,
                                               cache, best_payload_size);
    if (!pooled) {
        return std::unexpected(pooled.error());
    }

    return {};
}

[[nodiscard]] Result<void> optimize_chroma_table_clusters(
    std::span<const DctBlockI16> cb_blocks,
    std::span<const DctBlockI16> cr_blocks,
    std::span<const uint8_t> spans,
    std::span<LossyCoeffTable> tables,
    std::span<EncodedCoeffContextStream> cb_streams,
    std::span<EncodedCoeffContextStream> cr_streams,
    const SymbolCoding& coding,
    const LossyCoeffStreamConfig& config) {
    if (!config.use_table_bank || !config.use_table_cluster_selection || tables.size() < 2) {
        return {};
    }

    auto cache_result =
        make_chroma_bank_cache(tables, cb_streams, cr_streams, coding, config);
    if (!cache_result) {
        return std::unexpected(cache_result.error());
    }
    BankPayloadCache cache = std::move(*cache_result);
    TableCandidateCache candidate_cache;
    candidate_cache.init(tables, coding.num_symbols);
    size_t best_payload_size = cache.total();

    for (size_t pass = 0; pass < kTableClusterMaxPasses; ++pass) {
        bool changed = false;
        for (size_t context_index = 0; context_index < tables.size(); ++context_index) {
            const std::vector<size_t> candidate_indices =
                candidate_cache.candidates(tables, context_index);
            if (candidate_indices.empty()) {
                continue;
            }

            const bool use_significance_map = cb_streams[context_index].use_significance_map;
            const CoeffContextAnalysis cb_analysis =
                analyze_coeff_context(cb_blocks, spans, static_cast<int>(context_index),
                                      use_significance_map);
            const CoeffContextAnalysis cr_analysis =
                analyze_coeff_context(cr_blocks, spans, static_cast<int>(context_index),
                                      use_significance_map);
            if (cb_analysis.active_blocks == 0 && cr_analysis.active_blocks == 0) {
                continue;
            }
            const std::vector<uint32_t> counts = build_chroma_counts(
                cb_blocks, cr_blocks, spans, static_cast<int>(context_index), coding,
                use_significance_map);

            std::vector<uint8_t> best_table_bytes = cache.table_bytes[context_index];
            size_t best_stream_size = cache.stream_sizes[context_index];
            size_t best_candidate = tables.size();  // original table
            EncodedCoeffContextStream best_cb_stream = std::move(cb_streams[context_index]);
            EncodedCoeffContextStream best_cr_stream = std::move(cr_streams[context_index]);

            for (size_t candidate_index : candidate_indices) {
                if (!table_supports_counts(tables[candidate_index], counts)) {
                    continue;
                }
                auto candidate_cb_stream = encode_coeff_context_stream(
                    cb_blocks, spans, static_cast<int>(context_index), cb_analysis,
                    tables[candidate_index], coding, config, use_significance_map);
                if (!candidate_cb_stream) {
                    return std::unexpected(candidate_cb_stream.error());
                }
                auto candidate_cr_stream = encode_coeff_context_stream(
                    cr_blocks, spans, static_cast<int>(context_index), cr_analysis,
                    tables[candidate_index], coding, config, use_significance_map);
                if (!candidate_cr_stream) {
                    return std::unexpected(candidate_cr_stream.error());
                }
                const size_t candidate_stream_size =
                    coeff_context_stream_size(*candidate_cb_stream, tables[candidate_index],
                                              coding, config) +
                    coeff_context_stream_size(*candidate_cr_stream, tables[candidate_index],
                                              coding, config);
                cache.table_bytes[context_index] = cache.table_bytes[candidate_index];
                cache.set_stream_size(context_index, candidate_stream_size);
                const size_t trial_payload_size = cache.total();
                if (trial_payload_size < best_payload_size) {
                    best_payload_size = trial_payload_size;
                    best_candidate = candidate_index;
                    best_table_bytes = cache.table_bytes[context_index];
                    best_stream_size = candidate_stream_size;
                    best_cb_stream = std::move(*candidate_cb_stream);
                    best_cr_stream = std::move(*candidate_cr_stream);
                    changed = true;
                }
            }

            cache.table_bytes[context_index] = std::move(best_table_bytes);
            cache.set_stream_size(context_index, best_stream_size);
            if (best_candidate < tables.size()) {
                tables[context_index] = tables[best_candidate];
                candidate_cache.set_from(context_index, best_candidate);
            }
            cb_streams[context_index] = std::move(best_cb_stream);
            cr_streams[context_index] = std::move(best_cr_stream);
        }

        if (!changed) {
            break;
        }
    }

    auto pooled = try_pooled_chroma_band_tables(cb_blocks, cr_blocks, spans, tables, cb_streams,
                                                cr_streams, coding, config, cache,
                                                best_payload_size);
    if (!pooled) {
        return std::unexpected(pooled.error());
    }

    return {};
}

}

// #tilt: tilted tables are only defined inside a merged stream
// (per-symbol table selection); the plane group selects the
// multiplier row (0 = luma, 1 = chroma).
[[nodiscard]] Result<void> validate_tilt_config(const LossyCoeffStreamConfig& config) {
    if (!config.use_tilted_tables) {
        return {};
    }
    if (!config.use_merged_rans_streams) {
        return std::unexpected(Error{ErrorCode::InvalidParameter,
                                     "tilted coefficient tables require merged rANS streams"});
    }
    if (config.tilt_plane_group < 0 || config.tilt_plane_group > 1) {
        return std::unexpected(Error{ErrorCode::InvalidParameter,
                                     "tilt plane group must be 0 (luma) or 1 (chroma)"});
    }
    return {};
}

Result<std::vector<uint8_t>> encode_lossy_plane_payload(
    std::span<const DctBlockI16> blocks,
    std::span<const uint8_t> spans,
    uint8_t max_coeff_span,
    const LossyCoeffStreamConfig& config,
    LossyCoeffPayloadStats* stats) {
    if (auto valid = validate_tilt_config(config); !valid) {
        return std::unexpected(valid.error());
    }
    if (config.use_table_bank && !config.adaptive_coefficient_tables) {
        return std::unexpected(Error{ErrorCode::InvalidParameter,
                                     "coefficient table bank requires adaptive coefficient tables"});
    }
    if (blocks.size() != spans.size()) {
        return std::unexpected(Error{ErrorCode::InvalidParameter,
                                     "lossy plane coefficient blocks and spans must match"});
    }

    const SymbolCoding coding = make_symbol_coding(config);
    const int coeff_limit = coefficient_limit(max_coeff_span, config);
    ByteWriter writer;
    std::vector<LossyCoeffTable> tables;
    std::vector<EncodedCoeffContextStream> streams;
    std::vector<uint8_t> significance_flags;
    std::vector<uint8_t> sign_modes;
    tables.reserve(static_cast<size_t>(coeff_limit));
    streams.reserve(static_cast<size_t>(coeff_limit));
    if (config.use_significance_maps) {
        significance_flags.reserve(static_cast<size_t>(coeff_limit));
    }
    if (coding.split_magnitude_signs && config.use_adaptive_sign_streams) {
        sign_modes.reserve(static_cast<size_t>(coeff_limit));
    }

    LossyCoeffStreamConfig raw_config = config;
    raw_config.use_significance_maps = false;
    LossyCoeffStreamConfig sparse_config = config;
    sparse_config.use_significance_maps = true;

    for (int coeff_index = 0; coeff_index < coeff_limit; ++coeff_index) {
        const CoeffContextAnalysis analysis =
            analyze_coeff_context(blocks, spans, coeff_index, config.use_significance_maps);
        if (analysis.active_blocks == 0) {
            tables.push_back(make_single_symbol_table(coding));
            EncodedCoeffContextStream empty_stream;
            streams.push_back(std::move(empty_stream));
            if (config.use_significance_maps) {
                significance_flags.push_back(0);
            }
            if (coding.split_magnitude_signs && config.use_adaptive_sign_streams) {
                sign_modes.push_back(kCoefficientSignModeRawPacked);
            }
            continue;
        }

        auto raw_counts = build_plane_counts(blocks, spans, coeff_index, coding, false);
        LossyCoeffTable raw_table;
        raw_table.build_from_counts(raw_counts.data(), coding.num_symbols);
        auto raw_stream = encode_coeff_context_stream(blocks, spans, coeff_index, analysis,
                                                      raw_table, coding, raw_config, false);
        if (!raw_stream) {
            return std::unexpected(raw_stream.error());
        }

        bool use_sparse_mode = false;
        LossyCoeffTable selected_table;
        EncodedCoeffContextStream selected_stream = std::move(*raw_stream);
        const LossyCoeffTable* previous_table =
            (!config.use_table_bank && !tables.empty()) ? &tables.back() : nullptr;

        if (config.use_significance_maps) {
            auto sparse_counts = build_plane_counts(blocks, spans, coeff_index, coding, true);
            LossyCoeffTable sparse_table;
            if (analysis.nonzero_count == 0) {
                sparse_table = make_single_symbol_table(coding);
            } else {
                sparse_table.build_from_counts(sparse_counts.data(), coding.num_symbols);
            }
            auto sparse_stream = encode_coeff_context_stream(blocks, spans, coeff_index, analysis,
                                                             sparse_table, coding, sparse_config, true);
            if (!sparse_stream) {
                return std::unexpected(sparse_stream.error());
            }

            auto raw_table_size = serialized_lossy_coeff_table_size(raw_table, coding.num_symbols, raw_config,
                                                                    previous_table);
            if (!raw_table_size) {
                return std::unexpected(raw_table_size.error());
            }
            const size_t raw_stream_size = coeff_context_stream_size(*raw_stream, raw_table, coding, raw_config);
            auto sparse_table_size = serialized_lossy_coeff_table_size(sparse_table, coding.num_symbols, sparse_config,
                                                                       previous_table);
            if (!sparse_table_size) {
                return std::unexpected(sparse_table_size.error());
            }
            const size_t sparse_stream_size = coeff_context_stream_size(*sparse_stream, sparse_table, coding, sparse_config);

            use_sparse_mode = *sparse_table_size + sparse_stream_size < *raw_table_size + raw_stream_size;
            if (use_sparse_mode) {
                selected_table = std::move(sparse_table);
                selected_stream = std::move(*sparse_stream);
            }
            significance_flags.push_back(static_cast<uint8_t>(use_sparse_mode));
        }
        if (!use_sparse_mode) {
            selected_table = std::move(raw_table);
        }

        tables.push_back(std::move(selected_table));
        streams.push_back(std::move(selected_stream));
        if (coding.split_magnitude_signs && config.use_adaptive_sign_streams) {
            sign_modes.push_back(streams.back().sign_mode);
        }
    }

    auto cluster_result = optimize_plane_table_clusters(blocks, spans, tables, streams, coding, config);
    if (!cluster_result) {
        return std::unexpected(cluster_result.error());
    }

    // #m3: parametric entries, winning-only per bank entry, after clustering.
    std::vector<std::optional<ParametricM3>> table_params(tables.size());
    if (config.use_table_bank && config.use_parametric_m3_tables) {
        auto cache_result = make_plane_bank_cache(tables, streams, coding, config);
        if (!cache_result) {
            return std::unexpected(cache_result.error());
        }
        BankPayloadCache cache = std::move(*cache_result);
        size_t best_payload_size = cache.total();
        auto m3_result = try_parametric_m3_plane_tables(blocks, spans, tables, streams,
                                                        table_params, coding, config,
                                                        cache, best_payload_size);
        if (!m3_result) {
            return std::unexpected(m3_result.error());
        }
    }

    // Byte breakdown (Phase 1 diagnostic): measure each section as it is
    // written, so the caller can see whether tables or coded data dominate.
    size_t flag_bytes = 0;
    size_t table_bytes = 0;
    size_t stream_bytes = 0;
    if (config.use_significance_maps) {
        const size_t before = writer.size();
        auto flag_result = write_significance_mode_flags(writer, significance_flags);
        if (!flag_result) {
            return std::unexpected(flag_result.error());
        }
        flag_bytes += writer.size() - before;
    }
    if (coding.split_magnitude_signs && config.use_adaptive_sign_streams) {
        const size_t before = writer.size();
        auto sign_result = write_sign_mode_flags(writer, sign_modes);
        if (!sign_result) {
            return std::unexpected(sign_result.error());
        }
        flag_bytes += writer.size() - before;
    }

    if (config.use_table_bank) {
        const size_t before = writer.size();
        auto bank_result = write_coefficient_table_bank(writer, tables, coding.num_symbols,
                                                        table_params);
        if (!bank_result) {
            return std::unexpected(bank_result.error());
        }
        table_bytes += writer.size() - before;
    }

    const LossyCoeffTable* previous_table = nullptr;
    std::array<size_t, 64> position_stream_bytes{};
    if (config.use_merged_rans_streams) {
        // #rans: V12 — all tables first (bank above, or sequential
        // here), then one merged stream section for the whole payload.
        // No per-position stream exists, so position_stream_bytes
        // stays zero; stream_bytes is the merged section size.
        if (!config.use_table_bank) {
            for (size_t context_index = 0; context_index < tables.size(); ++context_index) {
                const size_t before = writer.size();
                auto table_result = write_lossy_coeff_table(writer, tables[context_index],
                                                            coding.num_symbols, config,
                                                            previous_table);
                if (!table_result) {
                    return std::unexpected(table_result.error());
                }
                table_bytes += writer.size() - before;
                previous_table = &tables[context_index];
            }
        }
        const size_t before = writer.size();
        // #tilt: V13 — build the tilted-table cache over the payload's
        // base tables (bank or sequential); the cache borrows `tables`.
        auto tilt_cache = tilt_cache_for(config, tables, coding);
        auto merged_result = write_merged_plane_payload_streams(
            writer, blocks, spans, tables, streams, coding,
            tilt_cache ? &*tilt_cache : nullptr);
        if (!merged_result) {
            return std::unexpected(merged_result.error());
        }
        stream_bytes += writer.size() - before;
    } else {
        for (size_t context_index = 0; context_index < tables.size(); ++context_index) {
            if (!config.use_table_bank) {
                const size_t before = writer.size();
                auto table_result = write_lossy_coeff_table(writer, tables[context_index], coding.num_symbols, config,
                                                            previous_table);
                if (!table_result) {
                    return std::unexpected(table_result.error());
                }
                table_bytes += writer.size() - before;
                previous_table = &tables[context_index];
            }
            const size_t before = writer.size();
            auto write_result = write_coeff_context_stream(writer, streams[context_index],
                                                           tables[context_index], coding, config);
            if (!write_result) {
                return std::unexpected(write_result.error());
            }
            const size_t stream_delta = writer.size() - before;
            stream_bytes += stream_delta;
            if (context_index < position_stream_bytes.size()) {
                position_stream_bytes[context_index] = stream_delta;
            }
        }
    }

    if (stats != nullptr) {
        stats->flag_bytes = flag_bytes;
        stats->table_bytes = table_bytes;
        stats->stream_bytes = stream_bytes;
        stats->total_bytes = writer.size();
        stats->position_stream_bytes = position_stream_bytes;
        size_t sign_total = 0;
        for (const auto& s : streams) sign_total += s.sign_bits.size();
        stats->sign_bytes = sign_total;
    }

    return writer.finish();
}

Result<std::vector<uint8_t>> encode_lossy_chroma_payload(
    std::span<const DctBlockI16> cb_blocks,
    std::span<const DctBlockI16> cr_blocks,
    std::span<const uint8_t> spans,
    uint8_t max_coeff_span,
    const LossyCoeffStreamConfig& config,
    LossyCoeffPayloadStats* stats) {
    if (auto valid = validate_tilt_config(config); !valid) {
        return std::unexpected(valid.error());
    }
    if (config.use_table_bank && !config.adaptive_coefficient_tables) {
        return std::unexpected(Error{ErrorCode::InvalidParameter,
                                     "coefficient table bank requires adaptive coefficient tables"});
    }
    if (cb_blocks.size() != spans.size() || cr_blocks.size() != spans.size()) {
        return std::unexpected(Error{ErrorCode::InvalidParameter,
                                     "lossy chroma coefficient blocks and spans must match"});
    }

    const SymbolCoding coding = make_symbol_coding(config);
    const int coeff_limit = coefficient_limit(max_coeff_span, config);
    ByteWriter writer;
    std::vector<LossyCoeffTable> tables;
    std::vector<EncodedCoeffContextStream> cb_streams;
    std::vector<EncodedCoeffContextStream> cr_streams;
    std::vector<uint8_t> significance_flags;
    std::vector<uint8_t> cb_sign_modes;
    std::vector<uint8_t> cr_sign_modes;
    tables.reserve(static_cast<size_t>(coeff_limit));
    cb_streams.reserve(static_cast<size_t>(coeff_limit));
    cr_streams.reserve(static_cast<size_t>(coeff_limit));
    if (config.use_significance_maps) {
        significance_flags.reserve(static_cast<size_t>(coeff_limit));
    }
    if (coding.split_magnitude_signs && config.use_adaptive_sign_streams) {
        cb_sign_modes.reserve(static_cast<size_t>(coeff_limit));
        cr_sign_modes.reserve(static_cast<size_t>(coeff_limit));
    }

    LossyCoeffStreamConfig raw_config = config;
    raw_config.use_significance_maps = false;
    LossyCoeffStreamConfig sparse_config = config;
    sparse_config.use_significance_maps = true;

    for (int coeff_index = 0; coeff_index < coeff_limit; ++coeff_index) {
        const CoeffContextAnalysis cb_analysis =
            analyze_coeff_context(cb_blocks, spans, coeff_index, config.use_significance_maps);
        const CoeffContextAnalysis cr_analysis =
            analyze_coeff_context(cr_blocks, spans, coeff_index, config.use_significance_maps);
        if (cb_analysis.active_blocks == 0) {
            tables.push_back(make_single_symbol_table(coding));
            EncodedCoeffContextStream empty_stream;
            cb_streams.push_back(empty_stream);
            cr_streams.push_back(std::move(empty_stream));
            if (config.use_significance_maps) {
                significance_flags.push_back(0);
            }
            if (coding.split_magnitude_signs && config.use_adaptive_sign_streams) {
                cb_sign_modes.push_back(kCoefficientSignModeRawPacked);
                cr_sign_modes.push_back(kCoefficientSignModeRawPacked);
            }
            continue;
        }

        auto raw_counts = build_chroma_counts(cb_blocks, cr_blocks, spans, coeff_index, coding, false);
        LossyCoeffTable raw_table;
        raw_table.build_from_counts(raw_counts.data(), coding.num_symbols);
        auto raw_cb_stream = encode_coeff_context_stream(cb_blocks, spans, coeff_index, cb_analysis,
                                                         raw_table, coding, raw_config, false);
        if (!raw_cb_stream) {
            return std::unexpected(raw_cb_stream.error());
        }
        auto raw_cr_stream = encode_coeff_context_stream(cr_blocks, spans, coeff_index, cr_analysis,
                                                         raw_table, coding, raw_config, false);
        if (!raw_cr_stream) {
            return std::unexpected(raw_cr_stream.error());
        }

        bool use_sparse_mode = false;
        LossyCoeffTable selected_table;
        EncodedCoeffContextStream selected_cb_stream = std::move(*raw_cb_stream);
        EncodedCoeffContextStream selected_cr_stream = std::move(*raw_cr_stream);

        const LossyCoeffTable* previous_table =
            (!config.use_table_bank && !tables.empty()) ? &tables.back() : nullptr;

        if (config.use_significance_maps) {
            auto sparse_counts = build_chroma_counts(cb_blocks, cr_blocks, spans, coeff_index, coding, true);
            LossyCoeffTable sparse_table;
            if (cb_analysis.nonzero_count + cr_analysis.nonzero_count == 0) {
                sparse_table = make_single_symbol_table(coding);
            } else {
                sparse_table.build_from_counts(sparse_counts.data(), coding.num_symbols);
            }
            auto sparse_cb_stream = encode_coeff_context_stream(cb_blocks, spans, coeff_index, cb_analysis,
                                                                sparse_table, coding, sparse_config, true);
            if (!sparse_cb_stream) {
                return std::unexpected(sparse_cb_stream.error());
            }
            auto sparse_cr_stream = encode_coeff_context_stream(cr_blocks, spans, coeff_index, cr_analysis,
                                                                sparse_table, coding, sparse_config, true);
            if (!sparse_cr_stream) {
                return std::unexpected(sparse_cr_stream.error());
            }

            auto raw_table_size = serialized_lossy_coeff_table_size(raw_table, coding.num_symbols, raw_config,
                                                                    previous_table);
            if (!raw_table_size) {
                return std::unexpected(raw_table_size.error());
            }
            const size_t raw_cb_stream_size = coeff_context_stream_size(*raw_cb_stream, raw_table, coding, raw_config);
            const size_t raw_cr_stream_size = coeff_context_stream_size(*raw_cr_stream, raw_table, coding, raw_config);
            auto sparse_table_size = serialized_lossy_coeff_table_size(sparse_table, coding.num_symbols, sparse_config,
                                                                       previous_table);
            if (!sparse_table_size) {
                return std::unexpected(sparse_table_size.error());
            }
            const size_t sparse_cb_stream_size = coeff_context_stream_size(*sparse_cb_stream, sparse_table, coding, sparse_config);
            const size_t sparse_cr_stream_size = coeff_context_stream_size(*sparse_cr_stream, sparse_table, coding, sparse_config);

            use_sparse_mode =
                *sparse_table_size + sparse_cb_stream_size + sparse_cr_stream_size <
                *raw_table_size + raw_cb_stream_size + raw_cr_stream_size;
            if (use_sparse_mode) {
                selected_table = std::move(sparse_table);
                selected_cb_stream = std::move(*sparse_cb_stream);
                selected_cr_stream = std::move(*sparse_cr_stream);
            }
            significance_flags.push_back(static_cast<uint8_t>(use_sparse_mode));
        }
        if (!use_sparse_mode) {
            selected_table = std::move(raw_table);
        }

        tables.push_back(std::move(selected_table));
        cb_streams.push_back(std::move(selected_cb_stream));
        cr_streams.push_back(std::move(selected_cr_stream));
        if (coding.split_magnitude_signs && config.use_adaptive_sign_streams) {
            cb_sign_modes.push_back(cb_streams.back().sign_mode);
            cr_sign_modes.push_back(cr_streams.back().sign_mode);
        }
    }

    auto cluster_result = optimize_chroma_table_clusters(
        cb_blocks, cr_blocks, spans, tables, cb_streams, cr_streams, coding, config);
    if (!cluster_result) {
        return std::unexpected(cluster_result.error());
    }

    // #m3: parametric entries, winning-only per bank entry, after clustering.
    std::vector<std::optional<ParametricM3>> table_params(tables.size());
    if (config.use_table_bank && config.use_parametric_m3_tables) {
        auto cache_result =
            make_chroma_bank_cache(tables, cb_streams, cr_streams, coding, config);
        if (!cache_result) {
            return std::unexpected(cache_result.error());
        }
        BankPayloadCache cache = std::move(*cache_result);
        size_t best_payload_size = cache.total();
        auto m3_result = try_parametric_m3_chroma_tables(
            cb_blocks, cr_blocks, spans, tables, cb_streams, cr_streams, table_params, coding,
            config, cache, best_payload_size);
        if (!m3_result) {
            return std::unexpected(m3_result.error());
        }
    }

    // Byte breakdown (Phase 1 diagnostic): see encode_lossy_plane_payload.
    size_t flag_bytes = 0;
    size_t table_bytes = 0;
    size_t stream_bytes = 0;
    if (config.use_significance_maps) {
        const size_t before = writer.size();
        auto flag_result = write_significance_mode_flags(writer, significance_flags);
        if (!flag_result) {
            return std::unexpected(flag_result.error());
        }
        flag_bytes += writer.size() - before;
    }
    if (coding.split_magnitude_signs && config.use_adaptive_sign_streams) {
        const size_t before = writer.size();
        auto cb_sign_result = write_sign_mode_flags(writer, cb_sign_modes);
        if (!cb_sign_result) {
            return std::unexpected(cb_sign_result.error());
        }
        flag_bytes += writer.size() - before;
        const size_t before_cr = writer.size();
        auto cr_sign_result = write_sign_mode_flags(writer, cr_sign_modes);
        if (!cr_sign_result) {
            return std::unexpected(cr_sign_result.error());
        }
        flag_bytes += writer.size() - before_cr;
    }

    if (config.use_table_bank) {
        const size_t before = writer.size();
        auto bank_result = write_coefficient_table_bank(writer, tables, coding.num_symbols,
                                                        table_params);
        if (!bank_result) {
            return std::unexpected(bank_result.error());
        }
        table_bytes += writer.size() - before;
    }

    const LossyCoeffTable* previous_table = nullptr;
    std::array<size_t, 64> position_stream_bytes{};
    if (config.use_merged_rans_streams) {
        // #rans: V12 — all tables first (bank above, or sequential
        // here), then one merged stream section for the whole payload.
        if (!config.use_table_bank) {
            for (size_t context_index = 0; context_index < tables.size(); ++context_index) {
                const size_t before = writer.size();
                auto table_result = write_lossy_coeff_table(writer, tables[context_index],
                                                            coding.num_symbols, config,
                                                            previous_table);
                if (!table_result) {
                    return std::unexpected(table_result.error());
                }
                table_bytes += writer.size() - before;
                previous_table = &tables[context_index];
            }
        }
        const size_t before = writer.size();
        // #tilt: V13 — build the tilted-table cache over the payload's
        // base tables (bank or sequential); the cache borrows `tables`.
        auto tilt_cache = tilt_cache_for(config, tables, coding);
        auto merged_result = write_merged_chroma_payload_streams(
            writer, cb_blocks, cr_blocks, spans, tables, cb_streams, cr_streams, coding,
            tilt_cache ? &*tilt_cache : nullptr);
        if (!merged_result) {
            return std::unexpected(merged_result.error());
        }
        stream_bytes += writer.size() - before;
    } else {
        for (size_t context_index = 0; context_index < tables.size(); ++context_index) {
            if (!config.use_table_bank) {
                const size_t before = writer.size();
                auto table_result = write_lossy_coeff_table(writer, tables[context_index], coding.num_symbols, config,
                                                            previous_table);
                if (!table_result) {
                    return std::unexpected(table_result.error());
                }
                table_bytes += writer.size() - before;
                previous_table = &tables[context_index];
            }
            const size_t before_cb = writer.size();
            auto write_cb = write_coeff_context_stream(writer, cb_streams[context_index],
                                                       tables[context_index], coding, config);
            if (!write_cb) {
                return std::unexpected(write_cb.error());
            }
            const size_t cb_delta = writer.size() - before_cb;
            stream_bytes += cb_delta;
            const size_t before_cr = writer.size();
            auto write_cr = write_coeff_context_stream(writer, cr_streams[context_index],
                                                       tables[context_index], coding, config);
            if (!write_cr) {
                return std::unexpected(write_cr.error());
            }
            const size_t cr_delta = writer.size() - before_cr;
            stream_bytes += cr_delta;
            if (context_index < position_stream_bytes.size()) {
                position_stream_bytes[context_index] = cb_delta + cr_delta;
            }
        }
    }

    if (stats != nullptr) {
        stats->flag_bytes = flag_bytes;
        stats->table_bytes = table_bytes;
        stats->stream_bytes = stream_bytes;
        stats->total_bytes = writer.size();
        stats->position_stream_bytes = position_stream_bytes;
        size_t sign_total = 0;
        for (const auto& s : cb_streams) sign_total += s.sign_bits.size();
        for (const auto& s : cr_streams) sign_total += s.sign_bits.size();
        stats->sign_bytes = sign_total;
    }

    return writer.finish();
}

Result<std::vector<DctBlockI16>> decode_lossy_plane_payload(
    ByteReader& reader,
    std::span<const uint8_t> spans,
    uint8_t max_coeff_span,
    const LossyCoeffStreamConfig& config) {
    if (auto valid = validate_tilt_config(config); !valid) {
        return std::unexpected(valid.error());
    }
    if (config.use_table_bank && !config.adaptive_coefficient_tables) {
        return std::unexpected(Error{ErrorCode::DecodeFailed,
                                     "coefficient table bank requires adaptive coefficient tables"});
    }
    const SymbolCoding coding = make_symbol_coding(config);
    const int coeff_limit = coefficient_limit(max_coeff_span, config);
    std::vector<DctBlockI16> blocks(spans.size());
    std::vector<uint8_t> significance_flags(static_cast<size_t>(coeff_limit), 0);
    std::vector<uint8_t> sign_modes(static_cast<size_t>(coeff_limit), kCoefficientSignModeRawPacked);

    if (config.use_significance_maps) {
        auto flags = read_significance_mode_flags(reader, static_cast<size_t>(coeff_limit));
        if (!flags) {
            return std::unexpected(flags.error());
        }
        significance_flags = std::move(*flags);
    }
    if (coding.split_magnitude_signs && config.use_adaptive_sign_streams) {
        auto flags = read_sign_mode_flags(reader, static_cast<size_t>(coeff_limit));
        if (!flags) {
            return std::unexpected(flags.error());
        }
        sign_modes = std::move(*flags);
    }

    // #rans: V12 — all tables first (bank or sequential), then one
    // merged stream section for the whole payload.
    if (config.use_merged_rans_streams) {
        std::vector<LossyCoeffTable> tables;
        tables.reserve(static_cast<size_t>(coeff_limit));
        if (config.use_table_bank) {
            auto bank = read_coefficient_table_bank(reader, static_cast<size_t>(coeff_limit),
                                                    coding.num_symbols, "lossy", coding.offset,
                                                    coding.split_magnitude_signs);
            if (!bank) {
                return std::unexpected(bank.error());
            }
            tables = std::move(*bank);
        } else {
            std::optional<LossyCoeffTable> previous_table;
            for (int coeff_index = 0; coeff_index < coeff_limit; ++coeff_index) {
                auto table = read_lossy_coeff_table(reader, coding, config,
                                                    previous_table ? &*previous_table : nullptr);
                if (!table) {
                    return std::unexpected(table.error());
                }
                tables.push_back(*table);
                previous_table = *table;
            }
        }
        auto tilt_cache = tilt_cache_for(config, tables, coding);
        auto merged = read_merged_plane_payload_streams(
            reader, spans, tables, coding, significance_flags, sign_modes, blocks,
            tilt_cache ? &*tilt_cache : nullptr);
        if (!merged) {
            return std::unexpected(merged.error());
        }
        return blocks;
    }

    if (config.use_table_bank) {
        auto tables = read_coefficient_table_bank(reader, static_cast<size_t>(coeff_limit),
                                                  coding.num_symbols, "lossy", coding.offset,
                                                  coding.split_magnitude_signs);
        if (!tables) {
            return std::unexpected(tables.error());
        }
        for (int coeff_index = 0; coeff_index < coeff_limit; ++coeff_index) {
            auto stream = read_coeff_context_stream(reader, spans, coeff_index,
                                                    (*tables)[static_cast<size_t>(coeff_index)],
                                                    coding, blocks, "lossy", config,
                                                    significance_flags[static_cast<size_t>(coeff_index)] != 0,
                                                    sign_modes[static_cast<size_t>(coeff_index)]);
            if (!stream) {
                return std::unexpected(stream.error());
            }
        }
        return blocks;
    }

    std::optional<LossyCoeffTable> previous_table;
    for (int coeff_index = 0; coeff_index < coeff_limit; ++coeff_index) {
        auto table = read_lossy_coeff_table(reader, coding, config,
                                            previous_table ? &*previous_table : nullptr);
        if (!table) {
            return std::unexpected(table.error());
        }
        auto stream = read_coeff_context_stream(reader, spans, coeff_index, *table, coding,
                                                blocks, "lossy", config,
                                                significance_flags[static_cast<size_t>(coeff_index)] != 0,
                                                sign_modes[static_cast<size_t>(coeff_index)]);
        if (!stream) {
            return std::unexpected(stream.error());
        }
        previous_table = *table;
    }

    return blocks;
}

Result<DecodedLossyChromaPayload> decode_lossy_chroma_payload(
    ByteReader& reader,
    std::span<const uint8_t> spans,
    uint8_t max_coeff_span,
    const LossyCoeffStreamConfig& config) {
    if (auto valid = validate_tilt_config(config); !valid) {
        return std::unexpected(valid.error());
    }
    if (config.use_table_bank && !config.adaptive_coefficient_tables) {
        return std::unexpected(Error{ErrorCode::DecodeFailed,
                                     "coefficient table bank requires adaptive coefficient tables"});
    }
    const SymbolCoding coding = make_symbol_coding(config);
    const int coeff_limit = coefficient_limit(max_coeff_span, config);
    std::vector<uint8_t> significance_flags(static_cast<size_t>(coeff_limit), 0);
    std::vector<uint8_t> cb_sign_modes(static_cast<size_t>(coeff_limit), kCoefficientSignModeRawPacked);
    std::vector<uint8_t> cr_sign_modes(static_cast<size_t>(coeff_limit), kCoefficientSignModeRawPacked);

    if (config.use_significance_maps) {
        auto flags = read_significance_mode_flags(reader, static_cast<size_t>(coeff_limit));
        if (!flags) {
            return std::unexpected(flags.error());
        }
        significance_flags = std::move(*flags);
    }
    if (coding.split_magnitude_signs && config.use_adaptive_sign_streams) {
        auto cb_flags = read_sign_mode_flags(reader, static_cast<size_t>(coeff_limit));
        if (!cb_flags) {
            return std::unexpected(cb_flags.error());
        }
        cb_sign_modes = std::move(*cb_flags);

        auto cr_flags = read_sign_mode_flags(reader, static_cast<size_t>(coeff_limit));
        if (!cr_flags) {
            return std::unexpected(cr_flags.error());
        }
        cr_sign_modes = std::move(*cr_flags);
    }

    DecodedLossyChromaPayload payload;
    payload.cb_blocks.resize(spans.size());
    payload.cr_blocks.resize(spans.size());

    // #rans: V12 — all tables first (bank or sequential), then one
    // merged stream section for the whole payload.
    if (config.use_merged_rans_streams) {
        std::vector<LossyCoeffTable> tables;
        tables.reserve(static_cast<size_t>(coeff_limit));
        if (config.use_table_bank) {
            auto bank = read_coefficient_table_bank(reader, static_cast<size_t>(coeff_limit),
                                                    coding.num_symbols, "lossy", coding.offset,
                                                    coding.split_magnitude_signs);
            if (!bank) {
                return std::unexpected(bank.error());
            }
            tables = std::move(*bank);
        } else {
            std::optional<LossyCoeffTable> previous_table;
            for (int coeff_index = 0; coeff_index < coeff_limit; ++coeff_index) {
                auto table = read_lossy_coeff_table(reader, coding, config,
                                                    previous_table ? &*previous_table : nullptr);
                if (!table) {
                    return std::unexpected(table.error());
                }
                tables.push_back(*table);
                previous_table = *table;
            }
        }
        auto tilt_cache = tilt_cache_for(config, tables, coding);
        auto merged = read_merged_chroma_payload_streams(
            reader, spans, tables, coding, significance_flags, cb_sign_modes, cr_sign_modes,
            payload.cb_blocks, payload.cr_blocks, tilt_cache ? &*tilt_cache : nullptr);
        if (!merged) {
            return std::unexpected(merged.error());
        }
        return payload;
    }

    if (config.use_table_bank) {
        auto tables = read_coefficient_table_bank(reader, static_cast<size_t>(coeff_limit),
                                                  coding.num_symbols, "lossy", coding.offset,
                                                  coding.split_magnitude_signs);
        if (!tables) {
            return std::unexpected(tables.error());
        }
        for (int coeff_index = 0; coeff_index < coeff_limit; ++coeff_index) {
            const auto& table = (*tables)[static_cast<size_t>(coeff_index)];
            auto cb_stream = read_coeff_context_stream(reader, spans, coeff_index, table, coding,
                                                       payload.cb_blocks, "lossy", config,
                                                       significance_flags[static_cast<size_t>(coeff_index)] != 0,
                                                       cb_sign_modes[static_cast<size_t>(coeff_index)]);
            if (!cb_stream) {
                return std::unexpected(cb_stream.error());
            }

            auto cr_stream = read_coeff_context_stream(reader, spans, coeff_index, table, coding,
                                                       payload.cr_blocks, "lossy", config,
                                                       significance_flags[static_cast<size_t>(coeff_index)] != 0,
                                                       cr_sign_modes[static_cast<size_t>(coeff_index)]);
            if (!cr_stream) {
                return std::unexpected(cr_stream.error());
            }
        }
        return payload;
    }

    std::optional<LossyCoeffTable> previous_table;
    for (int coeff_index = 0; coeff_index < coeff_limit; ++coeff_index) {
        auto table = read_lossy_coeff_table(reader, coding, config,
                                            previous_table ? &*previous_table : nullptr);
        if (!table) {
            return std::unexpected(table.error());
        }

        auto cb_stream = read_coeff_context_stream(reader, spans, coeff_index, *table, coding,
                                                   payload.cb_blocks, "lossy", config,
                                                   significance_flags[static_cast<size_t>(coeff_index)] != 0,
                                                   cb_sign_modes[static_cast<size_t>(coeff_index)]);
        if (!cb_stream) {
            return std::unexpected(cb_stream.error());
        }

        auto cr_stream = read_coeff_context_stream(reader, spans, coeff_index, *table, coding,
                                                   payload.cr_blocks, "lossy", config,
                                                   significance_flags[static_cast<size_t>(coeff_index)] != 0,
                                                   cr_sign_modes[static_cast<size_t>(coeff_index)]);
        if (!cr_stream) {
            return std::unexpected(cr_stream.error());
        }

        previous_table = *table;
    }

    return payload;
}

}

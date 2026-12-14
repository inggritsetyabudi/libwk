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
#include "coeff_table_stream.h"

#include <limits>

namespace wk {

namespace {

[[nodiscard]] Error invalid_table_error(std::string_view label, std::string message) {
    return Error{ErrorCode::RansError,
                 std::string(label) + " coefficient table " + std::move(message)};
}

[[nodiscard]] std::vector<uint32_t> collect_exact_counts(const LossyCoeffTable& table,
                                                         int num_symbols) {
    std::vector<uint32_t> counts(static_cast<size_t>(num_symbols), 0);
    for (int symbol = 0; symbol < num_symbols; ++symbol) {
        counts[static_cast<size_t>(symbol)] = table.symbol(symbol).freq;
    }
    return counts;
}

[[nodiscard]] Result<void> validate_exact_counts(const std::vector<uint32_t>& counts,
                                                 std::string_view label) {
    uint64_t total = 0;
    for (uint32_t count : counts) {
        total += count;
    }
    if (total != LossyCoeffTable::TABLE_SIZE) {
        return std::unexpected(
            invalid_table_error(label, "does not sum to rANS table size"));
    }
    return {};
}

// #sa: one pass over the frequencies collects everything the
// encoding choice needs; no per-call vector allocations.
struct TableStats {
    int first_nonzero = -1;
    int last_nonzero = -1;
    size_t nonzero_count = 0;
    bool fits_u8 = true;
    size_t delta_count = 0;
    bool delta_fits_i8 = true;
};

[[nodiscard]] TableStats collect_table_stats(const LossyCoeffTable& table,
                                             const LossyCoeffTable* previous_table,
                                             int num_symbols) {
    TableStats stats;
    for (int symbol = 0; symbol < num_symbols; ++symbol) {
        const uint16_t freq = table.symbol(symbol).freq;
        if (freq != 0) {
            if (stats.first_nonzero < 0) {
                stats.first_nonzero = symbol;
            }
            stats.last_nonzero = symbol;
            ++stats.nonzero_count;
            if (freq > std::numeric_limits<uint8_t>::max()) {
                stats.fits_u8 = false;
            }
        }
        if (previous_table != nullptr) {
            const int delta = static_cast<int>(freq) -
                              static_cast<int>(previous_table->symbol(symbol).freq);
            if (delta != 0) {
                ++stats.delta_count;
                if (delta < std::numeric_limits<int8_t>::min() ||
                    delta > std::numeric_limits<int8_t>::max()) {
                    stats.delta_fits_i8 = false;
                }
            }
        }
    }
    return stats;
}

struct TableEncodingChoice {
    CoeffTableEncoding encoding;
    size_t payload_bytes;  // after the encoding byte
    TableStats stats;
};

// Encoding choice shared by the writer and the size computation so
// the two cannot drift. Candidate order and strict-less tie-breaking
// match the original writer exactly.
[[nodiscard]] Result<TableEncodingChoice> choose_table_encoding(
    const LossyCoeffTable& table,
    int num_symbols,
    const LossyCoeffTable* previous_table,
    const std::optional<ParametricM3> params) {
    if (num_symbols <= 0) {
        return std::unexpected(Error{ErrorCode::InvalidParameter,
                                     "coefficient table symbol count must be positive"});
    }
    // #m3: a parametric entry replaces the table entirely with its 8
    // fitted bytes; the reader rebuilds the same table from them.
    if (params.has_value()) {
        return TableEncodingChoice{CoeffTableEncoding::ParametricM3, 7u, {}};
    }
    if (table.num_symbols() < num_symbols ||
        (previous_table != nullptr && previous_table->num_symbols() < num_symbols)) {
        return std::unexpected(Error{ErrorCode::InvalidParameter,
                                     "coefficient table symbol count exceeds table"});
    }

    TableStats stats = collect_table_stats(table, previous_table, num_symbols);
    if (previous_table != nullptr && stats.delta_count == 0) {
        return TableEncodingChoice{CoeffTableEncoding::ReusePrevious, 0u, stats};
    }
    if (stats.nonzero_count == 0) {
        return std::unexpected(Error{ErrorCode::InvalidParameter,
                                     "coefficient table must contain at least one symbol"});
    }
    if (stats.nonzero_count == 1 &&
        table.symbol(stats.first_nonzero).freq == LossyCoeffTable::TABLE_SIZE) {
        return TableEncodingChoice{CoeffTableEncoding::SingleSymbol, 2u, stats};
    }
    if (stats.nonzero_count > std::numeric_limits<uint16_t>::max()) {
        return std::unexpected(Error{ErrorCode::InvalidParameter,
                                     "coefficient table has too many sparse symbols"});
    }

    const size_t dense_symbol_count =
        static_cast<size_t>(stats.last_nonzero - stats.first_nonzero + 1);
    TableEncodingChoice best{CoeffTableEncoding::DenseRange,
                             4u + dense_symbol_count * sizeof(uint16_t), stats};
    const auto consider = [&best](CoeffTableEncoding encoding, size_t payload_bytes) {
        if (payload_bytes < best.payload_bytes) {
            best.encoding = encoding;
            best.payload_bytes = payload_bytes;
        }
    };
    consider(CoeffTableEncoding::SparsePairs,
             2u + stats.nonzero_count * sizeof(uint16_t) * 2u);
    if (stats.fits_u8) {
        consider(CoeffTableEncoding::DenseRangeU8, 4u + dense_symbol_count);
        consider(CoeffTableEncoding::SparsePairsU8, 2u + stats.nonzero_count * 3u);
    }
    if (previous_table != nullptr && stats.delta_fits_i8 && stats.delta_count > 0) {
        consider(CoeffTableEncoding::DeltaSparseI8, 2u + stats.delta_count * 3u);
    }
    return best;
}

}  // namespace

Result<size_t> serialized_coefficient_table_size(const LossyCoeffTable& table,
                                                 int num_symbols,
                                                 const LossyCoeffTable* previous_table,
                                                 const std::optional<ParametricM3> params) {
    auto choice = choose_table_encoding(table, num_symbols, previous_table, params);
    if (!choice) {
        return std::unexpected(choice.error());
    }
    return 1u + choice->payload_bytes;
}

Result<std::vector<uint8_t>> serialize_coefficient_table(
    const LossyCoeffTable& table,
    int num_symbols,
    const std::optional<ParametricM3> params) {
    ByteWriter writer;
    auto written = write_coefficient_table(writer, table, num_symbols, nullptr, params);
    if (!written) {
        return std::unexpected(written.error());
    }
    return writer.finish();
}

Result<void> write_coefficient_table(ByteWriter& writer,
                                     const LossyCoeffTable& table,
                                     int num_symbols,
                                     const LossyCoeffTable* previous_table,
                                     const std::optional<ParametricM3> params) {
    auto choice = choose_table_encoding(table, num_symbols, previous_table, params);
    if (!choice) {
        return std::unexpected(choice.error());
    }
    const TableStats& stats = choice->stats;

    if (choice->encoding == CoeffTableEncoding::ParametricM3) {
        write_parametric_m3_entry(writer, *params);
        return {};
    }
    writer.write_u8(static_cast<uint8_t>(choice->encoding));
    switch (choice->encoding) {
    case CoeffTableEncoding::ReusePrevious:
        return {};
    case CoeffTableEncoding::SingleSymbol:
        writer.write_u16(static_cast<uint16_t>(stats.first_nonzero));
        return {};
    case CoeffTableEncoding::DenseRange:
    case CoeffTableEncoding::DenseRangeU8:
        writer.write_u16(static_cast<uint16_t>(stats.first_nonzero));
        writer.write_u16(static_cast<uint16_t>(stats.last_nonzero));
        for (int symbol = stats.first_nonzero; symbol <= stats.last_nonzero; ++symbol) {
            const uint16_t freq = table.symbol(symbol).freq;
            if (choice->encoding == CoeffTableEncoding::DenseRangeU8) {
                writer.write_u8(static_cast<uint8_t>(freq));
            } else {
                writer.write_u16(freq);
            }
        }
        return {};
    case CoeffTableEncoding::SparsePairs:
    case CoeffTableEncoding::SparsePairsU8:
        writer.write_u16(static_cast<uint16_t>(stats.nonzero_count));
        for (int symbol = stats.first_nonzero; symbol <= stats.last_nonzero; ++symbol) {
            const uint16_t freq = table.symbol(symbol).freq;
            if (freq == 0) {
                continue;
            }
            writer.write_u16(static_cast<uint16_t>(symbol));
            if (choice->encoding == CoeffTableEncoding::SparsePairsU8) {
                writer.write_u8(static_cast<uint8_t>(freq));
            } else {
                writer.write_u16(freq);
            }
        }
        return {};
    case CoeffTableEncoding::DeltaSparseI8:
        writer.write_u16(static_cast<uint16_t>(stats.delta_count));
        for (int symbol = 0; symbol < num_symbols; ++symbol) {
            const int delta = static_cast<int>(table.symbol(symbol).freq) -
                              static_cast<int>(previous_table->symbol(symbol).freq);
            if (delta == 0) {
                continue;
            }
            writer.write_u16(static_cast<uint16_t>(symbol));
            writer.write_u8(static_cast<uint8_t>(delta & 0xFF));
        }
        return {};
    default:
        break;
    }
    return std::unexpected(Error{ErrorCode::InvalidParameter,
                                 "coefficient table encoder selected an unsupported mode"});
}

Result<LossyCoeffTable> read_coefficient_table(ByteReader& reader,
                                               int num_symbols,
                                               std::string_view label,
                                               int limit,
                                               bool split,
                                               const LossyCoeffTable* previous_table) {
    if (num_symbols <= 0) {
        return std::unexpected(
            Error{ErrorCode::InvalidParameter, "coefficient table symbol count must be positive"});
    }

    auto encoding = reader.read_u8();
    if (!encoding) {
        return std::unexpected(encoding.error());
    }

    // #m3: a parametric entry carries no exact counts, so the normalized
    // fitted table IS the definition and skips the exact-count checks
    // below. limit/split come from the decoder config, never the file,
    // which is what makes the reconstruction deterministic.
    if (static_cast<CoeffTableEncoding>(*encoding) == CoeffTableEncoding::ParametricM3) {
        auto params = read_parametric_m3_params(reader, limit, label);
        if (!params) {
            return std::unexpected(params.error());
        }
        return reconstruct_parametric_m3(*params, limit, split);
    }

    std::vector<uint32_t> counts(static_cast<size_t>(num_symbols), 0);
    switch (static_cast<CoeffTableEncoding>(*encoding)) {
    case CoeffTableEncoding::ReusePrevious: {
        if (previous_table == nullptr) {
            return std::unexpected(invalid_table_error(label, "reuses a missing previous table"));
        }
        return *previous_table;
    }
    case CoeffTableEncoding::DeltaSparseI8: {
        if (previous_table == nullptr) {
            return std::unexpected(invalid_table_error(label, "uses delta coding without a previous table"));
        }
        counts = collect_exact_counts(*previous_table, num_symbols);

        auto pair_count = reader.read_u16();
        if (!pair_count) {
            return std::unexpected(pair_count.error());
        }
        if (*pair_count == 0) {
            return std::unexpected(invalid_table_error(label, "has zero delta pairs"));
        }

        std::vector<uint8_t> seen(static_cast<size_t>(num_symbols), 0);
        for (uint16_t i = 0; i < *pair_count; ++i) {
            auto symbol = reader.read_u16();
            auto delta_byte = reader.read_u8();
            if (!symbol || !delta_byte) {
                return std::unexpected(Error{ErrorCode::TruncatedInput,
                                             std::string(label) + " coefficient table is truncated"});
            }
            if (*symbol >= num_symbols) {
                return std::unexpected(invalid_table_error(label, "has invalid delta symbol index"));
            }
            if (seen[*symbol] != 0) {
                return std::unexpected(invalid_table_error(label, "duplicates a delta symbol"));
            }
            seen[*symbol] = 1;

            const int delta = *delta_byte <= 127
                ? static_cast<int>(*delta_byte)
                : static_cast<int>(*delta_byte) - 256;
            const int updated = static_cast<int>(counts[*symbol]) + delta;
            if (updated < 0 ||
                updated > static_cast<int>(LossyCoeffTable::TABLE_SIZE)) {
                return std::unexpected(invalid_table_error(label, "has an out-of-range delta frequency"));
            }
            counts[*symbol] = static_cast<uint32_t>(updated);
        }
        break;
    }
    case CoeffTableEncoding::SingleSymbol: {
        auto symbol = reader.read_u16();
        if (!symbol) {
            return std::unexpected(symbol.error());
        }
        if (*symbol >= num_symbols) {
            return std::unexpected(invalid_table_error(label, "has invalid single-symbol index"));
        }
        counts[*symbol] = LossyCoeffTable::TABLE_SIZE;
        break;
    }
    case CoeffTableEncoding::DenseRange: {
        auto first = reader.read_u16();
        auto last = reader.read_u16();
        if (!first || !last) {
            return std::unexpected(Error{ErrorCode::TruncatedInput,
                                         std::string(label) + " coefficient table is truncated"});
        }
        if (*first > *last || *last >= num_symbols) {
            return std::unexpected(invalid_table_error(label, "has invalid dense range"));
        }
        for (uint16_t symbol_index = *first; symbol_index <= *last; ++symbol_index) {
            auto freq = reader.read_u16();
            if (!freq) {
                return std::unexpected(freq.error());
            }
            counts[symbol_index] = *freq;
        }
        break;
    }
    case CoeffTableEncoding::DenseRangeU8: {
        auto first = reader.read_u16();
        auto last = reader.read_u16();
        if (!first || !last) {
            return std::unexpected(Error{ErrorCode::TruncatedInput,
                                         std::string(label) + " coefficient table is truncated"});
        }
        if (*first > *last || *last >= num_symbols) {
            return std::unexpected(invalid_table_error(label, "has invalid dense range"));
        }
        for (uint16_t symbol_index = *first; symbol_index <= *last; ++symbol_index) {
            auto freq = reader.read_u8();
            if (!freq) {
                return std::unexpected(freq.error());
            }
            counts[symbol_index] = *freq;
        }
        break;
    }
    case CoeffTableEncoding::SparsePairs: {
        auto pair_count = reader.read_u16();
        if (!pair_count) {
            return std::unexpected(pair_count.error());
        }
        if (*pair_count == 0) {
            return std::unexpected(invalid_table_error(label, "has zero sparse pairs"));
        }
        for (uint16_t i = 0; i < *pair_count; ++i) {
            auto symbol = reader.read_u16();
            auto freq = reader.read_u16();
            if (!symbol || !freq) {
                return std::unexpected(Error{ErrorCode::TruncatedInput,
                                             std::string(label) + " coefficient table is truncated"});
            }
            if (*symbol >= num_symbols) {
                return std::unexpected(invalid_table_error(label, "has invalid sparse symbol index"));
            }
            if (*freq == 0) {
                return std::unexpected(invalid_table_error(label, "has zero sparse frequency"));
            }
            if (counts[*symbol] != 0) {
                return std::unexpected(invalid_table_error(label, "duplicates a sparse symbol"));
            }
            counts[*symbol] = *freq;
        }
        break;
    }
    case CoeffTableEncoding::SparsePairsU8: {
        auto pair_count = reader.read_u16();
        if (!pair_count) {
            return std::unexpected(pair_count.error());
        }
        if (*pair_count == 0) {
            return std::unexpected(invalid_table_error(label, "has zero sparse pairs"));
        }
        for (uint16_t i = 0; i < *pair_count; ++i) {
            auto symbol = reader.read_u16();
            auto freq = reader.read_u8();
            if (!symbol || !freq) {
                return std::unexpected(Error{ErrorCode::TruncatedInput,
                                             std::string(label) + " coefficient table is truncated"});
            }
            if (*symbol >= num_symbols) {
                return std::unexpected(invalid_table_error(label, "has invalid sparse symbol index"));
            }
            if (*freq == 0) {
                return std::unexpected(invalid_table_error(label, "has zero sparse frequency"));
            }
            if (counts[*symbol] != 0) {
                return std::unexpected(invalid_table_error(label, "duplicates a sparse symbol"));
            }
            counts[*symbol] = *freq;
        }
        break;
    }
    default:
        return std::unexpected(invalid_table_error(label, "uses an unknown encoding"));
    }

    auto counts_valid = validate_exact_counts(counts, label);
    if (!counts_valid) {
        return std::unexpected(counts_valid.error());
    }

    LossyCoeffTable table;
    table.build_from_counts(counts.data(), num_symbols);
    for (int i = 0; i < num_symbols; ++i) {
        if (table.symbol(i).freq != counts[static_cast<size_t>(i)]) {
            return std::unexpected(invalid_table_error(label, "failed exact reconstruction"));
        }
    }
    return table;
}

}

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
#include <gtest/gtest.h>

#include "../src/core/coeff_table_stream.h"

using namespace wk;

namespace {

LossyCoeffTable make_table(const std::initializer_list<std::pair<int, uint32_t>>& entries,
                           int num_symbols) {
    std::vector<uint32_t> counts(static_cast<size_t>(num_symbols), 0);
    for (const auto& [symbol, count] : entries) {
        counts[static_cast<size_t>(symbol)] = count;
    }

    LossyCoeffTable table;
    table.build_from_counts(counts.data(), num_symbols);
    return table;
}

void expect_tables_equal(const LossyCoeffTable& actual,
                         const LossyCoeffTable& expected,
                         int num_symbols) {
    for (int symbol = 0; symbol < num_symbols; ++symbol) {
        EXPECT_EQ(actual.symbol(symbol).freq, expected.symbol(symbol).freq)
            << "symbol " << symbol;
    }
}

}

TEST(CoeffTableStreamTest, SingleSymbolRoundTrip) {
    constexpr int kNumSymbols = 8;
    auto table = make_table({{3, 1}}, kNumSymbols);

    ByteWriter writer;
    auto written = write_coefficient_table(writer, table, kNumSymbols);
    ASSERT_TRUE(written.has_value()) << written.error().message;

    const auto bytes = writer.finish();
    ASSERT_FALSE(bytes.empty());
    EXPECT_EQ(bytes.front(), static_cast<uint8_t>(CoeffTableEncoding::SingleSymbol));

    ByteReader reader(bytes);
    auto parsed = read_coefficient_table(reader, kNumSymbols, "unit", 7, true);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    EXPECT_EQ(parsed->symbol(3).freq, LossyCoeffTable::TABLE_SIZE);
}

TEST(CoeffTableStreamTest, SparsePairsU8RoundTrip) {
    constexpr int kNumSymbols = 256;
    auto table = make_table({
        {0, 1}, {15, 1}, {30, 1}, {45, 1}, {60, 1}, {75, 1},
        {90, 1}, {105, 1}, {120, 1}, {135, 1}, {150, 1}, {165, 1},
        {180, 1}, {195, 1}, {210, 1}, {225, 1}, {240, 1}, {255, 1}
    }, kNumSymbols);

    ByteWriter writer;
    auto written = write_coefficient_table(writer, table, kNumSymbols);
    ASSERT_TRUE(written.has_value()) << written.error().message;

    const auto bytes = writer.finish();
    ASSERT_FALSE(bytes.empty());
    EXPECT_EQ(bytes.front(), static_cast<uint8_t>(CoeffTableEncoding::SparsePairsU8));

    ByteReader reader(bytes);
    auto parsed = read_coefficient_table(reader, kNumSymbols, "unit", 255, true);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    for (int i = 0; i < kNumSymbols; ++i) {
        EXPECT_EQ(parsed->symbol(i).freq, table.symbol(i).freq);
    }
}

TEST(CoeffTableStreamTest, DenseRangeU8RoundTrip) {
    constexpr int kNumSymbols = 64;
    auto table = make_table({
        {8, 1}, {9, 1}, {10, 1}, {11, 1}, {12, 1},
        {13, 1}, {14, 1}, {15, 1}, {16, 1}, {17, 1},
        {18, 1}, {19, 1}, {20, 1}, {21, 1}, {22, 1},
        {23, 1}, {24, 1}, {25, 1}, {26, 1}, {27, 1}
    }, kNumSymbols);

    ByteWriter writer;
    auto written = write_coefficient_table(writer, table, kNumSymbols);
    ASSERT_TRUE(written.has_value()) << written.error().message;

    const auto bytes = writer.finish();
    ASSERT_FALSE(bytes.empty());
    EXPECT_EQ(bytes.front(), static_cast<uint8_t>(CoeffTableEncoding::DenseRangeU8));

    ByteReader reader(bytes);
    auto parsed = read_coefficient_table(reader, kNumSymbols, "unit", 63, true);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    for (int i = 0; i < kNumSymbols; ++i) {
        EXPECT_EQ(parsed->symbol(i).freq, table.symbol(i).freq);
    }
}

TEST(CoeffTableStreamTest, FallsBackToDenseRangeU16ForWideFrequencies) {
    constexpr int kNumSymbols = 32;
    auto table = make_table({{8, 1}, {9, 1}}, kNumSymbols);

    ByteWriter writer;
    auto written = write_coefficient_table(writer, table, kNumSymbols);
    ASSERT_TRUE(written.has_value()) << written.error().message;

    const auto bytes = writer.finish();
    ASSERT_FALSE(bytes.empty());
    EXPECT_EQ(bytes.front(), static_cast<uint8_t>(CoeffTableEncoding::DenseRange));

    ByteReader reader(bytes);
    auto parsed = read_coefficient_table(reader, kNumSymbols, "unit", 31, true);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    for (int i = 0; i < kNumSymbols; ++i) {
        EXPECT_EQ(parsed->symbol(i).freq, table.symbol(i).freq);
    }
}

TEST(CoeffTableStreamTest, FallsBackToSparsePairsU16ForWideFrequencies) {
    constexpr int kNumSymbols = 32;
    auto table = make_table({{1, 1}, {17, 1}, {31, 1}}, kNumSymbols);

    ByteWriter writer;
    auto written = write_coefficient_table(writer, table, kNumSymbols);
    ASSERT_TRUE(written.has_value()) << written.error().message;

    const auto bytes = writer.finish();
    ASSERT_FALSE(bytes.empty());
    EXPECT_EQ(bytes.front(), static_cast<uint8_t>(CoeffTableEncoding::SparsePairs));

    ByteReader reader(bytes);
    auto parsed = read_coefficient_table(reader, kNumSymbols, "unit", 31, true);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    for (int i = 0; i < kNumSymbols; ++i) {
        EXPECT_EQ(parsed->symbol(i).freq, table.symbol(i).freq);
    }
}

TEST(CoeffTableStreamTest, ReusesPreviousTableWhenFrequenciesMatch) {
    constexpr int kNumSymbols = 32;
    auto table = make_table({{2, 1}, {7, 1}, {19, 1}}, kNumSymbols);

    ByteWriter writer;
    auto written = write_coefficient_table(writer, table, kNumSymbols, &table);
    ASSERT_TRUE(written.has_value()) << written.error().message;

    const auto bytes = writer.finish();
    ASSERT_EQ(bytes.size(), 1u);
    EXPECT_EQ(bytes.front(), static_cast<uint8_t>(CoeffTableEncoding::ReusePrevious));

    ByteReader reader(bytes);
    auto parsed = read_coefficient_table(reader, kNumSymbols, "unit", 31, true, &table);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    expect_tables_equal(*parsed, table, kNumSymbols);
}

TEST(CoeffTableStreamTest, DeltaEncodesSmallSequentialTableChanges) {
    constexpr int kNumSymbols = 512;
    auto previous = make_table({{3, 1000}, {101, 1000}, {205, 1000}, {411, 1000}}, kNumSymbols);
    auto current = make_table({{3, 900}, {101, 1100}, {205, 1000}, {411, 1000}}, kNumSymbols);

    ByteWriter writer;
    auto written = write_coefficient_table(writer, current, kNumSymbols, &previous);
    ASSERT_TRUE(written.has_value()) << written.error().message;

    const auto bytes = writer.finish();
    ASSERT_FALSE(bytes.empty());
    EXPECT_EQ(bytes.front(), static_cast<uint8_t>(CoeffTableEncoding::DeltaSparseI8));

    ByteReader reader(bytes);
    auto parsed = read_coefficient_table(reader, kNumSymbols, "unit", 511, true, &previous);
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;
    expect_tables_equal(*parsed, current, kNumSymbols);
}

TEST(CoeffTableStreamTest, RejectsReuseWithoutPreviousTable) {
    ByteWriter writer;
    writer.write_u8(static_cast<uint8_t>(CoeffTableEncoding::ReusePrevious));
    const auto bytes = writer.finish();

    ByteReader reader(bytes);
    auto parsed = read_coefficient_table(reader, 8, "unit", 7, true);
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error().code, ErrorCode::RansError);
    EXPECT_NE(parsed.error().message.find("missing previous table"), std::string::npos);
}

TEST(CoeffTableStreamTest, RejectsDeltaWithoutPreviousTable) {
    ByteWriter writer;
    writer.write_u8(static_cast<uint8_t>(CoeffTableEncoding::DeltaSparseI8));
    writer.write_u16(1);
    writer.write_u16(7);
    writer.write_u8(1);
    const auto bytes = writer.finish();

    ByteReader reader(bytes);
    auto parsed = read_coefficient_table(reader, 32, "unit", 31, true);
    ASSERT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error().code, ErrorCode::RansError);
    EXPECT_NE(parsed.error().message.find("without a previous table"), std::string::npos);
}

TEST(CoeffTableStreamTest, RejectsUnknownEncoding) {
    ByteWriter writer;
    writer.write_u8(0xFF);
    const auto bytes = writer.finish();

    ByteReader reader(bytes);
    auto parsed = read_coefficient_table(reader, 8, "unit", 7, true);
    EXPECT_FALSE(parsed.has_value());
    EXPECT_EQ(parsed.error().code, ErrorCode::RansError);
}

// #sa: serialized size must match the writer byte count exactly, for
// every encoding the writer can pick (the size feeds RDO decisions).
TEST(CoeffTableStreamTest, SerializedSizeMatchesWriter) {
    struct Case {
        LossyCoeffTable table;
        int num_symbols;
        const LossyCoeffTable* previous;
    };
    const auto single = make_table({{3, 1}}, 8);
    const auto dense_u16 = make_table({{8, 1}, {9, 1}}, 32);
    const auto sparse_u16 = make_table({{1, 1}, {17, 1}, {31, 1}}, 32);
    const auto prev = make_table({{3, 1000}, {101, 1000}, {205, 1000}, {411, 1000}}, 512);
    const auto delta = make_table({{3, 900}, {101, 1100}, {205, 1000}, {411, 1000}}, 512);
    const auto wide = make_table({{0, 5}, {700, 3}, {2048, 2}}, 2049);
    std::vector<uint32_t> dense_counts(64, 0);
    for (int i = 8; i < 28; ++i) dense_counts[static_cast<size_t>(i)] = 1;
    LossyCoeffTable dense_u8;
    dense_u8.build_from_counts(dense_counts.data(), 64);
    std::vector<uint32_t> sparse_counts(256, 0);
    for (int i = 0; i < 256; i += 15) sparse_counts[static_cast<size_t>(i)] = 1;
    LossyCoeffTable sparse_u8;
    sparse_u8.build_from_counts(sparse_counts.data(), 256);

    const std::vector<Case> cases = {
        {single, 8, nullptr}, {dense_u16, 32, nullptr}, {sparse_u16, 32, nullptr},
        {dense_u8, 64, nullptr}, {sparse_u8, 256, nullptr}, {wide, 2049, nullptr},
        {delta, 512, &prev}, {prev, 512, &prev}, {delta, 512, nullptr},
    };
    for (const auto& c : cases) {
        ByteWriter writer;
        ASSERT_TRUE(write_coefficient_table(writer, c.table, c.num_symbols, c.previous).has_value());
        const auto size = serialized_coefficient_table_size(c.table, c.num_symbols, c.previous);
        ASSERT_TRUE(size.has_value()) << size.error().message;
        EXPECT_EQ(*size, writer.size());
        const auto bytes = serialize_coefficient_table(c.table, c.num_symbols, std::nullopt);
        ASSERT_TRUE(bytes.has_value()) << bytes.error().message;
        ByteWriter plain;
        ASSERT_TRUE(write_coefficient_table(plain, c.table, c.num_symbols).has_value());
        EXPECT_EQ(*bytes, plain.finish());
    }
    // Parametric entry: fixed 8 bytes regardless of the table.
    const ParametricM3 params{/*z_q=*/10, /*p1_q=*/20, /*r_q=*/3, /*max_mag=*/100};
    ByteWriter writer;
    ASSERT_TRUE(write_coefficient_table(writer, wide, 2049, nullptr, params).has_value());
    const auto size = serialized_coefficient_table_size(wide, 2049, nullptr, params);
    ASSERT_TRUE(size.has_value());
    EXPECT_EQ(*size, writer.size());
    EXPECT_EQ(*size, 8u);
    // Errors mirror the writer.
    EXPECT_FALSE(serialized_coefficient_table_size(wide, 0).has_value());
    LossyCoeffTable empty;
    EXPECT_FALSE(serialized_coefficient_table_size(empty, 8).has_value());
}

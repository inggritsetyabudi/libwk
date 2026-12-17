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

// AVX2 kernels, Fase 12 S0 (proof kernel K6 subsample_420).
// This TU is compiled with per-file -mavx2 (see
// src/arch/x86_64/arch.cmake) — never a global -march. The rest of
// the library stays baseline x86-64, so the binary runs on machines
// without AVX2 and the dispatch table picks the scalar path there.
#include "kernels_avx2.h"

#include <algorithm>
#include <cstdint>
#include <immintrin.h>

#include "../../core/dct.h"

namespace wk::arch {

// K6 subsample_420, AVX2. Bit-identical to subsample_420_scalar for
// any int16 input: the scalar computes (sum+2)/4 with C++
// truncation toward zero; the vector path adds 3 to negative
// (sum+2) before the arithmetic shift, which is exactly truncation
// for division by 4. Sums stay in int32 ([-131072, 131068]) and
// results in int16, so _mm_packs_epi32 never saturates.
// 8 outputs per iteration (one 256-bit load per row); odd widths,
// odd heights and the replicated edge column/row fall to the scalar
// tail, which is the same code as subsample_420_scalar.
void subsample_420_avx2(const int16_t* in, int16_t* out, uint32_t width,
                         uint32_t height) {
    const uint32_t out_w = (width + 1) / 2;
    const uint32_t out_h = (height + 1) / 2;
    // Outputs whose 16 input columns fit: 2*j + 16 <= width.
    const uint32_t vec_out =
        (width >= 16) ? (width - 16) / 2 + 1 : 0;

    const __m256i ones = _mm256_set1_epi16(1);
    const __m256i two = _mm256_set1_epi32(2);
    const __m256i three = _mm256_set1_epi32(3);

    for (uint32_t row = 0; row < out_h; ++row) {
        const uint32_t r0 = row * 2;
        const uint32_t r1 = std::min(r0 + 1, height - 1);
        const int16_t* in0 = in + static_cast<size_t>(r0) * width;
        const int16_t* in1 = in + static_cast<size_t>(r1) * width;
        int16_t* out_row = out + static_cast<size_t>(row) * out_w;

        uint32_t col = 0;
        for (; col < vec_out; col += 8) {
            const __m256i a = _mm256_loadu_si256(
                reinterpret_cast<const __m256i*>(in0 + 2 * col));
            const __m256i b = _mm256_loadu_si256(
                reinterpret_cast<const __m256i*>(in1 + 2 * col));
            // Pairwise horizontal sums: 8 x int32 per row.
            __m256i s = _mm256_add_epi32(_mm256_madd_epi16(a, ones),
                                         _mm256_madd_epi16(b, ones));
            s = _mm256_add_epi32(s, two);
            // Truncating /4: add 3 where s < 0, then shift.
            const __m256i neg = _mm256_srai_epi32(s, 31);
            s = _mm256_add_epi32(s, _mm256_and_si256(neg, three));
            s = _mm256_srai_epi32(s, 2);
            // _mm256_packs_epi32 packs lane-wise (low lane first), so
            // pack the two 128-bit halves with the 128-bit pack.
            const __m128i packed = _mm_packs_epi32(
                _mm256_castsi256_si128(s),
                _mm256_extracti128_si256(s, 1));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(out_row + col),
                             packed);
        }
        // Scalar tail: odd widths and the replicated edge column.
        for (; col < out_w; ++col) {
            const uint32_t c0 = col * 2;
            const uint32_t c1 = std::min(c0 + 1, width - 1);
            const int sum = in0[c0] + in0[c1] + in1[c0] + in1[c1];
            out_row[col] = static_cast<int16_t>((sum + 2) / 4);
        }
    }
}

// K1/K2 DCT + Haar 8x8, AVX2. Bit-identical to scalar by
// construction: one lane per output coefficient (forward) or output
// sample (inverse), and each lane runs the scalar mul/add sequence
// in the same order (index 0..7, mul then add, never FMA — this TU
// is -mavx2 -ffp-contract=off, no -mfma). Basis tables come from
// dct.cpp accessors (exact same float bits); the transposed copies
// below only copy bits. Column passes run as row passes between two
// register transposes (pure data movement, no arithmetic).
namespace {

using Table8 = std::array<std::array<float, 8>, 8>;

Table8 transposed(const Table8& table) {
    Table8 out{};
    for (int k = 0; k < 8; ++k) {
        for (int n = 0; n < 8; ++n) {
            out[n][k] = table[k][n];
        }
    }
    return out;
}

const Table8& cosine_transposed() {
    static const Table8 table = transposed(cosine_table());
    return table;
}

const Table8& haar_transposed() {
    static const Table8 table = transposed(haar_table());
    return table;
}

// alpha(0) literal must match dct.cpp alpha() bit for bit. Built
// inside the kernel, never as a global: a global __m256 initializer
// could emit AVX2 instructions at program startup on machines
// without AVX2, before dispatch ever picks the scalar path.
constexpr float kAlpha0 = 0.35355339059327376220f;

// Forward 1D: lane k accumulates sum_n data[n] * table[k][n].
__m256 forward_1d(__m256 data, const Table8& table_t, bool scale_alpha) {
    alignas(32) float in[8];
    _mm256_store_ps(in, data);
    __m256 acc = _mm256_setzero_ps();
    for (int n = 0; n < 8; ++n) {
        acc = _mm256_add_ps(
            acc, _mm256_mul_ps(_mm256_set1_ps(in[n]),
                               _mm256_loadu_ps(table_t[n].data())));
    }
    if (scale_alpha) {
        acc = _mm256_mul_ps(
            acc, _mm256_set_ps(0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f,
                               kAlpha0));
    }
    return acc;
}

// Inverse 1D: lane n accumulates sum_k term[k] * table[k][n], where
// term[k] is alpha(k)*data[k] for DCT, data[k] for Haar (scalar mul,
// same association as dct.cpp).
__m256 inverse_1d(__m256 data, const Table8& table, bool scale_alpha) {
    alignas(32) float in[8];
    _mm256_store_ps(in, data);
    __m256 acc = _mm256_setzero_ps();
    for (int k = 0; k < 8; ++k) {
        const float term =
            scale_alpha ? ((k == 0 ? kAlpha0 : 0.5f) * in[k]) : in[k];
        acc = _mm256_add_ps(
            acc, _mm256_mul_ps(_mm256_set1_ps(term),
                               _mm256_loadu_ps(table[k].data())));
    }
    return acc;
}

void transpose_8x8(__m256 rows[8]) {
    const __m256 t0 = _mm256_unpacklo_ps(rows[0], rows[1]);
    const __m256 t1 = _mm256_unpackhi_ps(rows[0], rows[1]);
    const __m256 t2 = _mm256_unpacklo_ps(rows[2], rows[3]);
    const __m256 t3 = _mm256_unpackhi_ps(rows[2], rows[3]);
    const __m256 t4 = _mm256_unpacklo_ps(rows[4], rows[5]);
    const __m256 t5 = _mm256_unpackhi_ps(rows[4], rows[5]);
    const __m256 t6 = _mm256_unpacklo_ps(rows[6], rows[7]);
    const __m256 t7 = _mm256_unpackhi_ps(rows[6], rows[7]);
    const __m256 u0 = _mm256_shuffle_ps(t0, t2, 0x44);
    const __m256 u1 = _mm256_shuffle_ps(t0, t2, 0xEE);
    const __m256 u2 = _mm256_shuffle_ps(t1, t3, 0x44);
    const __m256 u3 = _mm256_shuffle_ps(t1, t3, 0xEE);
    const __m256 u4 = _mm256_shuffle_ps(t4, t6, 0x44);
    const __m256 u5 = _mm256_shuffle_ps(t4, t6, 0xEE);
    const __m256 u6 = _mm256_shuffle_ps(t5, t7, 0x44);
    const __m256 u7 = _mm256_shuffle_ps(t5, t7, 0xEE);
    rows[0] = _mm256_permute2f128_ps(u0, u4, 0x20);
    rows[1] = _mm256_permute2f128_ps(u1, u5, 0x20);
    rows[2] = _mm256_permute2f128_ps(u2, u6, 0x20);
    rows[3] = _mm256_permute2f128_ps(u3, u7, 0x20);
    rows[4] = _mm256_permute2f128_ps(u0, u4, 0x31);
    rows[5] = _mm256_permute2f128_ps(u1, u5, 0x31);
    rows[6] = _mm256_permute2f128_ps(u2, u6, 0x31);
    rows[7] = _mm256_permute2f128_ps(u3, u7, 0x31);
}

void load_rows(const std::array<float, 64>& block, __m256 rows[8]) {
    for (int r = 0; r < 8; ++r) {
        rows[r] = _mm256_loadu_ps(&block[r * 8]);
    }
}

void store_rows(std::array<float, 64>& block, const __m256 rows[8]) {
    for (int r = 0; r < 8; ++r) {
        _mm256_storeu_ps(&block[r * 8], rows[r]);
    }
}

void transform_2d_avx2(std::array<float, 64>& block, const Table8& table,
                       const Table8& table_t, bool inverse,
                       bool scale_alpha) {
    __m256 rows[8];
    load_rows(block, rows);
    if (!inverse) {
        for (int r = 0; r < 8; ++r) {
            rows[r] = forward_1d(rows[r], table_t, scale_alpha);
        }
        transpose_8x8(rows);
        for (int r = 0; r < 8; ++r) {
            rows[r] = forward_1d(rows[r], table_t, scale_alpha);
        }
        transpose_8x8(rows);
    } else {
        transpose_8x8(rows);
        for (int r = 0; r < 8; ++r) {
            rows[r] = inverse_1d(rows[r], table, scale_alpha);
        }
        transpose_8x8(rows);
        for (int r = 0; r < 8; ++r) {
            rows[r] = inverse_1d(rows[r], table, scale_alpha);
        }
    }
    store_rows(block, rows);
}

}  // namespace

void dct_2d_forward_avx2(std::array<float, 64>& block) {
    transform_2d_avx2(block, cosine_table(), cosine_transposed(),
                      false, true);
}

void dct_2d_inverse_avx2(std::array<float, 64>& block) {
    transform_2d_avx2(block, cosine_table(), cosine_transposed(),
                      true, true);
}

void haar_2d_forward_avx2(std::array<float, 64>& block) {
    transform_2d_avx2(block, haar_table(), haar_transposed(),
                      false, false);
}

void haar_2d_inverse_avx2(std::array<float, 64>& block) {
    transform_2d_avx2(block, haar_table(), haar_transposed(),
                      true, false);
}

}  // namespace wk::arch

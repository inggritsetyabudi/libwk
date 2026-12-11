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

}  // namespace wk::arch

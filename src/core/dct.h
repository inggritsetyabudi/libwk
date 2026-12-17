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


#include "common.h"
#include <array>

namespace wk {

constexpr std::array<int, 64> ZIGZAG_ORDER = {{
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63
}};

constexpr std::array<int, 64> ZIGZAG_INV = [] {
    std::array<int, 64> inv{};
    for (int i = 0; i < 64; ++i) {
        inv[ZIGZAG_ORDER[i]] = i;
    }
    return inv;
}();

using DctBlock = std::array<float, 64>;
using DctBlockI16 = std::array<int16_t, 64>;


void dct_1d_forward(float* data);


void dct_2d_forward(DctBlock& block);


void dct_forward_from_pixels(const int16_t* pixels, int stride, DctBlock& out);


void dct_1d_inverse(float* data);


void dct_2d_inverse(DctBlock& block);

// #haar: Haar wavelet 8x8 orthonormal basis (rows: DC, half-difference,
// quarter-differences, pair-differences). Verified orthonormal
// (max|H*H^T-I| ~ 3e-9); the first Haar kernel tried in the probe was
// NOT orthonormal (0.707) and produced fake -37%..-62% wins — never
// trust a Haar number without this check (see haar_test.cpp).
void haar_1d_forward(float* data);
void haar_1d_inverse(float* data);
void haar_2d_forward(DctBlock& block);
void haar_2d_inverse(DctBlock& block);

// Dispatch: Haar when use_haar, DCT otherwise. RDO and encode/decode
// must use the same transform for the same block (see predict.cpp).
void transform_2d_forward(DctBlock& block, bool use_haar);
void transform_2d_inverse(DctBlock& block, bool use_haar);

// Scalar 2D transforms (dispatch fallback; Fase 12 S2). The public
// dct_2d_*/haar_2d_* above route through wk::dispatch::table().
void dct_2d_forward_scalar(DctBlock& block);
void dct_2d_inverse_scalar(DctBlock& block);
void haar_2d_forward_scalar(DctBlock& block);
void haar_2d_inverse_scalar(DctBlock& block);

// Transform basis tables, single source of truth: SIMD kernels must
// use these exact float bits, never recompute them.
const std::array<std::array<float, 8>, 8>& cosine_table();
const std::array<std::array<float, 8>, 8>& haar_table();


void dct_inverse_to_pixels(const DctBlock& block, int16_t* pixels,
                            int stride, int16_t max_val);

}

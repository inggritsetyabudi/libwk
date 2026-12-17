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

// AVX2 kernels (Fase 12). Plain declarations only — the bodies live
// in per-file AVX2 translation units in this folder, so no intrinsic
// ever leaks into src/core/. Call only via wk::dispatch::table()
// (or directly from tests); never call from core code.
#include <array>
#include <cstdint>

namespace wk::arch {

// K6 subsample_420, AVX2: bit-identical to subsample_420_scalar for
// any int16 input (see tests/arch_test.cpp). Assumes nothing about
// alignment; handles odd widths/heights via a scalar tail.
void subsample_420_avx2(const int16_t* in, int16_t* out, uint32_t width,
                         uint32_t height);

// K1/K2 DCT + Haar 8x8 2D transforms, AVX2: bit-identical to the
// scalar transforms for any float input. One lane per output
// coefficient/sample; per-lane mul/add order matches scalar exactly,
// no FMA (see kernels_avx2.cpp).
void dct_2d_forward_avx2(std::array<float, 64>& block);
void dct_2d_inverse_avx2(std::array<float, 64>& block);
void haar_2d_forward_avx2(std::array<float, 64>& block);
void haar_2d_inverse_avx2(std::array<float, 64>& block);

}  // namespace wk::arch

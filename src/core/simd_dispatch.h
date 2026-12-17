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

// Fase 12 SIMD dispatch (S0). ISA-neutral kernel table, resolved
// ONCE from wk::arch::cpu_features(); default is scalar. src/core/
// calls kernels only through this table — no intrinsics in core.
// Each entry carries its implementation name so tests can prove
// which path the dispatch actually picked (G6).
#include <array>
#include <cstdint>

// Relative include (like threading.h): resolves from this file's own
// directory, so test TUs without src/ on their include path work too.
#include "../arch/cpu_features.h"

namespace wk::dispatch {

// One kernel signature per entry; add a column per kernel, one row
// per ISA (scalar first, AVX2 next; AVX512/NEON later, if ever).
using Subsample420Fn = void (*)(const int16_t* in, int16_t* out,
                                uint32_t width, uint32_t height);

using Transform2dFn = void (*)(std::array<float, 64>& block);

struct Table {
    Subsample420Fn subsample_420 = nullptr;
    // "scalar" | "avx2" — which implementation subsample_420 points to.
    const char* subsample_420_impl = "scalar";
    Transform2dFn dct_2d_forward = nullptr;
    const char* dct_2d_forward_impl = "scalar";
    Transform2dFn dct_2d_inverse = nullptr;
    const char* dct_2d_inverse_impl = "scalar";
    Transform2dFn haar_2d_forward = nullptr;
    const char* haar_2d_forward_impl = "scalar";
    Transform2dFn haar_2d_inverse = nullptr;
    const char* haar_2d_inverse_impl = "scalar";
};

// The resolved table (same object on every call).
const Table& table();

// Test hook only: force re-resolution with the given features
// (nullptr restores real CPU detection). Production never calls it.
void override_features(const arch::CpuFeatures* features);

}  // namespace wk::dispatch

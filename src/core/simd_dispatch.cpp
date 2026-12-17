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
#include "simd_dispatch.h"

#include <atomic>
#include <mutex>
#include <optional>

#include "colorspace.h"
#include "dct.h"
#if defined(WK_ARCH_X86_64)
#include "../arch/x86_64/kernels_avx2.h"
#endif

namespace wk::dispatch {

namespace {

// Tables are immutable function-local statics, so a reference handed
// out before an override stays valid after it.
const Table& resolve(const arch::CpuFeatures& features) {
    static const Table scalar_table{
        &subsample_420_scalar, "scalar",
        &dct_2d_forward_scalar, "scalar",
        &dct_2d_inverse_scalar, "scalar",
        &haar_2d_forward_scalar, "scalar",
        &haar_2d_inverse_scalar, "scalar"};
#if defined(WK_ARCH_X86_64)
    static const Table avx2_table{
        &arch::subsample_420_avx2, "avx2",
        &arch::dct_2d_forward_avx2, "avx2",
        &arch::dct_2d_inverse_avx2, "avx2",
        &arch::haar_2d_forward_avx2, "avx2",
        &arch::haar_2d_inverse_avx2, "avx2"};
    if (features.avx2) {
        return avx2_table;
    }
#else
    (void)features;
#endif
    return scalar_table;
}

std::mutex g_mutex;
std::atomic<const Table*> g_table{nullptr};
std::optional<arch::CpuFeatures> g_override;

}  // namespace

const Table& table() {
    const Table* cached = g_table.load(std::memory_order_acquire);
    if (cached == nullptr) {
        std::lock_guard<std::mutex> lock(g_mutex);
        cached = g_table.load(std::memory_order_relaxed);
        if (cached == nullptr) {
            const arch::CpuFeatures features =
                g_override.has_value() ? *g_override : arch::cpu_features();
            cached = &resolve(features);
            g_table.store(cached, std::memory_order_release);
        }
    }
    return *cached;
}

void override_features(const arch::CpuFeatures* features) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (features != nullptr) {
        g_override = *features;
    } else {
        g_override.reset();
    }
    g_table.store(nullptr, std::memory_order_release);
}

}  // namespace wk::dispatch

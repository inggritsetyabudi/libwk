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
#include <cmath>
#include <cstring>
#include <cstdint>
#include <random>
#include <utility>
#include <vector>
#include "../src/arch/arch.h"
#include "../src/arch/cpu_features.h"
#include "../src/core/colorspace.h"
#include "../src/core/dct.h"
#include "../src/core/simd_dispatch.h"
#if defined(WK_ARCH_X86_64)
#include "../src/arch/x86_64/kernels_avx2.h"
#endif

using namespace wk;

// The dispatch in src/arch/arch.h must resolve to exactly one target
// and report it. The #if chain here mirrors the header's own order,
// so a drift between the two (e.g. a new arch added to one but not
// the other) fails this test instead of silently picking generic.
TEST(ArchTest, NameMatchesCompileTimeTarget) {
    const char* name = arch_name();
    ASSERT_NE(name, nullptr);
    ASSERT_NE(name[0], '\0');
#if defined(__EMSCRIPTEN__)
    EXPECT_STREQ(name, "wasm");
#elif defined(__x86_64__) || defined(_M_X64)
    EXPECT_STREQ(name, "x86_64");
#elif defined(__aarch64__) || defined(_M_ARM64)
    EXPECT_STREQ(name, "aarch64");
#elif defined(__arm__) || defined(_M_ARM)
    EXPECT_STREQ(name, "arm");
#else
    EXPECT_STREQ(name, "generic");
#endif
}

TEST(ArchTest, ExactlyOneTargetMacroIsDefined) {
    int defined = 0;
#if defined(WK_ARCH_WASM)
    ++defined;
#endif
#if defined(WK_ARCH_X86_64)
    ++defined;
#endif
#if defined(WK_ARCH_AARCH64)
    ++defined;
#endif
#if defined(WK_ARCH_ARM)
    ++defined;
#endif
#if defined(WK_ARCH_GENERIC)
    ++defined;
#endif
    EXPECT_EQ(defined, 1);
}

// CPU feature detection (src/arch/cpu_features.h): the report is
// deterministic, and its flags must agree with the compile-time
// target. Only architecturally guaranteed flags are asserted
// positively; everything else is checked for consistency (a wider
// flag implies the narrower ones it builds on).
TEST(ArchTest, CpuFeaturesIsDeterministic) {
    const arch::CpuFeatures first = arch::cpu_features();
    const arch::CpuFeatures second = arch::cpu_features();
    EXPECT_EQ(first.sse2, second.sse2);
    EXPECT_EQ(first.sse4_1, second.sse4_1);
    EXPECT_EQ(first.avx2, second.avx2);
    EXPECT_EQ(first.avx512f, second.avx512f);
    EXPECT_EQ(first.neon, second.neon);
    EXPECT_EQ(first.sve, second.sve);
    EXPECT_EQ(first.sve2, second.sve2);
}

TEST(ArchTest, CpuFeaturesMatchesCompileTimeTarget) {
    const arch::CpuFeatures features = arch::cpu_features();
#if defined(__x86_64__) || defined(_M_X64)
    // SSE2 is part of the x86-64 baseline, so it must be present.
    EXPECT_TRUE(features.sse2);
    // AVX-512F implies AVX2, and AVX2 implies SSE4.1.
    if (features.avx512f) {
        EXPECT_TRUE(features.avx2);
    }
    if (features.avx2) {
        EXPECT_TRUE(features.sse4_1);
    }
    EXPECT_FALSE(features.neon);
    EXPECT_FALSE(features.sve);
    EXPECT_FALSE(features.sve2);
#elif defined(__aarch64__) || defined(_M_ARM64)
    // NEON is mandatory on AArch64.
    EXPECT_TRUE(features.neon);
    // SVE2 implies SVE.
    if (features.sve2) {
        EXPECT_TRUE(features.sve);
    }
    EXPECT_FALSE(features.sse2);
    EXPECT_FALSE(features.sse4_1);
    EXPECT_FALSE(features.avx2);
    EXPECT_FALSE(features.avx512f);
#elif defined(__arm__) || defined(_M_ARM)
    // NEON is optional on 32-bit ARM: no positive assertion, only
    // that no x86 flag can ever be set here.
    EXPECT_FALSE(features.sse2);
    EXPECT_FALSE(features.sse4_1);
    EXPECT_FALSE(features.avx2);
    EXPECT_FALSE(features.avx512f);
    EXPECT_FALSE(features.sve);
    EXPECT_FALSE(features.sve2);
#else
    // Generic and wasm: detection reports nothing.
    EXPECT_FALSE(features.sse2);
    EXPECT_FALSE(features.sse4_1);
    EXPECT_FALSE(features.avx2);
    EXPECT_FALSE(features.avx512f);
    EXPECT_FALSE(features.neon);
    EXPECT_FALSE(features.sve);
    EXPECT_FALSE(features.sve2);
#endif
}

// ---- Fase 12 S0: dispatch table + K6 subsample_420 (AVX2) ----
// TDD: these tests were written before the AVX2 kernel existed, so
// they failed (link error: no subsample_420_avx2 symbol) until the
// kernel landed; the dispatch-selection test fails while the table
// still resolves to scalar.

namespace {

// Deterministic pseudo-random plane in [lo, hi].
std::vector<int16_t> RandomPlane(uint32_t w, uint32_t h, int lo, int hi,
                                 uint32_t seed) {
    std::mt19937 rng(seed);
    std::uniform_int_distribution<int> dist(lo, hi);
    std::vector<int16_t> plane(static_cast<size_t>(w) * h);
    for (auto& v : plane) {
        v = static_cast<int16_t>(dist(rng));
    }
    return plane;
}

uint32_t SubsampleOutW(uint32_t w) { return (w + 1) / 2; }
uint32_t SubsampleOutH(uint32_t h) { return (h + 1) / 2; }

void ExpectSubsampleIdentical(const std::vector<int16_t>& in, uint32_t w,
                              uint32_t h, dispatch::Subsample420Fn other) {
    std::vector<int16_t> ref(SubsampleOutW(w) * SubsampleOutH(h));
    std::vector<int16_t> got(ref.size());
    subsample_420_scalar(in.data(), ref.data(), w, h);
    other(in.data(), got.data(), w, h);
    EXPECT_EQ(got, ref) << "w=" << w << " h=" << h;
}

}  // namespace

TEST(DispatchTest, SelectsAvx2WhenAvailable) {
    const arch::CpuFeatures features = arch::cpu_features();
    const dispatch::Table& table = dispatch::table();
    if (features.avx2) {
        EXPECT_STREQ(table.subsample_420_impl, "avx2");
        EXPECT_NE(table.subsample_420, &subsample_420_scalar);
        EXPECT_STREQ(table.dct_2d_forward_impl, "avx2");
        EXPECT_STREQ(table.dct_2d_inverse_impl, "avx2");
        EXPECT_STREQ(table.haar_2d_forward_impl, "avx2");
        EXPECT_STREQ(table.haar_2d_inverse_impl, "avx2");
        EXPECT_NE(table.dct_2d_forward, &dct_2d_forward_scalar);
        EXPECT_NE(table.haar_2d_inverse, &haar_2d_inverse_scalar);
    } else {
        EXPECT_STREQ(table.subsample_420_impl, "scalar");
        EXPECT_EQ(table.subsample_420, &subsample_420_scalar);
        EXPECT_STREQ(table.dct_2d_forward_impl, "scalar");
        EXPECT_EQ(table.dct_2d_forward, &dct_2d_forward_scalar);
        EXPECT_EQ(table.haar_2d_inverse, &haar_2d_inverse_scalar);
    }
}

TEST(DispatchTest, ScalarFallbackWhenAvx2Disabled) {
    // Force re-resolution with no ISA flags: the table must fall
    // back to scalar, and the dispatched call must still be correct.
    struct RestoreOverride {
        ~RestoreOverride() { dispatch::override_features(nullptr); }
    };
    RestoreOverride restore;
    arch::CpuFeatures no_simd;
    dispatch::override_features(&no_simd);
    const dispatch::Table& table = dispatch::table();
    EXPECT_STREQ(table.subsample_420_impl, "scalar");
    EXPECT_EQ(table.subsample_420, &subsample_420_scalar);
    EXPECT_STREQ(table.dct_2d_forward_impl, "scalar");
    EXPECT_EQ(table.dct_2d_forward, &dct_2d_forward_scalar);
    EXPECT_EQ(table.dct_2d_inverse, &dct_2d_inverse_scalar);
    EXPECT_EQ(table.haar_2d_forward, &haar_2d_forward_scalar);
    EXPECT_EQ(table.haar_2d_inverse, &haar_2d_inverse_scalar);
    const auto in = RandomPlane(37, 23, 0, 4095, 7);
    ExpectSubsampleIdentical(in, 37, 23, &subsample_420);
    // Restore real detection: AVX2 must be selected again here.
    dispatch::override_features(nullptr);
    if (arch::cpu_features().avx2) {
        EXPECT_STREQ(dispatch::table().subsample_420_impl, "avx2");
    }
}

TEST(DispatchTest, TableIsResolvedOnce) {
    // Two reads return the same table object (resolve-once).
    const dispatch::Table& first = dispatch::table();
    const dispatch::Table& second = dispatch::table();
    EXPECT_EQ(&first, &second);
}

#if defined(WK_ARCH_X86_64)

// Scalar vs AVX2 must be bit-identical: random planes at every bit
// depth the codec stores (samples are int16_t at 8/10/12-bit).
TEST(Subsample420Avx2Test, MatchesScalarRandomAllDepths) {
    const std::pair<uint32_t, uint32_t> sizes[] = {
        {1, 1}, {2, 2}, {3, 3}, {5, 7}, {16, 16}, {17, 13},
        {31, 29}, {64, 48}, {65, 65}, {257, 131}, {320, 240},
    };
    const int max_vals[] = {255, 1023, 4095};
    uint32_t seed = 1234;
    for (const auto& [w, h] : sizes) {
        for (int mx : max_vals) {
            const auto in = RandomPlane(w, h, 0, mx, seed++);
            ExpectSubsampleIdentical(in, w, h, &arch::subsample_420_avx2);
        }
    }
}

// The kernel is exact for ANY int16 input (not only valid samples):
// scalar (sum+2)/4 truncates toward zero, the AVX2 path corrects
// the arithmetic shift for negative sums, so they must agree even
// on negative and extreme values.
TEST(Subsample420Avx2Test, MatchesScalarFullInt16Range) {
    const std::pair<uint32_t, uint32_t> sizes[] = {
        {1, 1}, {3, 5}, {17, 13}, {33, 31}, {64, 64},
    };
    uint32_t seed = 99;
    for (const auto& [w, h] : sizes) {
        const auto in = RandomPlane(w, h, -32768, 32767, seed++);
        ExpectSubsampleIdentical(in, w, h, &arch::subsample_420_avx2);
    }
    // Hand-picked rounding edges: sums whose (sum+2) is -1..-3 mod 4,
    // where floor-shift and trunc-division would disagree uncorrected.
    for (int16_t v : {-1, -2, -3, -4, -5, -32768, 32767}) {
        std::vector<int16_t> in(4, v);
        ExpectSubsampleIdentical(in, 2, 2, &arch::subsample_420_avx2);
    }
}

// Exhaustive small sizes: every odd/even width/height combination
// up to 33x17 exercises the vector tail and the edge replication.
TEST(Subsample420Avx2Test, MatchesScalarExhaustiveSmallSizes) {
    uint32_t seed = 4242;
    for (uint32_t w = 1; w <= 33; ++w) {
        for (uint32_t h = 1; h <= 17; ++h) {
            const auto in = RandomPlane(w, h, 0, 4095, seed++);
            ExpectSubsampleIdentical(in, w, h, &arch::subsample_420_avx2);
        }
    }
}

// S2: DCT/Haar AVX2 must be bit-identical to scalar (memcmp, not
// tolerance) — one lane per output, scalar mul/add order per lane.
namespace {

void ExpectTransformIdentical(const DctBlock& in,
                              dispatch::Transform2dFn scalar_fn,
                              dispatch::Transform2dFn avx2_fn,
                              const char* what) {
    DctBlock ref = in;
    DctBlock got = in;
    scalar_fn(ref);
    avx2_fn(got);
    EXPECT_EQ(std::memcmp(ref.data(), got.data(), sizeof(ref)), 0) << what;
}

void ExpectAllTransformsIdentical(const DctBlock& in, const char* what) {
    ExpectTransformIdentical(in, &dct_2d_forward_scalar,
                             &arch::dct_2d_forward_avx2, what);
    ExpectTransformIdentical(in, &dct_2d_inverse_scalar,
                             &arch::dct_2d_inverse_avx2, what);
    ExpectTransformIdentical(in, &haar_2d_forward_scalar,
                             &arch::haar_2d_forward_avx2, what);
    ExpectTransformIdentical(in, &haar_2d_inverse_scalar,
                             &arch::haar_2d_inverse_avx2, what);
}

}  // namespace

TEST(TransformAvx2Test, MatchesScalarRandomAllDepths) {
    std::mt19937 rng(20261214);
    // Residual-like ranges per bit depth, plus coefficient-scale.
    const float ranges[] = {255.0f, 1023.0f, 4095.0f, 32768.0f};
    for (float range : ranges) {
        std::uniform_real_distribution<float> dist(-range, range);
        for (int iter = 0; iter < 200; ++iter) {
            DctBlock block;
            for (float& v : block) v = dist(rng);
            ExpectAllTransformsIdentical(block, "random");
        }
        // Integer-valued samples (pixel residuals are exact ints).
        std::uniform_int_distribution<int> idist(
            -static_cast<int>(range), static_cast<int>(range));
        for (int iter = 0; iter < 200; ++iter) {
            DctBlock block;
            for (float& v : block) v = static_cast<float>(idist(rng));
            ExpectAllTransformsIdentical(block, "random-int");
        }
    }
}

TEST(TransformAvx2Test, MatchesScalarAdversarial) {
    std::vector<DctBlock> blocks;
    DctBlock b{};
    b.fill(0.0f);
    blocks.push_back(b);
    b.fill(-0.0f);
    blocks.push_back(b);
    b.fill(128.0f);
    blocks.push_back(b);
    for (int i = 0; i < 64; ++i) {  // checkerboard extremes
        b[i] = ((i / 8 + i % 8) % 2 == 0) ? 4095.0f : -4095.0f;
    }
    blocks.push_back(b);
    for (int i = 0; i < 64; ++i) {  // ramp with .5 ties
        b[i] = static_cast<float>(i) - 31.5f;
    }
    blocks.push_back(b);
    for (int i = 0; i < 64; ++i) {  // denormals and tiny values
        b[i] = (i % 2 == 0) ? 1e-42f : -3e-41f;
    }
    blocks.push_back(b);
    for (int i = 0; i < 64; ++i) {  // huge magnitudes
        b[i] = (i % 3 == 0) ? 1e30f : ((i % 3 == 1) ? -1e30f : 1.0f);
    }
    blocks.push_back(b);
    for (int i = 0; i < 64; ++i) {  // single impulse, each position
        DctBlock imp{};
        imp.fill(0.0f);
        imp[i] = 2047.0f;
        blocks.push_back(imp);
    }
    for (const DctBlock& block : blocks) {
        ExpectAllTransformsIdentical(block, "adversarial");
    }
}

TEST(TransformTest, DispatchedMatchesScalar) {
    std::mt19937 rng(99);
    std::uniform_real_distribution<float> dist(-4095.0f, 4095.0f);
    for (int iter = 0; iter < 100; ++iter) {
        DctBlock in;
        for (float& v : in) v = dist(rng);
        DctBlock ref = in;
        DctBlock got = in;
        dct_2d_forward_scalar(ref);
        dct_2d_forward(got);
        EXPECT_EQ(std::memcmp(ref.data(), got.data(), sizeof(ref)), 0);
        ref = in;
        got = in;
        haar_2d_inverse_scalar(ref);
        haar_2d_inverse(got);
        EXPECT_EQ(std::memcmp(ref.data(), got.data(), sizeof(ref)), 0);
    }
}

#endif  // WK_ARCH_X86_64

// The public entry point (dispatched) matches scalar on random
// planes, whatever the resolved implementation is.
TEST(Subsample420Test, DispatchedMatchesScalar) {
    const std::pair<uint32_t, uint32_t> sizes[] = {
        {1, 1}, {7, 5}, {33, 19}, {128, 96}, {333, 211},
    };
    uint32_t seed = 777;
    for (const auto& [w, h] : sizes) {
        const auto in = RandomPlane(w, h, 0, 4095, seed++);
        ExpectSubsampleIdentical(in, w, h, &subsample_420);
    }
}

// Copyright 2026 Inggrit Setya Budi
// SPDX-License-Identifier: Apache-2.0
//
// Fase 12 S0 micro-benchmark: subsample_420 scalar vs AVX2 vs
// dispatched call, plus raw dispatch-table call overhead.
// Standalone: compiled by tools/fase12_s0_harness.py against the
// S0 build's libwk.a (not part of the CMake build).
// Usage: bench_subsample420 [reps]
// Prints CSV: size,impl,median_us,min_us,max_us,reps,checksum
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

#include "core/colorspace.h"
#include "core/simd_dispatch.h"
#if defined(WK_ARCH_X86_64)
#include "arch/x86_64/kernels_avx2.h"
#endif

namespace {

using Clock = std::chrono::steady_clock;

struct Stats {
    double median_us;
    double min_us;
    double max_us;
};

Stats Bench(wk::dispatch::Subsample420Fn fn, const std::vector<int16_t>& in,
            std::vector<int16_t>& out, uint32_t w, uint32_t h, int reps,
            uint64_t& sink) {
    // Warmup (caches + branch predictors).
    for (int i = 0; i < 20; ++i) {
        fn(in.data(), out.data(), w, h);
    }
    std::vector<double> times;
    times.reserve(static_cast<size_t>(reps));
    for (int i = 0; i < reps; ++i) {
        const auto t0 = Clock::now();
        fn(in.data(), out.data(), w, h);
        const auto t1 = Clock::now();
        times.push_back(
            std::chrono::duration<double, std::micro>(t1 - t0).count());
        // Keep the output alive so the call cannot be DCE'd.
        uint64_t s = 0;
        for (size_t k = 0; k < out.size(); k += 997) {
            s += static_cast<uint16_t>(out[k]);
        }
        sink += s;
    }
    std::sort(times.begin(), times.end());
    Stats st;
    st.median_us = times[times.size() / 2];
    st.min_us = times.front();
    st.max_us = times.back();
    return st;
}

void RunSize(uint32_t w, uint32_t h, int reps) {
    std::mt19937 rng(1234u + w * 31u + h);
    std::uniform_int_distribution<int> dist(0, 4095);
    std::vector<int16_t> in(static_cast<size_t>(w) * h);
    for (auto& v : in) {
        v = static_cast<int16_t>(dist(rng));
    }
    const uint32_t ow = (w + 1) / 2;
    const uint32_t oh = (h + 1) / 2;
    std::vector<int16_t> out(static_cast<size_t>(ow) * oh);
    uint64_t sink = 0;

    const Stats s_scalar = Bench(&wk::subsample_420_scalar, in, out, w, h,
                                 reps, sink);
    std::printf("%ux%u,scalar,%.3f,%.3f,%.3f,%d,%llu\n", w, h,
                s_scalar.median_us, s_scalar.min_us, s_scalar.max_us, reps,
                static_cast<unsigned long long>(sink));
#if defined(WK_ARCH_X86_64)
    const Stats s_avx2 =
        Bench(&wk::arch::subsample_420_avx2, in, out, w, h, reps, sink);
    std::printf("%ux%u,avx2,%.3f,%.3f,%.3f,%d,%llu\n", w, h, s_avx2.median_us,
                s_avx2.min_us, s_avx2.max_us, reps,
                static_cast<unsigned long long>(sink));
#endif
    const Stats s_disp = Bench(&wk::subsample_420, in, out, w, h, reps, sink);
    std::printf("%ux%u,dispatched,%.3f,%.3f,%.3f,%d,%llu\n", w, h,
                s_disp.median_us, s_disp.min_us, s_disp.max_us, reps,
                static_cast<unsigned long long>(sink));
    std::printf("%ux%u,impl,%s,,,,%llu\n", w, h,
                wk::dispatch::table().subsample_420_impl,
                static_cast<unsigned long long>(sink));
}

}  // namespace

int main(int argc, char** argv) {
    int reps = 200;
    if (argc > 1) {
        reps = std::atoi(argv[1]);
    }
    std::printf("size,impl,median_us,min_us,max_us,reps,checksum\n");
    // Raw dispatch-table resolution cost: one cached atomic load.
    {
        const int n = 1000000;
        uint64_t sink = 0;
        const auto t0 = Clock::now();
        for (int i = 0; i < n; ++i) {
            sink +=
                reinterpret_cast<uintptr_t>(wk::dispatch::table().subsample_420);
        }
        const auto t1 = Clock::now();
        const double ns = std::chrono::duration<double, std::nano>(t1 - t0).count() / n;
        std::printf("table_call,ns_per_call,%.3f,,,,%llu\n", ns,
                    static_cast<unsigned long long>(sink));
    }
    RunSize(64, 64, reps);
    RunSize(768, 512, reps);
    RunSize(1920, 1080, reps / 2 > 0 ? reps / 2 : 1);
    RunSize(1919, 1079, reps / 2 > 0 ? reps / 2 : 1);
    RunSize(3840, 2160, reps / 4 > 0 ? reps / 4 : 1);
    return 0;
}

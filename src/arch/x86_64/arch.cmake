# src/arch/x86_64 — x86-64 target. Declares this target's
# compilable sources (read from the single source list,
# cmake/wk_sources.txt) and its headers.
#
# Fase 12 SIMD: kernels_avx2.cpp gets per-file -mavx2 here — never
# a global -march. The rest of the library stays baseline x86-64,
# so the binary runs on machines without AVX2 and the dispatch
# table (src/core/simd_dispatch.cpp) picks scalar there. This
# fragment is only included for WK_ARCH_DIR=x86_64 (see
# cmake/wk_arch.cmake); the Emscripten build never sees it.
wk_read_sources(arch_x86_64 WK_ARCH_TARGET_SOURCES)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    set_source_files_properties(${WK_ARCH_TARGET_SOURCES}
        PROPERTIES COMPILE_OPTIONS "-mavx2;-ffp-contract=off")
endif()
set(WK_ARCH_TARGET_HEADERS
    "${CMAKE_CURRENT_LIST_DIR}/cpu_features.h"
    "${CMAKE_CURRENT_LIST_DIR}/kernels_avx2.h")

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

// #tilt: prefix-energy tilt of the lossy magnitude tables (layout V13).
// Per magnitude symbol, the base rANS table is re-weighted by a
// spec-baked multiplier indexed by (plane group, coefficient band,
// prefix-energy bucket, magnitude class):
//   P'(m) ∝ P_base(m) * t[pg][band][bucket][class(m)]
// The multiplier is 1.0 for the base distribution; the trained values
// tilt probability mass toward magnitudes that follow a high-energy
// prefix (textured blocks) and away from them after a quiet prefix.
// The tilt is a pure re-coding: the coefficients do not change, so
// ΔPSNR is 0 by construction. Position 0 uses the base table (no
// prefix yet). See SPEC v0.2.13 and tools/tilt_probe_2026-11-29.md.

#include "coeff_table_stream.h"
#include "dct.h"

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace wk {

inline constexpr int kTiltNumPlaneGroups = 2;  // 0 = luma, 1 = chroma
inline constexpr int kTiltNumBands = 5;        // DC, LF, MF, HF1, HF2
inline constexpr int kTiltNumBuckets = 6;      // prefix-energy buckets
inline constexpr int kTiltNumClasses = 6;      // magnitude classes
inline constexpr int64_t kTiltScaleQ24 = 16777216;  // 2^24

// Tilt multipliers, Q24 fixed point (stored value = t * 2^24).
// Layout [pg][band][bucket][class].
using TiltMultipliers =
    std::array<std::array<std::array<std::array<int64_t, kTiltNumClasses>, kTiltNumBuckets>,
                          kTiltNumBands>,
               kTiltNumPlaneGroups>;

// The baked tilt set (defined in tilt.cpp, generated from the retrained
// tilt_full.bin). All values are strictly positive.
extern const TiltMultipliers kTiltMultipliers;

// Coefficient band of a stream position (analyze.py BAND):
// 0 = DC, 1 = LF 1-5, 2 = MF 6-15, 3 = HF1 16-35, 4 = HF2 36-63.
[[nodiscard]] int tilt_band_of(int coeff_index);

// Magnitude class: 0, 1, 2-3, 4-7, 8-15, 16+.
[[nodiscard]] int tilt_mag_class(int magnitude);

// Prefix-energy bucket: 0, 1, 2-3, 4-7, 8-15, 16+.
[[nodiscard]] int tilt_energy_bucket(int prefix_energy);

// Prefix energy of a block at a position: sum |q| over positions < p
// in the same block (zigzag order, the stream's own order).
[[nodiscard]] int tilt_prefix_energy(const DctBlockI16& block, int coeff_index);

// Tilted rANS counts for one (base table, pg, band, bucket), at 2^24
// scale (each supported symbol gets at least 1; unsupported symbols
// stay 0). out_counts is resized to num_symbols. The split alphabet
// (split_magnitude_signs, symbols are magnitudes 0..offset) tilts
// magnitudes directly; the signed alphabet (symbols are values
// -offset..offset stored at value + offset) tilts the magnitude
// distribution and preserves the conditional sign split of the base
// table. Ported from the tilt probe prototype (tilt_truecost.cpp).
void tilted_counts(const LossyCoeffTable& base, int num_symbols,
                   const TiltMultipliers& tilt, int pg, int band, int bucket,
                   std::vector<uint32_t>& out_counts, bool split_magnitude_signs);

// A tilted table, built from tilted_counts with the codec's own
// RansTable::build_from_counts (12-bit), so the bytes are true cost.
// Support is preserved: a symbol with nonzero base frequency keeps a
// nonzero tilted frequency, and vice versa.
[[nodiscard]] LossyCoeffTable make_tilted_table(const LossyCoeffTable& base, int num_symbols,
                                                const TiltMultipliers& tilt, int pg, int band,
                                                int bucket, bool split_magnitude_signs);

// Lazily-built tilted tables for one coefficient payload. base_tables
// is borrowed (the payload's own tables); pg selects the plane group.
// table_for returns the base table for coeff_index 0 or a negative
// bucket, and the tilted table for (coeff_index, bucket) otherwise,
// building it once and caching it.
class TiltTableCache {
public:
    TiltTableCache(std::span<const LossyCoeffTable> base_tables, int pg, int num_symbols,
                   bool split_magnitude_signs, const TiltMultipliers& tilt = kTiltMultipliers);

    [[nodiscard]] const LossyCoeffTable& table_for(int coeff_index, int bucket) const;

private:
    std::span<const LossyCoeffTable> base_tables_;
    int pg_ = 0;
    int num_symbols_ = 0;
    bool split_magnitude_signs_ = false;
    const TiltMultipliers& tilt_;
    mutable std::array<std::array<std::optional<LossyCoeffTable>, kTiltNumBuckets>, 64> cache_{};
};

}  // namespace wk

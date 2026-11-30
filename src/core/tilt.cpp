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

#include "tilt.h"

#include <algorithm>
#include <cmath>

namespace wk {

// #tilt: baked multipliers, Q24 fixed point (stored value = t * 2^24).
// Trained on main 0bd9b3c (tilt_full.bin from the probe); the 1873ee1f
// retrain reproduced the identical bytes (coefficient dumps byte-identical
// — V12/BEST changed no coefficient), so these ARE the retrained values.
// Generated from the .bin with: python3 -c "import numpy as np;
// t = np.fromfile(<bin>, dtype='<f8').reshape(2,5,6,6);
// q = np.round(t * 16777216).astype(np.int64)".
// Layout [pg][band][bucket][class]: pg 0 = luma, 1 = chroma; band 0 = DC,
// 1 = LF 1-5, 2 = MF 6-15, 3 = HF1 16-35, 4 = HF2 36-63; bucket 0..5
// prefix-energy; class 0..5 magnitude 0 / 1 / 2-3 / 4-7 / 8-15 / 16+.
const TiltMultipliers kTiltMultipliers = {{
    {{
        {{
            {16777216, 16777216, 16777216, 16777216, 16777216, 16777216},
            {16777216, 16777216, 16777216, 16777216, 16777216, 16777216},
            {16777216, 16777216, 16777216, 16777216, 16777216, 16777216},
            {16777216, 16777216, 16777216, 16777216, 16777216, 16777216},
            {16777216, 16777216, 16777216, 16777216, 16777216, 16777216},
            {16777216, 16777216, 16777216, 16777216, 16777216, 16777216},
        }},
        {{
            {20588336, 20051048, 15412343, 8578097, 5009180, 3014507},
            {19399770, 19608009, 16145350, 10389087, 6350453, 4566597},
            {19106297, 19143781, 16048788, 11891292, 7879448, 5027221},
            {18912438, 18404498, 15663713, 13926854, 10102147, 7029240},
            {15324985, 15656562, 18803946, 19277010, 18472380, 14466783},
            {8595602, 9051779, 18188531, 33031204, 48900519, 63376689},
        }},
        {{
            {28335438, 4148023, 503121, 508857, 2396802, 37610620},
            {27258561, 6395116, 387603, 168009, 791352, 12417900},
            {23953702, 12368050, 1293115, 124955, 235423, 3694256},
            {21511273, 16285489, 3044812, 303553, 62165, 975488},
            {19400439, 17939829, 8257979, 1670646, 233272, 488066},
            {13443753, 16897397, 26148611, 30320435, 31148793, 31252356},
        }},
        {{
            {26252673, 2111319, 198362, 822989, 6126140, 251310965},
            {25937050, 3011777, 125353, 346721, 2580913, 105876096},
            {25088201, 4981136, 343544, 167687, 1248223, 51205530},
            {22249623, 11403819, 1144011, 95565, 474245, 19454815},
            {20789488, 14077848, 3136829, 478271, 136928, 5617170},
            {15553471, 17896945, 20378275, 20891561, 20971163, 20971163},
        }},
        {{
            {25186411, 3099029, 268888, 3518669, 671010123, 3355050615},
            {25137111, 3392112, 120622, 1578458, 301011951, 1505059754},
            {24847499, 4110143, 66040, 864203, 164803534, 824017671},
            {23819661, 6409767, 74617, 976437, 186206591, 931032953},
            {21965246, 10494250, 443443, 552657, 105391602, 526958009},
            {16127016, 17719361, 18345040, 18359019, 18359019, 18359019},
        }},
    }},
    {{
        {{
            {16777216, 16777216, 16777216, 16777216, 16777216, 16777216},
            {16777216, 16777216, 16777216, 16777216, 16777216, 16777216},
            {16777216, 16777216, 16777216, 16777216, 16777216, 16777216},
            {16777216, 16777216, 16777216, 16777216, 16777216, 16777216},
            {16777216, 16777216, 16777216, 16777216, 16777216, 16777216},
            {16777216, 16777216, 16777216, 16777216, 16777216, 16777216},
        }},
        {{
            {25104945, 13899338, 6970220, 2772244, 1518670, 930099},
            {19784945, 19645169, 10202145, 4607337, 2000419, 1642227},
            {18707256, 18958588, 13769683, 6755650, 3609298, 3076511},
            {14537585, 18589029, 22143143, 16647038, 9844155, 5626909},
            {9667042, 14741820, 31466134, 39152765, 29275519, 21103227},
            {4562363, 7989097, 26751273, 66905746, 108148250, 129499229},
        }},
        {{
            {25830880, 4065182, 175546, 237572, 778817, 5648769},
            {23912482, 9257917, 475631, 229888, 502418, 3644045},
            {22034412, 14030169, 1395763, 111376, 146046, 1059276},
            {19567304, 19333534, 4170829, 476666, 97664, 472239},
            {17456788, 20670512, 11845723, 2788103, 553145, 382092},
            {12465076, 14465883, 33118089, 41864302, 43703424, 44069449},
        }},
        {{
            {20458162, 1653438, 582535, 7621592, 199976045, 2799664632},
            {20351457, 3264372, 335444, 4388783, 115153301, 1612146215},
            {19767239, 8455752, 101232, 1324466, 34751462, 486520464},
            {18699426, 16556383, 314320, 391658, 10276356, 143868979},
            {17776253, 23091475, 945621, 153690, 4032525, 56455353},
            {16110600, 15495859, 23994677, 24294610, 24294610, 24294610},
        }},
        {{
            {16994626, 8220835840, 3004142, 167772160, 8220835840, 8220835840},
            {17927920, 3345029756, 1222375, 68265913, 3345029756, 3345029756},
            {18266690, 1312663909, 959374, 26789059, 1312663909, 1312663909},
            {18375786, 502621051, 1102038, 10257572, 502621051, 502621051},
            {18272192, 135653563, 2627312, 2768440, 135653563, 135653563},
            {16440255, 20357144, 19925675, 20357144, 20357144, 20357144},
        }},
    }},
}};

int tilt_band_of(int coeff_index) {
    if (coeff_index <= 0) return 0;
    if (coeff_index <= 5) return 1;
    if (coeff_index <= 15) return 2;
    if (coeff_index <= 35) return 3;
    return 4;
}

int tilt_mag_class(int magnitude) {
    if (magnitude <= 0) return 0;
    if (magnitude == 1) return 1;
    if (magnitude <= 3) return 2;
    if (magnitude <= 7) return 3;
    if (magnitude <= 15) return 4;
    return 5;
}

int tilt_energy_bucket(int prefix_energy) {
    if (prefix_energy <= 0) return 0;
    if (prefix_energy == 1) return 1;
    if (prefix_energy <= 3) return 2;
    if (prefix_energy <= 7) return 3;
    if (prefix_energy <= 15) return 4;
    return 5;
}

int tilt_prefix_energy(const DctBlockI16& block, int coeff_index) {
    const int limit = std::clamp(coeff_index, 0, 64);
    int energy = 0;
    for (int q = 0; q < limit; ++q) {
        energy += std::abs(static_cast<int>(block[static_cast<size_t>(q)]));
    }
    return energy;
}

void tilted_counts(const LossyCoeffTable& base, int num_symbols,
                   const TiltMultipliers& tilt, int pg, int band, int bucket,
                   std::vector<uint32_t>& out_counts, bool split_magnitude_signs) {
    constexpr double kScale = 16777216.0;  // 2^24
    out_counts.assign(static_cast<size_t>(num_symbols), 0);
    // Split alphabet: symbols are magnitudes 0..offset. Signed alphabet:
    // symbols are values -offset..offset stored at symbol value + offset.
    const int offset = split_magnitude_signs ? num_symbols - 1 : (num_symbols - 1) / 2;
    if (split_magnitude_signs) {
        std::vector<double> pm(static_cast<size_t>(num_symbols), 0.0);
        double tot = 0.0;
        for (int m = 0; m < num_symbols; ++m) {
            const uint16_t f = base.symbol(m).freq;
            if (f == 0) continue;
            pm[m] = static_cast<double>(f) / 4096.0 *
                    static_cast<double>(tilt[static_cast<size_t>(pg)][static_cast<size_t>(band)]
                                            [static_cast<size_t>(bucket)]
                                            [static_cast<size_t>(tilt_mag_class(m))]) /
                    static_cast<double>(kTiltScaleQ24);
            tot += pm[m];
        }
        for (int m = 0; m < num_symbols; ++m) {
            if (tot <= 0.0 || pm[m] <= 0.0) continue;
            out_counts[static_cast<size_t>(m)] = static_cast<uint32_t>(
                std::max<int64_t>(1, std::llround(pm[m] / tot * kScale)));
        }
        return;
    }
    std::vector<double> pmag(static_cast<size_t>(offset) + 1, 0.0);
    double tot = 0.0;
    for (int m = 0; m <= offset; ++m) {
        double p = 0.0;
        if (m == 0) {
            p = static_cast<double>(base.symbol(offset).freq) / 4096.0;
        } else {
            p = (static_cast<double>(base.symbol(offset + m).freq) +
                 static_cast<double>(base.symbol(offset - m).freq)) /
                4096.0;
        }
        pmag[m] = p * static_cast<double>(tilt[static_cast<size_t>(pg)][static_cast<size_t>(band)]
                                                [static_cast<size_t>(bucket)]
                                                [static_cast<size_t>(tilt_mag_class(m))]) /
                  static_cast<double>(kTiltScaleQ24);
        tot += pmag[m];
    }
    for (int m = 0; m <= offset; ++m) {
        if (tot <= 0.0 || pmag[m] <= 0.0) continue;
        const double pm = pmag[m] / tot;
        if (m == 0) {
            out_counts[static_cast<size_t>(offset)] = static_cast<uint32_t>(
                std::max<int64_t>(1, std::llround(pm * kScale)));
        } else {
            const double fp = static_cast<double>(base.symbol(offset + m).freq);
            const double fm = static_cast<double>(base.symbol(offset - m).freq);
            const double denom = fp + fm;
            if (denom <= 0.0) continue;
            out_counts[static_cast<size_t>(offset + m)] = static_cast<uint32_t>(
                std::max<int64_t>(1, std::llround(pm * (fp / denom) * kScale)));
            out_counts[static_cast<size_t>(offset - m)] = static_cast<uint32_t>(
                std::max<int64_t>(1, std::llround(pm * (fm / denom) * kScale)));
        }
    }
}

LossyCoeffTable make_tilted_table(const LossyCoeffTable& base, int num_symbols,
                                  const TiltMultipliers& tilt, int pg, int band, int bucket,
                                  bool split_magnitude_signs) {
    std::vector<uint32_t> counts;
    tilted_counts(base, num_symbols, tilt, pg, band, bucket, counts, split_magnitude_signs);
    LossyCoeffTable table;
    table.build_from_counts(counts.data(), num_symbols);
    return table;
}

TiltTableCache::TiltTableCache(std::span<const LossyCoeffTable> base_tables, int pg,
                               int num_symbols, bool split_magnitude_signs,
                               const TiltMultipliers& tilt)
    : base_tables_(base_tables),
      pg_(pg),
      num_symbols_(num_symbols),
      split_magnitude_signs_(split_magnitude_signs),
      tilt_(tilt) {}

const LossyCoeffTable& TiltTableCache::table_for(int coeff_index, int bucket) const {
    if (coeff_index <= 0 || bucket < 0 ||
        coeff_index >= static_cast<int>(base_tables_.size())) {
        return base_tables_[static_cast<size_t>(coeff_index)];
    }
    auto& slot =
        cache_[static_cast<size_t>(coeff_index)][static_cast<size_t>(bucket)];
    if (!slot.has_value()) {
        slot = make_tilted_table(base_tables_[static_cast<size_t>(coeff_index)], num_symbols_,
                                 tilt_, pg_, tilt_band_of(coeff_index), bucket,
                                 split_magnitude_signs_);
    }
    return *slot;
}

}  // namespace wk

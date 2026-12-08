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

#include "textui_detect.h"

#include <algorithm>
#include <cmath>

namespace wk {

namespace {

// Otsu separation: |mean(class1) - mean(class0)| at the best split
// (first-max tie-break), over a block's 64 luma values.
double otsu_sep(const double* hist) {
    double sum = 0, total = 0;
    for (int i = 0; i < 256; ++i) {
        sum += i * hist[i];
        total += hist[i];
    }
    double w0 = 0, sum0 = 0, best = -1, best_sep = 0;
    for (int t = 0; t < 255; ++t) {
        w0 += hist[t];
        sum0 += t * hist[t];
        double w1 = total - w0;
        if (w0 == 0 || w1 == 0) continue;
        const double m0 = sum0 / w0, m1 = (sum - sum0) / w1;
        const double between = w0 * w1 * (m1 - m0) * (m1 - m0);
        if (between > best) {
            best = between;
            best_sep = std::abs(m1 - m0);
        }
    }
    return best_sep;
}

struct BlockFeats {
    double max_grad = 0, otsu = 0, edge_dens = 0;
    double y_mean = 0, cb_mean = 0, cr_mean = 0, cb_std = 0, cr_std = 0;
    double hue = 0;
};

// #skinbox: skin box is Cb 95-130 / Cr 131-175 (Cr > Cb, as in
// control_field.cpp and the 16 Nov diag) with hue atan2(Cb-128,
// Cr-128); the uniformity gate is OR, like control_field — one
// varying chroma channel is enough to separate skin from a
// perfectly uniform beige wall.
bool is_skin(const BlockFeats& f) {
    return f.cb_mean >= 95 && f.cb_mean <= 130 && f.cr_mean >= 131 && f.cr_mean <= 175 &&
           f.hue >= -75 && f.hue <= -15 && f.y_mean >= 50 && f.y_mean <= 220 &&
           (f.cb_std > 2 || f.cr_std > 2);
}

bool is_textui(const BlockFeats& f) {
    if (is_skin(f)) return false;
    return f.max_grad >= 150 || (f.otsu >= 90 && f.edge_dens >= 0.05);
}

}  // namespace

double tile_textui_fraction(const int16_t* y, const int16_t* cb, const int16_t* cr,
                            uint32_t width, uint32_t height, uint32_t x0, uint32_t y0,
                            uint32_t tw, uint32_t th) {
    const auto at = [&](const int16_t* p, uint32_t xx, uint32_t yy) {
        return static_cast<double>(
            p[std::min(yy, height - 1) * width + std::min(xx, width - 1)]);
    };
    const uint32_t blocks_x = (tw + 7) / 8;
    const uint32_t blocks_y = (th + 7) / 8;
    uint32_t textui = 0;
    for (uint32_t by = 0; by < blocks_y; ++by) {
        for (uint32_t bx = 0; bx < blocks_x; ++bx) {
            const uint32_t bx0 = x0 + bx * 8, by0 = y0 + by * 8;
            double hist[256] = {};
            BlockFeats f;
            double cb2 = 0, cr2 = 0;
            uint32_t edge_strong = 0, edge_total = 0;
            for (uint32_t r = 0; r < 8; ++r) {
                for (uint32_t c = 0; c < 8; ++c) {
                    const uint32_t xx = bx0 + c, yy = by0 + r;
                    const double yv = at(y, xx, yy), cbv = at(cb, xx, yy), crv = at(cr, xx, yy);
                    f.y_mean += yv;
                    f.cb_mean += cbv;
                    f.cr_mean += crv;
                    cb2 += cbv * cbv;
                    cr2 += crv * crv;
                    hist[std::clamp(static_cast<int>(yv), 0, 255)]++;
                    if (c < 7) {
                        const double d = std::abs(yv - at(y, xx + 1, yy));
                        f.max_grad = std::max(f.max_grad, d);
                        if (d > 32) ++edge_strong;
                        ++edge_total;
                    }
                    if (r < 7) {
                        const double d = std::abs(yv - at(y, xx, yy + 1));
                        f.max_grad = std::max(f.max_grad, d);
                        if (d > 32) ++edge_strong;
                        ++edge_total;
                    }
                }
            }
            f.y_mean /= 64;
            f.cb_mean /= 64;
            f.cr_mean /= 64;
            f.cb_std = std::sqrt(std::max(0.0, cb2 / 64 - f.cb_mean * f.cb_mean));
            f.cr_std = std::sqrt(std::max(0.0, cr2 / 64 - f.cr_mean * f.cr_mean));
            f.hue = std::atan2(f.cb_mean - 128, f.cr_mean - 128) * 180.0 / 3.14159265358979323846;
            f.otsu = otsu_sep(hist);
            f.edge_dens = static_cast<double>(edge_strong) / edge_total;
            if (is_textui(f)) ++textui;
        }
    }
    return static_cast<double>(textui) / (blocks_x * blocks_y);
}

bool tile_is_textui(const int16_t* y, const int16_t* cb, const int16_t* cr, uint32_t width,
                    uint32_t height, uint32_t x0, uint32_t y0, uint32_t tw, uint32_t th) {
    for (uint32_t sy = 0; sy < th; sy += kTextuiSubTileSize) {
        for (uint32_t sx = 0; sx < tw; sx += kTextuiSubTileSize) {
            const uint32_t stw = std::min(kTextuiSubTileSize, tw - sx);
            const uint32_t sth = std::min(kTextuiSubTileSize, th - sy);
            if (tile_textui_fraction(y, cb, cr, width, height, x0 + sx, y0 + sy, stw,
                                     sth) >= kTextuiSubTileMinFraction) {
                return true;
            }
        }
    }
    return false;
}

}  // namespace wk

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

#include "lossless.h"
#include "coeff_table_stream.h"
#include <array>
#include <unordered_map>
#include <algorithm>
#include <cstring>
#include <optional>
#include <type_traits>

namespace wk {



void apply_subtract_green(uint8_t* rgba, uint32_t width, uint32_t height) {
    size_t count = static_cast<size_t>(width) * height;
    for (size_t i = 0; i < count; i++) {
        uint8_t g = rgba[i * 4 + 1];
        rgba[i * 4 + 0] = static_cast<uint8_t>((rgba[i * 4 + 0] - g) & 0xFF);
        rgba[i * 4 + 2] = static_cast<uint8_t>((rgba[i * 4 + 2] - g) & 0xFF);
    }
}

void undo_subtract_green(uint8_t* rgba, uint32_t width, uint32_t height) {
    size_t count = static_cast<size_t>(width) * height;
    for (size_t i = 0; i < count; i++) {
        uint8_t g = rgba[i * 4 + 1];
        rgba[i * 4 + 0] = static_cast<uint8_t>((rgba[i * 4 + 0] + g) & 0xFF);
        rgba[i * 4 + 2] = static_cast<uint8_t>((rgba[i * 4 + 2] + g) & 0xFF);
    }
}

// #bitdepth
void apply_subtract_green16(uint16_t* rgba, uint32_t width, uint32_t height,
                            uint8_t bit_depth) {
    const uint16_t mod =
        static_cast<uint16_t>((1u << bit_depth) - 1u);
    size_t count = static_cast<size_t>(width) * height;
    for (size_t i = 0; i < count; i++) {
        uint16_t g = rgba[i * 4 + 1];
        rgba[i * 4 + 0] = static_cast<uint16_t>((rgba[i * 4 + 0] - g) & mod);
        rgba[i * 4 + 2] = static_cast<uint16_t>((rgba[i * 4 + 2] - g) & mod);
    }
}

// #bitdepth
void undo_subtract_green16(uint16_t* rgba, uint32_t width, uint32_t height,
                           uint8_t bit_depth) {
    const uint16_t mod =
        static_cast<uint16_t>((1u << bit_depth) - 1u);
    size_t count = static_cast<size_t>(width) * height;
    for (size_t i = 0; i < count; i++) {
        uint16_t g = rgba[i * 4 + 1];
        rgba[i * 4 + 0] = static_cast<uint16_t>((rgba[i * 4 + 0] + g) & mod);
        rgba[i * 4 + 2] = static_cast<uint16_t>((rgba[i * 4 + 2] + g) & mod);
    }
}

bool build_palette(const uint8_t* rgba, uint32_t width, uint32_t height,
                   Palette& palette) {
    std::unordered_map<uint32_t, int> color_map;
    size_t count = static_cast<size_t>(width) * height;

    for (size_t i = 0; i < count; i++) {
        uint32_t color;
        std::memcpy(&color, rgba + i * 4, 4);
        if (color_map.find(color) == color_map.end()) {
            if (color_map.size() >= 256) return false;
            int idx = static_cast<int>(color_map.size());
            color_map[color] = idx;
        }
    }

    palette.count = static_cast<int>(color_map.size());
    for (const auto& [color, idx] : color_map) {
        palette.colors[idx] = color;
    }
    return true;
}

void apply_palette(const uint8_t* rgba, uint32_t width, uint32_t height,
                   const Palette& palette, uint8_t* indices) {
    std::unordered_map<uint32_t, uint8_t> color_to_idx;
    for (int i = 0; i < palette.count; i++) {
        color_to_idx[palette.colors[i]] = static_cast<uint8_t>(i);
    }

    size_t count = static_cast<size_t>(width) * height;
    for (size_t i = 0; i < count; i++) {
        uint32_t color;
        std::memcpy(&color, rgba + i * 4, 4);
        indices[i] = color_to_idx[color];
    }
}

void undo_palette(const uint8_t* indices, uint32_t width, uint32_t height,
                  const Palette& palette, uint8_t* rgba) {
    size_t count = static_cast<size_t>(width) * height;
    for (size_t i = 0; i < count; i++) {
        uint32_t color = palette.colors[indices[i]];
        std::memcpy(rgba + i * 4, &color, 4);
    }
}



std::vector<LzToken> lz_encode_indices(const uint8_t* indices, size_t count) {
    std::vector<LzToken> tokens;
    tokens.reserve(count);

    size_t i = 0;
    while (i < count) {

        size_t best_len = 0;
        size_t best_dist = 0;

        size_t max_dist = std::min(i, static_cast<size_t>(32768));
        for (size_t d = 1; d <= max_dist && d <= 4096; d++) {
            size_t len = 0;
            while (i + len < count && len < 258 &&
                   indices[i + len] == indices[i - d + len]) {
                len++;
            }
            if (len > best_len) {
                best_len = len;
                best_dist = d;
            }
        }

        if (best_len >= 3) {
            tokens.push_back({LzToken::BACKREFERENCE, 0,
                              static_cast<uint16_t>(best_dist),
                              static_cast<uint16_t>(best_len)});
            i += best_len;
        } else {
            tokens.push_back({LzToken::LITERAL, indices[i], 0, 0});
            i++;
        }
    }

    return tokens;
}

Result<void> lz_decode_indices(const std::vector<LzToken>& tokens,
                               uint8_t* indices, size_t count) {
    size_t pos = 0;
    for (const auto& tok : tokens) {
        if (tok.type == LzToken::LITERAL) {
            if (pos >= count) {
                return std::unexpected(Error{ErrorCode::LosslessError,
                    "LZ literal exceeds pixel count"});
            }
            indices[pos++] = tok.literal;
        } else if (tok.type == LzToken::BACKREFERENCE) {
            if (tok.distance == 0 || tok.distance > pos) {
                return std::unexpected(Error{ErrorCode::LosslessError,
                    "LZ backref distance out of range"});
            }
            if (tok.length > count - pos) {
                return std::unexpected(Error{ErrorCode::LosslessError,
                    "LZ backref exceeds pixel count"});
            }
            for (uint16_t j = 0; j < tok.length; j++) {
                indices[pos] = indices[pos - tok.distance];
                pos++;
            }
        } else {
            return std::unexpected(Error{ErrorCode::LosslessError,
                "unknown LZ token type"});
        }
    }
    if (pos != count) {
        return std::unexpected(Error{ErrorCode::LosslessError,
            "LZ stream produced fewer indices than pixels"});
    }
    return {};
}



// #bitdepth: sample predictor templated on the sample type; maxv is the
// largest sample value (255 at 8-bit, 2^bd - 1 at 10/12-bit). All
// intermediate arithmetic is int32 or wider (SPEC 3.3 item 6). With
// T = uint8_t and maxv = 255 this reproduces predict_pixel exactly.
template <typename T>
static inline T predict_sample(LosslessPred mode, T l, T t, T tr, T tl,
                               int maxv) {
    const int li = static_cast<int>(l);
    const int ti = static_cast<int>(t);
    const int tri = static_cast<int>(tr);
    const int tli = static_cast<int>(tl);
    switch (mode) {
        case LosslessPred::NONE:     return T(0);
        case LosslessPred::L:        return l;
        case LosslessPred::T:        return t;
        case LosslessPred::TR:       return tr;
        case LosslessPred::TL:       return tl;
        case LosslessPred::AVG_LT:   return static_cast<T>((li + ti + 1) / 2);
        case LosslessPred::AVG_LTR:  return static_cast<T>((li + ti + tri + 1) / 3);
        case LosslessPred::AVG_LTL:  return static_cast<T>((li + tli + 1) / 2);
        case LosslessPred::AVG_TTR:  return static_cast<T>((ti + tri + 1) / 2);
        case LosslessPred::AVG_TTL:  return static_cast<T>((ti + tli + 1) / 2);
        case LosslessPred::AVG_LTRTL:return static_cast<T>((li + ti + tri + tli + 2) / 4);
        case LosslessPred::SELECT: {
            int p = li + ti - tli;
            int pa = std::abs(p - li);
            int pb = std::abs(p - ti);
            int pc = std::abs(p - tli);
            if (pa <= pb && pa <= pc) return l;
            if (pb <= pc) return t;
            return tl;
        }
        case LosslessPred::CLAMP_ADD: {
            int v = li + ti - tli;
            return static_cast<T>(std::clamp(v, 0, maxv));
        }
        // JPEG-LS MED (ISO/IEC 14495): median edge detector. Best
        // lossless predictor on the benchmark photos (measured
        // 2026-11-15: -1.83% vs SELECT; see lossless_gap_diag).
        case LosslessPred::MED: {
            if (tli >= std::max(li, ti)) return static_cast<T>(std::min(li, ti));
            if (tli <= std::min(li, ti)) return static_cast<T>(std::max(li, ti));
            return static_cast<T>(li + ti - tli);
        }
        default: return T(0);
    }
}

static inline uint8_t predict_pixel(LosslessPred mode, uint8_t l, uint8_t t,
                                     uint8_t tr, uint8_t tl) {
    return predict_sample<uint8_t>(mode, l, t, tr, tl, 255);
}



// #best: gradient class from the causal reconstructed neighbours of
// the same channel (SPEC v0.2.12 Section 3.3 item 5). The class models
// the *width* of the residual distribution, not its value. The shift
// normalizes the gradient to 8-bit scale (SPEC v0.2.16 Section 3.3
// item 7: s = g >> (bd - 8)); shift 0 reproduces the 8-bit classes
// exactly. #bitdepth
template <typename T>
static inline int grad_class_t(T l, T t, T tl, int shift) {
    const int g = std::abs(static_cast<int>(l) - static_cast<int>(tl)) +
                  std::abs(static_cast<int>(t) - static_cast<int>(tl));
    const int s = g >> shift;
    return s == 0 ? 0 : s == 1 ? 1 : s <= 3 ? 2 : s <= 7 ? 3 :
           s <= 15 ? 4 : s <= 31 ? 5 : s <= 63 ? 6 : 7;
}

// #best: XCH class from the signed channel-0 residual at the same pixel
// (SPEC v0.2.12 Section 3.3 item 5, generalized to wide in SPEC v0.2.16
// Section 3.3 item 7). 0 for a zero residual; 1-7 for positive residuals
// in |r| bins 1-8, 9-16, ..., 49+; 8-14 for the same bins with negative
// sign. At 10/12-bit the residual is bit-depth-normalized
// (a = |sr| >> (bd - 8)) and bin 0 covers a == 0 (the Slice 1 precision
// fix: the naive (a - 1) / 8 form underflows at a == 0). With
// bit_depth 8 this reproduces the 8-bit bins exactly. #bitdepth
static inline int xch_class_wide(int residual_symbol, int bit_depth) {
    const int half = 1 << (bit_depth - 1);
    const int mod = 1 << bit_depth;
    const int sr = residual_symbol < half ? residual_symbol
                                          : residual_symbol - mod;
    if (sr == 0) return 0;
    const int a = std::abs(sr) >> (bit_depth - 8);
    const int bin = a == 0 ? 0 : std::min((a - 1) / 8, 6);
    return sr > 0 ? 1 + bin : 8 + bin;
}

// Residuals of one predictor for all four channels, raster order.
// #bitdepth: templated on the sample type; maxv is the largest sample
// value, so the residual is (sample - prediction) mod (maxv + 1)
// (SPEC 3.3 item 6). With T = uint8_t and maxv = 255 this reproduces
// compute_residuals exactly.
template <typename T>
using LosslessResidualsT = std::array<std::vector<T>, 4>;

using LosslessResiduals = LosslessResidualsT<uint8_t>;

template <typename T>
static void compute_residuals_t(const T* transformed, uint32_t width,
                                uint32_t height, LosslessPred pred_mode,
                                int maxv, LosslessResidualsT<T>& out) {
    const size_t pixel_count = static_cast<size_t>(width) * height;
    for (int ch = 0; ch < 4; ch++) {
        out[ch].assign(pixel_count, 0);
        for (uint32_t y = 0; y < height; y++) {
            for (uint32_t x = 0; x < width; x++) {
                const size_t idx = static_cast<size_t>(y) * width + x;
                const T val = transformed[idx * 4 + ch];
                const T l = (x > 0) ? transformed[(idx - 1) * 4 + ch] : T(0);
                const T t = (y > 0) ? transformed[(idx - width) * 4 + ch] : T(0);
                const T tr = (y > 0 && x < width - 1) ?
                    transformed[(idx - width + 1) * 4 + ch] : t;
                const T tl = (y > 0 && x > 0) ?
                    transformed[(idx - width - 1) * 4 + ch] : T(0);
                out[ch][idx] = static_cast<T>(
                    (static_cast<int>(val) -
                     static_cast<int>(predict_sample<T>(pred_mode, l, t, tr, tl, maxv))) &
                    maxv);
            }
        }
    }
}

static void compute_residuals(const uint8_t* transformed, uint32_t width,
                              uint32_t height, LosslessPred pred_mode,
                              LosslessResiduals& out) {
    compute_residuals_t<uint8_t>(transformed, width, height, pred_mode, 255, out);
}

// One rANS stream: adaptive frequency table + u32 length + payload
// (symbols encoded in reverse order, decoded forward). An empty symbol
// list writes a uniform table and the 4-byte encoder state, exactly as
// the prototype did for empty RLE value streams. #bitdepth: templated
// on the symbol type; num_symbols is the alphabet size (256 at 8-bit,
// 2^bd at 10/12-bit, SPEC 3.3 item 6). The writer never selects
// encoding 7 (ParametricM3) — write_coefficient_table only writes it
// when explicit params are passed, and lossless passes none.
template <typename T>
static Result<void> write_rans_stream_t(ByteWriter& out, const T* symbols,
                                        size_t n, int num_symbols) {
    std::vector<uint32_t> counts(static_cast<size_t>(num_symbols), 0);
    for (size_t i = 0; i < n; i++) counts[symbols[i]]++;
    RansTable<RANS_PRECISION_BITS> table;
    table.build_from_counts(counts.data(), num_symbols);
    // Adaptive table encoding (Slice 3): picks the smallest of
    // single-symbol / sparse / dense forms instead of raw
    // 256 x uint16. Never more than ~5 B worse per channel.
    auto table_r = write_coefficient_table(out, table, num_symbols, nullptr);
    if (!table_r) return std::unexpected(table_r.error());
    RansEncoder<RANS_PRECISION_BITS> enc;
    enc.init();
    for (size_t i = n; i > 0; i--) enc.encode(table, symbols[i - 1]);
    auto encoded = enc.finish();
    out.write_u32(static_cast<uint32_t>(encoded.size()));
    out.write_bytes(encoded);
    return {};
}

// Reads one (table + u32 length + payload) unit. The returned span
// points into the caller's input. #bitdepth: num_symbols is the
// alphabet size; limit is num_symbols - 1 (the split limit for a
// parametric rebuild, which the lossless writer never produces —
// limit/split only matter for rebuilding parametric entries, as in
// the 8-bit call below).
struct RansStreamBlob {
    RansTable<RANS_PRECISION_BITS> table;
    std::span<const uint8_t> data;
};

static Result<RansStreamBlob> read_rans_stream_t(ByteReader& reader,
                                                 std::string_view label,
                                                 int num_symbols) {
    RansTable<RANS_PRECISION_BITS> table;
    auto table_r = read_coefficient_table(reader, num_symbols, label,
                                          num_symbols - 1, true);
    if (!table_r) return std::unexpected(table_r.error());
    table = std::move(*table_r);
    auto len_r = reader.read_u32();
    if (!len_r) return std::unexpected(len_r.error());
    auto data_r = reader.read_bytes(*len_r);
    if (!data_r) return std::unexpected(data_r.error());
    return RansStreamBlob{std::move(table), *data_r};
}

// PLAIN path data (SPEC Section 3.3 item 3): one rANS stream per channel.
// #bitdepth: num_symbols is the alphabet size (256 / 2^bd).
template <typename T>
static Result<void> encode_plain_data_t(const LosslessResidualsT<T>& res,
                                        ByteWriter& out, int num_symbols) {
    for (int ch = 0; ch < 4; ch++) {
        auto r = write_rans_stream_t<T>(out, res[ch].data(), res[ch].size(),
                                        num_symbols);
        if (!r) return std::unexpected(r.error());
    }
    return {};
}

static Result<void> encode_plain_data(const LosslessResiduals& res,
                                      ByteWriter& out) {
    return encode_plain_data_t<uint8_t>(res, out, 256);
}

// GC1 data for one channel (SPEC v0.2.12 Section 3.3 item 5): one
// presence bitmap byte, then one rANS stream per present class.
// #bitdepth: shift normalizes the gradient (0 at 8-bit, bd - 8 at
// 10/12-bit); num_symbols is the alphabet size.
template <typename T>
static Result<void> encode_gc1_channel_t(const T* transformed,
                                         const std::vector<T>& res,
                                         uint32_t width, uint32_t height,
                                         int ch, ByteWriter& out, int shift,
                                         int num_symbols) {
    std::array<std::vector<T>, 8> cls;
    uint8_t bitmap = 0;
    for (uint32_t y = 0; y < height; y++) {
        for (uint32_t x = 0; x < width; x++) {
            const size_t idx = static_cast<size_t>(y) * width + x;
            const T l = (x > 0) ? transformed[(idx - 1) * 4 + ch] : T(0);
            const T t = (y > 0) ? transformed[(idx - width) * 4 + ch] : T(0);
            const T tl = (y > 0 && x > 0) ?
                transformed[(idx - width - 1) * 4 + ch] : T(0);
            const int c = grad_class_t<T>(l, t, tl, shift);
            bitmap |= static_cast<uint8_t>(1u << c);
            cls[c].push_back(res[idx]);
        }
    }
    out.write_u8(bitmap);
    for (int c = 0; c < 8; c++) {
        if ((bitmap & (1u << c)) == 0) continue;
        auto r = write_rans_stream_t<T>(out, cls[c].data(), cls[c].size(),
                                        num_symbols);
        if (!r) return std::unexpected(r.error());
    }
    return {};
}

// GC1 data for all four channels.
template <typename T>
static Result<void> encode_gc1_data_t(const T* transformed,
                                      const LosslessResidualsT<T>& res,
                                      uint32_t width, uint32_t height,
                                      ByteWriter& out, int shift,
                                      int num_symbols) {
    for (int ch = 0; ch < 4; ch++) {
        auto r = encode_gc1_channel_t<T>(transformed, res[ch], width, height,
                                         ch, out, shift, num_symbols);
        if (!r) return std::unexpected(r.error());
    }
    return {};
}

static Result<void> encode_gc1_data(const uint8_t* transformed,
                                    const LosslessResiduals& res,
                                    uint32_t width, uint32_t height,
                                    ByteWriter& out) {
    return encode_gc1_data_t<uint8_t>(transformed, res, width, height, out, 0,
                                      256);
}

// XCH data for channel 2 (SPEC v0.2.12 Section 3.3 item 5): a 2-byte
// presence bitmap (bits 0-14), then one rANS stream per present class.
// #bitdepth: classes come from xch_class_wide with the tile's bit depth.
template <typename T>
static Result<void> encode_xch_ch2_t(const std::vector<T>& res_ch0,
                                     const std::vector<T>& res_ch2,
                                     ByteWriter& out, int bit_depth,
                                     int num_symbols) {
    std::array<std::vector<T>, 15> cls;
    uint16_t bitmap = 0;
    for (size_t k = 0; k < res_ch0.size(); k++) {
        const int c = xch_class_wide(static_cast<int>(res_ch0[k]), bit_depth);
        bitmap |= static_cast<uint16_t>(1u << c);
        cls[c].push_back(res_ch2[k]);
    }
    out.write_u16(bitmap);
    for (int c = 0; c < 15; c++) {
        if ((bitmap & (1u << c)) == 0) continue;
        auto r = write_rans_stream_t<T>(out, cls[c].data(), cls[c].size(),
                                        num_symbols);
        if (!r) return std::unexpected(r.error());
    }
    return {};
}

// COMB2 data: GC1 for channels 0, 1, 3 plus the smaller of GC1/XCH for
// channel 2, all with the GC1-winning predictor. Returns the bytes and
// whether channel 2 took the XCH form.
template <typename T>
struct Comb2DataT {
    std::vector<uint8_t> bytes;
    bool ch2_is_xch = false;
};

using Comb2Data = Comb2DataT<uint8_t>;

template <typename T>
static Result<Comb2DataT<T>> encode_comb2_data_t(
    const T* transformed, const LosslessResidualsT<T>& res,
    uint32_t width, uint32_t height, int bit_depth, int num_symbols) {
    const int shift = bit_depth - 8;
    ByteWriter out;
    for (int ch : {0, 1, 3}) {
        auto r = encode_gc1_channel_t<T>(transformed, res[ch], width, height,
                                         ch, out, shift, num_symbols);
        if (!r) return std::unexpected(r.error());
    }
    ByteWriter gc2;
    auto r1 = encode_gc1_channel_t<T>(transformed, res[2], width, height, 2,
                                      gc2, shift, num_symbols);
    if (!r1) return std::unexpected(r1.error());
    ByteWriter xc2;
    auto r2 = encode_xch_ch2_t<T>(res[0], res[2], xc2, bit_depth, num_symbols);
    if (!r2) return std::unexpected(r2.error());
    const bool use_xch = xc2.size() < gc2.size();
    out.write_bytes(use_xch ? xc2.finish() : gc2.finish());
    return Comb2DataT<T>{out.finish(), use_xch};
}

static Result<Comb2Data> encode_comb2_data(const uint8_t* transformed,
                                           const LosslessResiduals& res,
                                           uint32_t width, uint32_t height) {
    return encode_comb2_data_t<uint8_t>(transformed, res, width, height, 8,
                                        256);
}

// RLE data (SPEC v0.2.12 Section 3.3 item 5): per channel, a run stream
// then a value stream. Run tokens: 255 = escape (adds 255 to the
// pending run); any other token ends the run with that many zeros.
// #bitdepth: the run stream holds byte tokens unchanged at every bit
// depth (SPEC 3.3 item 7); only the value stream widens to the
// residual alphabet.
template <typename T>
static Result<void> encode_rle_data_t(const LosslessResidualsT<T>& res,
                                      ByteWriter& out, int num_symbols) {
    for (int ch = 0; ch < 4; ch++) {
        std::vector<uint8_t> runs;
        std::vector<T> vals;
        size_t rl = 0;
        for (T r : res[ch]) {
            if (r == 0) {
                rl++;
                continue;
            }
            while (rl >= 255) {
                runs.push_back(255);
                rl -= 255;
            }
            runs.push_back(static_cast<uint8_t>(rl));
            vals.push_back(r);
            rl = 0;
        }
        if (rl > 0) {
            while (rl >= 255) {
                runs.push_back(255);
                rl -= 255;
            }
            runs.push_back(static_cast<uint8_t>(rl));
        }
        auto rr = write_rans_stream_t<uint8_t>(out, runs.data(), runs.size(),
                                               256);
        if (!rr) return std::unexpected(rr.error());
        auto vr = write_rans_stream_t<T>(out, vals.data(), vals.size(),
                                         num_symbols);
        if (!vr) return std::unexpected(vr.error());
    }
    return {};
}

static Result<void> encode_rle_data(const LosslessResiduals& res,
                                    ByteWriter& out) {
    return encode_rle_data_t<uint8_t>(res, out, 256);
}

// Reconstructs one channel from its residuals into the transformed
// buffer (same neighbour rules as the legacy decoder loop).
// #bitdepth: maxv is the largest sample value; reconstruction is
// (prediction + residual) mod (maxv + 1) (SPEC 3.3 item 6).
template <typename T>
static void reconstruct_channel_t(T* transformed,
                                  const std::vector<T>& residuals,
                                  uint32_t width, uint32_t height, int ch,
                                  LosslessPred pred_mode, int maxv) {
    for (uint32_t y = 0; y < height; y++) {
        for (uint32_t x = 0; x < width; x++) {
            const size_t idx = static_cast<size_t>(y) * width + x;
            const T l = (x > 0) ? transformed[(idx - 1) * 4 + ch] : T(0);
            const T t = (y > 0) ? transformed[(idx - width) * 4 + ch] : T(0);
            const T tr = (y > 0 && x < width - 1) ?
                transformed[(idx - width + 1) * 4 + ch] : t;
            const T tl = (y > 0 && x > 0) ?
                transformed[(idx - width - 1) * 4 + ch] : T(0);
            transformed[idx * 4 + ch] = static_cast<T>(
                (static_cast<int>(residuals[idx]) +
                 static_cast<int>(predict_sample<T>(pred_mode, l, t, tr, tl, maxv))) &
                maxv);
        }
    }
}

// Decodes one GC1 channel (bitmap + class streams) in a single raster
// pass. If res_out is non-null, each decoded residual is also stored
// there (needed by COMB2-X for channel 0). #bitdepth: shift normalizes
// the gradient; num_symbols is the alphabet size.
template <typename T>
static Result<void> decode_gc1_channel_t(ByteReader& reader,
                                         T* transformed, uint32_t width,
                                         uint32_t height, int ch,
                                         LosslessPred pred_mode, int maxv,
                                         int shift, int num_symbols,
                                         std::vector<T>* res_out) {
    auto bitmap_r = reader.read_u8();
    if (!bitmap_r) return std::unexpected(bitmap_r.error());
    const uint8_t bitmap = *bitmap_r;
    std::array<RansTable<RANS_PRECISION_BITS>, 8> tables;
    std::array<RansDecoder<RANS_PRECISION_BITS>, 8> decs;
    std::array<bool, 8> present{};
    for (int c = 0; c < 8; c++) {
        if ((bitmap & (1u << c)) == 0) continue;
        auto blob_r = read_rans_stream_t(reader, "lossless-best", num_symbols);
        if (!blob_r) return std::unexpected(blob_r.error());
        tables[c] = std::move(blob_r->table);
        decs[c].init(blob_r->data.data(), blob_r->data.size());
        if (!decs[c].ok()) {
            return std::unexpected(Error{ErrorCode::RansError,
                "invalid rANS stream header"});
        }
        present[c] = true;
    }
    for (uint32_t y = 0; y < height; y++) {
        for (uint32_t x = 0; x < width; x++) {
            const size_t idx = static_cast<size_t>(y) * width + x;
            const T l = (x > 0) ? transformed[(idx - 1) * 4 + ch] : T(0);
            const T t = (y > 0) ? transformed[(idx - width) * 4 + ch] : T(0);
            const T tl = (y > 0 && x > 0) ?
                transformed[(idx - width - 1) * 4 + ch] : T(0);
            const int c = grad_class_t<T>(l, t, tl, shift);
            if (!present[c]) {
                return std::unexpected(Error{ErrorCode::LosslessError,
                    "GC1 pixel class has no stream"});
            }
            const T res =
                static_cast<T>(decs[c].decode(tables[c]));
            if (!decs[c].ok()) {
                return std::unexpected(Error{ErrorCode::RansError,
                    "corrupt rANS stream"});
            }
            if (res_out != nullptr) res_out->push_back(res);
            const T tr = (y > 0 && x < width - 1) ?
                transformed[(idx - width + 1) * 4 + ch] : t;
            transformed[idx * 4 + ch] = static_cast<T>(
                (static_cast<int>(res) +
                 static_cast<int>(predict_sample<T>(pred_mode, l, t, tr, tl, maxv))) &
                maxv);
        }
    }
    return {};
}

// Decodes one BEST payload (transform-flags bit 2 set). The reader is
// positioned after the path byte. Returns the full RGBA raster.
// #bitdepth: templated on the sample type; bit_depth selects the
// alphabet (256 / 2^bd), the gradient shift, and the subtract-green
// inverse.
template <typename T>
static Result<std::vector<T>> decode_best_payload_t(
    ByteReader& reader, uint32_t width, uint32_t height,
    LosslessPred pred_mode, LosslessBestPath path, int bit_depth) {
    const int num_symbols = 1 << bit_depth;
    const int maxv = num_symbols - 1;
    const int shift = bit_depth - 8;
    const size_t pixel_count = static_cast<size_t>(width) * height;
    std::vector<T> transformed(pixel_count * 4);

    // Undo subtract-green on the transformed buffer before returning:
    // uint8_t buffers use the byte form, uint16_t buffers the wide form.
    auto undo_green = [&](std::vector<T>& buf) {
        if constexpr (std::is_same_v<T, uint16_t>) {
            undo_subtract_green16(buf.data(), width, height,
                                  static_cast<uint8_t>(bit_depth));
        } else {
            undo_subtract_green(reinterpret_cast<uint8_t*>(buf.data()),
                                width, height);
        }
    };

    if (path == LosslessBestPath::PLAIN) {
        LosslessResidualsT<T> res;
        for (int ch = 0; ch < 4; ch++) {
            auto blob_r = read_rans_stream_t(reader, "lossless-best",
                                             num_symbols);
            if (!blob_r) return std::unexpected(blob_r.error());
            RansDecoder<RANS_PRECISION_BITS> dec;
            dec.init(blob_r->data.data(), blob_r->data.size());
            if (!dec.ok()) {
                return std::unexpected(Error{ErrorCode::RansError,
                    "invalid rANS stream header"});
            }
            res[ch].resize(pixel_count);
            for (size_t i = 0; i < pixel_count; i++) {
                res[ch][i] =
                    static_cast<T>(dec.decode(blob_r->table));
                if (!dec.ok()) {
                    return std::unexpected(Error{ErrorCode::RansError,
                        "corrupt rANS stream"});
                }
            }
        }
        for (int ch = 0; ch < 4; ch++) {
            reconstruct_channel_t<T>(transformed.data(), res[ch], width, height,
                                     ch, pred_mode, maxv);
        }
        undo_green(transformed);
        return transformed;
    }

    if (path == LosslessBestPath::GC1 || path == LosslessBestPath::COMB2_G) {
        for (int ch = 0; ch < 4; ch++) {
            auto r = decode_gc1_channel_t<T>(reader, transformed.data(), width,
                                             height, ch, pred_mode, maxv,
                                             shift, num_symbols, nullptr);
            if (!r) return std::unexpected(r.error());
        }
        undo_green(transformed);
        return transformed;
    }

    if (path == LosslessBestPath::COMB2_X) {
        std::vector<T> res_ch0;
        res_ch0.reserve(pixel_count);
        for (int ch : {0, 1, 3}) {
            auto r = decode_gc1_channel_t<T>(reader, transformed.data(), width,
                                             height, ch, pred_mode, maxv,
                                             shift, num_symbols,
                                             ch == 0 ? &res_ch0 : nullptr);
            if (!r) return std::unexpected(r.error());
        }
        auto bitmap_r = reader.read_u16();
        if (!bitmap_r) return std::unexpected(bitmap_r.error());
        const uint16_t bitmap = *bitmap_r;
        if ((bitmap & 0x8000u) != 0) {
            return std::unexpected(Error{ErrorCode::LosslessError,
                "XCH class bitmap has bit 15 set"});
        }
        std::array<RansTable<RANS_PRECISION_BITS>, 15> tables;
        std::array<RansDecoder<RANS_PRECISION_BITS>, 15> decs;
        std::array<bool, 15> present{};
        for (int c = 0; c < 15; c++) {
            if ((bitmap & (1u << c)) == 0) continue;
            auto blob_r = read_rans_stream_t(reader, "lossless-best",
                                             num_symbols);
            if (!blob_r) return std::unexpected(blob_r.error());
            tables[c] = std::move(blob_r->table);
            decs[c].init(blob_r->data.data(), blob_r->data.size());
            if (!decs[c].ok()) {
                return std::unexpected(Error{ErrorCode::RansError,
                    "invalid rANS stream header"});
            }
            present[c] = true;
        }
        std::vector<T> res_ch2(pixel_count);
        for (size_t k = 0; k < pixel_count; k++) {
            const int c = xch_class_wide(static_cast<int>(res_ch0[k]),
                                         bit_depth);
            if (!present[c]) {
                return std::unexpected(Error{ErrorCode::LosslessError,
                    "XCH pixel class has no stream"});
            }
            res_ch2[k] = static_cast<T>(decs[c].decode(tables[c]));
            if (!decs[c].ok()) {
                return std::unexpected(Error{ErrorCode::RansError,
                    "corrupt rANS stream"});
            }
        }
        reconstruct_channel_t<T>(transformed.data(), res_ch2, width, height, 2,
                                 pred_mode, maxv);
        undo_green(transformed);
        return transformed;
    }

    // RLE.
    LosslessResidualsT<T> res;
    for (int ch = 0; ch < 4; ch++) {
        auto runs_r = read_rans_stream_t(reader, "lossless-best", 256);
        if (!runs_r) return std::unexpected(runs_r.error());
        auto vals_r = read_rans_stream_t(reader, "lossless-best", num_symbols);
        if (!vals_r) return std::unexpected(vals_r.error());
        RansDecoder<RANS_PRECISION_BITS> runs_dec;
        runs_dec.init(runs_r->data.data(), runs_r->data.size());
        if (!runs_dec.ok()) {
            return std::unexpected(Error{ErrorCode::RansError,
                "invalid rANS stream header"});
        }
        RansDecoder<RANS_PRECISION_BITS> vals_dec;
        vals_dec.init(vals_r->data.data(), vals_r->data.size());
        if (!vals_dec.ok()) {
            return std::unexpected(Error{ErrorCode::RansError,
                "invalid rANS stream header"});
        }
        res[ch].reserve(pixel_count);
        size_t pend = 0;
        size_t run_tokens = 0;
        // A run token is either an escape (255) or the end of a run;
        // each non-escape token is followed by at most one value (except
        // a trailing run), and each escape accounts for 255 zeros, so
        // the token count is bounded — a stream that decodes to an
        // unbounded run of escapes from a 4-byte rANS state
        // (single-symbol table) cannot loop forever.
        const size_t kMaxRunTokens = pixel_count + pixel_count / 255 + 2;
        while (res[ch].size() < pixel_count) {
            if (++run_tokens > kMaxRunTokens) {
                return std::unexpected(Error{ErrorCode::LosslessError,
                    "RLE run-token count exceeds tile"});
            }
            const int tok = runs_dec.decode(runs_r->table);
            if (!runs_dec.ok()) {
                return std::unexpected(Error{ErrorCode::RansError,
                    "corrupt RLE run stream"});
            }
            if (tok == 255) {
                pend += 255;
                continue;
            }
            const size_t zeros = pend + static_cast<size_t>(tok);
            pend = 0;
            if (zeros > pixel_count - res[ch].size()) {
                return std::unexpected(Error{ErrorCode::LosslessError,
                    "RLE run exceeds tile"});
            }
            res[ch].insert(res[ch].end(), zeros, T(0));
            if (res[ch].size() < pixel_count) {
                const int v = vals_dec.decode(vals_r->table);
                if (!vals_dec.ok()) {
                    return std::unexpected(Error{ErrorCode::RansError,
                        "corrupt RLE value stream"});
                }
                res[ch].push_back(static_cast<T>(v));
            }
        }
    }
    for (int ch = 0; ch < 4; ch++) {
        reconstruct_channel_t<T>(transformed.data(), res[ch], width, height, ch,
                                 pred_mode, maxv);
    }
    undo_green(transformed);
    return transformed;
}

// Decodes one BEST payload (transform-flags bit 2 set). The reader is
// positioned after the path byte. Returns the full RGBA raster.
static Result<std::vector<uint8_t>> decode_best_payload(
    ByteReader& reader, uint32_t width, uint32_t height,
    LosslessPred pred_mode, LosslessBestPath path) {
    return decode_best_payload_t<uint8_t>(reader, width, height, pred_mode,
                                          path, 8);
}

std::optional<std::vector<uint8_t>> lossless_encode_palette(
    const uint8_t* rgba, uint32_t width, uint32_t height) {
    Palette palette;
    if (!build_palette(rgba, width, height, palette)) return std::nullopt;

    const size_t pixel_count = static_cast<size_t>(width) * height;
    ByteWriter pw;
    pw.write_u16(static_cast<uint16_t>(palette.count));
    for (int i = 0; i < palette.count; i++) {
        pw.write_u32(palette.colors[i]);
    }
    std::vector<uint8_t> indices(pixel_count);
    apply_palette(rgba, width, height, palette, indices.data());
    auto tokens = lz_encode_indices(indices.data(), pixel_count);
    pw.write_u32(static_cast<uint32_t>(tokens.size()));
    for (const auto& tok : tokens) {
        pw.write_u8(static_cast<uint8_t>(tok.type));
        if (tok.type == LzToken::LITERAL) {
            pw.write_u8(tok.literal);
        } else {
            pw.write_u16(tok.distance);
            pw.write_u16(tok.length);
        }
    }
    return pw.finish();
}

Result<std::vector<uint8_t>> lossless_encode_wide(
    const uint16_t* rgba16, uint32_t width, uint32_t height,
    uint8_t bit_depth) {
    if (bit_depth != 10 && bit_depth != 12) {
        return std::unexpected(Error{ErrorCode::UnsupportedFeature,
            "lossless wide supports 10/12-bit only"});
    }
    const int num_symbols = 1 << bit_depth;
    const int maxv = num_symbols - 1;
    const size_t pixel_count = static_cast<size_t>(width) * height;

    std::vector<uint16_t> transformed(pixel_count * 4);
    std::memcpy(transformed.data(), rgba16,
                pixel_count * 4 * sizeof(uint16_t));
    apply_subtract_green16(transformed.data(), width, height, bit_depth);

    // #best: BEST path selection, same structure as the 8-bit encoder
    // (top-3 predictors SELECT/MED/CLAMP_ADD, winning-only per tile) —
    // but no palette path: the palette payload is 8-bit only in v1
    // (SPEC 3.3 item 8), so the per-tile predictor path always wins
    // by default. The flags byte carries bit 3 (wide) + bit 1
    // (adaptive tables, mandatory on the wide path) + bit 2 when a
    // BEST path wins.
    static constexpr LosslessPred kBestPreds[3] = {
        LosslessPred::SELECT, LosslessPred::MED, LosslessPred::CLAMP_ADD};
    std::array<LosslessResidualsT<uint16_t>, 3> res_by_pred;
    for (int pi = 0; pi < 3; pi++) {
        compute_residuals_t<uint16_t>(transformed.data(), width, height,
                                      kBestPreds[pi], maxv, res_by_pred[pi]);
    }
    std::vector<uint8_t> plain_data[3];
    std::vector<uint8_t> gc1_data[3];
    for (int pi = 0; pi < 3; pi++) {
        ByteWriter plain_out;
        auto pr = encode_plain_data_t<uint16_t>(res_by_pred[pi], plain_out,
                                                num_symbols);
        if (!pr) return std::unexpected(pr.error());
        plain_data[pi] = plain_out.finish();
        ByteWriter gc1_out;
        auto gr = encode_gc1_data_t<uint16_t>(transformed.data(),
                                              res_by_pred[pi], width, height,
                                              gc1_out, bit_depth - 8,
                                              num_symbols);
        if (!gr) return std::unexpected(gr.error());
        gc1_data[pi] = gc1_out.finish();
    }
    auto argmin_size = [](const std::vector<uint8_t>* arr, int n) {
        int best = 0;
        for (int i = 1; i < n; i++) {
            if (arr[i].size() < arr[best].size()) best = i;
        }
        return best;
    };
    const int best_pi = argmin_size(plain_data, 3);
    const int best_gpi = argmin_size(gc1_data, 3);
    // RLE uses the PLAIN-winning predictor (prototype definition).
    ByteWriter rle_out;
    auto rr = encode_rle_data_t<uint16_t>(res_by_pred[best_pi], rle_out,
                                          num_symbols);
    if (!rr) return std::unexpected(rr.error());
    const std::vector<uint8_t> rle_data = rle_out.finish();
    // COMB2 uses the GC1-winning predictor (prototype definition).
    auto comb2_r = encode_comb2_data_t<uint16_t>(
        transformed.data(), res_by_pred[best_gpi], width, height, bit_depth,
        num_symbols);
    if (!comb2_r) return std::unexpected(comb2_r.error());
    const Comb2DataT<uint16_t> comb2 = std::move(*comb2_r);

    // Candidate totals: PLAIN pays no path byte; every BEST path pays
    // one. Ties prefer PLAIN, then GC1, then COMB2, then RLE.
    LosslessPred pred_mode = kBestPreds[best_pi];
    LosslessBestPath best_path = LosslessBestPath::PLAIN;
    std::vector<uint8_t> nonpalette_payload = plain_data[best_pi];
    size_t best_total = plain_data[best_pi].size();
    if (gc1_data[best_gpi].size() + 1 < best_total) {
        best_total = gc1_data[best_gpi].size() + 1;
        best_path = LosslessBestPath::GC1;
        pred_mode = kBestPreds[best_gpi];
        nonpalette_payload = gc1_data[best_gpi];
    }
    if (comb2.bytes.size() + 1 < best_total) {
        best_total = comb2.bytes.size() + 1;
        best_path = comb2.ch2_is_xch ? LosslessBestPath::COMB2_X
                                     : LosslessBestPath::COMB2_G;
        pred_mode = kBestPreds[best_gpi];
        nonpalette_payload = comb2.bytes;
    }
    if (rle_data.size() + 1 < best_total) {
        best_path = LosslessBestPath::RLE;
        pred_mode = kBestPreds[best_pi];
        nonpalette_payload = rle_data;
    }
    const bool use_best = best_path != LosslessBestPath::PLAIN;
    if (use_best) {
        std::vector<uint8_t> with_path;
        with_path.reserve(nonpalette_payload.size() + 1);
        with_path.push_back(static_cast<uint8_t>(best_path));
        with_path.insert(with_path.end(), nonpalette_payload.begin(),
                         nonpalette_payload.end());
        nonpalette_payload = std::move(with_path);
    }

    ByteWriter header;
    const uint8_t flags = static_cast<uint8_t>(
        kLosslessTransformFlagWide | kLosslessTransformFlagAdaptiveTables |
        (use_best ? kLosslessTransformFlagBest : 0));
    header.write_u8(flags);
    header.write_u8(static_cast<uint8_t>(pred_mode));
    header.write_bytes(nonpalette_payload);

    return header.finish();
}

Result<std::vector<uint8_t>> lossless_encode(
    const uint8_t* rgba, uint32_t width, uint32_t height, uint8_t bit_depth) {

    // #bitdepth: 10/12-bit tiles go through the wide encoder (the byte
    // buffer holds uint16 samples little-endian, 8 bytes per pixel).
    if (bit_depth == 10 || bit_depth == 12) {
        return lossless_encode_wide(
            reinterpret_cast<const uint16_t*>(rgba), width, height,
            bit_depth);
    }

    if (bit_depth != 8) {
        return std::unexpected(Error{ErrorCode::UnsupportedFeature,
            "lossless bit depth must be 8, 10, or 12"});
    }

    size_t pixel_count = static_cast<size_t>(width) * height;


    std::vector<uint8_t> transformed(pixel_count * 4);
    std::memcpy(transformed.data(), rgba, pixel_count * 4);
    apply_subtract_green(transformed.data(), width, height);


    // Palette path payload (when the image fits a palette): the palette
    // itself plus LZ-coded indices. Encoded into a temp buffer so it can
    // be compared against the predictor path below.
    auto palette_payload_opt = lossless_encode_palette(rgba, width, height);
    const bool palette_possible = palette_payload_opt.has_value();
    std::vector<uint8_t> palette_payload =
        palette_possible ? std::move(*palette_payload_opt) : std::vector<uint8_t>{};

    // #best: BEST path selection. Measure the true coded size of the
    // top-3 predictors (SELECT/MED/CLAMP_ADD, the top 3 on every
    // benchmark photo by a clear margin — tools/lossless_gap_diag,
    // 2026-11-15; the rest are 5-15% worse) for the PLAIN, GC1 and
    // RLE coders, then COMB2 with the GC1-winning predictor, and keep
    // the smallest total per tile (winning-only, SPEC v0.2.12 Section
    // 3.3 item 4). The winner's bytes are already encoded, so there is
    // no re-encode. A PLAIN win writes the legacy payload (no path
    // byte, no flags bit 2); a BEST win adds one path byte.
    static constexpr LosslessPred kBestPreds[3] = {
        LosslessPred::SELECT, LosslessPred::MED, LosslessPred::CLAMP_ADD};
    std::array<LosslessResiduals, 3> res_by_pred;
    for (int pi = 0; pi < 3; pi++) {
        compute_residuals(transformed.data(), width, height, kBestPreds[pi],
                          res_by_pred[pi]);
    }
    std::vector<uint8_t> plain_data[3];
    std::vector<uint8_t> gc1_data[3];
    for (int pi = 0; pi < 3; pi++) {
        ByteWriter plain_out;
        auto pr = encode_plain_data(res_by_pred[pi], plain_out);
        if (!pr) return std::unexpected(pr.error());
        plain_data[pi] = plain_out.finish();
        ByteWriter gc1_out;
        auto gr = encode_gc1_data(transformed.data(), res_by_pred[pi],
                                  width, height, gc1_out);
        if (!gr) return std::unexpected(gr.error());
        gc1_data[pi] = gc1_out.finish();
    }
    auto argmin_size = [](const std::vector<uint8_t>* arr, int n) {
        int best = 0;
        for (int i = 1; i < n; i++) {
            if (arr[i].size() < arr[best].size()) best = i;
        }
        return best;
    };
    const int best_pi = argmin_size(plain_data, 3);
    const int best_gpi = argmin_size(gc1_data, 3);
    // RLE uses the PLAIN-winning predictor (prototype definition).
    ByteWriter rle_out;
    auto rr = encode_rle_data(res_by_pred[best_pi], rle_out);
    if (!rr) return std::unexpected(rr.error());
    const std::vector<uint8_t> rle_data = rle_out.finish();
    // COMB2 uses the GC1-winning predictor (prototype definition).
    auto comb2_r = encode_comb2_data(transformed.data(), res_by_pred[best_gpi],
                                     width, height);
    if (!comb2_r) return std::unexpected(comb2_r.error());
    const Comb2Data comb2 = std::move(*comb2_r);

    // Candidate totals: PLAIN pays no path byte; every BEST path pays
    // one. Ties prefer PLAIN, then GC1, then COMB2, then RLE.
    LosslessPred pred_mode = kBestPreds[best_pi];
    LosslessBestPath best_path = LosslessBestPath::PLAIN;
    std::vector<uint8_t> nonpalette_payload = plain_data[best_pi];
    size_t best_total = plain_data[best_pi].size();
    if (gc1_data[best_gpi].size() + 1 < best_total) {
        best_total = gc1_data[best_gpi].size() + 1;
        best_path = LosslessBestPath::GC1;
        pred_mode = kBestPreds[best_gpi];
        nonpalette_payload = gc1_data[best_gpi];
    }
    if (comb2.bytes.size() + 1 < best_total) {
        best_total = comb2.bytes.size() + 1;
        best_path = comb2.ch2_is_xch ? LosslessBestPath::COMB2_X
                                     : LosslessBestPath::COMB2_G;
        pred_mode = kBestPreds[best_gpi];
        nonpalette_payload = comb2.bytes;
    }
    if (rle_data.size() + 1 < best_total) {
        best_path = LosslessBestPath::RLE;
        pred_mode = kBestPreds[best_pi];
        nonpalette_payload = rle_data;
    }
    const bool use_best = best_path != LosslessBestPath::PLAIN;
    if (use_best) {
        std::vector<uint8_t> with_path;
        with_path.reserve(nonpalette_payload.size() + 1);
        with_path.push_back(static_cast<uint8_t>(best_path));
        with_path.insert(with_path.end(), nonpalette_payload.begin(),
                         nonpalette_payload.end());
        nonpalette_payload = std::move(with_path);
    }

    // Path selection: the palette is not always smaller. A smooth
    // 256-color gradient predicts to near-zero residuals (499 B) while
    // its palette path costs 7,193 B in LZ indices; a 2-color
    // checkerboard is 14.5% smaller via predictors (measured
    // 2026-11-15, exp-h1). Encode both paths and keep the smaller; the
    // palette wins ties. The flags byte tells the decoder which path
    // the payload holds, so the format is unchanged.
    const bool use_palette =
        palette_possible && palette_payload.size() <= nonpalette_payload.size();

    ByteWriter header;
    // Adaptive frequency tables (bit 1) apply to the non-palette path
    // only; the palette path carries no frequency tables.
    const uint8_t flags = static_cast<uint8_t>(
        (use_palette ? kLosslessTransformFlagPalette : 0) |
        (use_palette ? 0 : kLosslessTransformFlagAdaptiveTables) |
        (use_palette ? 0 : (use_best ? kLosslessTransformFlagBest : 0)));
    header.write_u8(flags);
    header.write_u8(static_cast<uint8_t>(pred_mode));

    if (use_palette) {
        header.write_bytes(palette_payload);
    } else {
        // Winner's bytes were encoded during selection above.
        header.write_bytes(nonpalette_payload);
    }

    return header.finish();
}



Result<std::vector<uint16_t>> lossless_decode_wide(
    std::span<const uint8_t> data, uint32_t width, uint32_t height,
    uint8_t bit_depth) {
    if (bit_depth != 10 && bit_depth != 12) {
        return std::unexpected(Error{ErrorCode::UnsupportedFeature,
            "lossless wide supports 10/12-bit only"});
    }
    const int num_symbols = 1 << bit_depth;
    const int maxv = num_symbols - 1;

    ByteReader reader(data);
    size_t pixel_count = static_cast<size_t>(width) * height;

    auto flags_r = reader.read_u8();
    if (!flags_r) return std::unexpected(flags_r.error());
    const uint8_t flags = *flags_r;
    const bool use_palette = (flags & kLosslessTransformFlagPalette) != 0;
    const bool adaptive_tables =
        (flags & kLosslessTransformFlagAdaptiveTables) != 0;
    const bool use_best = (flags & kLosslessTransformFlagBest) != 0;
    const bool wide = (flags & kLosslessTransformFlagWide) != 0;
    // SPEC 3.3 item 1 + Section 10 rule 17: every flag violation is
    // the lossless validation error (LosslessError), never the blanket
    // UnsupportedFeature — the six RED tests of Slice 1 pin this down.
    if ((flags & 0xF0) != 0) {
        return std::unexpected(Error{ErrorCode::LosslessError,
            "lossless transform flags have reserved bits set"});
    }
    if (use_palette) {
        return std::unexpected(Error{ErrorCode::LosslessError,
            "lossless palette path is 8-bit only"});
    }
    if (!wide) {
        return std::unexpected(Error{ErrorCode::LosslessError,
            "lossless wide flag clear in a 10/12-bit file"});
    }
    if (!adaptive_tables) {
        return std::unexpected(Error{ErrorCode::LosslessError,
            "lossless wide path requires adaptive tables"});
    }

    auto pred_mode_r = reader.read_u8();
    if (!pred_mode_r) return std::unexpected(pred_mode_r.error());
    LosslessPred pred_mode = static_cast<LosslessPred>(*pred_mode_r);

    // Reject an unknown predictor before decoding a single pixel: a
    // value outside the enum would silently decode to wrong pixels
    // (predict_sample returns 0 for it). MED=13 is the newest valid
    // value; anything at or above NUM_PREDS is corrupt.
    if (static_cast<uint8_t>(pred_mode) >= static_cast<uint8_t>(LosslessPred::NUM_PREDS)) {
        return std::unexpected(Error{ErrorCode::LosslessError,
            "lossless predictor mode out of range"});
    }

    if (use_best) {
        auto path_r = reader.read_u8();
        if (!path_r) return std::unexpected(path_r.error());
        const uint8_t path = *path_r;
        if (path > static_cast<uint8_t>(LosslessBestPath::RLE)) {
            return std::unexpected(Error{ErrorCode::LosslessError,
                "lossless BEST path out of range"});
        }
        auto best_r = decode_best_payload_t<uint16_t>(
            reader, width, height, pred_mode,
            static_cast<LosslessBestPath>(path), bit_depth);
        if (!best_r) return std::unexpected(best_r.error());
        return std::move(*best_r);
    }

    // Read all four channel headers (table + rANS stream) before
    // allocating the frame-sized transformed buffer (#hole8): the
    // header reads are the only payload validation here, so they
    // must run first. The spans point into the caller's input.
    // The raw legacy table form (bit 1 clear) is not defined for wide
    // samples (SPEC 3.3 item 6), so only the adaptive form is read.
    struct ChannelInput {
        RansTable<RANS_PRECISION_BITS> table;
        std::span<const uint8_t> enc_data;
    };
    std::array<ChannelInput, 4> channels;
    for (int ch = 0; ch < 4; ch++) {
        auto table_r = read_coefficient_table(reader, num_symbols, "lossless",
                                              num_symbols - 1, true);
        if (!table_r) return std::unexpected(table_r.error());

        auto enc_size = reader.read_u32();
        if (!enc_size) return std::unexpected(enc_size.error());
        auto enc_data = reader.read_bytes(*enc_size);
        if (!enc_data) return std::unexpected(enc_data.error());
        channels[ch] = {std::move(*table_r), *enc_data};
    }

    std::vector<uint16_t> transformed(pixel_count * 4);

    for (int ch = 0; ch < 4; ch++) {
        RansDecoder<RANS_PRECISION_BITS> dec;
        dec.init(channels[ch].enc_data.data(), channels[ch].enc_data.size());
        if (!dec.ok()) {
            return std::unexpected(Error{ErrorCode::RansError, "invalid rANS stream header"});
        }

        std::vector<uint16_t> residuals(pixel_count);
        for (size_t i = 0; i < pixel_count; i++) {
            residuals[i] = static_cast<uint16_t>(dec.decode(channels[ch].table));
            if (!dec.ok()) {
                return std::unexpected(Error{ErrorCode::RansError, "corrupt rANS stream"});
            }
        }

        reconstruct_channel_t<uint16_t>(transformed.data(), residuals, width,
                                        height, ch, pred_mode, maxv);
    }

    undo_subtract_green16(transformed.data(), width, height, bit_depth);
    return transformed;
}

Result<std::vector<uint8_t>> lossless_decode(
    std::span<const uint8_t> data, uint32_t width, uint32_t height,
    uint8_t bit_depth) {

    // #bitdepth: 10/12-bit tiles decode through the wide decoder; the
    // returned bytes hold the uint16 raster little-endian (8 B/px RGBA).
    if (bit_depth == 10 || bit_depth == 12) {
        auto wide = lossless_decode_wide(data, width, height, bit_depth);
        if (!wide) return std::unexpected(wide.error());
        std::vector<uint8_t> out(wide->size() * sizeof(uint16_t));
        std::memcpy(out.data(), wide->data(), out.size());
        return out;
    }

    if (bit_depth != 8) {
        return std::unexpected(Error{ErrorCode::UnsupportedFeature,
            "lossless bit depth must be 8, 10, or 12"});
    }

    ByteReader reader(data);
    size_t pixel_count = static_cast<size_t>(width) * height;

    auto flags_r = reader.read_u8();
    if (!flags_r) return std::unexpected(flags_r.error());
    const uint8_t flags = *flags_r;
    const bool use_palette = (flags & kLosslessTransformFlagPalette) != 0;
    const bool adaptive_tables =
        (flags & kLosslessTransformFlagAdaptiveTables) != 0;
    const bool use_best = (flags & kLosslessTransformFlagBest) != 0;
    // Reserved bits must be zero; the adaptive-tables and BEST bits are
    // meaningless (and invalid) on the palette path, which carries no
    // tables.
    if ((flags & ~(kLosslessTransformFlagPalette |
                   kLosslessTransformFlagAdaptiveTables |
                   kLosslessTransformFlagBest)) != 0) {
        return std::unexpected(Error{ErrorCode::LosslessError,
            "lossless transform flags have reserved bits set"});
    }
    if (use_palette && adaptive_tables) {
        return std::unexpected(Error{ErrorCode::LosslessError,
            "lossless adaptive-tables flag set on palette path"});
    }
    if (use_palette && use_best) {
        return std::unexpected(Error{ErrorCode::LosslessError,
            "lossless BEST flag set on palette path"});
    }

    auto pred_mode_r = reader.read_u8();
    if (!pred_mode_r) return std::unexpected(pred_mode_r.error());
    LosslessPred pred_mode = static_cast<LosslessPred>(*pred_mode_r);

    // Reject an unknown predictor before decoding a single pixel: a
    // value outside the enum would silently decode to wrong pixels
    // (predict_pixel returns 0 for it). MED=13 is the newest valid
    // value; anything at or above NUM_PREDS is corrupt.
    if (static_cast<uint8_t>(pred_mode) >= static_cast<uint8_t>(LosslessPred::NUM_PREDS)) {
        return std::unexpected(Error{ErrorCode::LosslessError,
            "lossless predictor mode out of range"});
    }

    // Allocated lazily below, after the payload proves itself (#hole8):
    // a truncated stream must fail before a frame-sized raster exists.
    std::vector<uint8_t> output;

    if (use_palette) {
        auto count_r = reader.read_u16();
        if (!count_r) return std::unexpected(count_r.error());

        // The palette array holds 256 entries; the count comes straight
        // from the file, so reject anything it cannot hold before writing
        // a single color. Zero is invalid too: a non-empty image always
        // has at least one palette entry.
        if (*count_r == 0 || *count_r > 256) {
            return std::unexpected(Error{ErrorCode::LosslessError,
                "palette count out of range"});
        }

        Palette palette;
        palette.count = *count_r;
        for (int i = 0; i < palette.count; i++) {
            auto c = reader.read_u32();
            if (!c) return std::unexpected(c.error());
            palette.colors[i] = *c;
        }

        auto token_count_r = reader.read_u32();
        if (!token_count_r) return std::unexpected(token_count_r.error());

        // Each token occupies at least its 1-byte type in the remaining
        // payload, so a larger claim cannot describe this tile. Check
        // before allocating the token vector: the count is a u32 from
        // the file and allocating it blindly is a trivial OOM.
        if (*token_count_r > reader.remaining()) {
            return std::unexpected(Error{ErrorCode::LosslessError,
                "LZ token count exceeds remaining payload"});
        }

        std::vector<LzToken> tokens(*token_count_r);
        for (uint32_t i = 0; i < *token_count_r; i++) {
            auto type_r = reader.read_u8();
            if (!type_r) return std::unexpected(type_r.error());
            tokens[i].type = static_cast<LzToken::Type>(*type_r);

            if (tokens[i].type == LzToken::LITERAL) {
                auto lit = reader.read_u8();
                if (!lit) return std::unexpected(lit.error());
                tokens[i].literal = *lit;
            } else {
                auto dist = reader.read_u16();
                if (!dist) return std::unexpected(dist.error());
                tokens[i].distance = *dist;
                auto len = reader.read_u16();
                if (!len) return std::unexpected(len.error());
                tokens[i].length = *len;
            }
        }

        std::vector<uint8_t> indices(pixel_count);
        auto lz = lz_decode_indices(tokens, indices.data(), pixel_count);
        if (!lz) return std::unexpected(lz.error());
        // Indices are uint8, so they are always in range of the 256-entry
        // array, but only the first palette.count entries were read from
        // the file; the rest are uninitialized. Reject out-of-palette
        // indices instead of decoding with garbage colors.
        for (size_t i = 0; i < pixel_count; ++i) {
            if (indices[i] >= palette.count) {
                return std::unexpected(Error{ErrorCode::LosslessError,
                    "palette index out of range"});
            }
        }
        output.assign(pixel_count * 4, 0);
        undo_palette(indices.data(), width, height, palette, output.data());
    } else {
        if (use_best) {
            auto path_r = reader.read_u8();
            if (!path_r) return std::unexpected(path_r.error());
            const uint8_t path = *path_r;
            if (path > static_cast<uint8_t>(LosslessBestPath::RLE)) {
                return std::unexpected(Error{ErrorCode::LosslessError,
                    "lossless BEST path out of range"});
            }
            auto best_r = decode_best_payload(reader, width, height, pred_mode,
                                              static_cast<LosslessBestPath>(path));
            if (!best_r) return std::unexpected(best_r.error());
            return std::move(*best_r);
        }

        // Read all four channel headers (table + rANS stream) before
        // allocating the frame-sized transformed buffer (#hole8): the
        // header reads are the only payload validation here, so they
        // must run first. The spans point into the caller's input.
        struct ChannelInput {
            RansTable<RANS_PRECISION_BITS> table;
            std::span<const uint8_t> enc_data;
        };
        std::array<ChannelInput, 4> channels;
        for (int ch = 0; ch < 4; ch++) {
            RansTable<RANS_PRECISION_BITS> table;
            if (adaptive_tables) {
                // #m3: lossless never writes tag 7; limit/split only
                // matter for rebuilding parametric entries, so the
                // 256-symbol range is expressed as split limit 255.
                auto table_r = read_coefficient_table(reader, 256, "lossless", 255, true);
                if (!table_r) return std::unexpected(table_r.error());
                table = std::move(*table_r);
            } else {
                // Legacy raw tables: 256 x uint16 frequencies.
                uint32_t counts[256];
                for (int i = 0; i < 256; i++) {
                    auto f = reader.read_u16();
                    if (!f) return std::unexpected(f.error());
                    counts[i] = *f;
                }
                table.build_from_counts(counts, 256);
            }

            auto enc_size = reader.read_u32();
            if (!enc_size) return std::unexpected(enc_size.error());
            auto enc_data = reader.read_bytes(*enc_size);
            if (!enc_data) return std::unexpected(enc_data.error());
            channels[ch] = {std::move(table), *enc_data};
        }

        std::vector<uint8_t> transformed(pixel_count * 4);

        for (int ch = 0; ch < 4; ch++) {
            RansDecoder<RANS_PRECISION_BITS> dec;
            dec.init(channels[ch].enc_data.data(), channels[ch].enc_data.size());
            if (!dec.ok()) {
                return std::unexpected(Error{ErrorCode::RansError, "invalid rANS stream header"});
            }

            std::vector<uint8_t> residuals(pixel_count);
            for (size_t i = 0; i < pixel_count; i++) {
                residuals[i] = static_cast<uint8_t>(dec.decode(channels[ch].table));
                if (!dec.ok()) {
                    return std::unexpected(Error{ErrorCode::RansError, "corrupt rANS stream"});
                }
            }


            for (uint32_t y = 0; y < height; y++) {
                for (uint32_t x = 0; x < width; x++) {
                    size_t idx = y * width + x;

                    uint8_t l  = (x > 0) ? transformed[(idx - 1) * 4 + ch] : 0;
                    uint8_t t  = (y > 0) ? transformed[(idx - width) * 4 + ch] : 0;
                    uint8_t tr = (y > 0 && x < width - 1) ?
                                  transformed[(idx - width + 1) * 4 + ch] : t;
                    uint8_t tl = (y > 0 && x > 0) ?
                                  transformed[(idx - width - 1) * 4 + ch] : 0;

                    uint8_t predicted = predict_pixel(pred_mode, l, t, tr, tl);
                    transformed[idx * 4 + ch] = static_cast<uint8_t>(
                        (residuals[idx] + predicted) & 0xFF);
                }
            }
        }


        undo_subtract_green(transformed.data(), width, height);
        output = std::move(transformed);
    }

    return output;
}

}

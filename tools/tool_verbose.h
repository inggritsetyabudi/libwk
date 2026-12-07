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

// Shared verbose-report helpers for wkenc/wkdec (#verbose): the
// per-tile listing and the raw chunk scan. Both print to stderr via
// log_debug, so they only appear with -v/--verbose; stdout stays
// clean for piped primary output. Colors follow --color/--no-color
// through log_color_enabled().
//
// These are display-only re-reads of bytes the tools already hold:
// the real validation already happened in parse_container/get_info
// (decode) or in the encoder itself (encode), so a failure here is
// reported as a note, never as a new error.

#include "tool_common.h"
#include "tool_log.h"
#include "../src/core/container.h"
#include "../src/core/decoder_internal.h"
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace wk::tool {

// One line per TILE chunk of an encoded file: grid position, layer
// flags (420/alpha), layout tag (lossy, peeked from the payload —
// the same peek the decoder uses) or transform flags (lossless),
// and payload size. Used by the verbose encode report where there
// is no TileStats (lossless, animation) and by the verbose decode
// report. Returns false when the container does not parse.
inline bool print_verbose_tiles(std::span<const uint8_t> data, bool is_lossless) {
    auto parsed = parse_container(data);
    if (!parsed) {
        log_debug("verbose tiles: container does not parse (" + parsed.error().message + ")");
        return false;
    }
    const bool color = log_color_enabled();
    for (size_t i = 0; i < parsed->tile_chunks.size(); ++i) {
        const auto& chunk = parsed->tile_chunks[i];
        auto header = parse_tile_header({chunk.payload.data(), 9});
        if (!header) {
            log_debug("tile " + std::to_string(i) + ": short tile header");
            continue;
        }
        std::string line = "tile " + std::to_string(i) + " (" +
                           std::to_string(header->tile_x) + "," +
                           std::to_string(header->tile_y) + "): ";
        if (header->layer_flags & TILE_CHROMA_420) line += "420 ";
        if (header->layer_flags & TILE_HAS_ALPHA) line += "alpha ";
        if (is_lossless) {
            const uint8_t flags = chunk.payload.size() > 9 ? chunk.payload[9] : 0;
            line += "flags " + lossless_flags_name(flags);
        } else {
            auto tag = peek_lossy_layout_tag(
                {chunk.payload.data() + 9, chunk.payload.size() - 9});
            line += "layout " + (tag ? colorize(lossy_layout_name(*tag), "\033[1;36m", color)
                                     : std::string("short payload"));
        }
        line += ", " + std::to_string(chunk.payload.size()) + " B";
        log_debug(line);
    }
    return true;
}

// Raw chunk scan of a .wk file: every chunk's type, flags, offset,
// and payload size, in file order. The framing is magic (5 B) +
// version (2 B), then type[4] + flags u8 + size u32 LE + payload per
// chunk; FEND ends the scan. Stops with a note (not an error) on a
// truncated tail — a valid file never has one, and validation already
// ran before this is called.
inline void print_verbose_chunks(std::span<const uint8_t> data) {
    if (data.size() < 7) {
        log_debug("chunks: file too short for a container header");
        return;
    }
    size_t pos = 7;
    size_t index = 0;
    while (pos + 9 <= data.size()) {
        const std::string_view type{reinterpret_cast<const char*>(data.data() + pos), 4};
        const uint8_t flags = data[pos + 4];
        const uint32_t size = static_cast<uint32_t>(data[pos + 5]) |
                              (static_cast<uint32_t>(data[pos + 6]) << 8) |
                              (static_cast<uint32_t>(data[pos + 7]) << 16) |
                              (static_cast<uint32_t>(data[pos + 8]) << 24);
        char flags_buf[8];
        std::snprintf(flags_buf, sizeof(flags_buf), "0x%02x", flags);
        log_debug("chunk " + std::to_string(index) + ": " + std::string(type) +
                  " flags " + flags_buf + " @ " +
                  std::to_string(pos) + ", " + std::to_string(size) + " B payload");
        if (type == "FEND") return;
        pos += 9 + size;
        ++index;
    }
    log_debug("chunks: scan stopped at offset " + std::to_string(pos) +
              " (truncated tail or missing FEND)");
}

}  // namespace wk::tool

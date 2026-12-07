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

// Helpers shared by the wk* command-line tools, so each one does not
// carry its own copy. (wkview keeps its own read_file_bytes: it reports
// a different message for a missing file.)

#include <wk/wk.hpp>
#include <cstdio>
#include <expected>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>
#include "../src/core/lossless.h"
#include "../src/core/mode_stream.h"

namespace wk::tool {

// Read a whole file into memory, or an error if it cannot be opened,
// sized, or read.
inline Result<std::vector<uint8_t>> read_file_bytes(std::string_view path) {
    std::ifstream file(std::string(path), std::ios::binary | std::ios::ate);
    if (!file) {
        return std::unexpected(Error{ErrorCode::IoError, "failed to open file"});
    }

    const std::streamsize size = file.tellg();
    if (size < 0) {
        return std::unexpected(Error{ErrorCode::IoError, "failed to determine file size"});
    }
    file.seekg(0, std::ios::beg);

    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    if (!file.read(reinterpret_cast<char*>(bytes.data()), size)) {
        return std::unexpected(Error{ErrorCode::IoError, "failed to read file"});
    }
    return bytes;
}

// Lossy layout tag (SPEC Section 3.2) as a short name for verbose
// reports: V4..V15. The tag constants live in src/core/mode_stream.h
// (single source of truth); this only maps them to names. Unknown
// tags print as "V? (0x........)". #verbose
inline std::string lossy_layout_name(uint32_t tag) {
    switch (tag) {
        case kLossyTileLayoutTagV1: return "V1";
        case kLossyTileLayoutTagV2: return "V2";
        case kLossyTileLayoutTagV3: return "V3";
        case kLossyTileLayoutTagV4: return "V4";
        case kLossyTileLayoutTagV5: return "V5";
        case kLossyTileLayoutTagV6: return "V6";
        case kLossyTileLayoutTagV7: return "V7";
        case kLossyTileLayoutTagV8: return "V8";
        case kLossyTileLayoutTagV9: return "V9";
        case kLossyTileLayoutTagV10: return "V10";
        case kLossyTileLayoutTagV11: return "V11";
        case kLossyTileLayoutTagV12: return "V12";
        case kLossyTileLayoutTagV13: return "V13";
        case kLossyTileLayoutTagV14: return "V14";
        case kLossyTileLayoutTagV15: return "V15";
        default: {
            char buf[16];
            std::snprintf(buf, sizeof(buf), "V? (0x%08x)", tag);
            return buf;
        }
    }
}

// Lossless tile transform-flags byte (SPEC Section 3.3) as a short
// name list for verbose reports, e.g. "palette+BEST" or "wide+tables".
// The flag constants live in src/core/lossless.h. #verbose
inline std::string lossless_flags_name(uint8_t flags) {
    std::string out;
    auto add = [&](const char* name) {
        if (!out.empty()) out += '+';
        out += name;
    };
    if (flags & kLosslessTransformFlagPalette) add("palette");
    if (flags & kLosslessTransformFlagAdaptiveTables) add("tables");
    if (flags & kLosslessTransformFlagBest) add("BEST");
    if (flags & kLosslessTransformFlagWide) add("wide");
    if (out.empty()) out = "plain";
    return out;
}

}  // namespace wk::tool

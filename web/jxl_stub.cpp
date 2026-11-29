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

// Web-only stub for the native-only JXL decoder (see
// src/core/jxl_decode.h: "Native only: JXL is not part of the web
// build"). image_io.cpp calls wk::jxl::has_jxl_magic / decode, and
// the real jxl_decode.cpp is excluded from the web build, so these
// two symbols are defined here instead. The web build never feeds
// JXL bytes to the decoder, so has_jxl_magic always says no and
// decode always fails cleanly.
#include "core/jxl_decode.h"

namespace wk::jxl {

bool has_jxl_magic(std::span<const uint8_t>) {
    return false;
}

Result<Image> decode(std::span<const uint8_t>) {
    return std::unexpected(Error{ErrorCode::UnsupportedFeature, "JXL decode is not available in the web build"});
}

}  // namespace wk::jxl

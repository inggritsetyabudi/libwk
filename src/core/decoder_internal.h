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

// Internal decoder entry points shared with the encoder's closed-loop
// canvas simulation (Fase 9 Slice 4.2) and the Slice 4.3 decoder.
// NOT public API: they operate on an in-memory WkFile and assume the
// caller upholds the invariants documented per function. Since 4.3,
// decode_frame_pixels resolves REFR entries against the canvas, so
// the public decode path and the encoder simulation agree.
// #anim #refr #fase9

#include "common.h"
#include "container.h"

namespace wk {

// Decodes one frame's own pixels (rect-sized raster) from an in-memory
// WkFile. A frame that uses REFR resolves its references against the
// canvas before it (SPEC Section 4.5, canvas definition): owned tiles
// are decoded, reference positions are filled from the canvas. The
// encoder's closed-loop simulation calls this for a frame whose
// references have not been decided yet (no REFR entries for it, so
// the owned-only path runs unchanged).
[[nodiscard]] Result<Image> decode_frame_pixels(const WkFile& file, uint32_t frame_index);

// The decoder canvas before frame frame_index: frames 0..frame_index-1
// composited in order onto a background-filled canvas, each frame's
// disposal applied after it is composited, REFR entries resolved
// against the running canvas (SPEC Section 4.5, canvas definition).
// frame_index == 0 returns the bare background canvas. Used by the
// encoder's closed-loop simulation (4.2) and by the Slice 4.3 decoder.
[[nodiscard]] Result<Image> animation_canvas_before(const WkFile& file, uint32_t frame_index);

}  // namespace wk

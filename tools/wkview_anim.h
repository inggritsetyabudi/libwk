// Copyright 2026 Inggrit Setya Budi
// SPDX-License-Identifier: Apache-2.0
//
// Animation playback state machine for wkview (Fase 9 Slice 5).
// Pure logic: no GUI, no decode, no clock of its own — the window loop
// feeds elapsed milliseconds and the machine decides which frame to
// show. Testable in ctest (tests/animation_playback_test.cpp).
// #anim #wkview
#pragma once

#include <cstdint>
#include <vector>

namespace wkview {

// Loop semantics (GIF convention): loop_count is the number of
// additional full plays after the first; 0 means infinite. A frame
// with delay_ms 0 shows for 1 ms (never spins). Missing delays
// default to 100 ms.
class AnimationPlayback {
  public:
    AnimationPlayback(uint32_t frame_count, std::vector<uint16_t> delays_ms,
                      uint16_t loop_count)
        : frame_count_(frame_count),
          delays_(std::move(delays_ms)),
          loop_count_(loop_count) {}

    [[nodiscard]] uint32_t current_frame() const { return current_; }
    [[nodiscard]] bool playing() const { return playing_; }
    [[nodiscard]] bool finished() const { return finished_; }
    [[nodiscard]] uint32_t loops_done() const { return loops_done_; }
    [[nodiscard]] uint32_t frame_count() const { return frame_count_; }

    // Effective delay of a frame in ms (>= 1; out of range is 100).
    [[nodiscard]] uint16_t delay_ms(uint32_t frame) const {
        if (frame >= frame_count_) {
            return 100;
        }
        if (frame >= delays_.size()) {
            return 100;
        }
        return delays_[frame] == 0 ? 1 : delays_[frame];
    }

    // Starts (or resumes) playback. After a finished run, restarts
    // from frame 0 with the loop counter reset.
    void play() {
        if (finished_) {
            current_ = 0;
            loops_done_ = 0;
            finished_ = false;
            accumulated_ms_ = 0;
        }
        playing_ = true;
    }

    void pause() { playing_ = false; }

    // Manual step: moves one frame (wrapping), pauses, and clears a
    // finished state so the user can keep stepping past the end.
    void step_next() {
        if (frame_count_ == 0) {
            return;
        }
        current_ = (current_ + 1) % frame_count_;
        playing_ = false;
        finished_ = false;
        accumulated_ms_ = 0;
    }

    void step_prev() {
        if (frame_count_ == 0) {
            return;
        }
        current_ = (current_ + frame_count_ - 1) % frame_count_;
        playing_ = false;
        finished_ = false;
        accumulated_ms_ = 0;
    }

    // Advances the clock by elapsed_ms. Returns true when the
    // displayed frame changed. Leftover time carries across frames,
    // and one call may span several frames and loops. When the last
    // allowed play ends, playback stops on the last frame (finished).
    bool tick(uint64_t elapsed_ms) {
        if (!playing_ || finished_ || frame_count_ <= 1) {
            return false;
        }
        accumulated_ms_ += elapsed_ms;
        bool changed = false;
        while (accumulated_ms_ >= delay_ms(current_)) {
            accumulated_ms_ -= delay_ms(current_);
            if (current_ == frame_count_ - 1) {
                ++loops_done_;
                if (loop_count_ != 0 && loops_done_ > loop_count_) {
                    finished_ = true;
                    playing_ = false;
                    accumulated_ms_ = 0;
                    break;
                }
                current_ = 0;
            } else {
                ++current_;
            }
            changed = true;
        }
        return changed;
    }

  private:
    uint32_t frame_count_ = 0;
    std::vector<uint16_t> delays_;
    uint16_t loop_count_ = 0;
    uint32_t current_ = 0;
    uint32_t loops_done_ = 0;
    uint64_t accumulated_ms_ = 0;
    bool playing_ = false;
    bool finished_ = false;
};

}  // namespace wkview

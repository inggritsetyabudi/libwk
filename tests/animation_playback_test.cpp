// Copyright 2026 Inggrit Setya Budi
// SPDX-License-Identifier: Apache-2.0
//
// Fase 9 Slice 5 — wkview animation playback state machine: frame
// advance by delay, loop counting (GIF semantics: loop_count is the
// number of additional full plays after the first; 0 is infinite),
// manual stepping, pause/resume. Pure logic, no GUI, no decode.
// #anim #wkview
#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include "../tools/wkview_anim.h"

namespace {

using wkview::AnimationPlayback;

TEST(AnimationPlayback, AdvancesByDelayAndCarriesRemainder) {
    AnimationPlayback playback(3, {100, 100, 100}, 0);
    playback.play();
    EXPECT_EQ(playback.current_frame(), 0u);
    EXPECT_FALSE(playback.tick(99));
    EXPECT_EQ(playback.current_frame(), 0u);
    EXPECT_TRUE(playback.tick(1));
    EXPECT_EQ(playback.current_frame(), 1u);
    // 250 ms from frame 1: f1 -> f2 (100), f2 -> f0 (100), 50 ms left.
    EXPECT_TRUE(playback.tick(250));
    EXPECT_EQ(playback.current_frame(), 0u);
    EXPECT_TRUE(playback.tick(50));
    EXPECT_EQ(playback.current_frame(), 1u);
}

TEST(AnimationPlayback, TickReturnsFalseWithoutFrameChange) {
    AnimationPlayback playback(3, {100, 100, 100}, 0);
    playback.play();
    EXPECT_FALSE(playback.tick(50));
    EXPECT_EQ(playback.current_frame(), 0u);
}

TEST(AnimationPlayback, PausedTickDoesNothing) {
    AnimationPlayback playback(3, {100, 100, 100}, 0);
    playback.play();
    playback.pause();
    EXPECT_FALSE(playback.playing());
    EXPECT_FALSE(playback.tick(1000));
    EXPECT_EQ(playback.current_frame(), 0u);
    playback.play();
    EXPECT_TRUE(playback.tick(100));
    EXPECT_EQ(playback.current_frame(), 1u);
}

TEST(AnimationPlayback, PerFrameDelaysAreHonoured) {
    AnimationPlayback playback(3, {50, 200, 100}, 0);
    playback.play();
    EXPECT_TRUE(playback.tick(50));
    EXPECT_EQ(playback.current_frame(), 1u);
    EXPECT_FALSE(playback.tick(199));
    EXPECT_EQ(playback.current_frame(), 1u);
    EXPECT_TRUE(playback.tick(1));
    EXPECT_EQ(playback.current_frame(), 2u);
}

TEST(AnimationPlayback, FiniteLoopFinishesOnLastFrame) {
    // loop_count 1: two total plays, then stop on the last frame.
    AnimationPlayback playback(3, {100, 100, 100}, 1);
    playback.play();
    for (int i = 0; i < 5; ++i) {
        EXPECT_TRUE(playback.tick(100));
    }
    EXPECT_EQ(playback.current_frame(), 2u);
    EXPECT_TRUE(playback.playing());
    EXPECT_FALSE(playback.finished());
    // Sixth advance wraps past the end of the second play: finished.
    EXPECT_FALSE(playback.tick(100));
    EXPECT_EQ(playback.current_frame(), 2u);
    EXPECT_FALSE(playback.playing());
    EXPECT_TRUE(playback.finished());
    EXPECT_FALSE(playback.tick(1000));
    EXPECT_EQ(playback.current_frame(), 2u);
}

TEST(AnimationPlayback, InfiniteLoopNeverFinishes) {
    AnimationPlayback playback(2, {100, 100}, 0);
    playback.play();
    for (int i = 0; i < 10; ++i) {
        playback.tick(100);
    }
    EXPECT_FALSE(playback.finished());
    EXPECT_TRUE(playback.playing());
}

TEST(AnimationPlayback, SingleTickCanSpanSeveralFramesAndLoops) {
    AnimationPlayback playback(2, {100, 100}, 1);
    playback.play();
    // 450 ms: f0 -> f1 -> f0 (loop 1 done) -> f1 -> wrap past the end
    // of the second play stops on the last frame. The displayed frame
    // moved (f0 -> f1), so the tick reports a change.
    EXPECT_TRUE(playback.tick(450));
    EXPECT_EQ(playback.current_frame(), 1u);
    EXPECT_TRUE(playback.finished());
    EXPECT_EQ(playback.loops_done(), 2u);
}

TEST(AnimationPlayback, StepNextWrapsAndPauses) {
    AnimationPlayback playback(3, {100, 100, 100}, 0);
    playback.play();
    playback.step_next();
    EXPECT_EQ(playback.current_frame(), 1u);
    EXPECT_FALSE(playback.playing());
    playback.step_next();
    playback.step_next();
    EXPECT_EQ(playback.current_frame(), 0u);
}

TEST(AnimationPlayback, StepPrevWrapsAndPauses) {
    AnimationPlayback playback(3, {100, 100, 100}, 0);
    playback.step_prev();
    EXPECT_EQ(playback.current_frame(), 2u);
    EXPECT_FALSE(playback.playing());
    playback.step_prev();
    EXPECT_EQ(playback.current_frame(), 1u);
}

TEST(AnimationPlayback, PlayAfterFinishedRestartsFromFrameZero) {
    AnimationPlayback playback(2, {100, 100}, 1);
    playback.play();
    // Two frames x two plays = four advances to finish.
    for (int i = 0; i < 4; ++i) {
        playback.tick(100);
    }
    EXPECT_TRUE(playback.finished());
    playback.play();
    EXPECT_FALSE(playback.finished());
    EXPECT_TRUE(playback.playing());
    EXPECT_EQ(playback.current_frame(), 0u);
    EXPECT_EQ(playback.loops_done(), 0u);
}

TEST(AnimationPlayback, StepAfterFinishedClearsFinished) {
    AnimationPlayback playback(2, {100, 100}, 1);
    playback.play();
    for (int i = 0; i < 4; ++i) {
        playback.tick(100);
    }
    EXPECT_TRUE(playback.finished());
    playback.step_next();
    EXPECT_FALSE(playback.finished());
    EXPECT_EQ(playback.current_frame(), 0u);
}

TEST(AnimationPlayback, SingleFrameNeverAdvances) {
    AnimationPlayback playback(1, {100}, 0);
    playback.play();
    EXPECT_FALSE(playback.tick(10000));
    EXPECT_EQ(playback.current_frame(), 0u);
    playback.step_next();
    EXPECT_EQ(playback.current_frame(), 0u);
    playback.step_prev();
    EXPECT_EQ(playback.current_frame(), 0u);
}

TEST(AnimationPlayback, ZeroDelayIsClampedToOneMillisecond) {
    AnimationPlayback playback(2, {0, 100}, 0);
    EXPECT_EQ(playback.delay_ms(0), 1u);
    playback.play();
    EXPECT_TRUE(playback.tick(1));
    EXPECT_EQ(playback.current_frame(), 1u);
}

TEST(AnimationPlayback, MissingDelaysDefaultToOneHundred) {
    AnimationPlayback playback(3, {50}, 0);
    EXPECT_EQ(playback.delay_ms(0), 50u);
    EXPECT_EQ(playback.delay_ms(1), 100u);
    EXPECT_EQ(playback.delay_ms(2), 100u);
    playback.play();
    EXPECT_TRUE(playback.tick(50));
    EXPECT_EQ(playback.current_frame(), 1u);
}

TEST(AnimationPlayback, EmptyDelaysDefaultToOneHundred) {
    AnimationPlayback playback(2, {}, 0);
    EXPECT_EQ(playback.delay_ms(0), 100u);
    EXPECT_EQ(playback.delay_ms(1), 100u);
}

TEST(AnimationPlayback, ZeroFramesIsDegenerateButSafe) {
    AnimationPlayback playback(0, {}, 0);
    playback.play();
    EXPECT_FALSE(playback.tick(1000));
    EXPECT_EQ(playback.current_frame(), 0u);
    playback.step_next();
    EXPECT_EQ(playback.current_frame(), 0u);
}

}  // namespace

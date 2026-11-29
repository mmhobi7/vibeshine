/**
 * @file tests/unit/test_video_frame_cadence.cpp
 * @brief Test src/video_frame_cadence.h
 */

#include "../tests_common.h"
#include "src/video_frame_cadence.h"

#include <chrono>

namespace {
  using namespace std::chrono_literals;
  namespace cad = video::cadence;

  struct feed_t {
    cad::frame_budget_t budget;
    cad::clock::time_point t {cad::clock::time_point {} + 1h};
    int changes = 0;

    explicit feed_t(double stream_fps):
        budget {stream_fps} {}

    /// Present `frames` frames at `fps`, counting budget changes.
    void run(double fps, int frames) {
      const auto interval = std::chrono::duration_cast<cad::clock::duration>(std::chrono::duration<double>(1.0 / fps));
      for (int i = 0; i < frames; ++i) {
        t += interval;
        changes += budget.observe(t) ? 1 : 0;
      }
    }
  };
}  // namespace

TEST(VideoFrameCadence, FullRateKeepsTheStreamBudget) {
  feed_t f {120};
  f.run(120, 600);
  EXPECT_EQ(f.budget.assumed_fps(), 120);
  EXPECT_EQ(f.changes, 0);
  EXPECT_EQ(f.budget.encoder_kbps(60000), 60000);
}

TEST(VideoFrameCadence, HalfRateGameDoublesTheEncoderBitrate) {
  feed_t f {120};
  f.run(60, 300);
  EXPECT_EQ(f.budget.assumed_fps(), 60);
  EXPECT_EQ(f.changes, 1);
  EXPECT_EQ(f.budget.encoder_kbps(50000), 100000);
}

TEST(VideoFrameCadence, SlowerFramesNeedASustainedLowAverage) {
  feed_t f {120};
  f.run(60, 55);  // under a second of history
  EXPECT_EQ(f.budget.assumed_fps(), 120);
  f.run(60, 60);  // two seconds: a full window plus the confirmation time
  EXPECT_EQ(f.budget.assumed_fps(), 120);
  f.run(60, 20);
  EXPECT_EQ(f.budget.assumed_fps(), 60);
}

TEST(VideoFrameCadence, ASlowdownFromFullRateIsBelievedWithinTwoSeconds) {
  feed_t f {120};
  f.run(120, 600);
  f.run(60, 120);
  EXPECT_EQ(f.budget.assumed_fps(), 60);
}

TEST(VideoFrameCadence, FasterFramesArePickedUpWithinAFewFrames) {
  feed_t f {120};
  f.run(60, 300);
  ASSERT_EQ(f.budget.assumed_fps(), 60);
  // The one-second average must move first: about 10 frames (83 ms) here.
  f.run(120, 12);
  EXPECT_GT(f.budget.assumed_fps(), 100);
  // Whatever the climb left over settles on the one-second average.
  f.run(120, 130);
  EXPECT_EQ(f.budget.assumed_fps(), 120);
}

TEST(VideoFrameCadence, SmallWobbleInsideTheBandDoesNotReconfigure) {
  feed_t f {120};
  f.run(64, 300);
  const int settled = f.changes;
  const double fps = f.budget.assumed_fps();
  for (int i = 0; i < 20; ++i) {
    f.run(58, 30);
    f.run(70, 30);
  }
  EXPECT_EQ(f.changes, settled);
  EXPECT_EQ(f.budget.assumed_fps(), fps);
}

TEST(VideoFrameCadence, NeverAssumesBelowThirtyFps) {
  feed_t f {120};
  f.run(12, 60);
  EXPECT_EQ(f.budget.assumed_fps(), 30);
  EXPECT_EQ(f.budget.encoder_kbps(40000), 160000);
}

TEST(VideoFrameCadence, PausesRestartTheWindow) {
  feed_t f {120};
  f.run(120, 240);
  // A stall (loading screen, alt-tab) is not a slow game: no frames, then full rate again.
  f.t += 2s;
  f.run(120, 240);
  EXPECT_EQ(f.budget.assumed_fps(), 120);
  EXPECT_EQ(f.changes, 0);
}

TEST(VideoFrameCadence, LowStreamRatesClampTheFloorToTheStreamRate) {
  feed_t f {24};
  f.run(24, 120);
  EXPECT_EQ(f.budget.assumed_fps(), 24);
  EXPECT_EQ(f.budget.encoder_kbps(20000), 20000);
}

TEST(VideoFrameCadence, FrameGenerationJitterAveragesOut) {
  // Frame generation alternates short and long intervals around the real rate.
  cad::frame_budget_t budget {120};
  auto t = cad::clock::time_point {} + 1h;
  for (int i = 0; i < 600; ++i) {
    t += (i % 2) ? 6ms : 26ms;  // 62.5 fps on average
    budget.observe(t);
  }
  EXPECT_NEAR(budget.assumed_fps(), 62.5, 1.0);
}

TEST(VideoFrameCadence, BurstsBetweenStallsDoNotSwingTheBudget) {
  // A game averaging about 92 fps: runs at 116 fps with a stall every 20 frames.
  feed_t f {120};
  const auto stall = [&] {
    f.run(116, 20);
    f.t += std::chrono::milliseconds {45};
  };
  for (int i = 0; i < 20; ++i) stall();
  const int settled = f.changes;
  const double fps = f.budget.assumed_fps();
  for (int i = 0; i < 150; ++i) stall();
  EXPECT_LE(f.changes - settled, 1);
  EXPECT_LT(std::abs(f.budget.assumed_fps() - fps), 12);
  EXPECT_LT(f.budget.assumed_fps(), 105);
}

TEST(VideoFrameCadence, AHitchInsideAFastSecondIsNotASlowerGame) {
  // A 120 fps game with a 200 ms hitch: the one-second average falls to ~96 fps,
  // but the game is back at full speed and must keep the stream budget.
  feed_t f {120};
  f.run(120, 240);
  f.t += 200ms;
  f.run(120, 240);
  EXPECT_EQ(f.budget.assumed_fps(), 120);
  EXPECT_EQ(f.changes, 0);
}

TEST(VideoFrameCadence, RepeatedHitchesAtAHalfRateGameStillSettleOnHalfRate) {
  // A genuinely slower game with periodic hitches is still believed.
  feed_t f {120};
  for (int i = 0; i < 6; ++i) {
    f.run(60, 50);
    f.t += 120ms;
  }
  f.run(60, 120);
  EXPECT_LE(f.budget.assumed_fps(), 60);
  EXPECT_GE(f.budget.assumed_fps(), 45);
}

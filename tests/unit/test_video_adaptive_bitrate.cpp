/**
 * @file tests/unit/test_video_adaptive_bitrate.cpp
 * @brief Test src/video_adaptive_bitrate.h
 */

#include "../tests_common.h"
#include "src/video_adaptive_bitrate.h"

#include <chrono>
#include <cstdint>
#include <optional>
#include <vector>

namespace {
  using namespace std::chrono_literals;
  using stream::abr::adaptive_bitrate_t;
  using stream::abr::counters_t;
  using stream::abr::decision_t;
  using stream::abr::reason_e;
  using stream::pacing::fec_block_t;

  constexpr std::uint32_t ceiling = 80'000;

  /// Drives a controller through simulated 500 ms windows.
  struct harness_t {
    adaptive_bitrate_t abr;
    adaptive_bitrate_t::time_point now {};
    counters_t counters;
    std::uint32_t ceiling_kbps;
    std::uint32_t rtt_ms = 3;
    bool live = true;  ///< How the simulated encoder applies decisions.
    std::vector<decision_t> decisions;

    explicit harness_t(bool enabled = true, std::uint32_t min_kbps = 0, std::uint32_t ceiling_kbps = ceiling):
        abr {enabled, min_kbps},
        ceiling_kbps {ceiling_kbps} {
      // First tick adopts the ceiling.
      EXPECT_FALSE(abr.tick(now, counters, ceiling_kbps, rtt_ms));
    }

    /// One window; `setup` injects this window's events. Returns its decision.
    template<class Setup>
    std::optional<decision_t> window(Setup &&setup, std::uint64_t packets = 5'000) {
      setup(abr);
      now += 500ms;
      counters.packets_sent += packets;
      auto decision = abr.tick(now, counters, ceiling_kbps, rtt_ms);
      if (decision) {
        decisions.push_back(*decision);
        abr.applied(decision->kbps, live);
      }
      return decision;
    }

    std::optional<decision_t> clean_window() {
      return window([](adaptive_bitrate_t &) {});
    }

    std::optional<decision_t> loss_window() {
      return window([](adaptive_bitrate_t &a) {
        a.on_block(fec_block_t::unrecoverable_block());
      });
    }

    /// Run clean windows until the target stops moving, up to `limit` windows.
    void run_clean(int limit) {
      for (int i = 0; i < limit; ++i) {
        clean_window();
      }
    }
  };
}  // namespace

TEST(AdaptiveBitrate, DisabledNeverDecides) {
  harness_t h {false};
  for (int i = 0; i < 20; ++i) {
    EXPECT_FALSE(h.loss_window());
  }
  EXPECT_EQ(h.abr.target_kbps(), 0u);
}

TEST(AdaptiveBitrate, StartsAtCeilingWithAutomaticFloor) {
  harness_t h;
  EXPECT_EQ(h.abr.target_kbps(), ceiling);
  EXPECT_EQ(h.abr.ceiling_kbps(), ceiling);
  EXPECT_EQ(h.abr.floor_kbps(), 8'000u);  // 10% of the ceiling

  harness_t low {true, 0, 20'000};
  EXPECT_EQ(low.abr.floor_kbps(), 3'000u);  // never below 3 Mbps

  harness_t configured {true, 10'000};
  EXPECT_EQ(configured.abr.floor_kbps(), 10'000u);

  harness_t tiny {true, 50'000, 20'000};
  EXPECT_EQ(tiny.abr.floor_kbps(), 20'000u);  // never above the ceiling
}

TEST(AdaptiveBitrate, StartupRecoveryRequestsAreIgnored) {
  harness_t h;
  // Keyframe requests while the stream starts say nothing about the path.
  for (int i = 0; i < 4; ++i) {
    EXPECT_FALSE(h.window([](adaptive_bitrate_t &a) {
      a.on_frame_loss_request();
    }));
  }
  h.run_clean(10);
  EXPECT_TRUE(h.decisions.empty());
}

TEST(AdaptiveBitrate, CleanPathHoldsTheCeiling) {
  harness_t h;
  h.run_clean(100);
  EXPECT_TRUE(h.decisions.empty());
  EXPECT_EQ(h.abr.target_kbps(), ceiling);
}

TEST(AdaptiveBitrate, SingleLossWindowIsIgnored) {
  harness_t h;
  h.run_clean(4);
  EXPECT_FALSE(h.loss_window());
  h.run_clean(10);
  EXPECT_TRUE(h.decisions.empty());
}

TEST(AdaptiveBitrate, ConfirmedLossCutsByLossBeta) {
  harness_t h;
  h.run_clean(4);
  EXPECT_FALSE(h.loss_window());
  const auto cut = h.loss_window();
  ASSERT_TRUE(cut);
  EXPECT_EQ(cut->reason, reason_e::loss);
  EXPECT_EQ(cut->kbps, 56'000u);  // 0.7 * 80000
}

TEST(AdaptiveBitrate, FrameLossRequestsAndSendFailuresCountAsLoss) {
  harness_t h;
  h.run_clean(4);
  h.window([](adaptive_bitrate_t &a) {
    a.on_frame_loss_request();
  });
  h.counters.send_failures += 1;
  const auto cut = h.clean_window();
  ASSERT_TRUE(cut);
  EXPECT_EQ(cut->reason, reason_e::loss);
}

TEST(AdaptiveBitrate, RecoveredLossAloneIsNotCongestion) {
  harness_t h;
  h.run_clean(4);
  // 10% of packets rebuilt by parity, but the round trip time is normal.
  for (int i = 0; i < 10; ++i) {
    h.window([](adaptive_bitrate_t &a) {
      a.on_block(fec_block_t::recovered_block(500, 1000));
    });
  }
  EXPECT_TRUE(h.decisions.empty());
}

TEST(AdaptiveBitrate, RecoveredLossWithInflatedDelayIsPressure) {
  harness_t h;
  h.run_clean(4);  // baseline 3 ms
  h.rtt_ms = 30;
  const auto recovered = [](adaptive_bitrate_t &a) {
    a.on_block(fec_block_t::recovered_block(500, 1000));
  };
  EXPECT_FALSE(h.window(recovered));
  const auto cut = h.window(recovered);
  ASSERT_TRUE(cut);
  EXPECT_EQ(cut->reason, reason_e::fec_pressure);
  EXPECT_EQ(cut->kbps, 68'000u);  // 0.85 * 80000
}

TEST(AdaptiveBitrate, SustainedDelayCutsBeforeAnyLoss) {
  harness_t h;
  h.run_clean(4);
  h.rtt_ms = 40;
  std::optional<decision_t> cut;
  int windows = 0;
  while (!cut && windows < 10) {
    cut = h.clean_window();
    ++windows;
  }
  ASSERT_TRUE(cut);
  EXPECT_EQ(cut->reason, reason_e::delay);
  EXPECT_EQ(windows, 4);  // 2 s hysteresis
}

TEST(AdaptiveBitrate, ShortDelaySpikeIsIgnored) {
  harness_t h;
  h.run_clean(4);
  h.rtt_ms = 40;
  h.clean_window();
  h.clean_window();
  h.rtt_ms = 3;
  h.run_clean(4);
  EXPECT_TRUE(h.decisions.empty());
}

TEST(AdaptiveBitrate, SmallRttRiseOnLowLatencyLinkIsNotInflated) {
  harness_t h;
  h.run_clean(4);
  h.rtt_ms = 12;  // 4x baseline but only 9 ms above it
  h.run_clean(20);
  EXPECT_TRUE(h.decisions.empty());
}

TEST(AdaptiveBitrate, PermanentRouteChangeIsAbsorbedByTheBaseline) {
  harness_t h;
  h.run_clean(4);
  h.rtt_ms = 60;  // e.g. roamed to a slower route
  for (int i = 0; i < 400; ++i) {
    h.clean_window();
  }
  // It cut while the change looked like a queue, but once the minute-long
  // baseline adopted the new route it recovered to the ceiling.
  EXPECT_FALSE(h.decisions.empty());
  EXPECT_EQ(h.abr.target_kbps(), ceiling);
  EXPECT_EQ(h.abr.baseline_rtt_ms(), 60u);
}

TEST(AdaptiveBitrate, SettlesAfterACutBeforeJudgingAgain) {
  harness_t h;
  h.run_clean(4);
  h.loss_window();
  ASSERT_TRUE(h.loss_window());
  // The next window still describes traffic sent at the old rate and is not
  // judged; the one after starts a fresh confirmation.
  EXPECT_FALSE(h.loss_window());
  EXPECT_FALSE(h.loss_window());
  // Then sustained loss cuts again.
  const auto second = h.loss_window();
  ASSERT_TRUE(second);
  EXPECT_EQ(second->kbps, 39'200u);  // 0.7 * 56000
}

TEST(AdaptiveBitrate, NeverCutsBelowTheFloor) {
  harness_t h {true, 30'000};
  for (int i = 0; i < 60; ++i) {
    h.loss_window();
  }
  EXPECT_EQ(h.abr.target_kbps(), 30'000u);
  for (const auto &d : h.decisions) {
    EXPECT_GE(d.kbps, 30'000u);
  }
}

TEST(AdaptiveBitrate, RecoversAlongTheCurveToTheCeiling) {
  harness_t h;
  h.run_clean(4);
  h.loss_window();
  ASSERT_TRUE(h.loss_window());
  const auto cut_at = h.decisions.size();

  // No increase before 3 s of clean path.
  for (int i = 0; i < 5; ++i) {
    EXPECT_FALSE(h.clean_window());
  }
  h.run_clean(80);  // 40 s
  EXPECT_EQ(h.abr.target_kbps(), ceiling);

  std::uint32_t previous = 56'000;
  for (auto i = cut_at; i < h.decisions.size(); ++i) {
    EXPECT_EQ(h.decisions[i].reason, reason_e::recovery);
    EXPECT_GT(h.decisions[i].kbps, previous);  // monotonic climb
    EXPECT_LE(h.decisions[i].kbps, ceiling);
    previous = h.decisions[i].kbps;
  }
  // The curve front-loads the climb: most of the gap is closed early.
  ASSERT_GT(h.decisions.size(), cut_at + 2);
  EXPECT_GT(h.decisions[cut_at + 2].kbps, 65'000u);
}

TEST(AdaptiveBitrate, FastConvergenceAimsRecoveryLower) {
  harness_t h;
  h.run_clean(4);
  h.loss_window();
  ASSERT_TRUE(h.loss_window());  // 80000 -> 56000, L = 80000
  // Recover partway, then lose again before reaching L.
  h.run_clean(8);
  const auto before_second_cut = h.abr.target_kbps();
  ASSERT_LT(before_second_cut, ceiling);
  ASSERT_GT(before_second_cut, 56'000u);
  h.loss_window();
  ASSERT_TRUE(h.loss_window());

  // The next recovery levels off near (1 + beta) / 2 of the interrupted rate
  // for a while, instead of heading straight back to 80000.
  h.run_clean(6 + 2 * 12);  // stable delay + K
  const auto expected_l = static_cast<std::uint32_t>(before_second_cut * 0.85);
  EXPECT_NEAR(double(h.abr.target_kbps()), double(expected_l), 0.06 * expected_l);
}

TEST(AdaptiveBitrate, ConsecutiveCutsKeepTheEpisodeStartAsTheTarget) {
  harness_t h;
  h.run_clean(4);
  h.loss_window();
  ASSERT_TRUE(h.loss_window());  // 80000 -> 56000
  h.loss_window();  // settling
  h.loss_window();  // starts a fresh confirmation
  ASSERT_TRUE(h.loss_window());  // 56000 -> 39200, no recovery in between
  ASSERT_EQ(h.abr.target_kbps(), 39'200u);

  // Both cuts belong to one episode, so recovery still aims for 80000 instead
  // of a target compounded down by each cut: by K it is back near the ceiling.
  h.run_clean(6 + 2 * 12);
  EXPECT_GT(h.abr.target_kbps(), 74'000u);
}

TEST(AdaptiveBitrate, DelayCutsHoldWhileTheQueueDrains) {
  harness_t h;
  h.run_clean(4);  // baseline 3 ms
  h.rtt_ms = 40;
  std::optional<decision_t> first;
  for (int i = 0; i < 10 && !first; ++i) {
    first = h.clean_window();
  }
  ASSERT_TRUE(first);
  EXPECT_EQ(first->reason, reason_e::delay);
  const auto cuts = h.decisions.size();

  // The round trip time falls after the cut but stays inflated for seconds:
  // the queue is draining, so no further cut.
  for (std::uint32_t rtt : {38u, 35u, 32u, 30u, 27u, 25u, 23u, 21u, 19u}) {
    h.rtt_ms = rtt;
    EXPECT_FALSE(h.clean_window()) << "cut while draining at " << rtt << " ms";
  }
  EXPECT_EQ(h.decisions.size(), cuts);

  // A plateau that stays inflated is a standing queue: cut again after the hysteresis.
  std::optional<decision_t> second;
  int windows = 0;
  while (!second && windows < 10) {
    second = h.clean_window();
    ++windows;
  }
  ASSERT_TRUE(second);
  EXPECT_EQ(second->reason, reason_e::delay);
  EXPECT_EQ(windows, 4);  // 2 s of plateau
}

TEST(AdaptiveBitrate, SteadyInflatedDelayKeepsCutting) {
  harness_t h;
  h.run_clean(4);
  h.rtt_ms = 40;  // a queue that never drains
  h.run_clean(30);
  // Not held by the draining rule: the round trip time never fell.
  EXPECT_GE(h.decisions.size(), 3u);
  for (const auto &d : h.decisions) {
    EXPECT_EQ(d.reason, reason_e::delay);
  }
}

TEST(AdaptiveBitrate, RebuiltEncodersGetFewerLargerSteps) {
  harness_t live;
  harness_t rebuilt;
  rebuilt.live = false;
  for (auto *h : {&live, &rebuilt}) {
    h->run_clean(4);
    h->loss_window();
    ASSERT_TRUE(h->loss_window());
    h->run_clean(80);
    EXPECT_EQ(h->abr.target_kbps(), ceiling);
  }
  EXPECT_LT(rebuilt.decisions.size(), live.decisions.size());
  for (std::size_t i = 2; i < rebuilt.decisions.size(); ++i) {
    const auto step = rebuilt.decisions[i].kbps - rebuilt.decisions[i - 1].kbps;
    EXPECT_TRUE(step >= rebuilt.decisions[i - 1].kbps / 10 || rebuilt.decisions[i].kbps == ceiling);
  }
}

TEST(AdaptiveBitrate, CeilingChangeRestartsAtTheNewCeiling) {
  harness_t h;
  h.run_clean(4);
  h.loss_window();
  ASSERT_TRUE(h.loss_window());
  ASSERT_EQ(h.abr.target_kbps(), 56'000u);

  // The client set 40 Mbps through /bitrate: the encoder is already there.
  h.ceiling_kbps = 40'000;
  EXPECT_FALSE(h.clean_window());
  EXPECT_EQ(h.abr.ceiling_kbps(), 40'000u);
  EXPECT_EQ(h.abr.target_kbps(), 40'000u);
  h.run_clean(40);
  EXPECT_EQ(h.abr.target_kbps(), 40'000u);
}

TEST(AdaptiveBitrate, UnacknowledgedDecisionTimesOut) {
  harness_t h;
  h.run_clean(4);
  h.loss_window();
  // Don't acknowledge the cut, as if the encoder thread were reinitializing.
  h.abr.on_block(fec_block_t::unrecoverable_block());
  h.now += 500ms;
  h.counters.packets_sent += 5'000;
  const auto cut = h.abr.tick(h.now, h.counters, h.ceiling_kbps, h.rtt_ms);
  ASSERT_TRUE(cut);
  // Pending: windows are counted but nothing is decided...
  for (int i = 0; i < 5; ++i) {
    h.now += 500ms;
    h.abr.on_block(fec_block_t::unrecoverable_block());
    EXPECT_FALSE(h.abr.tick(h.now, h.counters, h.ceiling_kbps, h.rtt_ms));
  }
  // ...until 3 s pass, then it carries on.
  h.loss_window();
  EXPECT_TRUE(h.loss_window());
}

TEST(AdaptiveBitrate, WindowSummaryReportsTheEvidence) {
  harness_t h;
  h.run_clean(4);
  h.window([](adaptive_bitrate_t &a) {
    a.on_block(fec_block_t::unrecoverable_block());
    a.on_block(fec_block_t::recovered_block(7, 100));
    a.on_frame_loss_request();
  });
  const auto &w = h.abr.last_window();
  EXPECT_EQ(w.unrecoverable_blocks, 1u);
  EXPECT_EQ(w.recovered_blocks, 1u);
  EXPECT_EQ(w.recovered_packets, 7u);
  EXPECT_EQ(w.frame_loss_requests, 1u);
  EXPECT_EQ(w.packets_sent, 5'000u);
  EXPECT_EQ(w.rtt_ms, 3u);
  EXPECT_EQ(w.baseline_rtt_ms, 3u);
}

namespace {
  struct capped_run_t {
    int loss_cuts = 0;
    double mean_kbps = 0;
    std::uint32_t peak_kbps = 0;
  };

  /// `windows` windows on a path that loses whenever the target exceeds `capacity`.
  capped_run_t run_capped(harness_t &h, std::uint32_t capacity, int windows) {
    capped_run_t r;
    double sum = 0;
    for (int i = 0; i < windows; ++i) {
      const auto d = h.abr.target_kbps() > capacity ? h.loss_window() : h.clean_window();
      if (d && d->reason == reason_e::loss) {
        ++r.loss_cuts;
      }
      sum += h.abr.target_kbps();
      r.peak_kbps = std::max(r.peak_kbps, h.abr.target_kbps());
    }
    r.mean_kbps = sum / windows;
    return r;
  }
}  // namespace

TEST(AdaptiveBitrate, ASingleLossEpisodeRemembersNothing) {
  harness_t h;
  h.run_clean(4);
  h.loss_window();
  ASSERT_TRUE(h.loss_window());
  EXPECT_FALSE(h.abr.remembered_loss_kbps());
  EXPECT_EQ(h.abr.limit_kbps(h.now), ceiling);
}

TEST(AdaptiveBitrate, RepeatedLossAtTheSameRateIsRemembered) {
  // A WAN path that tops out at 42 Mbps under an 80 Mbps ceiling, as measured:
  // without memory recovery returned to the losing rate about every 50 s.
  harness_t h;
  h.run_clean(4);
  run_capped(h, 42'000, 2 * 180);  // learn the path: 3 min
  ASSERT_TRUE(h.abr.remembered_loss_kbps());
  EXPECT_NEAR(double(*h.abr.remembered_loss_kbps()), 44'000.0, 6'000.0);

  // The next 10 min. Without memory the same simulation cuts 29 times.
  const auto r = run_capped(h, 42'000, 2 * 600);
  EXPECT_LE(r.loss_cuts, 6);  // at most one every ~100 s
  EXPECT_GT(r.mean_kbps, 34'000.0);  // still close to what the path carries
  EXPECT_LT(r.peak_kbps, 50'000u);
}

TEST(AdaptiveBitrate, APathThatGetsFasterIsFoundAgain) {
  harness_t h;
  h.run_clean(4);
  run_capped(h, 42'000, 2 * 180);
  ASSERT_TRUE(h.abr.remembered_loss_kbps());
  // The bottleneck goes away: within 6 minutes the ceiling is reached again.
  run_capped(h, 1'000'000, 2 * 360);
  EXPECT_EQ(h.abr.target_kbps(), ceiling);
}

TEST(AdaptiveBitrate, LossWellAboveTheRememberedRateStartsOver) {
  harness_t h;
  h.run_clean(4);
  run_capped(h, 42'000, 2 * 180);
  ASSERT_TRUE(h.abr.remembered_loss_kbps());
  // The path got faster and now loses only at 70 Mbps: one loss there is a new,
  // unconfirmed rate, so the old limit no longer applies.
  run_capped(h, 1'000'000, 2 * 300);
  run_capped(h, 70'000, 2 * 60);
  if (const auto lost_at = h.abr.remembered_loss_kbps()) {
    EXPECT_GT(*lost_at, 60'000u);
  }
}

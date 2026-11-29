/**
 * @file tests/unit/test_video_ltr_recovery.cpp
 * @brief Test src/video_ltr_recovery.h
 */

#include "../tests_common.h"
#include "src/video_ltr_recovery.h"

#include <chrono>
#include <utility>
#include <vector>

namespace {
  using namespace std::chrono_literals;
  namespace ltr = video::ltr;

  /// A 120 fps encoder that marks frames whenever the policy asks.
  struct encoder_t {
    ltr::recovery_t policy;
    ltr::clock::time_point now {ltr::clock::time_point {} + 1h};
    std::uint64_t frame = 0;
    int marks = 0;

    void run(int frames) {
      for (int i = 0; i < frames; ++i) {
        now += std::chrono::microseconds {8333};
        ++frame;
        if (const auto slot = policy.slot_to_mark(now)) {
          policy.marked(*slot, frame, now);
          ++marks;
        }
      }
    }
  };
}  // namespace

TEST(VideoLtrRecovery, MarksEveryMarkIntervalOnceWarmedUp) {
  encoder_t e;
  e.run(120);
  const int warm = e.marks;
  e.run(1200);  // 10 s
  EXPECT_GE(e.marks - warm, 63);
  EXPECT_LE(e.marks - warm, 68);
}

TEST(VideoLtrRecovery, NothingIsTrustedBeforeTheConfirmationDelay) {
  encoder_t e;
  e.run(30);  // 250 ms
  EXPECT_FALSE(e.policy.trusted_before(e.frame, e.now));
}

TEST(VideoLtrRecovery, ALateLossRecoversFromATrustedOlderFrame) {
  encoder_t e;
  e.run(120);
  // Frame 110 is lost; the request arrives 9 frames later (the measured median).
  const std::uint64_t lost = e.frame - 9;
  e.policy.invalidated(lost);
  const auto choice = e.policy.trusted_before(lost, e.now);
  ASSERT_TRUE(choice);
  EXPECT_LT(choice->frame, lost);
  EXPECT_GE(choice->age, ltr::policy::confirm_after);
  EXPECT_LE(choice->age, ltr::policy::confirm_after + 2 * ltr::policy::mark_interval);
}

TEST(VideoLtrRecovery, ALossCoveringASlotDropsIt) {
  encoder_t e;
  e.run(120);
  const auto first = e.policy.trusted_before(e.frame + 1, e.now);
  ASSERT_TRUE(first);
  // The client could not decode the trusted frame itself: it must not be used.
  e.policy.invalidated(first->frame);
  const auto next = e.policy.trusted_before(first->frame, e.now);
  if (next) {
    EXPECT_LT(next->frame, first->frame);
  }
  EXPECT_FALSE(e.policy.trusted_before(e.frame + 1, e.now) && e.policy.trusted_before(e.frame + 1, e.now)->frame >= first->frame);
}

TEST(VideoLtrRecovery, TheNewestTrustedSlotIsNeverOverwritten) {
  encoder_t e;
  for (int i = 0; i < 50; ++i) {
    e.run(13);
    // Whenever something is trusted, a recovery must stay possible after the next mark.
    if (const auto before = e.policy.trusted_before(e.frame + 1, e.now)) {
      e.run(1);
      const auto after = e.policy.trusted_before(e.frame + 1, e.now);
      ASSERT_TRUE(after);
      EXPECT_GE(after->frame, before->frame);
    }
  }
}

TEST(VideoLtrRecovery, AnIdrClearsEverySlot) {
  encoder_t e;
  e.run(120);
  ASSERT_TRUE(e.policy.trusted_before(e.frame + 1, e.now));
  e.policy.reset();
  EXPECT_FALSE(e.policy.trusted_before(e.frame + 1, e.now));
  // Marking restarts right away.
  EXPECT_TRUE(e.policy.slot_to_mark(e.now));
}

TEST(VideoLtrRecovery, BackToBackLossesWithNothingTrustedFallBackToAnIdr) {
  encoder_t e;
  e.run(120);
  e.policy.invalidated(1);
  EXPECT_FALSE(e.policy.trusted_before(e.frame, e.now));
}

TEST(VideoLtrRecovery, AcknowledgedFramesAreTrustedWithoutWaiting) {
  encoder_t e;
  e.run(1);
  ASSERT_EQ(e.marks, 1);
  const auto marked = e.frame;
  e.run(6);  // 50 ms: about one round trip
  EXPECT_FALSE(e.policy.trusted_before(e.frame, e.now));
  e.policy.acknowledged(marked);
  const auto choice = e.policy.trusted_before(e.frame, e.now);
  ASSERT_TRUE(choice);
  EXPECT_EQ(choice->frame, marked);
}

TEST(VideoLtrRecovery, OnceAClientAcknowledgesSilenceIsNoLongerTrust) {
  encoder_t e;
  e.run(1);
  e.policy.acknowledged(e.frame);
  e.run(120);  // later slots are never acknowledged
  const auto choice = e.policy.trusted_before(e.frame + 1, e.now);
  ASSERT_TRUE(choice);
  EXPECT_EQ(choice->frame, 1u);
}

TEST(VideoLtrRecovery, AnAcknowledgingClientKeepsFreshReferences) {
  // Every mark is acknowledged one round trip (45 ms) later.
  encoder_t e;
  std::vector<std::pair<ltr::clock::time_point, std::uint64_t>> pending;
  for (int i = 0; i < 1200; ++i) {
    const int before = e.marks;
    e.run(1);
    if (e.marks != before) {
      pending.emplace_back(e.now + 45ms, e.frame);
    }
    while (!pending.empty() && pending.front().first <= e.now) {
      e.policy.acknowledged(pending.front().second);
      pending.erase(pending.begin());
    }
    if (i > 120) {
      const auto choice = e.policy.trusted_before(e.frame + 1, e.now);
      ASSERT_TRUE(choice);
      EXPECT_LE(choice->age, 45ms + ltr::policy::mark_interval + 10ms);
    }
  }
}

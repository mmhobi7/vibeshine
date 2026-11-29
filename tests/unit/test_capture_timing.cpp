/**
 * @file tests/unit/test_capture_timing.cpp
 * @brief Test src/capture_timing.h
 */

#include "../tests_common.h"
#include "src/capture_timing.h"

#include <chrono>
#include <cstdint>
#include <string>

namespace {
  using namespace std::chrono_literals;
  namespace ct = stream::capture_timing;

  std::uint64_t get_u64_le(const std::uint8_t *p) {
    std::uint64_t v = 0;
    for (int i = 7; i >= 0; --i) {
      v = (v << 8) | p[i];
    }
    return v;
  }

  std::string le_bytes(std::uint64_t v) {
    std::string s(8, '\0');
    ct::put_u64_le(reinterpret_cast<std::uint8_t *>(s.data()), v);
    return s;
  }
}  // namespace

TEST(CaptureTiming, WireConstantsMatchTheClient) {
  // moonlight-common-c ControlStream.c and VideoDepacketizer.c
  EXPECT_EQ(ct::clock_request_type, 0x5510);
  EXPECT_EQ(ct::clock_reply_type, 0x5511);
  EXPECT_EQ(ct::request_bytes, 8u);
  EXPECT_EQ(ct::reply_bytes, 24u);
  EXPECT_EQ(ct::frame_header_bytes(8, false), 8u);
  EXPECT_EQ(ct::frame_header_bytes(8, true), 16u);
}

TEST(CaptureTiming, ReplyEchoesTheProbeAndAddsHostTimes) {
  const std::uint64_t client_sent = 0x0102030405060708ull;
  const auto reply = ct::build_reply(le_bytes(client_sent), 1'000'000, 1'000'250);
  ASSERT_TRUE(reply);
  EXPECT_EQ(get_u64_le(reply->data()), client_sent);
  EXPECT_EQ(get_u64_le(reply->data() + 8), 1'000'000u);
  EXPECT_EQ(get_u64_le(reply->data() + 16), 1'000'250u);
}

TEST(CaptureTiming, MalformedProbesAreIgnored) {
  EXPECT_FALSE(ct::build_reply(std::string(7, '\0'), 10, 20));
  EXPECT_FALSE(ct::build_reply(std::string(9, '\0'), 10, 20));
  // The client rejects these samples too (CaptureClock.h): no receive time, or
  // a send time before the receive time.
  EXPECT_FALSE(ct::build_reply(le_bytes(1), 0, 20));
  EXPECT_FALSE(ct::build_reply(le_bytes(1), 30, 20));
}

TEST(CaptureTiming, RepliesAreRateLimited) {
  const auto t0 = ct::clock::time_point {} + 10s;
  EXPECT_TRUE(ct::reply_allowed(std::nullopt, t0));
  EXPECT_FALSE(ct::reply_allowed(t0, t0 + 499ms));
  EXPECT_TRUE(ct::reply_allowed(t0, t0 + 500ms));
}

TEST(CaptureTiming, FrameTimestampPrefersPresentationTime) {
  const auto presented = ct::clock::time_point {} + 5s;
  const auto processing = presented + 3ms;
  EXPECT_EQ(ct::frame_capture_us(presented, processing), 5'000'000u);
  EXPECT_EQ(ct::frame_capture_us(std::nullopt, processing), 5'003'000u);
  EXPECT_EQ(ct::frame_capture_us(std::nullopt, std::nullopt), 0u);
}

TEST(CaptureTiming, FramesAndRepliesShareOneClock) {
  // A frame stamped now and a reply sent now land within a few ms of each other,
  // which is what lets the client convert frame times with the probe offset.
  const auto frame_us = ct::frame_capture_us(ct::clock::now(), std::nullopt);
  const auto reply_us = ct::host_now_us();
  EXPECT_GE(reply_us, frame_us);
  EXPECT_LT(reply_us - frame_us, 50'000u);
}

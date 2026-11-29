/**
 * @file tests/unit/test_display_handoff_policy.cpp
 * @brief Test src/display_handoff_policy.h
 */

#include "../tests_common.h"
#include "src/display_handoff_policy.h"

namespace {
  using display_handoff::before_virtual_removal;
  using display_handoff::output_t;
  using display_handoff::topology_t;

  const std::vector<output_t> connected {
    {"{physical-m32}", false},
    {"{virtual-client}", true},
  };
}  // namespace

TEST(DisplayHandoffPolicy, RemainingDesktopIsKept) {
  const topology_t remaining {{"{physical-m32}"}};
  EXPECT_EQ(before_virtual_removal(remaining, connected), remaining);
}

TEST(DisplayHandoffPolicy, RemainingVirtualPeerIsKept) {
  // Another client's screen stays active; no physical output is reintroduced.
  const topology_t remaining {{"{virtual-peer}"}};
  EXPECT_EQ(before_virtual_removal(remaining, connected), remaining);
}

TEST(DisplayHandoffPolicy, ExclusiveLayoutHandsOffToPhysicalOutputs) {
  const topology_t expected {{"{physical-m32}"}};
  EXPECT_EQ(before_virtual_removal({}, connected), expected);
  EXPECT_EQ(before_virtual_removal({{}}, connected), expected);
}

TEST(DisplayHandoffPolicy, EveryConnectedPhysicalOutputIsExtended) {
  const std::vector<output_t> outputs {
    {"{left}", false},
    {"{virtual}", true},
    {"", false},
    {"{right}", false},
  };
  const topology_t expected {{"{left}"}, {"{right}"}};
  EXPECT_EQ(before_virtual_removal({}, outputs), expected);
}

TEST(DisplayHandoffPolicy, HeadlessHostHasNothingToHandOff) {
  EXPECT_TRUE(before_virtual_removal({}, {{"{virtual-client}", true}}).empty());
}

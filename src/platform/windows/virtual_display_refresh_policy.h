/**
 * @file src/platform/windows/virtual_display_refresh_policy.h
 * @brief Refresh limits for the active-area timings advertised by Windows virtual displays.
 */
#pragma once

#include "src/framegen_policy.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>

namespace VDISPLAY::policy {
  struct creation_refresh_t {
    std::uint32_t requested_millihz;
    std::uint32_t descriptor_millihz;
  };
  inline std::uint32_t maximum_refresh_millihz(
    std::uint32_t total_height,
    std::optional<std::uint32_t> windows_build
  ) {
    // IddCx rejects modes whose horizontal scan frequency exceeds a limit: 1 MHz
    // before 24H2, 2 MHz from 24H2 (build 26100). Measured on 24H2 with a 2160-line
    // virtual display: 925 Hz is accepted and 930 Hz rejected, so 2 MHz, not
    // unlimited. A rejected rate removes the requested mode altogether, the APPLY
    // verification fails and the exclusive topology is rolled back, which made
    // every VRR session (fixed 1000 Hz request) fall back to a 120 Hz extended
    // display. Our driver uses total_height == active height. Floor the
    // millihertz result so fractional maximum modes never cross the validation
    // limit. Unknown OS versions use the older limit.
    const std::uint64_t scan_limit_millihz = windows_build && *windows_build >= 26100 ? 2'000'000'000ull : 1'000'000'000ull;
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(
      scan_limit_millihz / std::max(total_height, 1u),
      (std::numeric_limits<std::uint32_t>::max)()
    ));
  }

  inline std::uint32_t limit_refresh_millihz(
    std::uint32_t requested,
    std::uint32_t total_height,
    std::optional<std::uint32_t> windows_build
  ) {
    return std::min(requested, maximum_refresh_millihz(total_height, windows_build));
  }

  inline creation_refresh_t resolve_creation_refresh(
    std::uint32_t requested,
    std::uint32_t base,
    int multiplier,
    std::uint32_t total_height,
    std::optional<std::uint32_t> windows_build
  ) {
    requested = std::max(requested, framegen::saturating_refresh_millihz(base, multiplier));
    const auto limited = limit_refresh_millihz(requested, total_height, windows_build);
    // A capped maximum is not necessarily a multiple of the client rate.
    // Advertise that exact rate so APPLY does not fall back to a static mode.
    return {limited, limited != requested || base == 0 ? limited : base};
  }
}  // namespace VDISPLAY::policy

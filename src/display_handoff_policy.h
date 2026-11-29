/**
 * @file src/display_handoff_policy.h
 * @brief Keeps Windows from ever running with no active display when a
 * virtual screen retires.
 *
 * Retiring a virtual screen first applies the topology that should remain and
 * only then removes the screen. That remaining topology is the active desktop
 * minus virtual outputs, plus the screens that stay. An exclusive layout
 * deactivates every physical output, so when its last screen retires nothing
 * remains: the apply is a no-op and the removal leaves Windows with no active
 * display until the helper's asynchronous restore lands seconds later. A game
 * still presenting through that gap can hang the GPU
 * (DXGI_ERROR_DEVICE_HUNG), which happened with Cyberpunk 2077.
 *
 * In that case the desktop is handed to the connected physical outputs in
 * the same topology change that deactivates the screen. The helper's REVERT
 * then restores the exact saved layout as before.
 */
#pragma once

#include <string>
#include <vector>

namespace display_handoff {
  /// A connected output as display enumeration reports it.
  struct output_t {
    std::string device_id;
    bool is_virtual {false};
  };

  using topology_t = std::vector<std::vector<std::string>>;

  /**
   * @brief The topology to apply before a virtual screen is removed.
   * @param remaining The composed topology that should stay active.
   * @param connected Every connected output, active or not.
   * @return `remaining` when it keeps any output active; otherwise every
   *         connected physical output as an extended desktop. Empty only when
   *         no physical output is connected (a headless host).
   */
  inline topology_t before_virtual_removal(const topology_t &remaining, const std::vector<output_t> &connected) {
    for (const auto &group : remaining) {
      if (!group.empty()) {
        return remaining;
      }
    }
    topology_t handoff;
    for (const auto &output : connected) {
      if (output.is_virtual || output.device_id.empty()) {
        continue;
      }
      handoff.push_back({output.device_id});
    }
    return handoff;
  }
}  // namespace display_handoff

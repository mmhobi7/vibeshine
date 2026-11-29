/**
 * @file src/video_ltr_recovery.h
 * @brief Chooses long-term reference frames to recover from instead of IDRs.
 *
 * When the client loses a frame it asks the host to invalidate it and every
 * frame after it. The encoder can then predict from an older reference that
 * is still intact, but only if one is left in its short-term buffer (a few
 * frames). Over a 40 ms round trip at 120 fps the request arrives 5-10+ frames
 * late, every short-term reference is invalid, and recovery costs a full IDR.
 *
 * recovery_t keeps a few long-term reference slots instead. Every 150 ms the
 * encoder marks the current frame into a free slot and flags its packets; a
 * Moonlight client that completes a flagged frame acknowledges it
 * (SS_LTR_FRAME_ACK). An acknowledged slot is trusted. Until a client has sent
 * any acknowledgement, a slot instead becomes
 * trusted once enough time has passed that the client would already have
 * reported its loss: every lost frame produces an invalidation request whose
 * range starts at or before it, and any slot inside such a range is dropped.
 * A loss the short-term buffer can't cover is then repaired by predicting the
 * next frame from the newest trusted slot older than the loss: a P-frame a few
 * times the average size instead of a keyframe. A slot still waiting for
 * confirmation, and the newest trusted slot, are never overwritten. With
 * acknowledgements the reference used is about one round trip to 150 ms older;
 * without them 300-450 ms old.
 *
 * If a trusted slot later turns out not to have reached the client, the
 * client's next request covers it, it is dropped, and recovery falls back to
 * the other slot or an IDR. The policy is single-threaded: the encode loop
 * owns it, and both marking and invalidation requests run there.
 */
#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace video::ltr {
  using clock = std::chrono::steady_clock;

  namespace policy {
    /// Long-term reference slots: one trusted while two are being confirmed.
    inline constexpr std::size_t slots = 3;
    /// How often the current frame is marked into a slot.
    inline constexpr auto mark_interval = std::chrono::milliseconds {150};
    /// Age after which an unreported frame is trusted to have reached the client.
    inline constexpr auto confirm_after = std::chrono::milliseconds {300};
  }  // namespace policy

  /// A trusted long-term reference to recover from.
  struct choice_t {
    std::size_t slot;
    std::uint64_t frame;
    clock::duration age;
  };

  class recovery_t {
  public:
    /// An IDR clears every reference, long-term ones included.
    void reset() {
      slots_ = {};
      last_mark_.reset();
    }

    /**
     * @brief The slot to mark the frame about to be encoded into, if one is due.
     * Uses an empty slot, else the oldest trusted slot other than the newest
     * trusted one. Slots still waiting for confirmation are never overwritten.
     */
    std::optional<std::size_t> slot_to_mark(clock::time_point now) const {
      if (last_mark_ && now - *last_mark_ < policy::mark_interval) {
        return std::nullopt;
      }
      const auto keep = newest_trusted(now, std::nullopt);
      std::optional<std::size_t> pick;
      for (std::size_t i = 0; i < slots_.size(); ++i) {
        const auto &slot = slots_[i];
        if (!slot.frame) {
          return i;
        }
        // Never overwrite the newest trusted slot or one still being confirmed;
        // a slot the client never acknowledged is reused after the delay.
        if ((keep && keep->slot == i) || (!trusted(slot, now) && now - slot.marked_at < policy::confirm_after)) {
          continue;
        }
        if (!pick || slot.marked_at < slots_[*pick].marked_at) {
          pick = i;
        }
      }
      return pick;
    }

    /// The encoder marked `frame` into `slot`.
    void marked(std::size_t slot, std::uint64_t frame, clock::time_point now) {
      if (slot >= slots_.size()) {
        return;
      }
      slots_[slot] = {frame, now};
      last_mark_ = now;
    }

    /// The client received `frame` completely. From now on only acknowledged slots are trusted.
    void acknowledged(std::uint64_t frame) {
      acks_seen_ = true;
      for (auto &slot : slots_) {
        if (slot.frame && *slot.frame == frame) {
          slot.acknowledged = true;
        }
      }
    }

    /// The client could not use frames from `first` on; drop slots holding them.
    void invalidated(std::uint64_t first) {
      for (auto &slot : slots_) {
        if (slot.frame && *slot.frame >= first) {
          slot = {};
        }
      }
    }

    /// The newest trusted slot holding a frame older than `first`.
    std::optional<choice_t> trusted_before(std::uint64_t first, clock::time_point now) const {
      return newest_trusted(now, first);
    }

  private:
    struct slot_t {
      std::optional<std::uint64_t> frame;
      clock::time_point marked_at {};
      bool acknowledged = false;
    };

    bool trusted(const slot_t &slot, clock::time_point now) const {
      return slot.frame && (slot.acknowledged || (!acks_seen_ && now - slot.marked_at >= policy::confirm_after));
    }

    std::optional<choice_t> newest_trusted(clock::time_point now, std::optional<std::uint64_t> before) const {
      std::optional<choice_t> best;
      for (std::size_t i = 0; i < slots_.size(); ++i) {
        const auto &slot = slots_[i];
        if (!trusted(slot, now) || (before && *slot.frame >= *before)) {
          continue;
        }
        if (!best || *slot.frame > best->frame) {
          best = choice_t {i, *slot.frame, now - slot.marked_at};
        }
      }
      return best;
    }

    std::array<slot_t, policy::slots> slots_ {};
    std::optional<clock::time_point> last_mark_;
    bool acks_seen_ = false;
  };
}  // namespace video::ltr

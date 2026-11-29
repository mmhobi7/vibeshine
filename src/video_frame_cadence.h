/**
 * @file src/video_frame_cadence.h
 * @brief Keeps the encoder's per-frame bit budget right when the game renders
 * slower than the stream rate.
 *
 * The host only encodes frames the game presents, so a 120 fps stream of a game
 * running at 60 fps carries 60 frames a second. Encoder rate control, however,
 * sizes each frame as bitrate / stream fps (and NVENC's VBV is one stream-rate
 * frame), so such a stream sends about half its target bitrate and every frame
 * gets half the bits it could have.
 *
 * frame_budget_t tracks the real cadence of encoded frames and scales the
 * bitrate handed to the encoder by stream fps / real fps, so each frame gets
 * target / real fps and the wire rate lands on the target again.
 *
 * - Faster frames are picked up within about 100 ms, because a too-low assumed rate
 *   over-spends (frames sized for the slower cadence arrive faster). The new rate
 *   comes from the last 8 intervals, but only once the one-second average has
 *   moved too, so short bursts between stalls don't swing the budget.
 * - Slower frames are only believed once the one-second average has stayed
 *   low for `slow_confirm`. A single hitch drags that average down for at most
 *   one second (until it leaves the window) while the game is already back at
 *   full speed; believing it would multiply the encoder bitrate just as fast
 *   frames resume. A slower game, or one that stalls regularly, keeps the
 *   average down and is believed. Changes inside the hysteresis band are
 *   ignored, so reconfiguring stays rare. The same
 *   one-second average also settles a stepwise climb that stopped short.
 * - The assumed rate never drops below `min_fps`: sparse content (a paused game,
 *   a static desktop) must not turn single frames into a second's worth of bits.
 */
#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <deque>
#include <optional>

namespace video::cadence {
  using clock = std::chrono::steady_clock;

  namespace policy {
    /// Relative change in frame rate that triggers a new budget.
    inline constexpr double hysteresis = 1.15;
    /// Tighter band for raising the assumed rate from the one-second average.
    inline constexpr double settle_up = 1.08;
    /// Frame intervals used to detect a faster cadence.
    inline constexpr std::size_t fast_intervals = 8;
    /// Window used to detect a slower cadence, and the minimum time between slow-downs.
    inline constexpr auto slow_window = std::chrono::seconds {1};
    /// How long the one-second average must stay low before a slower rate is believed.
    /// Longer than the window, so one hitch leaves it before it can count.
    inline constexpr auto slow_confirm = std::chrono::milliseconds {1200};
    /// A gap this long means the game stopped presenting; the window restarts.
    inline constexpr auto gap_reset = std::chrono::milliseconds {250};
    /// Lowest assumed frame rate for streams faster than this.
    inline constexpr double min_fps = 30.0;
  }  // namespace policy

  class frame_budget_t {
  public:
    /**
     * @param stream_fps The negotiated stream rate the encoder was configured for.
     */
    explicit frame_budget_t(double stream_fps):
        stream_fps_ {std::max(stream_fps, 1.0)},
        min_fps_ {std::min(stream_fps_, policy::min_fps)},
        assumed_fps_ {stream_fps_} {}

    /**
     * @brief Record one freshly encoded (not repeated) frame.
     * @param t When the frame was presented, or encoded if unknown.
     * @return `true` when the assumed frame rate changed and the encoder bitrate should be updated.
     */
    bool observe(clock::time_point t) {
      if (!frames_.empty() && (t < frames_.back() || t - frames_.back() >= policy::gap_reset)) {
        frames_.clear();
        slow_since_.reset();
      }
      if (frames_.empty()) {
        window_start_ = t;
      }
      frames_.push_back(t);
      while (frames_.size() > 1 && t - frames_.front() > policy::slow_window) {
        frames_.pop_front();
      }

      // Faster: the last few intervals set the new rate, once the one-second
      // average confirms the game really sped up. Games that deliver frames in
      // bursts between stalls show short runs well above their true average;
      // following each burst would swing the budget up and back every second.
      if (frames_.size() > policy::fast_intervals) {
        const auto span = t - frames_[frames_.size() - 1 - policy::fast_intervals];
        const double fps = fps_over(policy::fast_intervals, span);
        const double average = fps_over(frames_.size() - 1, t - frames_.front());
        if (fps > assumed_fps_ * policy::hysteresis && average > assumed_fps_ * policy::settle_up) {
          return set_assumed(fps, t);
        }
      }

      // A full window of history and a settled budget: slower frames, and the residue of a
      // stepwise climb (an assumed rate a little below the real one over-spends) both settle
      // on the one-second average.
      if (t - window_start_ >= policy::slow_window && t - changed_at_ >= policy::slow_window && frames_.size() > 1) {
        const double fps = fps_over(frames_.size() - 1, t - frames_.front());
        if (fps > assumed_fps_ * policy::settle_up && assumed_fps_ < stream_fps_) {
          return set_assumed(fps, t);
        }
        if (fps * policy::hysteresis < assumed_fps_ && assumed_fps_ > min_fps_) {
          if (!slow_since_) {
            slow_since_ = t;
          }
          if (t - *slow_since_ >= policy::slow_confirm) {
            return set_assumed(fps, t);
          }
        } else {
          slow_since_.reset();
        }
      }
      return false;
    }

    /// The frame rate the encoder budget currently assumes.
    double assumed_fps() const {
      return assumed_fps_;
    }

    /// The negotiated stream rate.
    double stream_fps() const {
      return stream_fps_;
    }

    /**
     * @brief The bitrate to configure on the encoder for a target wire bitrate.
     * @param target_kbps The bitrate the stream should actually send.
     */
    int encoder_kbps(int target_kbps) const {
      return static_cast<int>(std::lround(target_kbps * (stream_fps_ / assumed_fps_)));
    }

  private:
    static double fps_over(std::size_t intervals, clock::duration span) {
      const double seconds = std::chrono::duration<double>(span).count();
      return seconds > 0 ? double(intervals) / seconds : 0.0;
    }

    bool set_assumed(double fps, clock::time_point t) {
      const double next = std::clamp(std::round(fps), min_fps_, stream_fps_);
      changed_at_ = t;
      slow_since_.reset();
      if (next == assumed_fps_) {
        return false;
      }
      assumed_fps_ = next;
      return true;
    }

    double stream_fps_;
    double min_fps_;
    double assumed_fps_;
    std::deque<clock::time_point> frames_;
    clock::time_point window_start_ {};
    clock::time_point changed_at_ {};
    std::optional<clock::time_point> slow_since_;
  };
}  // namespace video::cadence

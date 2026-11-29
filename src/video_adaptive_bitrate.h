/**
 * @file src/video_adaptive_bitrate.h
 * @brief Host-side adaptive encoder bitrate for ordinary H.264/HEVC/AV1 video.
 *
 * The controller lowers the encoder bitrate when the path to the client degrades
 * and recovers it once the path is clean again. It needs no client support
 * beyond what Moonlight already sends, and never exceeds the bitrate the client
 * asked for (or the host's `max_bitrate`).
 *
 * It combines two upstream Sunshine proposals:
 *
 * - From the loss/FEC controller (SunshineStream/Sunshine#5460): congestion is
 *   detected from validated `SS_FRAME_FEC_STATUS` block reports, IDR and
 *   reference-frame invalidation requests, and failed socket sends. A loss
 *   signal must repeat within a short span before it counts, and recovered
 *   (parity-rebuilt) loss only counts together with a raised round trip time.
 *   The round trip time is judged against this session's own recent minimum,
 *   not an absolute threshold.
 * - From MACCA (SunshineStream/Sunshine#6181): delay alone can lower the bitrate
 *   before the client loses anything, when the round trip time stays inflated
 *   for a hysteresis window (a building queue). Decreases are multiplicative.
 *   Recovery follows a CUBIC curve: fast at first, flattening near the rate held
 *   before the last decrease, then probing above it. With fast convergence, a
 *   decrease that interrupts a recovery aims the next recovery lower; repeated
 *   decreases within one congestion episode keep the rate where it began.
 * - Delay cuts judge the plateau, not the slope: while the round trip time is
 *   still falling after a cut, the queue is draining and no further cut follows.
 * - A path with a hard capacity loses at the same rate every time: CUBIC
 *   flattens at the rate held before the cut, which is the rate that lost, so
 *   every recovery ends in another loss burst (on one WAN path: cuts at 41-44
 *   Mbps every ~50 s). When a loss cut repeats near the previous one's rate,
 *   that rate is remembered. Recovery then holds `memory_margin` of it for
 *   `memory_hold`, after which the limit grows by `memory_growth` per
 *   `memory_growth_period`, so a path that got faster is found again within a
 *   few minutes. A single loss episode remembers nothing.
 *
 * The control thread feeds block reports and loss requests as they arrive and
 * calls tick() from its loop. The controller is not thread-safe: callers
 * serialize access. It holds policy only; the caller forwards a decision to the
 * encoder thread and reports back whether it was applied live or by rebuilding
 * the encoder, which makes later increases coarser and less frequent.
 */
#pragma once

#include "video_fec_status.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string_view>

namespace stream::abr {
  using namespace std::chrono_literals;

  /// Policy constants. Times are on the control loop's steady clock.
  namespace policy {
    /// Signals are aggregated into windows of this length.
    inline constexpr auto window = 500ms;
    /// A loss window must be followed by another within this span to cut.
    inline constexpr auto loss_confirmation_span = 1500ms;
    /// The round trip time must stay inflated this long to cut on delay alone.
    inline constexpr auto delay_hysteresis = 2s;
    /// Windows after a cut still describe the old rate; they are not judged.
    inline constexpr auto settle_after_cut = 1s;
    /// Stream start and client bitrate changes bring keyframes and recovery
    /// requests that say nothing about the path; they are not judged.
    inline constexpr auto settle_after_start = 2s;
    /// The path must be clean this long before recovery starts.
    inline constexpr auto stable_before_recovery = 3s;
    /// Minimum spacing of any two decisions.
    inline constexpr auto decision_interval = 1s;
    /// Minimum spacing of increases for encoders that change bitrate live.
    inline constexpr auto live_increase_interval = 1s;
    /// Minimum spacing of increases for encoders rebuilt to change bitrate.
    inline constexpr auto rebuild_increase_interval = 5s;
    /// CUBIC K: time the curve takes to return to the rate held before the cut.
    inline constexpr auto cubic_recovery = 12s;
    /// An unacknowledged decision is assumed applied after this long.
    inline constexpr auto acknowledgement_timeout = 3s;
    /// Round trip time minimum is taken over this many windows (60 s).
    inline constexpr std::size_t baseline_windows = 120;

    /// Multiplicative cut for confirmed unrecovered loss.
    inline constexpr double loss_beta = 0.7;
    /// Multiplicative cut for recovered loss with raised delay, or delay alone.
    inline constexpr double pressure_beta = 0.85;
    /// Recovered packets per packet sent that count as FEC pressure.
    inline constexpr double fec_pressure_ratio = 0.05;
    /// Recovered packets per packet sent still considered clean.
    inline constexpr double clean_fec_ratio = 0.01;
    /// Inflated round trip time: at least this many ms above the baseline...
    inline constexpr std::uint32_t inflated_rtt_margin_ms = 15;
    /// ...and at least this many times the baseline (as a ratio of 2).
    inline constexpr std::uint32_t inflated_rtt_ratio_x2 = 3;
    /// After a cut, a round trip time this far below the last reference means the
    /// queue is still draining: at least this many ms...
    inline constexpr std::uint32_t draining_rtt_margin_ms = 2;
    /// ...or this fraction of the reference (1/20 = 5%), whichever is larger.
    inline constexpr std::uint32_t draining_rtt_divisor = 20;

    /// Automatic floor: this fraction of the ceiling...
    inline constexpr std::uint32_t auto_floor_divisor = 10;
    /// ...but never below this.
    inline constexpr std::uint32_t auto_floor_min_kbps = 3000;
    /// Smallest increase worth applying live, as a fraction of the ceiling (1/100).
    inline constexpr std::uint32_t live_step_divisor = 100;
    /// Smallest increase worth rebuilding the encoder for, as a fraction of the target (1/10).
    inline constexpr std::uint32_t rebuild_step_divisor = 10;

    /// A loss cut at no more than this multiple of the remembered loss rate repeats it...
    inline constexpr double memory_match = 1.15;
    /// ...and confirms an unconfirmed loss rate if it came within this long.
    inline constexpr auto memory_confirm_within = 180s;
    /// Recovery holds this fraction of a confirmed loss rate...
    inline constexpr double memory_margin = 0.9;
    /// ...for this long after the last loss cut...
    inline constexpr auto memory_hold = 90s;
    /// ...then the limit grows by this fraction...
    inline constexpr double memory_growth = 0.04;
    /// ...per this period.
    inline constexpr auto memory_growth_period = 10s;
  }  // namespace policy

  /// Cumulative counters the control loop samples; other threads only increment them.
  struct counters_t {
    std::uint64_t packets_sent {};  ///< Video packets sent, including parity.
    std::uint64_t send_failures {};  ///< Frames abandoned by a failed socket send.
  };

  enum class reason_e {
    loss,  ///< Confirmed unrecoverable blocks, frame loss requests or send failures.
    fec_pressure,  ///< Heavy parity recovery while the round trip time is inflated.
    delay,  ///< Round trip time inflated for the whole hysteresis window.
    recovery,  ///< Clean path; following the recovery curve.
  };

  inline std::string_view reason_name(reason_e reason) {
    switch (reason) {
      case reason_e::loss:
        return "loss";
      case reason_e::fec_pressure:
        return "FEC pressure";
      case reason_e::delay:
        return "delay";
      case reason_e::recovery:
        return "recovery";
    }
    return "unknown";
  }

  struct decision_t {
    std::uint32_t kbps {};
    reason_e reason {};
  };

  /// What one window contained, kept for logging the decision it produced.
  struct window_summary_t {
    std::uint32_t unrecoverable_blocks {};
    std::uint32_t recovered_blocks {};
    std::uint32_t recovered_packets {};
    std::uint32_t frame_loss_requests {};
    std::uint64_t send_failures {};
    std::uint64_t packets_sent {};
    std::uint32_t rtt_ms {};
    std::uint32_t baseline_rtt_ms {};
  };

  struct adaptive_bitrate_access_t;

  class adaptive_bitrate_t {
  public:
    using clock = std::chrono::steady_clock;
    using time_point = clock::time_point;

    adaptive_bitrate_t() = default;

    /**
     * @param enabled Off keeps a fixed bitrate: tick() never decides anything.
     * @param min_kbps Bitrate floor; 0 picks one from the ceiling.
     */
    adaptive_bitrate_t(bool enabled, std::uint32_t min_kbps):
        enabled_ {enabled},
        configured_floor_kbps_ {min_kbps} {}

    bool enabled() const {
      return enabled_;
    }

    /// One validated, de-duplicated FEC block report.
    void on_block(const pacing::fec_block_t &block) {
      if (!enabled_) {
        return;
      }
      switch (block.kind) {
        case pacing::fec_block_t::kind_e::clean:
          break;
        case pacing::fec_block_t::kind_e::recovered:
          ++window_.recovered_blocks;
          window_.recovered_packets += block.lost;
          break;
        case pacing::fec_block_t::kind_e::unrecoverable:
          ++window_.unrecoverable_blocks;
          break;
      }
    }

    /// An IDR or reference-frame invalidation request: the client lost a frame.
    void on_frame_loss_request() {
      if (enabled_) {
        ++window_.frame_loss_requests;
      }
    }

    /**
     * @brief Advance the controller from the control loop.
     * @param now Current time.
     * @param counters Cumulative send counters.
     * @param ceiling_kbps Bitrate the client currently asks for, after host limits.
     *        A change (e.g. the client's own /bitrate request) restarts at the new ceiling.
     * @param rtt_ms Smoothed control-stream round trip time; 0 when unknown.
     * @return A new encoder target when one is due.
     */
    std::optional<decision_t> tick(time_point now, const counters_t &counters, std::uint32_t ceiling_kbps, std::uint32_t rtt_ms) {
      if (!enabled_ || ceiling_kbps == 0) {
        return std::nullopt;
      }
      if (ceiling_kbps != ceiling_kbps_) {
        restart(now, counters, ceiling_kbps);
        return std::nullopt;
      }
      if (now - window_start_ < policy::window) {
        return std::nullopt;
      }
      const auto summary = close_window(now, counters, rtt_ms);
      last_window_ = summary;

      if (pending_) {
        if (now - pending_->at < policy::acknowledgement_timeout) {
          return std::nullopt;
        }
        // The encoder thread never answered (e.g. it was reinitializing); the
        // target is in its config either way.
        applied(pending_->kbps, applied_live_);
      }
      if (settling_until_ && now < *settling_until_) {
        return std::nullopt;
      }
      settling_until_.reset();
      return decide(now, summary);
    }

    /**
     * @brief The encoder thread applied a decision.
     * @param kbps Bitrate now configured.
     * @param live `true` when the encoder changed in place, `false` when it was rebuilt.
     */
    void applied(std::uint32_t kbps, bool live) {
      if (!enabled_) {
        return;
      }
      applied_live_ = live;
      if (pending_ && pending_->kbps == kbps) {
        pending_.reset();
      }
    }

    std::uint32_t target_kbps() const {
      return target_kbps_;
    }

    std::uint32_t ceiling_kbps() const {
      return ceiling_kbps_;
    }

    std::uint32_t floor_kbps() const {
      return floor_kbps_;
    }

    std::uint32_t baseline_rtt_ms() const {
      return baseline_rtt();
    }

    /**
     * @brief The highest rate recovery may reach now: the ceiling, or less while
     * a confirmed loss rate is remembered.
     */
    std::uint32_t limit_kbps(time_point now) const {
      if (!loss_level_ || !loss_level_->confirmed) {
        return ceiling_kbps_;
      }
      const double past_hold = std::chrono::duration<double>(now - loss_level_->at - policy::memory_hold).count();
      const double periods = std::max(past_hold, 0.0) / std::chrono::duration<double>(policy::memory_growth_period).count();
      const double limit = loss_level_->kbps * policy::memory_margin * std::pow(1.0 + policy::memory_growth, periods);
      if (limit >= ceiling_kbps_) {
        return ceiling_kbps_;
      }
      return std::max(round_kbps(limit), floor_kbps_);
    }

    /// The confirmed loss rate recovery stays under, if any.
    std::optional<std::uint32_t> remembered_loss_kbps() const {
      if (!loss_level_ || !loss_level_->confirmed) {
        return std::nullopt;
      }
      return round_kbps(loss_level_->kbps);
    }

    /// The window that produced the latest tick() result, for logging.
    const window_summary_t &last_window() const {
      return last_window_;
    }

  private:
    friend struct adaptive_bitrate_access_t;

    struct pending_t {
      std::uint32_t kbps;
      time_point at;
    };

    struct window_counts_t {
      std::uint32_t unrecoverable_blocks {};
      std::uint32_t recovered_blocks {};
      std::uint32_t recovered_packets {};
      std::uint32_t frame_loss_requests {};
    };

    static std::uint32_t round_kbps(double kbps) {
      return static_cast<std::uint32_t>(std::max(kbps, 0.0) / 100.0) * 100;
    }

    void restart(time_point now, const counters_t &counters, std::uint32_t ceiling_kbps) {
      ceiling_kbps_ = ceiling_kbps;
      floor_kbps_ = configured_floor_kbps_ ? configured_floor_kbps_ : std::max(policy::auto_floor_min_kbps, ceiling_kbps / policy::auto_floor_divisor);
      floor_kbps_ = std::min(floor_kbps_, ceiling_kbps_);
      // The encoder is already at the ceiling: the session started there or
      // the client just set it.
      target_kbps_ = ceiling_kbps_;
      recovery_target_kbps_ = ceiling_kbps_;
      pending_.reset();
      settling_until_ = now + policy::settle_after_start;
      loss_window_at_.reset();
      inflated_since_.reset();
      clean_since_.reset();
      recovery_.reset();
      last_decision_at_.reset();
      last_increase_at_.reset();
      increased_since_cut_ = false;
      rtt_reference_ms_.reset();
      loss_level_.reset();
      window_ = {};
      window_start_ = now;
      last_counters_ = counters;
    }

    /// A loss cut that starts a congestion episode happened at `kbps`.
    void remember_loss(time_point now, std::uint32_t kbps) {
      const bool repeats = loss_level_ && kbps <= loss_level_->kbps * policy::memory_match &&
                           (loss_level_->confirmed || now - loss_level_->at <= policy::memory_confirm_within);
      if (repeats) {
        loss_level_ = loss_level_t {(loss_level_->kbps + kbps) / 2.0, now, true};
      } else {
        // First loss, or loss well above the remembered rate: the path changed.
        loss_level_ = loss_level_t {double(kbps), now, false};
      }
    }

    window_summary_t close_window(time_point now, const counters_t &counters, std::uint32_t rtt_ms) {
      window_summary_t summary;
      summary.unrecoverable_blocks = window_.unrecoverable_blocks;
      summary.recovered_blocks = window_.recovered_blocks;
      summary.recovered_packets = window_.recovered_packets;
      summary.frame_loss_requests = window_.frame_loss_requests;
      summary.packets_sent = counters.packets_sent - last_counters_.packets_sent;
      summary.send_failures = counters.send_failures - last_counters_.send_failures;
      summary.rtt_ms = rtt_ms;
      if (rtt_ms != 0) {
        rtt_history_.push_back(rtt_ms);
        if (rtt_history_.size() > policy::baseline_windows) {
          rtt_history_.pop_front();
        }
      }
      summary.baseline_rtt_ms = baseline_rtt();
      window_ = {};
      window_start_ = now;
      last_counters_ = counters;
      return summary;
    }

    std::uint32_t baseline_rtt() const {
      if (rtt_history_.empty()) {
        return 0;
      }
      return *std::min_element(rtt_history_.begin(), rtt_history_.end());
    }

    static bool rtt_inflated(const window_summary_t &w) {
      return w.rtt_ms != 0 && w.baseline_rtt_ms != 0 &&
             w.rtt_ms >= w.baseline_rtt_ms + policy::inflated_rtt_margin_ms &&
             std::uint64_t(w.rtt_ms) * 2 >= std::uint64_t(w.baseline_rtt_ms) * policy::inflated_rtt_ratio_x2;
    }

    static double recovered_ratio(const window_summary_t &w) {
      return w.packets_sent == 0 ? 0.0 : double(w.recovered_packets) / double(w.packets_sent);
    }

    std::optional<decision_t> decide(time_point now, const window_summary_t &w) {
      const bool inflated = rtt_inflated(w);
      const bool loss = w.unrecoverable_blocks != 0 || w.frame_loss_requests != 0 || w.send_failures != 0;
      const bool fec_pressure = recovered_ratio(w) >= policy::fec_pressure_ratio && inflated;

      if (inflated) {
        if (!inflated_since_) {
          inflated_since_ = now - policy::window;
        }
        // Still falling since the last cut: that cut is draining the queue.
        // Follow the descent and restart the hysteresis, so a further delay
        // cut needs the round trip time to stop falling while still inflated.
        if (rtt_reference_ms_) {
          const auto margin = std::max(policy::draining_rtt_margin_ms, *rtt_reference_ms_ / policy::draining_rtt_divisor);
          if (w.rtt_ms + margin < *rtt_reference_ms_) {
            rtt_reference_ms_ = w.rtt_ms;
            inflated_since_ = now;
          }
        }
      } else {
        inflated_since_.reset();
      }

      std::optional<reason_e> cut;
      if (loss || fec_pressure) {
        // One bad window can be a decoder hiccup or a single dropped burst;
        // two within the confirmation span are congestion.
        if (loss_window_at_ && now - *loss_window_at_ <= policy::loss_confirmation_span) {
          cut = loss ? reason_e::loss : reason_e::fec_pressure;
          if (loss_window_was_loss_) {
            cut = reason_e::loss;
          }
          loss_window_at_.reset();
        } else {
          loss_window_at_ = now;
          loss_window_was_loss_ = loss;
        }
      } else if (loss_window_at_ && now - *loss_window_at_ > policy::loss_confirmation_span) {
        loss_window_at_.reset();
      }
      if (!cut && inflated_since_ && now - *inflated_since_ >= policy::delay_hysteresis) {
        cut = reason_e::delay;
      }

      const bool clean = !loss && !inflated && recovered_ratio(w) < policy::clean_fec_ratio;
      if (clean) {
        if (!clean_since_) {
          clean_since_ = now - policy::window;
        }
      } else {
        clean_since_.reset();
        recovery_.reset();
      }

      if (cut) {
        return decrease(now, *cut, w.rtt_ms);
      }
      if (clean_since_ && now - *clean_since_ >= policy::stable_before_recovery) {
        return increase(now);
      }
      return std::nullopt;
    }

    bool decision_allowed(time_point now) const {
      return !last_decision_at_ || now - *last_decision_at_ >= policy::decision_interval;
    }

    decision_t emit(time_point now, std::uint32_t kbps, reason_e reason) {
      target_kbps_ = kbps;
      pending_ = pending_t {kbps, now};
      last_decision_at_ = now;
      return {kbps, reason};
    }

    std::optional<decision_t> decrease(time_point now, reason_e reason, std::uint32_t rtt_ms) {
      if (!decision_allowed(now) || target_kbps_ <= floor_kbps_) {
        return std::nullopt;
      }
      const double beta = reason == reason_e::loss ? policy::loss_beta : policy::pressure_beta;
      const auto next = std::max(round_kbps(target_kbps_ * beta), floor_kbps_);
      if (next >= target_kbps_) {
        return std::nullopt;
      }
      // Only the cut that starts an episode says where the path lost; later
      // cuts in the same episode are below it while the queue drains.
      if (reason != reason_e::delay && (increased_since_cut_ || target_kbps_ >= recovery_target_kbps_)) {
        remember_loss(now, target_kbps_);
      }
      if (target_kbps_ >= recovery_target_kbps_) {
        recovery_target_kbps_ = target_kbps_;
      } else if (increased_since_cut_) {
        // Fast convergence: a cut that interrupts a recovery before it reached
        // the previous rate means that rate is not available; aim lower.
        recovery_target_kbps_ = round_kbps(target_kbps_ * (1.0 + beta) / 2.0);
      }
      // Otherwise this cut continues the same congestion episode: keep aiming
      // for the rate held when it began rather than compounding the reduction.
      recovery_target_kbps_ = std::clamp(recovery_target_kbps_, next, ceiling_kbps_);
      increased_since_cut_ = false;
      rtt_reference_ms_ = rtt_ms ? std::optional<std::uint32_t> {rtt_ms} : std::nullopt;
      settling_until_ = now + policy::settle_after_cut;
      inflated_since_.reset();
      clean_since_.reset();
      recovery_.reset();
      return emit(now, next, reason);
    }

    std::optional<decision_t> increase(time_point now) {
      const auto limit = limit_kbps(now);
      if (target_kbps_ >= limit || !decision_allowed(now)) {
        return std::nullopt;
      }
      const auto interval = applied_live_ ? policy::live_increase_interval : policy::rebuild_increase_interval;
      if (last_increase_at_ && now - *last_increase_at_ < interval) {
        return std::nullopt;
      }
      if (!recovery_) {
        // The curve starts where the path became clean, at the current rate.
        recovery_ = recovery_t {now, double(target_kbps_)};
      }
      // B(t) = L + (L - T0) * ((t - K) / K)^3: equals T0 at t = 0, flattens at
      // L when t = K, then probes above L.
      const double t = std::chrono::duration<double>(now - recovery_->start).count();
      const double k = std::chrono::duration<double>(policy::cubic_recovery).count();
      const double l = std::min<double>(recovery_target_kbps_, limit);
      const double t0 = std::min(recovery_->from_kbps, l);
      const double curve = l + (l - t0) * std::pow((t - k) / k, 3);
      auto next = round_kbps(std::clamp(curve, double(target_kbps_), double(limit)));

      const auto min_step = applied_live_ ? std::max<std::uint32_t>(ceiling_kbps_ / policy::live_step_divisor, 100) :
                                            std::max<std::uint32_t>(target_kbps_ / policy::rebuild_step_divisor, 100);
      if (next < limit && next < target_kbps_ + min_step) {
        // Not worth an encoder change yet, but the curve keeps advancing. Near
        // the limit, finish the climb instead of stalling a step short.
        if (limit - target_kbps_ > min_step) {
          return std::nullopt;
        }
        next = limit;
      }
      last_increase_at_ = now;
      increased_since_cut_ = true;
      rtt_reference_ms_.reset();
      return emit(now, next, reason_e::recovery);
    }

    struct recovery_t {
      time_point start;
      double from_kbps;
    };

    struct loss_level_t {
      double kbps;  ///< Rate the path lost at (averaged over repeats).
      time_point at;  ///< When it last lost there.
      bool confirmed;  ///< Lost there at least twice.
    };

    bool enabled_ {false};
    std::uint32_t configured_floor_kbps_ {0};

    std::uint32_t ceiling_kbps_ {0};
    std::uint32_t floor_kbps_ {0};
    std::uint32_t target_kbps_ {0};
    std::uint32_t recovery_target_kbps_ {0};  ///< L: the rate held before the last cut.
    bool applied_live_ {true};  ///< Assume live until the encoder says it rebuilt.

    window_counts_t window_;
    time_point window_start_ {};
    counters_t last_counters_;
    window_summary_t last_window_;
    std::deque<std::uint32_t> rtt_history_;

    std::optional<pending_t> pending_;
    std::optional<time_point> settling_until_;
    std::optional<time_point> loss_window_at_;
    bool loss_window_was_loss_ {false};
    std::optional<time_point> inflated_since_;
    std::optional<time_point> clean_since_;
    std::optional<recovery_t> recovery_;
    std::optional<time_point> last_decision_at_;
    std::optional<time_point> last_increase_at_;
    bool increased_since_cut_ {false};  ///< A recovery step happened since the last cut.
    std::optional<std::uint32_t> rtt_reference_ms_;  ///< Round trip time at the last cut, following its descent.
    std::optional<loss_level_t> loss_level_;  ///< Where the path last lost, for repeated-loss memory.
  };
}  // namespace stream::abr

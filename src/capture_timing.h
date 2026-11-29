/**
 * @file src/capture_timing.h
 * @brief Host side of capture timing v1, which lets a client measure the latency
 * from a frame's presentation on the host display to its own display.
 *
 * Negotiation: the host's RTSP DESCRIBE reply carries `a=x-ss-video.captureTiming:1`;
 * a client that wants timing answers with `x-ml-video.captureTiming=1` in its
 * ANNOUNCE. Once a client sends that, it parses every short (0x01) frame header
 * as 16 bytes, so the host must honour it for the whole session.
 *
 * - Frames: the 8-byte short frame header is followed by 8 more bytes, the host
 *   monotonic time in microseconds (little-endian) at which the frame was
 *   presented on the captured display, or 0 when unknown.
 * - Clock: about once a second the client sends control message 0x5510 with its
 *   own send time (8 bytes). The host answers 0x5511 with 24 bytes: that value,
 *   the host receive time and the host send time, on the same monotonic clock.
 *   The client turns the best of these samples into a clock offset.
 *
 * Wire format and clock rules match Nonary's moonlight-common-c (ControlStream.c,
 * VideoDepacketizer.c) and the Amaterasu host.
 */
#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace stream::capture_timing {
  /// Client to host: clock probe carrying the client send time.
  inline constexpr std::uint16_t clock_request_type = 0x5510;
  /// Host to client: clock probe reply.
  inline constexpr std::uint16_t clock_reply_type = 0x5511;
  /// Bytes the capture timestamp adds to the short frame header.
  inline constexpr std::size_t frame_header_extension_bytes = 8;
  /// Clock probe request payload size.
  inline constexpr std::size_t request_bytes = 8;
  /// Clock probe reply payload size.
  inline constexpr std::size_t reply_bytes = 24;
  /// Replies are rate limited; the client probes once a second.
  inline constexpr auto min_reply_interval = std::chrono::milliseconds {500};

  using clock = std::chrono::steady_clock;

  /// The host clock both the frame timestamps and clock replies use (µs since the
  /// steady clock epoch; the performance counter on Windows).
  inline std::uint64_t host_us(clock::time_point t) {
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(t.time_since_epoch()).count();
    return us > 0 ? std::uint64_t(us) : 0;
  }

  inline std::uint64_t host_now_us() {
    return host_us(clock::now());
  }

  /**
   * @brief The capture time to put in a frame header.
   * @param presented When the frame was presented on the captured display.
   * @param processing_started When the host started processing it (fallback).
   * @return Host microseconds, or 0 when neither is known.
   */
  inline std::uint64_t frame_capture_us(const std::optional<clock::time_point> &presented, const std::optional<clock::time_point> &processing_started) {
    if (presented) {
      return host_us(*presented);
    }
    if (processing_started) {
      return host_us(*processing_started);
    }
    return 0;
  }

  /// Bytes of the frame header on the wire for a session.
  inline constexpr std::size_t frame_header_bytes(std::size_t short_header_bytes, bool enabled) {
    return short_header_bytes + (enabled ? frame_header_extension_bytes : 0);
  }

  inline void put_u64_le(std::uint8_t *out, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) {
      out[i] = std::uint8_t(v >> (8 * i));
    }
  }

  /**
   * @brief Build the reply payload for a clock probe.
   * @param request The probe payload (the client send time).
   * @param host_received_us Host clock when the probe arrived.
   * @param host_sent_us Host clock just before the reply is sent.
   * @return The 24-byte reply payload, or nothing for a malformed probe.
   */
  inline std::optional<std::array<std::uint8_t, reply_bytes>> build_reply(std::string_view request, std::uint64_t host_received_us, std::uint64_t host_sent_us) {
    if (request.size() != request_bytes || !host_received_us || host_sent_us < host_received_us) {
      return std::nullopt;
    }
    std::array<std::uint8_t, reply_bytes> reply {};
    for (std::size_t i = 0; i < request_bytes; ++i) {
      reply[i] = std::uint8_t(request[i]);  // echoed verbatim; the client matches on it
    }
    put_u64_le(reply.data() + 8, host_received_us);
    put_u64_le(reply.data() + 16, host_sent_us);
    return reply;
  }

  /// Whether a reply may be sent now, given the previous reply time.
  inline bool reply_allowed(const std::optional<clock::time_point> &last_reply, clock::time_point now) {
    return !last_reply || now - *last_reply >= min_reply_interval;
  }
}  // namespace stream::capture_timing

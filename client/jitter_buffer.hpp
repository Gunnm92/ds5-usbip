// SPDX-License-Identifier: MIT
// Jitter buffer between the network thread (push) and the audio thread (pull).
// Portable: no OS call. Thread-safe (one mutex, short critical sections).
#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <span>

#include "rtp.hpp"

namespace ds5client {

  struct JitterStats {
    std::uint64_t received = 0;   // packets accepted
    std::uint64_t lost = 0;       // sequence gaps (packets never received)
    std::uint64_t late = 0;       // packets older than the last one played/queued (dropped)
    std::uint64_t underruns = 0;  // pulls that found the buffer empty while playing
    std::uint64_t dropped = 0;    // 1 ms blocks dropped to bring the fill back to target
    std::uint64_t resets = 0;     // new SSRC or big jump: buffer restarted
    unsigned fill_ms = 0;         // current fill, whole milliseconds
    unsigned target_ms = 0;
    unsigned channels = 0;        // channels of the last packet (0 = none yet)
    bool playing = false;         // primed and outputting received audio
    std::array<int, kOutChannels> peak {};  // max |sample| per channel since the last stats() call
  };

  /**
   * @brief Rules:
   * - Starts "priming": pull() outputs silence until fill >= target, then "playing".
   * - push(): new SSRC, or seq jump > 1000 either way → reset (clear, priming).
   *   Duplicate or older seq than the newest queued one → late++, dropped.
   *   Gap of n missing packets (1 <= n <= target_ms) → lost += n, n silent
   *   blocks inserted; bigger gap → lost += n, no insertion.
   *   If fill would exceed target + 40 ms, the oldest block is dropped (dropped++).
   * - pull(out): fills out (interleaved 4 ch, any length multiple of 4 samples)
   *   from the queue, splitting blocks as needed. Empty while playing →
   *   underruns++, silence for the rest, back to priming.
   *   Drift: when, at a block boundary, fill > target + 5 ms for 500 consecutive
   *   pulled blocks, one whole block is dropped (dropped++) and the count restarts.
   * - set_target_ms(): clamped to [5, 200]; takes effect at once (no reset).
   */
  class JitterBuffer {
  public:
    explicit JitterBuffer(unsigned target_ms = 20);
    void set_target_ms(unsigned ms);
    unsigned target_ms() const;
    void push(const RtpPacket &packet);
    void pull(std::span<std::int16_t> out);
    /** @brief Snapshot; resets the peaks. */
    JitterStats stats();
    /**
     * @brief Milliseconds since the last push() call (any packet, even a late
     * one). INT64_MAX / 2 if nothing was ever pushed. Thread-safe.
     */
    std::int64_t ms_since_last_push() const;

  private:
    using Block = std::array<std::int16_t, kFramesPerPacket * kOutChannels>;
    mutable std::mutex mutex_;
    std::deque<Block> queue_;
    std::size_t offset_ = 0;  // samples already consumed from queue_.front()
    unsigned target_ms_;
    bool have_seq_ = false;
    std::uint16_t next_seq_ = 0;
    std::uint32_t ssrc_ = 0;
    unsigned over_count_ = 0;
    JitterStats stats_;
    bool pushed_ = false;
    std::chrono::steady_clock::time_point last_push_{};
  };

}  // namespace ds5client

// SPDX-License-Identifier: MIT
#include "jitter_buffer.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace ds5client {

  namespace {

    constexpr unsigned kMinTargetMs = 5;
    constexpr unsigned kMaxTargetMs = 200;
    constexpr int kMaxSeqJump = 1000;
    constexpr unsigned kDriftMarginMs = 5;
    // Burst room above the target; beyond it the oldest blocks are dropped at once.
    constexpr unsigned kOverflowMarginMs = 15;
    // Fill above target + kDriftMarginMs: one 1 ms block is dropped every kDriftBlocks blocks (up to 50 ms/s),
    // short holes instead of one long cut. A lasting excess is latency no burst explains (29/11: +35 ms).
    constexpr unsigned kDriftBlocks = 20;
    // One block is one packet = 1 ms = 48 frames x 4 channels.
    constexpr std::size_t kSamplesPerMs = kFramesPerPacket * kOutChannels;

    unsigned clamp_target(unsigned ms) { return std::clamp(ms, kMinTargetMs, kMaxTargetMs); }

    // Queued samples not yet pulled. Works on any deque of blocks.
    template <typename Queue>
    std::size_t queued_samples(const Queue &queue, std::size_t offset) {
      return queue.empty() ? 0 : queue.size() * kSamplesPerMs - offset;
    }

    unsigned whole_ms(std::size_t samples) { return static_cast<unsigned>(samples / kSamplesPerMs); }

    // Returned by ms_since_last_push() before the first packet: "very long ago".
    constexpr std::int64_t kNeverPushedMs = INT64_MAX / 2;

  }  // namespace

  JitterBuffer::JitterBuffer(unsigned target_ms) : target_ms_(clamp_target(target_ms)) {}

  void JitterBuffer::set_target_ms(unsigned ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    target_ms_ = clamp_target(ms);
  }

  unsigned JitterBuffer::target_ms() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return target_ms_;
  }

  void JitterBuffer::push(const RtpPacket &packet) {
    std::lock_guard<std::mutex> lock(mutex_);
    pushed_ = true;
    last_push_ = std::chrono::steady_clock::now();
    stats_.channels = packet.channels;

    bool restart = !have_seq_ || packet.ssrc != ssrc_;
    int diff = 0;  // packet.seq relative to next_seq_, signed 16-bit
    if (!restart) {
      diff = static_cast<std::int16_t>(static_cast<std::uint16_t>(packet.seq - next_seq_));
      restart = diff > kMaxSeqJump || diff < -kMaxSeqJump;
    }
    if (restart) {
      if (have_seq_) ++stats_.resets;
      queue_.clear();
      offset_ = 0;
      stats_.playing = false;
      over_count_ = 0;
      ssrc_ = packet.ssrc;
      have_seq_ = true;
      next_seq_ = packet.seq;
      diff = 0;
    }

    if (diff < 0) {  // duplicate or older than the newest queued packet
      ++stats_.late;
      return;
    }
    if (diff > 0) {  // missing packets
      const auto missing = static_cast<unsigned>(diff);
      stats_.lost += missing;
      if (missing <= target_ms_) {
        for (unsigned i = 0; i < missing; ++i) queue_.push_back(Block{});
      }
    }

    queue_.push_back(packet.frames);
    next_seq_ = static_cast<std::uint16_t>(packet.seq + 1);
    ++stats_.received;

    const unsigned limit = target_ms_ + kOverflowMarginMs;
    while (whole_ms(queued_samples(queue_, offset_)) > limit) {
      queue_.pop_front();
      offset_ = 0;
      ++stats_.dropped;
    }
  }

  void JitterBuffer::pull(std::span<std::int16_t> out) {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::size_t target_samples = static_cast<std::size_t>(target_ms_) * kSamplesPerMs;
    if (!stats_.playing && queued_samples(queue_, offset_) >= target_samples) stats_.playing = true;

    std::size_t pos = 0;
    while (pos < out.size()) {
      if (!stats_.playing) break;  // priming: silence for the rest
      if (queue_.empty()) {        // underrun while playing: back to priming
        ++stats_.underruns;
        stats_.playing = false;
        break;
      }

      const Block &front = queue_.front();
      const std::size_t block_size = front.size();
      const std::size_t n = std::min(out.size() - pos, block_size - offset_);
      for (std::size_t i = 0; i < n; ++i) {
        const std::int16_t sample = front[offset_ + i];
        out[pos + i] = sample;
        const int magnitude = sample < 0 ? -static_cast<int>(sample) : static_cast<int>(sample);
        int &peak = stats_.peak[(pos + i) % kOutChannels];
        if (magnitude > peak) peak = magnitude;
      }
      pos += n;
      offset_ += n;

      if (offset_ == block_size) {
        // Block boundary: drift check on the fill that remains.
        queue_.pop_front();
        offset_ = 0;
        if (queue_.size() > target_ms_ + kDriftMarginMs) {
          if (++over_count_ >= kDriftBlocks) {
            over_count_ = 0;
            if (!queue_.empty()) {
              queue_.pop_front();
              ++stats_.dropped;
            }
          }
        } else {
          over_count_ = 0;
        }
      }
    }

    std::fill(out.begin() + static_cast<std::ptrdiff_t>(pos), out.end(), std::int16_t{0});
  }

  JitterStats JitterBuffer::stats() {
    std::lock_guard<std::mutex> lock(mutex_);
    JitterStats snapshot = stats_;
    snapshot.fill_ms = whole_ms(queued_samples(queue_, offset_));
    snapshot.target_ms = target_ms_;
    stats_.peak.fill(0);
    return snapshot;
  }

  std::int64_t JitterBuffer::ms_since_last_push() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!pushed_) return kNeverPushedMs;
    const auto elapsed = std::chrono::steady_clock::now() - last_push_;
    return static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
  }

}  // namespace ds5client

// SPDX-License-Identifier: MIT
#include "mixer.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>

namespace ds5client {

  namespace {

    constexpr std::size_t kChannels = 4;
    constexpr std::size_t kSpeakerChannels = 2;  // channels 1-2; 3-4 are the haptics

    std::int16_t scale_speaker(std::int16_t sample, float volume) {
      const long scaled = std::lrint(static_cast<float>(sample) * volume);
      return static_cast<std::int16_t>(std::clamp(scaled, -32768L, 32767L));
    }

  }  // namespace

  void Mixer::set(const MixSettings &s) {
    haptics_gain_.store(s.haptics_gain, std::memory_order_relaxed);
    speaker_volume_.store(s.speaker_volume, std::memory_order_relaxed);
  }

  MixSettings Mixer::get() const {
    MixSettings s;
    s.haptics_gain = haptics_gain_.load(std::memory_order_relaxed);
    s.speaker_volume = speaker_volume_.load(std::memory_order_relaxed);
    return s;
  }

  void Mixer::apply(std::span<std::int16_t> frames) const {
    const float haptics = haptics_gain_.load(std::memory_order_relaxed);
    const float speaker = speaker_volume_.load(std::memory_order_relaxed);
    for (std::size_t i = 0; i < frames.size(); ++i) {
      const std::size_t channel = i % kChannels;
      if (channel < kSpeakerChannels) {
        if (speaker != 1.0f) frames[i] = scale_speaker(frames[i], speaker);
      } else {
        frames[i] = shape_haptic(frames[i], haptics);
      }
    }
  }

  // Copied from the server (src/usbip/haptics_rtp.cpp): keep both in step.
  std::int16_t shape_haptic(std::int16_t sample, float gain) {
    if (gain == 1.0f) return sample;
    float x = sample / 32768.0f * gain;
    const float a = std::fabs(x);
    if (a > 0.5f) {
      const float y = 0.5f + 0.5f * std::tanh((a - 0.5f) / 0.5f);
      x = x < 0 ? -y : y;
    }
    return static_cast<std::int16_t>(std::lrint(std::clamp(x, -1.0f, 32767.0f / 32768.0f) * 32768.0f));
  }

}  // namespace ds5client

// SPDX-License-Identifier: MIT
// Gain of the haptic channels and volume of the speaker channels, applied to
// the frames just before they go to the sound card. Portable: no OS call.
#pragma once

#include <atomic>
#include <cstdint>
#include <span>

namespace ds5client {

  struct MixSettings {
    float haptics_gain = 1.0f;    // channels 3-4, soft-clipped above half scale
    float speaker_volume = 1.0f;  // channels 1-2, plain scaling; 0 mutes
  };

  /** @brief Gains set from the settings (tray, file) and read by the audio thread. */
  class Mixer {
  public:
    /** @brief Thread-safe. */
    void set(const MixSettings &s);
    /** @brief Thread-safe. */
    MixSettings get() const;
    /**
     * @brief In place on interleaved 4-channel S16 frames (FL FR RL RR):
     * channels 1-2 are multiplied by speaker_volume and clamped; channels 3-4
     * are shaped by haptics_gain (see shape_haptic).
     */
    void apply(std::span<std::int16_t> frames) const;

  private:
    std::atomic<float> haptics_gain_{1.0f};
    std::atomic<float> speaker_volume_{1.0f};
  };

  /**
   * @brief Haptic gain with soft clipping: gain 1 returns the sample unchanged;
   * otherwise the sample is scaled and magnitudes above half scale are bent
   * towards full scale with tanh, so gains above 1 do not hard-clip.
   */
  std::int16_t shape_haptic(std::int16_t sample, float gain);

}  // namespace ds5client

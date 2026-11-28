// SPDX-License-Identifier: MIT
// Finds the controller's ALSA card (Linux).
#pragma once

#include <optional>
#include <string>

namespace ds5client {

  struct AlsaCard {
    int index = -1;    // N of /proc/asound/cardN
    std::string name;  // content of /proc/asound/cardN/id, trimmed
  };

  /**
   * @brief First card whose <proc_root>/cardN/usbid (trimmed) is "054c:0ce6"
   * (DS5Dongle and wired DualSense) or "054c:0df2" (DualSense Edge), N from 0 to 31.
   * @param proc_root "/proc/asound" normally; tests pass a fake tree.
   */
  std::optional<AlsaCard> find_controller_card(const std::string &proc_root = "/proc/asound");

  /**
   * @brief Sets every playback volume control of hw:index to its maximum and
   * unmutes it (alsa-lib loaded with dlopen). @return false if alsa-lib is
   * missing or the mixer cannot be opened.
   */
  bool set_card_volume_max(int index);

}  // namespace ds5client

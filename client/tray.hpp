// SPDX-License-Identifier: MIT
// "ds5-usbip-client tray": StatusNotifierItem icon (Linux, libdbus via dlopen).
#pragma once

#include <string>

namespace ds5client {

  /** @brief Runs until "Quit". @return process exit code (1 if no D-Bus / no tray host). */
  int run_tray(const std::string &status_path, const std::string &settings_path);

}  // namespace ds5client

// SPDX-License-Identifier: MIT
// "ds5-usbip-client install | uninstall | doctor" (Linux, per user, no root).
#pragma once

#include <string>

namespace ds5client {

  struct InstallOptions {
    std::string self_path;      // /proc/self/exe resolved
    bool latency_rule = false;  // also install the WirePlumber 128-frame rule
    bool start = true;          // systemctl --user enable --now
  };
  int run_install(const InstallOptions &options);
  int run_uninstall();
  /** @brief Prints checks (port, controller card, PipeWire, D-Bus tray host, service) and hints. */
  int run_doctor(unsigned port);

  /** @brief Text of the files written by install (also used by tests). */
  std::string service_unit_text(const std::string &exe_path);
  std::string autostart_desktop_text(const std::string &exe_path);
  std::string latency_rule_text();

}  // namespace ds5client

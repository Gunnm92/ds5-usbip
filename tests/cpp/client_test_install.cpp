// SPDX-License-Identifier: MIT
// Checks the texts written by "ds5-usbip-client install" (no files touched).
#include <string>

#include "client_check.hpp"
#include "install.hpp"

void test_install() {
  using namespace ds5client;

  const std::string unit = service_unit_text("/x/ds5");
  CHECK(unit.find("ExecStart=/x/ds5 run") != std::string::npos);
  CHECK(unit.find("WantedBy=default.target") != std::string::npos);

  const std::string desktop = autostart_desktop_text("/x/ds5");
  CHECK(desktop.find("Exec=/x/ds5 tray") != std::string::npos);
  CHECK(desktop.find("Type=Application") != std::string::npos);

  const std::string rule = latency_rule_text();
  CHECK(rule.find("api.alsa.period-size = 128") != std::string::npos);
}

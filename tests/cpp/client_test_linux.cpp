// SPDX-License-Identifier: MIT
// Device finder checks on a fake /proc/asound tree.
#include "client_check.hpp"
#include "device_finder.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;

namespace {

void write_text(const fs::path &file, const std::string &text) {
  fs::create_directories(file.parent_path());
  std::ofstream out(file, std::ios::binary);
  out << text;
}

}  // namespace

void test_linux() {
  char pattern[] = "/tmp/ds5ct-XXXXXX";
  const char *made = mkdtemp(pattern);
  CHECK(made != nullptr);
  if (!made) return;
  const fs::path root = made;

  // card0: a headset; card2: the controller, with trailing newlines as in procfs.
  write_text(root / "asound" / "card0" / "usbid", "046d:0a44\n");
  write_text(root / "asound" / "card0" / "id", "Headset\n");
  write_text(root / "asound" / "card2" / "usbid", "054c:0ce6\n");
  write_text(root / "asound" / "card2" / "id", "Controller\n");

  const auto card = ds5client::find_controller_card((root / "asound").string());
  CHECK(card.has_value());
  if (card) {
    CHECK(card->index == 2);
    CHECK(card->name == "Controller");
  }

  // A DualSense Edge (054c:0df2) is also a controller.
  fs::remove_all(root / "asound" / "card2");
  write_text(root / "asound" / "card3" / "usbid", "054c:0df2\n");
  write_text(root / "asound" / "card3" / "id", "DualSenseEdge\n");
  const auto edge = ds5client::find_controller_card((root / "asound").string());
  CHECK(edge.has_value());
  if (edge) {
    CHECK(edge->index == 3);
    CHECK(edge->name == "DualSenseEdge");
  }

  fs::create_directories(root / "empty");
  CHECK(!ds5client::find_controller_card((root / "empty").string()).has_value());

  std::error_code ec;
  fs::remove_all(root, ec);

  test_install();
}

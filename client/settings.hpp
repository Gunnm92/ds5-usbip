// SPDX-License-Identifier: MIT
// Settings file and status file of the client. Portable: no OS call except
// file I/O through the standard library.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "jitter_buffer.hpp"

namespace ds5client {

  /**
   * @brief "key=value" lines, "#" starts a comment, blanks around key/value
   * trimmed, blank lines ignored, unknown keys and invalid values ignored, a
   * later valid line wins. Keys: latency_ms (5..200), port (1..65535),
   * backend (auto|pipewire|alsa), haptics_gain (0.25..4), speaker_volume
   * (percent 0..100), paused (0|1).
   */
  struct Settings {
    std::optional<unsigned> latency_ms;
    std::optional<unsigned> port;
    std::optional<std::string> backend;
    std::optional<float> haptics_gain;
    std::optional<unsigned> speaker_volume;
    std::optional<bool> paused;
  };
  Settings parse_settings(std::string_view text);
  /** @brief Missing or unreadable file → empty settings. */
  Settings load_settings(const std::string &path);
  /**
   * @brief Rewrites path keeping every line except the one(s) for key, then
   * appends "key=value". Atomic (write "<path>.tmp", rename). Creates the
   * file and its parent directories if needed. @return false on I/O error.
   */
  bool store_setting(const std::string &path, std::string_view key, std::string_view value);

  /** @brief What the daemon publishes every second (read by the tray). */
  struct Status {
    std::string backend;       // "pipewire", "alsa" or "" (none)
    std::string device;        // human-readable target, "" when no controller found
    bool device_found = false;
    bool paused = false;       // paused by the settings
    bool receiving = false;    // a packet arrived in the last 2 s
    unsigned port = 0;
    float haptics_gain = 1.0f;
    unsigned speaker_volume = 100;  // percent
    std::int64_t updated_ms = 0;  // Unix time, ms
    JitterStats jitter;
  };
  /**
   * @brief One-line JSON, keys in this order: backend, device, device_found,
   * paused, receiving, port, haptics_gain (one decimal), speaker_volume,
   * channels, playing, target_ms, fill_ms, received, lost, late, underruns,
   * dropped, resets, peak_db (array of 4, dBFS rounded to 0.1, -120.0 for 0),
   * updated_ms. Strings JSON-escaped.
   */
  std::string status_json(const Status &status);
  /** @brief Parses what status_json() writes (only those keys). nullopt if malformed. */
  std::optional<Status> parse_status_json(std::string_view json);
  /** @brief Atomic write (tmp + rename). @return false on error. */
  bool write_file_atomically(const std::string &path, std::string_view text);

  /** @brief $XDG_CONFIG_HOME/ds5-usbip-client.conf (default ~/.config/...). */
  std::string default_settings_path();
  /** @brief $XDG_RUNTIME_DIR/ds5-usbip-client.json (default /tmp/ds5-usbip-client-<uid>.json). */
  std::string default_status_path();

}  // namespace ds5client

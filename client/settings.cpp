// SPDX-License-Identifier: MIT
#include "settings.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>

#include <unistd.h>

namespace ds5client {

  namespace {

    constexpr unsigned kMinLatencyMs = 5;
    constexpr unsigned kMaxLatencyMs = 200;
    constexpr unsigned kMaxPort = 65535;
    constexpr int kFullScale = 32768;
    constexpr double kMinHapticsGain = 0.25;
    constexpr double kMaxHapticsGain = 4.0;
    constexpr unsigned kMaxSpeakerPercent = 100;

    std::string_view trim(std::string_view s) {
      const std::size_t first = s.find_first_not_of(" \t\r");
      if (first == std::string_view::npos) return {};
      const std::size_t last = s.find_last_not_of(" \t\r");
      return s.substr(first, last - first + 1);
    }

    // The line without its "#" comment, trimmed.
    std::string_view content(std::string_view line) { return trim(line.substr(0, line.find('#'))); }

    // Key of a "key=value" line; empty for blank, comment or other lines.
    std::string_view line_key(std::string_view line) {
      const std::string_view text = content(line);
      const std::size_t eq = text.find('=');
      if (eq == std::string_view::npos) return {};
      return trim(text.substr(0, eq));
    }

    std::optional<unsigned> parse_uint(std::string_view s) {
      if (s.empty() || s.size() > 9) return std::nullopt;
      unsigned value = 0;
      for (const char c : s) {
        if (c < '0' || c > '9') return std::nullopt;
        value = value * 10 + static_cast<unsigned>(c - '0');
      }
      return value;
    }

    // A finite decimal in [min, max] ("1.5"; the C locale is always in use).
    std::optional<double> parse_ranged_double(std::string_view s, double min, double max) {
      const std::string text(s);
      if (text.empty()) return std::nullopt;
      char *end = nullptr;
      const double v = std::strtod(text.c_str(), &end);
      if (end != text.c_str() + text.size() || !std::isfinite(v) || v < min || v > max) return std::nullopt;
      return v;
    }

    // Applies one key=value; invalid values are ignored.
    void apply(Settings &settings, std::string_view key, std::string_view value) {
      if (key == "latency_ms") {
        const auto v = parse_uint(value);
        if (v && *v >= kMinLatencyMs && *v <= kMaxLatencyMs) settings.latency_ms = *v;
      } else if (key == "port") {
        const auto v = parse_uint(value);
        if (v && *v >= 1 && *v <= kMaxPort) settings.port = *v;
      } else if (key == "backend") {
        if (value == "auto" || value == "pipewire" || value == "alsa") settings.backend = std::string(value);
      } else if (key == "haptics_gain") {
        const auto v = parse_ranged_double(value, kMinHapticsGain, kMaxHapticsGain);
        if (v) settings.haptics_gain = static_cast<float>(*v);
      } else if (key == "speaker_volume") {
        const auto v = parse_uint(value);
        if (v && *v <= kMaxSpeakerPercent) settings.speaker_volume = *v;
      } else if (key == "paused") {
        if (value == "0") settings.paused = false;
        if (value == "1") settings.paused = true;
      }
    }

    void append_escaped(std::string &out, std::string_view s) {
      out += '"';
      for (const char ch : s) {
        const auto uc = static_cast<unsigned char>(ch);
        switch (ch) {
          case '"': out += "\\\""; break;
          case '\\': out += "\\\\"; break;
          case '\n': out += "\\n"; break;
          case '\r': out += "\\r"; break;
          case '\t': out += "\\t"; break;
          default:
            if (uc < 0x20) {
              char buf[8];
              std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(uc));
              out += buf;
            } else {
              out += ch;
            }
        }
      }
      out += '"';
    }

    // dBFS of a peak, one decimal; -120.0 for silence.
    std::string format_db(int peak) {
      double db = -120.0;
      if (peak > 0) db = 20.0 * std::log10(static_cast<double>(peak) / kFullScale);
      double rounded = std::round(db * 10.0) / 10.0;
      if (rounded == 0.0) rounded = 0.0;  // no "-0.0"
      char buf[32];
      std::snprintf(buf, sizeof buf, "%.1f", rounded);
      return buf;
    }

    // Peak from dBFS; 0 at -120 dB and below.
    int peak_from_db(double db) {
      if (db <= -120.0) return 0;
      const double peak = std::round(kFullScale * std::pow(10.0, db / 20.0));
      return static_cast<int>(std::clamp(peak, 0.0, static_cast<double>(kFullScale)));
    }

    void append_utf8(std::string &out, unsigned code) {
      if (code < 0x80) {
        out += static_cast<char>(code);
      } else if (code < 0x800) {
        out += static_cast<char>(0xC0 | (code >> 6));
        out += static_cast<char>(0x80 | (code & 0x3F));
      } else {
        out += static_cast<char>(0xE0 | (code >> 12));
        out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (code & 0x3F));
      }
    }

    bool is_json_ws(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

    // Minimal JSON reader: just enough for the flat status object.
    class JsonReader {
    public:
      explicit JsonReader(std::string_view text) : text_(text) {}

      void skip_ws() {
        while (pos_ < text_.size() && is_json_ws(text_[pos_])) ++pos_;
      }

      bool consume(char c) {
        skip_ws();
        if (pos_ < text_.size() && text_[pos_] == c) {
          ++pos_;
          return true;
        }
        return false;
      }

      bool at_end() {
        skip_ws();
        return pos_ == text_.size();
      }

      std::optional<std::string> string() {
        if (!consume('"')) return std::nullopt;
        std::string out;
        while (pos_ < text_.size()) {
          const char c = text_[pos_++];
          if (c == '"') return out;
          if (c == '\\') {
            if (pos_ >= text_.size()) return std::nullopt;
            const char e = text_[pos_++];
            switch (e) {
              case '"': out += '"'; break;
              case '\\': out += '\\'; break;
              case '/': out += '/'; break;
              case 'b': out += '\b'; break;
              case 'f': out += '\f'; break;
              case 'n': out += '\n'; break;
              case 'r': out += '\r'; break;
              case 't': out += '\t'; break;
              case 'u': {
                if (pos_ + 4 > text_.size()) return std::nullopt;
                unsigned code = 0;
                for (int i = 0; i < 4; ++i) {
                  const char h = text_[pos_++];
                  unsigned digit = 0;
                  if (h >= '0' && h <= '9') {
                    digit = static_cast<unsigned>(h - '0');
                  } else if (h >= 'a' && h <= 'f') {
                    digit = static_cast<unsigned>(h - 'a' + 10);
                  } else if (h >= 'A' && h <= 'F') {
                    digit = static_cast<unsigned>(h - 'A' + 10);
                  } else {
                    return std::nullopt;
                  }
                  code = code * 16 + digit;
                }
                append_utf8(out, code);
                break;
              }
              default: return std::nullopt;
            }
          } else if (static_cast<unsigned char>(c) < 0x20) {
            return std::nullopt;
          } else {
            out += c;
          }
        }
        return std::nullopt;  // unterminated
      }

      std::optional<double> number() {
        skip_ws();
        static constexpr std::string_view kChars = "0123456789+-.eE";
        const std::size_t start = pos_;
        while (pos_ < text_.size() && kChars.find(text_[pos_]) != std::string_view::npos) ++pos_;
        if (pos_ == start) return std::nullopt;
        const std::string token(text_.substr(start, pos_ - start));
        char *end = nullptr;
        const double value = std::strtod(token.c_str(), &end);
        if (end != token.c_str() + token.size()) return std::nullopt;
        return value;
      }

      std::optional<bool> boolean() {
        if (literal("true")) return true;
        if (literal("false")) return false;
        return std::nullopt;
      }

      // Skips any JSON value (used for unknown keys).
      bool skip_value(int depth = 0) {
        skip_ws();
        if (depth > 32 || pos_ >= text_.size()) return false;
        const char c = text_[pos_];
        if (c == '"') return string().has_value();
        if (c == '{') {
          ++pos_;
          if (consume('}')) return true;
          do {
            if (!string() || !consume(':') || !skip_value(depth + 1)) return false;
          } while (consume(','));
          return consume('}');
        }
        if (c == '[') {
          ++pos_;
          if (consume(']')) return true;
          do {
            if (!skip_value(depth + 1)) return false;
          } while (consume(','));
          return consume(']');
        }
        if (c == 't' || c == 'f') return boolean().has_value();
        if (c == 'n') return literal("null");
        return number().has_value();
      }

    private:
      bool literal(std::string_view word) {
        skip_ws();
        if (text_.substr(pos_, word.size()) != word) return false;
        pos_ += word.size();
        return true;
      }

      std::string_view text_;
      std::size_t pos_ = 0;
    };

    template <typename T>
    T clamp_unsigned(double v) {
      if (!(v > 0.0)) return 0;
      const auto max = std::numeric_limits<T>::max();
      if (v >= static_cast<double>(max)) return max;
      return static_cast<T>(v);
    }

    bool read_number(JsonReader &reader, double &out) {
      const auto v = reader.number();
      if (!v) return false;
      out = *v;
      return true;
    }

    // Reads the value of one known key into status; false on wrong type.
    bool read_member(JsonReader &reader, std::string_view key, Status &status) {
      if (key == "backend" || key == "device") {
        const auto v = reader.string();
        if (!v) return false;
        (key == "backend" ? status.backend : status.device) = *v;
        return true;
      }
      if (key == "device_found" || key == "playing" || key == "paused" || key == "receiving") {
        const auto v = reader.boolean();
        if (!v) return false;
        if (key == "device_found") {
          status.device_found = *v;
        } else if (key == "paused") {
          status.paused = *v;
        } else if (key == "receiving") {
          status.receiving = *v;
        } else {
          status.jitter.playing = *v;
        }
        return true;
      }
      if (key == "haptics_gain") {
        double v = 0.0;
        if (!read_number(reader, v)) return false;
        status.haptics_gain = static_cast<float>(v);
        return true;
      }
      if (key == "peak_db") {
        if (!reader.consume('[')) return false;
        for (std::size_t i = 0; i < kOutChannels; ++i) {
          double db = 0.0;
          if (i > 0 && !reader.consume(',')) return false;
          if (!read_number(reader, db)) return false;
          status.jitter.peak[i] = peak_from_db(db);
        }
        return reader.consume(']');
      }
      if (key == "updated_ms") {
        double v = 0.0;
        if (!read_number(reader, v)) return false;
        status.updated_ms = static_cast<std::int64_t>(std::clamp(v, -9.0e18, 9.0e18));
        return true;
      }

      double v = 0.0;
      if (key == "port" || key == "speaker_volume" || key == "channels" || key == "target_ms" ||
          key == "fill_ms" || key == "received" || key == "lost" || key == "late" || key == "underruns" ||
          key == "dropped" || key == "resets") {
        if (!read_number(reader, v)) return false;
      } else {
        return reader.skip_value();
      }
      if (key == "port") {
        status.port = clamp_unsigned<unsigned>(v);
      } else if (key == "speaker_volume") {
        status.speaker_volume = clamp_unsigned<unsigned>(v);
      } else if (key == "channels") {
        status.jitter.channels = clamp_unsigned<unsigned>(v);
      } else if (key == "target_ms") {
        status.jitter.target_ms = clamp_unsigned<unsigned>(v);
      } else if (key == "fill_ms") {
        status.jitter.fill_ms = clamp_unsigned<unsigned>(v);
      } else if (key == "received") {
        status.jitter.received = clamp_unsigned<std::uint64_t>(v);
      } else if (key == "lost") {
        status.jitter.lost = clamp_unsigned<std::uint64_t>(v);
      } else if (key == "late") {
        status.jitter.late = clamp_unsigned<std::uint64_t>(v);
      } else if (key == "underruns") {
        status.jitter.underruns = clamp_unsigned<std::uint64_t>(v);
      } else if (key == "dropped") {
        status.jitter.dropped = clamp_unsigned<std::uint64_t>(v);
      } else {  // resets
        status.jitter.resets = clamp_unsigned<std::uint64_t>(v);
      }
      return true;
    }

  }  // namespace

  Settings parse_settings(std::string_view text) {
    Settings settings;
    while (!text.empty()) {
      const std::size_t nl = text.find('\n');
      const std::string_view line = text.substr(0, nl);
      text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
      const std::string_view body = content(line);
      const std::size_t eq = body.find('=');
      if (eq == std::string_view::npos) continue;
      apply(settings, trim(body.substr(0, eq)), trim(body.substr(eq + 1)));
    }
    return settings;
  }

  Settings load_settings(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    std::ostringstream text;
    text << in.rdbuf();
    return parse_settings(text.str());
  }

  bool write_file_atomically(const std::string &path, std::string_view text) {
    const std::string tmp = path + ".tmp";
    {
      std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
      if (!out) return false;
      out.write(text.data(), static_cast<std::streamsize>(text.size()));
      out.close();
      if (!out) {
        std::remove(tmp.c_str());
        return false;
      }
    }
    if (std::rename(tmp.c_str(), path.c_str()) != 0) {
      std::remove(tmp.c_str());
      return false;
    }
    return true;
  }

  bool store_setting(const std::string &path, std::string_view key, std::string_view value) {
    std::error_code ec;
    const std::filesystem::path parent = std::filesystem::path(path).parent_path();
    if (!parent.empty()) {
      std::filesystem::create_directories(parent, ec);
      if (ec) return false;
    }

    std::string text;
    {
      std::ifstream in(path);
      std::string line;
      while (std::getline(in, line)) {
        const std::string_view existing = line_key(line);
        if (!existing.empty() && existing == key) continue;
        text += line;
        text += '\n';
      }
    }
    text += key;
    text += '=';
    text += value;
    text += '\n';
    return write_file_atomically(path, text);
  }

  std::string status_json(const Status &status) {
    const JitterStats &j = status.jitter;
    std::string out = "{\"backend\":";
    append_escaped(out, status.backend);
    out += ",\"device\":";
    append_escaped(out, status.device);
    out += std::string(",\"device_found\":") + (status.device_found ? "true" : "false");
    out += std::string(",\"paused\":") + (status.paused ? "true" : "false");
    out += std::string(",\"receiving\":") + (status.receiving ? "true" : "false");
    out += ",\"port\":" + std::to_string(status.port);
    char gain[32];
    std::snprintf(gain, sizeof gain, "%.1f", static_cast<double>(status.haptics_gain));
    out += std::string(",\"haptics_gain\":") + gain;
    out += ",\"speaker_volume\":" + std::to_string(status.speaker_volume);
    out += ",\"channels\":" + std::to_string(j.channels);
    out += std::string(",\"playing\":") + (j.playing ? "true" : "false");
    out += ",\"target_ms\":" + std::to_string(j.target_ms);
    out += ",\"fill_ms\":" + std::to_string(j.fill_ms);
    out += ",\"received\":" + std::to_string(j.received);
    out += ",\"lost\":" + std::to_string(j.lost);
    out += ",\"late\":" + std::to_string(j.late);
    out += ",\"underruns\":" + std::to_string(j.underruns);
    out += ",\"dropped\":" + std::to_string(j.dropped);
    out += ",\"resets\":" + std::to_string(j.resets);
    out += ",\"peak_db\":[";
    for (std::size_t i = 0; i < kOutChannels; ++i) {
      if (i > 0) out += ',';
      out += format_db(j.peak[i]);
    }
    out += "],\"updated_ms\":" + std::to_string(status.updated_ms);
    out += '}';
    return out;
  }

  std::optional<Status> parse_status_json(std::string_view json) {
    JsonReader reader(json);
    if (!reader.consume('{')) return std::nullopt;
    Status status;
    if (!reader.consume('}')) {
      do {
        const auto key = reader.string();
        if (!key || !reader.consume(':')) return std::nullopt;
        if (!read_member(reader, *key, status)) return std::nullopt;
      } while (reader.consume(','));
      if (!reader.consume('}')) return std::nullopt;
    }
    if (!reader.at_end()) return std::nullopt;
    return status;
  }

  std::string default_settings_path() {
    const char *xdg = std::getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg) return std::string(xdg) + "/ds5-usbip-client.conf";
    const char *home = std::getenv("HOME");
    return std::string(home ? home : "") + "/.config/ds5-usbip-client.conf";
  }

  std::string default_status_path() {
    const char *runtime = std::getenv("XDG_RUNTIME_DIR");
    if (runtime && *runtime) return std::string(runtime) + "/ds5-usbip-client.json";
    return "/tmp/ds5-usbip-client-" + std::to_string(static_cast<unsigned long>(getuid())) + ".json";
  }

}  // namespace ds5client

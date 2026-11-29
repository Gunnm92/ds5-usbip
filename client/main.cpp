// SPDX-License-Identifier: MIT
// ds5-usbip-client: receives the DualSense audio sent by ds5-usbip (SteamBox,
// Sunshine of sunshine-ds) over RTP and plays it on the controller's sound
// card only (DS5Dongle, wired DualSense or DualSense Edge).
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "install.hpp"
#include "jitter_buffer.hpp"
#include "mixer.hpp"
#include "output.hpp"
#include "rtp.hpp"
#include "settings.hpp"
#include "tray.hpp"

namespace {

  using namespace ds5client;

  constexpr const char *kVersion = "0.1.3";
  constexpr unsigned kDefaultPort = 46100;
  // A packet received in the last 2 s means "receiving": otherwise the output pauses.
  constexpr std::int64_t kReceivingMs = 2000;
  // A status file older than this means the client is not running.
  constexpr std::int64_t kFreshMs = 3000;
  constexpr float kMinHapticsGain = 0.25f;
  constexpr float kMaxHapticsGain = 4.0f;
  std::atomic<bool> g_stop {false};

  void on_signal(int) {
    g_stop = true;
  }

  void log_line(std::string_view msg) {
    std::fprintf(stderr, "%.*s\n", static_cast<int>(msg.size()), msg.data());
  }

  void usage() {
    std::printf(
      "ds5-usbip-client %s : haptiques et haut-parleur de la DualSense reçus de SteamBox\n"
      "\n"
      "Usage :\n"
      "  ds5-usbip-client [run] [options]   reçoit le flux RTP et le joue sur la manette\n"
      "  ds5-usbip-client tray              icône de la zone de notification\n"
      "  ds5-usbip-client test [--port N]   envoie un signal de test (vibrations) au client en marche\n"
      "  ds5-usbip-client install [--latency-rule] [--no-start]\n"
      "                                     installe pour l'utilisateur (service + icône)\n"
      "  ds5-usbip-client uninstall         retire l'installation\n"
      "  ds5-usbip-client doctor [--port N] vérifie la configuration\n"
      "\n"
      "Options de run :\n"
      "  --port N          port UDP de réception (défaut 46100)\n"
      "  --latency-ms N    tampon de réception en ms, 5 à 200 (défaut 20)\n"
      "  --backend B       auto | pipewire | alsa (défaut auto)\n"
      "  --haptics-gain X  gain des haptiques, 0,25 à 4 (défaut 1)\n"
      "  --speaker-volume N  volume du haut-parleur de la manette, 0 à 100 %% (défaut 100)\n"
      "  --settings FILE   fichier de réglages, relu chaque seconde (défaut %s)\n"
      "  --status FILE     état JSON écrit chaque seconde (défaut %s)\n",
      kVersion,
      default_settings_path().c_str(),
      default_status_path().c_str()
    );
  }

  bool parse_uint(const char *text, unsigned min, unsigned max, unsigned &out) {
    char *end = nullptr;
    unsigned long v = std::strtoul(text, &end, 10);
    if (!text[0] || *end || v < min || v > max) {
      return false;
    }
    out = static_cast<unsigned>(v);
    return true;
  }

  // Accepts "1.5" and "1,5".
  bool parse_gain(const char *text, float &out) {
    std::string copy(text);
    std::replace(copy.begin(), copy.end(), ',', '.');
    char *end = nullptr;
    const double v = std::strtod(copy.c_str(), &end);
    if (copy.empty() || *end || !(v >= kMinHapticsGain && v <= kMaxHapticsGain)) {
      return false;
    }
    out = static_cast<float>(v);
    return true;
  }

  // "1,5" style, as the tray writes it.
  std::string gain_text(float gain) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%g", static_cast<double>(gain));
    std::string text = buf;
    std::replace(text.begin(), text.end(), '.', ',');
    return text;
  }

  std::int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
  }

  int open_socket(unsigned port) {
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
      return -1;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    int rcvbuf = 256 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);
    timeval tv {0, 200000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(static_cast<std::uint16_t>(port));
    if (bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr) < 0) {
      close(fd);
      return -1;
    }
    return fd;
  }

  int run(int argc, char **argv, int first) {
    std::string settings_path = default_settings_path();
    std::string status_path = default_status_path();
    std::optional<unsigned> cli_port, cli_latency, cli_speaker;
    std::optional<float> cli_haptics;
    std::optional<std::string> cli_backend;
    for (int i = first; i < argc; ++i) {
      std::string a = argv[i];
      auto value = [&]() -> const char * {
        if (i + 1 >= argc) {
          std::fprintf(stderr, "%s : valeur manquante\n", a.c_str());
          std::exit(2);
        }
        return argv[++i];
      };
      unsigned v = 0;
      if (a == "--port") {
        if (!parse_uint(value(), 1, 65535, v)) {
          std::fprintf(stderr, "--port : 1 à 65535\n");
          return 2;
        }
        cli_port = v;
      } else if (a == "--latency-ms") {
        if (!parse_uint(value(), 5, 200, v)) {
          std::fprintf(stderr, "--latency-ms : 5 à 200\n");
          return 2;
        }
        cli_latency = v;
      } else if (a == "--backend") {
        cli_backend = value();
        if (*cli_backend != "auto" && *cli_backend != "pipewire" && *cli_backend != "alsa") {
          std::fprintf(stderr, "--backend : auto, pipewire ou alsa\n");
          return 2;
        }
      } else if (a == "--haptics-gain") {
        float gain = 1.0f;
        if (!parse_gain(value(), gain)) {
          std::fprintf(stderr, "--haptics-gain : 0,25 à 4\n");
          return 2;
        }
        cli_haptics = gain;
      } else if (a == "--speaker-volume") {
        if (!parse_uint(value(), 0, 100, v)) {
          std::fprintf(stderr, "--speaker-volume : 0 à 100\n");
          return 2;
        }
        cli_speaker = v;
      } else if (a == "--settings") {
        settings_path = value();
      } else if (a == "--status") {
        status_path = value();
      } else if (a == "-h" || a == "--help") {
        usage();
        return 0;
      } else {
        std::fprintf(stderr, "option inconnue : %s (voir --help)\n", a.c_str());
        return 2;
      }
    }

    // Command line wins at start; later changes of the file (tray) apply live.
    Settings file = load_settings(settings_path);
    unsigned port = cli_port.value_or(file.port.value_or(kDefaultPort));
    unsigned latency = cli_latency.value_or(file.latency_ms.value_or(20));
    std::string backend = cli_backend.value_or(file.backend.value_or("auto"));
    std::optional<unsigned> last_file_latency = file.latency_ms;
    std::optional<float> last_file_haptics = file.haptics_gain;
    std::optional<unsigned> last_file_speaker = file.speaker_volume;
    std::optional<bool> last_file_paused = file.paused;

    float haptics = cli_haptics.value_or(file.haptics_gain.value_or(1.0f));
    unsigned speaker = cli_speaker.value_or(file.speaker_volume.value_or(100));
    bool paused = file.paused.value_or(false);
    Mixer mixer;
    mixer.set(MixSettings{haptics, static_cast<float>(speaker) / 100.0f});

    JitterBuffer jitter(latency);

    std::unique_ptr<Output> output;
    if (backend == "auto" || backend == "pipewire") {
      output = make_pipewire_output(log_line);
      if (!output && backend == "pipewire") {
        log_line("PipeWire indisponible (bibliothèque ou démon absent)");
        return 1;
      }
    }
    if (!output && (backend == "auto" || backend == "alsa")) {
      output = make_alsa_output(log_line);
    }
    if (!output) {
      log_line("aucune sortie audio : ni PipeWire ni ALSA (libasound.so.2) disponibles");
      return 1;
    }

    int fd = open_socket(port);
    if (fd < 0) {
      std::fprintf(stderr, "port UDP %u : %s\n", port, std::strerror(errno));
      return 1;
    }

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    std::signal(SIGPIPE, SIG_IGN);

    if (!output->start([&jitter, &mixer](std::span<std::int16_t> out) {
          jitter.pull(out);
          mixer.apply(out);
        })) {
      log_line(std::string("échec du démarrage de la sortie ") + output->name());
      close(fd);
      return 1;
    }
    std::fprintf(stderr, "ds5-usbip-client %s : UDP %u, sortie %s, tampon %u ms\n", kVersion, port, output->name(), latency);

    std::thread net([&] {
      std::vector<std::uint8_t> buf(2048);
      while (!g_stop) {
        ssize_t n = recv(fd, buf.data(), buf.size(), 0);
        if (n <= 0) {
          continue;
        }
        if (auto p = parse_rtp(std::span<const std::uint8_t>(buf.data(), static_cast<std::size_t>(n)))) {
          jitter.push(*p);
        }
      }
    });

    bool was_playing = false;
    std::string last_device;
    bool output_active = true;  // last value given to set_active(); the output starts active
    unsigned ticks = 0;
    while (!g_stop) {
      // Every 100 ms: auto-pause. Output paused by the settings, or no packet for 2 s.
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      const bool receiving = jitter.ms_since_last_push() < kReceivingMs;
      const bool active = !paused && receiving;
      if (active != output_active) {
        output->set_active(active);
        if (!active) {
          log_line(paused ? "en pause (réglage)" : "sortie en pause (pas de flux)");
        } else {
          log_line("sortie reprise");
        }
        output_active = active;
      }

      // Every 10th tick (1 s): settings and status.
      if (++ticks < 10) {
        continue;
      }
      ticks = 0;

      Settings s = load_settings(settings_path);
      if (s.latency_ms && s.latency_ms != last_file_latency) {
        jitter.set_target_ms(*s.latency_ms);
        std::fprintf(stderr, "tampon : %u ms\n", jitter.target_ms());
      }
      last_file_latency = s.latency_ms;

      if (s.haptics_gain && s.haptics_gain != last_file_haptics) {
        haptics = *s.haptics_gain;
        mixer.set(MixSettings{haptics, static_cast<float>(speaker) / 100.0f});
        log_line("intensité des haptiques : ×" + gain_text(haptics));
      }
      last_file_haptics = s.haptics_gain;

      if (s.speaker_volume && s.speaker_volume != last_file_speaker) {
        speaker = *s.speaker_volume;
        mixer.set(MixSettings{haptics, static_cast<float>(speaker) / 100.0f});
        log_line("haut-parleur de la manette : " + std::to_string(speaker) + " %");
      }
      last_file_speaker = s.speaker_volume;

      if (s.paused && s.paused != last_file_paused) {
        paused = *s.paused;
      }
      last_file_paused = s.paused;

      Status st;
      st.backend = output->name();
      st.device = output->device();
      st.device_found = !st.device.empty();
      st.paused = paused;
      st.receiving = jitter.ms_since_last_push() < kReceivingMs;
      st.port = port;
      st.haptics_gain = haptics;
      st.speaker_volume = speaker;
      st.updated_ms = now_ms();
      st.jitter = jitter.stats();
      if (st.device != last_device) {
        log_line(st.device.empty() ? "manette absente : en attente" : "manette : " + st.device);
        last_device = st.device;
      }
      if (st.jitter.playing != was_playing) {
        if (st.jitter.playing) {
          std::fprintf(stderr, "flux reçu (%u canaux)\n", st.jitter.channels);
        } else {
          log_line("flux interrompu");
        }
        was_playing = st.jitter.playing;
      }
      write_file_atomically(status_path, status_json(st) + "\n");
    }

    net.join();
    output->stop();
    close(fd);
    std::filesystem::remove(status_path);
    return 0;
  }

  // ---- test signal ---------------------------------------------------------

  // Test pattern, one packet per millisecond (48 frames): what the daemon plays.
  struct TestPhase {
    const char *label;
    unsigned ms;
    bool left;   // channel 3: haptic left (RL)
    bool right;  // channel 4: haptic right (RR)
  };
  constexpr std::array<TestPhase, 5> kTestPhases = {{
    {"vibration gauche (canal 3)", 1000, true, false},
    {"silence", 300, false, false},
    {"vibration droite (canal 4)", 1000, false, true},
    {"silence", 300, false, false},
    {"les deux (canaux 3 et 4)", 1000, true, true},
  }};
  constexpr double kPi = 3.14159265358979323846;
  constexpr double kTestHz = 80.0;
  constexpr double kTestAmplitude = 16000.0;
  constexpr std::size_t kHeaderBytes = 12;
  constexpr std::size_t kPacketBytes = kHeaderBytes + kFramesPerPacket * kOutChannels * 2;

  void put_be16(std::uint8_t *p, std::uint16_t v) {
    p[0] = static_cast<std::uint8_t>(v >> 8);
    p[1] = static_cast<std::uint8_t>(v & 0xFF);
  }

  void put_be32(std::uint8_t *p, std::uint32_t v) {
    put_be16(p, static_cast<std::uint16_t>(v >> 16));
    put_be16(p + 2, static_cast<std::uint16_t>(v & 0xFFFF));
  }

  // One RTP packet: RTP v2, payload type 127, 4 channels, big-endian S16.
  // first_frame is the frame index inside the phase, for a continuous sine.
  void build_test_packet(std::array<std::uint8_t, kPacketBytes> &pkt, std::uint16_t seq, std::uint32_t timestamp,
                         std::uint32_t ssrc, const TestPhase &phase, std::uint64_t first_frame) {
    pkt[0] = 0x80;
    pkt[1] = kPayloadType;
    put_be16(pkt.data() + 2, seq);
    put_be32(pkt.data() + 4, timestamp);
    put_be32(pkt.data() + 8, ssrc);
    std::uint8_t *out = pkt.data() + kHeaderBytes;
    for (unsigned f = 0; f < kFramesPerPacket; ++f) {
      const double t = static_cast<double>(first_frame + f) / kRate;
      const auto value = static_cast<std::int16_t>(
          std::lrint(kTestAmplitude * std::sin(2.0 * kPi * kTestHz * t)));
      const std::uint16_t raw = static_cast<std::uint16_t>(value);
      const std::uint16_t zero = 0;
      // Channels 1-2 (speaker) stay silent.
      put_be16(out + 0, zero);
      put_be16(out + 2, zero);
      put_be16(out + 4, phase.left ? raw : zero);
      put_be16(out + 6, phase.right ? raw : zero);
      out += kOutChannels * 2;
    }
  }

  std::optional<Status> read_status_file(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::nullopt;
    std::ostringstream text;
    text << in.rdbuf();
    return parse_status_json(text.str());
  }

  int run_test(int argc, char **argv) {
    std::optional<unsigned> cli_port;
    for (int i = 2; i < argc; ++i) {
      const std::string a = argv[i];
      if (a == "--port" && i + 1 < argc) {
        unsigned v = 0;
        if (!parse_uint(argv[++i], 1, 65535, v)) {
          std::fprintf(stderr, "--port : 1 à 65535\n");
          return 2;
        }
        cli_port = v;
      } else {
        std::fprintf(stderr, "option inconnue : %s\n", a.c_str());
        return 2;
      }
    }
    const unsigned port = cli_port.value_or(load_settings(default_settings_path()).port.value_or(kDefaultPort));

    // The daemon must be running, not paused, and have written its status recently.
    const auto status = read_status_file(default_status_path());
    if (!status || now_ms() - status->updated_ms > kFreshMs) {
      std::printf("le client ne tourne pas : lancez « systemctl --user start ds5-usbip-client » ou "
                  "« ds5-usbip-client run »\n");
      return 1;
    }
    if (status->paused) {
      std::printf("le client est en pause : reprenez la sortie depuis l'icône de la zone de notification\n");
      return 1;
    }

    const int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
      std::fprintf(stderr, "socket UDP impossible : %s\n", std::strerror(errno));
      return 1;
    }
    sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(static_cast<std::uint16_t>(port));

    std::mt19937 rng {std::random_device {}()};
    const auto ssrc = static_cast<std::uint32_t>(rng());
    auto seq = static_cast<std::uint16_t>(rng());
    auto timestamp = static_cast<std::uint32_t>(rng());

    timespec next {};
    clock_gettime(CLOCK_MONOTONIC, &next);
    std::array<std::uint8_t, kPacketBytes> pkt {};
    for (const TestPhase &phase : kTestPhases) {
      std::printf("%s\n", phase.label);
      std::fflush(stdout);
      for (unsigned ms = 0; ms < phase.ms; ++ms) {
        build_test_packet(pkt, seq, timestamp, ssrc, phase, static_cast<std::uint64_t>(ms) * kFramesPerPacket);
        if (sendto(fd, pkt.data(), pkt.size(), 0, reinterpret_cast<sockaddr *>(&addr), sizeof addr) < 0) {
          std::fprintf(stderr, "envoi impossible vers 127.0.0.1:%u : %s\n", port, std::strerror(errno));
          close(fd);
          return 1;
        }
        ++seq;
        timestamp += kFramesPerPacket;
        // One packet per millisecond, paced on the monotonic clock.
        next.tv_nsec += 1000000;
        if (next.tv_nsec >= 1000000000) {
          next.tv_sec += 1;
          next.tv_nsec -= 1000000000;
        }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, nullptr);
      }
    }
    close(fd);
    std::printf("test terminé\n");
    return 0;
  }

  std::string self_exe() {
    std::error_code ec;
    auto p = std::filesystem::read_symlink("/proc/self/exe", ec);
    return ec ? std::string() : p.string();
  }

}  // namespace

int main(int argc, char **argv) {
  std::string cmd = argc > 1 ? argv[1] : "run";
  if (cmd == "-h" || cmd == "--help" || cmd == "help") {
    usage();
    return 0;
  }
  if (cmd == "--version") {
    std::printf("ds5-usbip-client %s\n", kVersion);
    return 0;
  }
  if (cmd == "tray") {
    return ds5client::run_tray(ds5client::default_status_path(), ds5client::default_settings_path());
  }
  if (cmd == "test") {
    return run_test(argc, argv);
  }
  if (cmd == "install") {
    ds5client::InstallOptions opts;
    opts.self_path = self_exe();
    for (int i = 2; i < argc; ++i) {
      std::string a = argv[i];
      if (a == "--latency-rule") {
        opts.latency_rule = true;
      } else if (a == "--no-start") {
        opts.start = false;
      } else {
        std::fprintf(stderr, "option inconnue : %s\n", a.c_str());
        return 2;
      }
    }
    return ds5client::run_install(opts);
  }
  if (cmd == "uninstall") {
    return ds5client::run_uninstall();
  }
  if (cmd == "doctor") {
    unsigned port = 46100;
    if (argc > 3 && std::string(argv[2]) == "--port" && !parse_uint(argv[3], 1, 65535, port)) {
      std::fprintf(stderr, "--port : 1 à 65535\n");
      return 2;
    }
    return ds5client::run_doctor(port);
  }
  if (cmd == "run") {
    return run(argc, argv, 2);
  }
  // No subcommand: options of run.
  return run(argc, argv, 1);
}

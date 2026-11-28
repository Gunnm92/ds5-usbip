// SPDX-License-Identifier: MIT
#include <alsa/asoundlib.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "device_finder.hpp"
#include "dynlib.hpp"
#include "output.hpp"

namespace ds5client {
namespace {

constexpr unsigned int kRate = 48000;
constexpr unsigned int kChannels = 4;
constexpr snd_pcm_uframes_t kPeriodFrames = 128;
constexpr snd_pcm_uframes_t kBufferFrames = 512;

// alsa-lib PCM entry points, resolved by name (no link dependency).
struct PcmApi {
  int (*open)(snd_pcm_t **, const char *, snd_pcm_stream_t, int) = nullptr;
  int (*close)(snd_pcm_t *) = nullptr;
  int (*hw_params_malloc)(snd_pcm_hw_params_t **) = nullptr;
  void (*hw_params_free)(snd_pcm_hw_params_t *) = nullptr;
  int (*hw_params_any)(snd_pcm_t *, snd_pcm_hw_params_t *) = nullptr;
  int (*hw_params_set_access)(snd_pcm_t *, snd_pcm_hw_params_t *, snd_pcm_access_t) = nullptr;
  int (*hw_params_set_format)(snd_pcm_t *, snd_pcm_hw_params_t *, snd_pcm_format_t) = nullptr;
  int (*hw_params_set_channels)(snd_pcm_t *, snd_pcm_hw_params_t *, unsigned int) = nullptr;
  int (*hw_params_set_rate_near)(snd_pcm_t *, snd_pcm_hw_params_t *, unsigned int *, int *) = nullptr;
  int (*hw_params_set_period_size_near)(snd_pcm_t *, snd_pcm_hw_params_t *, snd_pcm_uframes_t *,
                                        int *) = nullptr;
  int (*hw_params_set_buffer_size_near)(snd_pcm_t *, snd_pcm_hw_params_t *, snd_pcm_uframes_t *) =
      nullptr;
  int (*hw_params)(snd_pcm_t *, snd_pcm_hw_params_t *) = nullptr;
  int (*prepare)(snd_pcm_t *) = nullptr;
  snd_pcm_sframes_t (*writei)(snd_pcm_t *, const void *, snd_pcm_uframes_t) = nullptr;
  int (*recover)(snd_pcm_t *, int, int) = nullptr;
  const char *(*strerror)(int) = nullptr;
};

bool load_pcm_api(const DynLib &lib, PcmApi &api) {
  return lib.get(api.open, "snd_pcm_open") && lib.get(api.close, "snd_pcm_close") &&
         lib.get(api.hw_params_malloc, "snd_pcm_hw_params_malloc") &&
         lib.get(api.hw_params_free, "snd_pcm_hw_params_free") &&
         lib.get(api.hw_params_any, "snd_pcm_hw_params_any") &&
         lib.get(api.hw_params_set_access, "snd_pcm_hw_params_set_access") &&
         lib.get(api.hw_params_set_format, "snd_pcm_hw_params_set_format") &&
         lib.get(api.hw_params_set_channels, "snd_pcm_hw_params_set_channels") &&
         lib.get(api.hw_params_set_rate_near, "snd_pcm_hw_params_set_rate_near") &&
         lib.get(api.hw_params_set_period_size_near, "snd_pcm_hw_params_set_period_size_near") &&
         lib.get(api.hw_params_set_buffer_size_near, "snd_pcm_hw_params_set_buffer_size_near") &&
         lib.get(api.hw_params, "snd_pcm_hw_params") &&
         lib.get(api.prepare, "snd_pcm_prepare") && lib.get(api.writei, "snd_pcm_writei") &&
         lib.get(api.recover, "snd_pcm_recover") && lib.get(api.strerror, "snd_strerror");
}

class AlsaOutput final : public Output {
public:
  AlsaOutput(LogFn log, std::unique_ptr<DynLib> lib, PcmApi api)
      : log_(std::move(log)), lib_(std::move(lib)), api_(api) {}

  ~AlsaOutput() override { stop(); }

  bool start(PullFn pull) override {
    if (thread_.joinable()) return true;
    pull_ = std::move(pull);
    stop_ = false;
    thread_ = std::thread([this] { run(); });
    return true;
  }

  void stop() override {
    stop_ = true;
    if (thread_.joinable()) thread_.join();
  }

  // The thread closes or opens the PCM at its next step (within one period).
  void set_active(bool active) override { active_ = active; }

  const char *name() const override { return "alsa"; }

  std::string device() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return device_;
  }

private:
  void run();
  std::string configure(snd_pcm_t *pcm) const;
  void wait_ms(int ms) const;
  void say(const std::string &message) const;
  void report_once(const std::string &key, const std::string &message);
  void set_device(std::string value);

  LogFn log_;
  std::unique_ptr<DynLib> lib_;
  PcmApi api_;
  PullFn pull_;
  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::atomic<bool> active_{true};
  mutable std::mutex mutex_;
  std::string device_;
  std::set<std::string> reported_;  // only touched by thread_
};

void AlsaOutput::run() {
  std::vector<std::int16_t> frames(kPeriodFrames * kChannels);

  while (!stop_) {
    if (!active_) {
      // Paused: the PCM stays closed. The label still tells the tray that the
      // controller is there; it is re-checked every 200 ms.
      const auto card = find_controller_card();
      set_device(card ? "hw:" + std::to_string(card->index) + " (" + card->name + ")" : std::string());
      wait_ms(200);
      continue;
    }
    const auto card = find_controller_card();
    if (!card) {
      set_device("");
      wait_ms(1000);
      continue;
    }
    const std::string hw = "hw:" + std::to_string(card->index);
    const std::string label = hw + " (" + card->name + ")";
    const std::string card_key = std::to_string(card->index);

    if (!set_card_volume_max(card->index)) {
      report_once("mixer:" + card_key, "ALSA: cannot set the volume of " + hw + " (mixer unavailable)");
    }

    snd_pcm_t *pcm = nullptr;
    const int err = api_.open(&pcm, hw.c_str(), SND_PCM_STREAM_PLAYBACK, 0);
    if (err < 0) {
      std::string message = "ALSA: cannot open " + hw + ": " + api_.strerror(err);
      if (err == -EBUSY) message += " (PipeWire or another program holds the card)";
      report_once("open:" + card_key + ":" + std::to_string(err), message + ", retrying");
      wait_ms(1000);
      continue;
    }

    const std::string config_error = configure(pcm);
    if (!config_error.empty()) {
      api_.close(pcm);
      report_once("config:" + card_key + ":" + config_error,
                  "ALSA: " + hw + " does not accept 48 kHz S16 4 channels: " + config_error +
                      ", retrying");
      wait_ms(1000);
      continue;
    }

    set_device(label);
    say("ALSA: playing on " + label);

    while (!stop_ && active_) {
      pull_(std::span<std::int16_t>(frames));
      const snd_pcm_sframes_t written = api_.writei(pcm, frames.data(), kPeriodFrames);
      if (written >= 0) continue;
      if (written == -EPIPE || written == -ESTRPIPE) {
        // Underrun or suspend: recover silently and keep playing.
        if (api_.recover(pcm, static_cast<int>(written), 1) >= 0) continue;
      }
      say("ALSA: " + label + " lost: " + api_.strerror(static_cast<int>(written)));
      break;
    }

    api_.close(pcm);
    if (!stop_ && !active_) {
      say("ALSA: " + label + " libérée (en pause)");
      continue;  // the paused branch keeps the label up to date
    }
    set_device("");
  }
  set_device("");
}

// Returns an empty string when the PCM is configured, else the failing step.
std::string AlsaOutput::configure(snd_pcm_t *pcm) const {
  snd_pcm_hw_params_t *hw = nullptr;
  if (api_.hw_params_malloc(&hw) < 0) return "hw_params_malloc failed";

  std::string error;
  auto step = [&](const char *what, int result) {
    if (result < 0 && error.empty()) {
      error = std::string(what) + ": " + api_.strerror(result);
    }
  };

  unsigned int rate = kRate;
  int dir = 0;
  snd_pcm_uframes_t period = kPeriodFrames;
  snd_pcm_uframes_t buffer = kBufferFrames;

  step("hw_params_any", api_.hw_params_any(pcm, hw));
  step("access", api_.hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED));
  step("format", api_.hw_params_set_format(pcm, hw, SND_PCM_FORMAT_S16_LE));
  step("channels", api_.hw_params_set_channels(pcm, hw, kChannels));
  step("rate", api_.hw_params_set_rate_near(pcm, hw, &rate, &dir));
  step("period", api_.hw_params_set_period_size_near(pcm, hw, &period, &dir));
  step("buffer", api_.hw_params_set_buffer_size_near(pcm, hw, &buffer));
  step("hw_params", api_.hw_params(pcm, hw));
  api_.hw_params_free(hw);

  if (error.empty() && rate != kRate) {
    error = "rate " + std::to_string(rate) + " Hz granted instead of 48000 Hz";
  }
  if (error.empty()) {
    step("prepare", api_.prepare(pcm));
  }
  return error;
}

void AlsaOutput::wait_ms(int ms) const {
  for (int waited = 0; waited < ms && !stop_; waited += 100) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
}

void AlsaOutput::say(const std::string &message) const {
  if (log_) log_(message);
}

void AlsaOutput::report_once(const std::string &key, const std::string &message) {
  if (reported_.insert(key).second) say(message);
}

void AlsaOutput::set_device(std::string value) {
  std::lock_guard<std::mutex> lock(mutex_);
  device_ = std::move(value);
}

}  // namespace

std::unique_ptr<Output> make_alsa_output(LogFn log) {
  auto lib = std::make_unique<DynLib>("libasound.so.2");
  if (!lib->ok()) return nullptr;
  PcmApi api;
  if (!load_pcm_api(*lib, api)) return nullptr;
  return std::make_unique<AlsaOutput>(std::move(log), std::move(lib), api);
}

}  // namespace ds5client

// SPDX-License-Identifier: MIT
// Audio output to the controller's sound card (DS5Dongle or wired DualSense,
// USB 054c:0ce6 or 054c:0df2 for the Edge). Linux backends: PipeWire (output_pipewire.cpp) and direct
// ALSA (output_alsa.cpp); a Windows backend (WASAPI) can implement the same
// interface later.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace ds5client {

  using LogFn = std::function<void(std::string_view)>;
  /** @brief Fills interleaved 4-channel S16 frames (FL FR RL RR). Called from the audio thread. */
  using PullFn = std::function<void(std::span<std::int16_t>)>;

  class Output {
  public:
    virtual ~Output() = default;
    /**
     * @brief Starts the backend's own thread and returns at once. The thread
     * waits for the controller, plays pull() on it, and when the controller
     * goes away stops and waits again. Never plays on any other device.
     * @return false if the backend cannot run at all (library or daemon missing).
     */
    virtual bool start(PullFn pull) = 0;
    /** @brief Stops and joins the thread. Idempotent. */
    virtual void stop() = 0;
    /**
     * @brief false = pause: stop playing and release the device as much as the
     * backend allows (PipeWire: pw_stream_set_active(stream, false) under the
     * loop lock, the stream stays linked; ALSA: close the PCM). true = resume.
     * Thread-safe, cheap if unchanged. Starts active.
     */
    virtual void set_active(bool active) = 0;
    /** @brief "pipewire" or "alsa". */
    virtual const char *name() const = 0;
    /** @brief Current target, e.g. "hw:2 (DualSense Wireless Controller)"; "" while waiting. Thread-safe. */
    virtual std::string device() const = 0;
  };

  /** @brief nullptr if libpipewire-0.3.so.0 cannot be loaded or no PipeWire daemon answers. */
  std::unique_ptr<Output> make_pipewire_output(LogFn log);
  /** @brief nullptr if libasound.so.2 cannot be loaded. */
  std::unique_ptr<Output> make_alsa_output(LogFn log);

}  // namespace ds5client

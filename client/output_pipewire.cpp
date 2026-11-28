// SPDX-License-Identifier: MIT
#include <pipewire/loop.h>
#include <pipewire/pipewire.h>
#include <pipewire/thread-loop.h>
#include <spa/param/audio/raw.h>
#include <spa/param/audio/raw-utils.h>
#include <spa/pod/builder.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include "device_finder.hpp"
#include "dynlib.hpp"
#include "output.hpp"

// Everything from libpipewire is called through pointers resolved with dlsym:
// no exported pw_* symbol may be referenced directly. Only static inline
// helpers from the headers (pw_core_get_registry, pw_registry_add_listener,
// spa_hook_remove, spa_dict_lookup, spa_format_audio_raw_build, the loop
// timer helpers pw_loop_add_timer / pw_loop_update_timer /
// pw_loop_destroy_source, ...) are used directly, because they only call
// through struct function pointers.

namespace ds5client {
namespace {

constexpr std::uint32_t kChannels = 4;
constexpr std::uint32_t kRate = 48000;
constexpr std::uint32_t kFrameBytes = kChannels * sizeof(std::int16_t);
constexpr std::uint64_t kLatencyFrames = 128;  // node.latency = 128/48000
// pw_buffer::requested exists from PipeWire 0.3.49 on: read it only then.
constexpr std::tuple<unsigned, unsigned, unsigned> kRequestedSince{0, 3, 49};

// PipeWire entry points, resolved by name. Optional: pw_get_library_version.
struct PwApi {
  void (*init)(int *, char ***) = nullptr;
  pw_thread_loop *(*thread_loop_new)(const char *, const spa_dict *) = nullptr;
  pw_loop *(*thread_loop_get_loop)(pw_thread_loop *) = nullptr;
  int (*thread_loop_start)(pw_thread_loop *) = nullptr;
  void (*thread_loop_stop)(pw_thread_loop *) = nullptr;
  void (*thread_loop_lock)(pw_thread_loop *) = nullptr;
  void (*thread_loop_unlock)(pw_thread_loop *) = nullptr;
  void (*thread_loop_destroy)(pw_thread_loop *) = nullptr;
  pw_context *(*context_new)(pw_loop *, pw_properties *, std::size_t) = nullptr;
  pw_core *(*context_connect)(pw_context *, pw_properties *, std::size_t) = nullptr;
  void (*context_destroy)(pw_context *) = nullptr;
  int (*core_disconnect)(pw_core *) = nullptr;
  pw_properties *(*properties_new)(const char *, ...) = nullptr;
  int (*properties_set)(pw_properties *, const char *, const char *) = nullptr;
  pw_stream *(*stream_new)(pw_core *, const char *, pw_properties *) = nullptr;
  void (*stream_add_listener)(pw_stream *, spa_hook *, const pw_stream_events *, void *) = nullptr;
  int (*stream_connect)(pw_stream *, spa_direction, std::uint32_t, pw_stream_flags,
                        const spa_pod **, std::uint32_t) = nullptr;
  int (*stream_disconnect)(pw_stream *) = nullptr;
  void (*stream_destroy)(pw_stream *) = nullptr;
  pw_buffer *(*stream_dequeue_buffer)(pw_stream *) = nullptr;
  int (*stream_queue_buffer)(pw_stream *, pw_buffer *) = nullptr;
  void (*proxy_destroy)(pw_proxy *) = nullptr;
  // Optional: without it, set_active(false) cannot pause the stream.
  int (*stream_set_active)(pw_stream *, bool) = nullptr;
  const char *(*library_version)() = nullptr;
};

bool load_pw_api(const DynLib &lib, PwApi &api) {
  lib.get(api.library_version, "pw_get_library_version");
  lib.get(api.stream_set_active, "pw_stream_set_active");
  return lib.get(api.init, "pw_init") && lib.get(api.thread_loop_new, "pw_thread_loop_new") &&
         lib.get(api.thread_loop_get_loop, "pw_thread_loop_get_loop") &&
         lib.get(api.thread_loop_start, "pw_thread_loop_start") &&
         lib.get(api.thread_loop_stop, "pw_thread_loop_stop") &&
         lib.get(api.thread_loop_lock, "pw_thread_loop_lock") &&
         lib.get(api.thread_loop_unlock, "pw_thread_loop_unlock") &&
         lib.get(api.thread_loop_destroy, "pw_thread_loop_destroy") &&
         lib.get(api.context_new, "pw_context_new") &&
         lib.get(api.context_connect, "pw_context_connect") &&
         lib.get(api.context_destroy, "pw_context_destroy") &&
         lib.get(api.core_disconnect, "pw_core_disconnect") &&
         lib.get(api.properties_new, "pw_properties_new") &&
         lib.get(api.properties_set, "pw_properties_set") &&
         lib.get(api.stream_new, "pw_stream_new") &&
         lib.get(api.stream_add_listener, "pw_stream_add_listener") &&
         lib.get(api.stream_connect, "pw_stream_connect") &&
         lib.get(api.stream_disconnect, "pw_stream_disconnect") &&
         lib.get(api.stream_destroy, "pw_stream_destroy") &&
         lib.get(api.stream_dequeue_buffer, "pw_stream_dequeue_buffer") &&
         lib.get(api.stream_queue_buffer, "pw_stream_queue_buffer") &&
         lib.get(api.proxy_destroy, "pw_proxy_destroy");
}

// True if the runtime library is new enough to fill pw_buffer::requested.
bool has_requested_field(const PwApi &api) {
  if (!api.library_version) return false;
  unsigned major = 0;
  unsigned minor = 0;
  unsigned micro = 0;
  if (std::sscanf(api.library_version(), "%u.%u.%u", &major, &minor, &micro) < 2) return false;
  return std::tuple(major, minor, micro) >= kRequestedSince;
}

bool contains(std::string_view text, std::string_view part) {
  return text.find(part) != std::string_view::npos;
}

// Names under which a DualSense sink shows up in PipeWire.
bool is_controller_name(std::string_view text) {
  return contains(text, "DualSense") || contains(text, "Sony_Interactive_Entertainment") ||
         contains(text, "ds5_dongle_sink");
}

std::string dict_value(const spa_dict *props, const char *key) {
  const char *value = spa_dict_lookup(props, key);
  return value ? value : "";
}

struct SinkInfo {
  std::string node_name;  // shown in logs and device()
  std::string target;     // value of target.object: object.serial, else node.name
  int card = -1;          // ALSA card index when known
};

class PipeWireOutput final : public Output {
public:
  PipeWireOutput(LogFn log, std::unique_ptr<DynLib> lib, PwApi api)
      : lib_(std::move(lib)), api_(api), log_(std::move(log)) {
    registry_events_.version = PW_VERSION_REGISTRY_EVENTS;
    registry_events_.global = &PipeWireOutput::on_global;
    registry_events_.global_remove = &PipeWireOutput::on_global_remove;
    stream_events_.version = PW_VERSION_STREAM_EVENTS;
    stream_events_.state_changed = &PipeWireOutput::on_state;
    stream_events_.process = &PipeWireOutput::on_process;
    has_requested_ = has_requested_field(api_);
  }

  ~PipeWireOutput() override { stop(); }

  // Connects to the daemon once and disconnects; false if no daemon answers.
  bool probe() {
    const bool ok = connect_core();
    release();
    return ok;
  }

  bool start(PullFn pull) override;
  void stop() override;
  void set_active(bool active) override;
  const char *name() const override { return "pipewire"; }

  std::string device() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return device_;
  }

private:
  // Connection objects, created without the loop running.
  bool connect_core();
  // Destroys the context, the thread loop and the core. The loop must be stopped.
  void release();
  // Stream lifecycle. Called with the thread-loop lock held.
  void reconcile();
  bool create_stream(const SinkInfo &sink, std::uint32_t id);
  void destroy_stream();
  // Pauses or resumes the stream if it exists. Called with the lock held.
  void apply_active();

  void handle_global(std::uint32_t id, const char *type, const spa_dict *props);
  void handle_global_remove(std::uint32_t id);

  void say(const std::string &message) const;
  void set_device(std::string value);

  static void on_global(void *data, std::uint32_t id, std::uint32_t permissions, const char *type,
                        std::uint32_t version, const spa_dict *props);
  static void on_global_remove(void *data, std::uint32_t id);
  static void on_state(void *data, pw_stream_state old, pw_stream_state state, const char *error);
  static void on_process(void *data);
  // Periodic reconcile (every second), runs in the loop thread.
  static void on_timer(void *data, std::uint64_t expirations);

  // Declared first so it is destroyed last: the function pointers live in it.
  std::unique_ptr<DynLib> lib_;
  PwApi api_;
  LogFn log_;
  PullFn pull_;
  bool has_requested_ = false;
  bool started_ = false;

  pw_thread_loop *loop_ = nullptr;
  pw_loop *main_loop_ = nullptr;
  pw_context *context_ = nullptr;
  pw_core *core_ = nullptr;
  pw_registry *registry_ = nullptr;
  spa_hook registry_hook_{};
  pw_registry_events registry_events_{};

  // Controller sinks currently in the graph, by node id.
  std::map<std::uint32_t, SinkInfo> controllers_;

  // Periodic timer on the loop: retries a dead stream without a registry event.
  spa_source *timer_ = nullptr;
  std::atomic<bool> active_{true};  // wanted state, see set_active()

  pw_stream *stream_ = nullptr;
  spa_hook stream_hook_{};
  pw_stream_events stream_events_{};
  bool stream_dead_ = false;  // set in state_changed; destroyed by reconcile()
  std::uint32_t stream_target_ = PW_ID_ANY;
  std::string stream_node_;  // node.name of the stream target, for logs and device()

  mutable std::mutex mutex_;
  std::string device_;  // guarded by mutex_
};

bool PipeWireOutput::connect_core() {
  api_.init(nullptr, nullptr);
  loop_ = api_.thread_loop_new("ds5-usbip-pw", nullptr);
  if (!loop_) return false;
  main_loop_ = api_.thread_loop_get_loop(loop_);
  context_ = api_.context_new(main_loop_, nullptr, 0);
  if (!context_) return false;
  core_ = api_.context_connect(context_, nullptr, 0);
  return core_ != nullptr;
}

void PipeWireOutput::release() {
  if (core_) {
    api_.core_disconnect(core_);
    core_ = nullptr;
  }
  if (context_) {
    api_.context_destroy(context_);
    context_ = nullptr;
  }
  if (loop_) {
    api_.thread_loop_destroy(loop_);
    loop_ = nullptr;
  }
  main_loop_ = nullptr;
}

bool PipeWireOutput::start(PullFn pull) {
  if (started_) return true;
  pull_ = std::move(pull);
  if (!loop_ && !connect_core()) {
    release();
    return false;
  }

  // The loop is not running yet, so the registry can be set up without the lock.
  registry_ = pw_core_get_registry(core_, PW_VERSION_REGISTRY, 0);
  if (!registry_) {
    release();
    return false;
  }
  registry_hook_ = spa_hook{};
  pw_registry_add_listener(registry_, &registry_hook_, &registry_events_, this);

  // Added before the loop runs, like the registry above.
  timer_ = pw_loop_add_timer(main_loop_, &PipeWireOutput::on_timer, this);
  if (timer_) {
    timespec period{1, 0};  // not const: the header takes non-const pointers
    pw_loop_update_timer(main_loop_, timer_, &period, &period, false);
  }

  if (api_.thread_loop_start(loop_) < 0) {
    stop();
    return false;
  }
  started_ = true;
  say(std::string("PipeWire: connected") +
      (has_requested_ ? "" : " (old library: fixed 128-frame callbacks)"));
  return true;
}

void PipeWireOutput::stop() {
  if (!loop_) return;
  if (started_) api_.thread_loop_lock(loop_);
  if (timer_) {
    pw_loop_destroy_source(main_loop_, timer_);
    timer_ = nullptr;
  }
  destroy_stream();
  if (registry_) {
    spa_hook_remove(&registry_hook_);
    api_.proxy_destroy(reinterpret_cast<pw_proxy *>(registry_));
    registry_ = nullptr;
  }
  if (started_) {
    api_.thread_loop_unlock(loop_);
    api_.thread_loop_stop(loop_);  // joins the loop thread: must not hold the lock
    started_ = false;
  }
  release();
  controllers_.clear();
}

void PipeWireOutput::set_active(bool active) {
  // Unchanged: nothing to do. The loop thread reads active_ when it creates a stream.
  if (active_.exchange(active) == active) return;
  if (!started_) return;
  api_.thread_loop_lock(loop_);
  apply_active();
  api_.thread_loop_unlock(loop_);
}

void PipeWireOutput::apply_active() {
  if (!stream_ || !api_.stream_set_active) return;
  api_.stream_set_active(stream_, active_.load());
}

void PipeWireOutput::handle_global(std::uint32_t id, const char *type, const spa_dict *props) {
  if (!props || !type || std::strcmp(type, "PipeWire:Interface:Node") != 0) return;
  const char *media_class = spa_dict_lookup(props, "media.class");
  if (!media_class || std::strcmp(media_class, "Audio/Sink") != 0) return;

  const std::string node_name = dict_value(props, "node.name");
  const std::string description = dict_value(props, "node.description");
  const std::string path = dict_value(props, "object.path");
  const std::optional<AlsaCard> card = find_controller_card();

  const bool by_name = is_controller_name(node_name) || is_controller_name(description) ||
                       is_controller_name(path);
  const bool by_card =
      card && (std::string_view(path).starts_with("alsa:pcm:" + std::to_string(card->index) + ":") ||
               std::string_view(path).starts_with("alsa:acp:" + std::to_string(card->index) + ":"));
  if (!by_name && !by_card) return;

  SinkInfo sink;
  sink.node_name = node_name.empty() ? std::to_string(id) : node_name;
  const std::string serial = dict_value(props, "object.serial");  // absent on old PipeWire
  sink.target = !serial.empty() ? serial : node_name;
  if (sink.target.empty()) sink.target = std::to_string(id);
  sink.card = card ? card->index : -1;

  controllers_[id] = sink;
  say("PipeWire: controller sink " + sink.node_name + " (id " + std::to_string(id) + ")");
  reconcile();
}

void PipeWireOutput::handle_global_remove(std::uint32_t id) {
  controllers_.erase(id);
  if (stream_ && id == stream_target_) {
    say("PipeWire: controller sink removed");
    destroy_stream();
  }
  reconcile();
}

void PipeWireOutput::reconcile() {
  if (stream_ && stream_dead_) {
    say("PipeWire: stream stopped, reconnecting");
    destroy_stream();
  }
  if (stream_ || controllers_.empty()) return;
  const auto first = controllers_.begin();
  create_stream(first->second, first->first);
}

bool PipeWireOutput::create_stream(const SinkInfo &sink, std::uint32_t id) {
  // Format: S16 native endian, 48 kHz, FL FR RL RR. Built first: nothing to undo on failure.
  std::array<std::uint8_t, 1024> pod_buffer{};
  spa_pod_builder builder =
      SPA_POD_BUILDER_INIT(pod_buffer.data(), static_cast<std::uint32_t>(pod_buffer.size()));
  spa_audio_info_raw info{};
  info.format = SPA_AUDIO_FORMAT_S16;
  info.rate = kRate;
  info.channels = kChannels;
  info.position[0] = SPA_AUDIO_CHANNEL_FL;
  info.position[1] = SPA_AUDIO_CHANNEL_FR;
  info.position[2] = SPA_AUDIO_CHANNEL_RL;
  info.position[3] = SPA_AUDIO_CHANNEL_RR;
  const spa_pod *params[1] = {spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info)};
  if (!params[0]) {
    say("PipeWire: cannot build the audio format");
    return false;
  }

  if (sink.card >= 0) set_card_volume_max(sink.card);

  pw_properties *props = api_.properties_new(nullptr);
  if (!props) return false;
  api_.properties_set(props, "media.type", "Audio");
  api_.properties_set(props, "media.category", "Playback");
  api_.properties_set(props, "media.role", "Game");
  api_.properties_set(props, "node.name", "ds5_usbip_haptics");
  api_.properties_set(props, "node.description", "DualSense haptiques (ds5-usbip)");
  api_.properties_set(props, "node.latency", "128/48000");
  api_.properties_set(props, "node.dont-reconnect", "true");
  api_.properties_set(props, "node.dont-fallback", "true");
  api_.properties_set(props, "stream.dont-remix", "true");
  api_.properties_set(props, "target.object", sink.target.c_str());
  api_.properties_set(props, "node.target", std::to_string(id).c_str());

  stream_ = api_.stream_new(core_, "ds5-usbip-client", props);  // consumes props
  if (!stream_) {
    say("PipeWire: cannot create the stream");
    return false;
  }
  stream_dead_ = false;
  stream_target_ = id;
  stream_node_ = sink.node_name;
  stream_hook_ = spa_hook{};
  api_.stream_add_listener(stream_, &stream_hook_, &stream_events_, this);

  const auto flags = static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT |
                                                  PW_STREAM_FLAG_MAP_BUFFERS |
                                                  PW_STREAM_FLAG_RT_PROCESS);
  if (api_.stream_connect(stream_, PW_DIRECTION_OUTPUT, PW_ID_ANY, flags, params, 1) < 0) {
    say("PipeWire: cannot connect the stream to " + sink.node_name);
    destroy_stream();
    return false;
  }
  // A stream created while paused starts paused.
  if (!active_.load()) apply_active();
  say("PipeWire: connecting to " + sink.node_name);
  return true;
}

void PipeWireOutput::destroy_stream() {
  set_device("");
  if (!stream_) return;
  pw_stream *old = stream_;
  // Cleared first: callbacks that run during teardown see no stream and do nothing.
  stream_ = nullptr;
  stream_dead_ = false;
  stream_target_ = PW_ID_ANY;
  stream_node_.clear();
  api_.stream_disconnect(old);
  api_.stream_destroy(old);
}

void PipeWireOutput::say(const std::string &message) const {
  if (log_) log_(message);
}

void PipeWireOutput::set_device(std::string value) {
  std::lock_guard<std::mutex> lock(mutex_);
  device_ = std::move(value);
}

void PipeWireOutput::on_timer(void *data, std::uint64_t) {
  static_cast<PipeWireOutput *>(data)->reconcile();
}

void PipeWireOutput::on_global(void *data, std::uint32_t id, std::uint32_t, const char *type,
                               std::uint32_t, const spa_dict *props) {
  static_cast<PipeWireOutput *>(data)->handle_global(id, type, props);
}

void PipeWireOutput::on_global_remove(void *data, std::uint32_t id) {
  static_cast<PipeWireOutput *>(data)->handle_global_remove(id);
}

void PipeWireOutput::on_state(void *data, pw_stream_state, pw_stream_state state,
                              const char *error) {
  auto *self = static_cast<PipeWireOutput *>(data);
  if (!self->stream_) return;
  // PAUSED means linked to the sink but not running (also our own pause): the device is there.
  if (state == PW_STREAM_STATE_PAUSED || state == PW_STREAM_STATE_STREAMING) {
    self->set_device("pipewire:" + self->stream_node_);
    if (state == PW_STREAM_STATE_STREAMING) self->say("PipeWire: streaming to " + self->stream_node_);
  } else if (state == PW_STREAM_STATE_ERROR || state == PW_STREAM_STATE_UNCONNECTED) {
    // Not destroyed here: destroying a stream from its own callback is unsafe.
    self->stream_dead_ = true;
    self->set_device("");
    self->say(std::string("PipeWire: stream ") +
              (state == PW_STREAM_STATE_ERROR ? "error" : "unconnected") +
              (error ? std::string(": ") + error : std::string()));
  }
}

void PipeWireOutput::on_process(void *data) {
  auto *self = static_cast<PipeWireOutput *>(data);
  if (!self->stream_) return;
  pw_buffer *buf = self->api_.stream_dequeue_buffer(self->stream_);
  if (!buf) return;

  spa_data *d = (buf->buffer && buf->buffer->n_datas > 0) ? &buf->buffer->datas[0] : nullptr;
  if (d && d->data && d->chunk && self->pull_) {
    const std::uint64_t max_frames = d->maxsize / kFrameBytes;
    // Use the frame count the server asks for; fixed 128 frames on old libraries.
    const std::uint64_t wanted =
        (self->has_requested_ && buf->requested > 0) ? buf->requested : kLatencyFrames;
    const std::uint64_t frames = wanted < max_frames ? wanted : max_frames;
    self->pull_(std::span<std::int16_t>(static_cast<std::int16_t *>(d->data),
                                        frames * kChannels));
    d->chunk->offset = 0;
    d->chunk->stride = static_cast<std::int32_t>(kFrameBytes);
    d->chunk->size = static_cast<std::uint32_t>(frames * kFrameBytes);
  }
  self->api_.stream_queue_buffer(self->stream_, buf);
}

}  // namespace

std::unique_ptr<Output> make_pipewire_output(LogFn log) {
  auto lib = std::make_unique<DynLib>("libpipewire-0.3.so.0");
  if (!lib->ok()) return nullptr;
  PwApi api;
  if (!load_pw_api(*lib, api)) return nullptr;
  auto output = std::make_unique<PipeWireOutput>(std::move(log), std::move(lib), api);
  if (!output->probe()) return nullptr;
  return output;
}

}  // namespace ds5client

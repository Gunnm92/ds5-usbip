// SPDX-License-Identifier: MIT
// "ds5-usbip-client tray": StatusNotifierItem icon plus a com.canonical.dbusmenu
// menu. libdbus is loaded with dlopen; every dbus_* call goes through a pointer
// resolved at run time, so the binary has no libdbus dependency.
#include "tray.hpp"

#include <dbus/dbus.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <utility>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "dynlib.hpp"
#include "settings.hpp"

namespace ds5client {
namespace {

using Clock = std::chrono::steady_clock;

constexpr const char *kDbusLib = "libdbus-1.so.3";
constexpr const char *kUnit = "ds5-usbip-client.service";
constexpr const char *kSniPath = "/StatusNotifierItem";
constexpr const char *kSniIface = "org.kde.StatusNotifierItem";
constexpr const char *kMenuPath = "/MenuBar";
constexpr const char *kMenuIface = "com.canonical.dbusmenu";
constexpr const char *kWatcherService = "org.kde.StatusNotifierWatcher";
constexpr const char *kWatcherPath = "/StatusNotifierWatcher";
constexpr const char *kWatcherIface = "org.kde.StatusNotifierWatcher";
constexpr const char *kPropsIface = "org.freedesktop.DBus.Properties";
constexpr const char *kIntroIface = "org.freedesktop.DBus.Introspectable";

// Menu ids (dbusmenu). Ids 11..15, 41..46, 51..54 are radio choices.
constexpr int32_t kIdStatus = 1;
constexpr int32_t kIdSep1 = 2;
constexpr int32_t kIdLatency = 10;
constexpr int32_t kIdLatencyFirst = 11;  // 11..15 map to kLatencies
constexpr int32_t kIdPause = 20;
constexpr int32_t kIdAutostart = 21;
constexpr int32_t kIdJournal = 22;
constexpr int32_t kIdSep2 = 3;
constexpr int32_t kIdQuit = 30;
constexpr int32_t kIdHaptics = 40;
constexpr int32_t kIdHapticsFirst = 41;  // 41..46 map to kHapticsChoices
constexpr int32_t kIdSpeaker = 50;
constexpr int32_t kIdSpeakerFirst = 51;  // 51..54 map to kSpeakerChoices
constexpr int32_t kIdTest = 60;
constexpr int32_t kIdAdvanced = 70;
constexpr int32_t kIdService = 72;
constexpr std::array<unsigned, 5> kLatencies = {10, 15, 20, 30, 40};

struct GainChoice {
  const char *label;
  const char *setting;  // value written to the settings file
  float gain;
};
constexpr std::array<GainChoice, 6> kHapticsChoices = {{
    {"×0,5", "0.5", 0.5f},
    {"×1", "1", 1.0f},
    {"×1,5", "1.5", 1.5f},
    {"×2", "2", 2.0f},
    {"×3", "3", 3.0f},
    {"×4", "4", 4.0f},
}};

struct SpeakerChoice {
  const char *label;
  unsigned percent;  // written to the settings file
};
constexpr std::array<SpeakerChoice, 4> kSpeakerChoices = {{
    {"Muet", 0},
    {"25 %", 25},
    {"50 %", 50},
    {"100 %", 100},
}};

// The status file is rewritten every second: older than this, the client is not running.
constexpr int64_t kFreshMs = 3000;

struct Rgb {
  uint8_t r, g, b;
};
constexpr Rgb kGray{0x8A, 0x8A, 0x8A};
constexpr Rgb kOrange{0xF0, 0xA0, 0x30};
constexpr Rgb kGreen{0x3C, 0xC0, 0x60};
constexpr Rgb kWhite{0xFF, 0xFF, 0xFF};

enum class Tone { Gray, Orange, Green };

// What the tray shows; rebuilt every second.
struct Snapshot {
  Tone tone = Tone::Gray;
  bool running = false;  // status file fresh: the daemon is running
  bool paused = false;   // "paused" in the settings file
  bool enabled = false;  // systemctl --user is-enabled
  unsigned latency_ms = 20;
  float haptics_gain = 1.0f;
  unsigned speaker_volume = 100;  // percent
  std::string status_line;
  std::string tooltip;
};

enum class PropKind { Str, Bool, Int, UInt };

// A dbusmenu item property (value stored in whichever field matches kind).
struct MenuProp {
  std::string key;
  PropKind kind = PropKind::Str;
  std::string text;
  bool flag = false;
  int32_t num = 0;
};

// A dbusmenu item; children are serialized recursively.
struct MenuNode {
  int32_t id = 0;
  std::vector<MenuProp> props;
  std::vector<MenuNode> children;
};

MenuProp str_prop(std::string key, std::string value) {
  MenuProp p;
  p.key = std::move(key);
  p.kind = PropKind::Str;
  p.text = std::move(value);
  return p;
}

MenuProp bool_prop(std::string key, bool value) {
  MenuProp p;
  p.key = std::move(key);
  p.kind = PropKind::Bool;
  p.flag = value;
  return p;
}

MenuProp int_prop(std::string key, int32_t value) {
  MenuProp p;
  p.key = std::move(key);
  p.kind = PropKind::Int;
  p.num = value;
  return p;
}

// Every libdbus function used here. Members are filled by dlsym; the types come
// from the header through decltype, which does not odr-use the declarations.
struct DbusApi {
#define DS5_DBUS_FN(name) std::add_pointer_t<decltype(::name)> name = nullptr;
  DS5_DBUS_FN(dbus_bus_get)
  DS5_DBUS_FN(dbus_bus_add_match)
  DS5_DBUS_FN(dbus_bus_request_name)
  DS5_DBUS_FN(dbus_connection_add_filter)
  DS5_DBUS_FN(dbus_connection_register_object_path)
  DS5_DBUS_FN(dbus_connection_read_write_dispatch)
  DS5_DBUS_FN(dbus_connection_send)
  DS5_DBUS_FN(dbus_connection_send_with_reply_and_block)
  DS5_DBUS_FN(dbus_message_new_method_call)
  DS5_DBUS_FN(dbus_message_new_method_return)
  DS5_DBUS_FN(dbus_message_new_signal)
  DS5_DBUS_FN(dbus_message_new_error)
  DS5_DBUS_FN(dbus_message_unref)
  DS5_DBUS_FN(dbus_message_get_type)
  DS5_DBUS_FN(dbus_message_get_path)
  DS5_DBUS_FN(dbus_message_get_interface)
  DS5_DBUS_FN(dbus_message_get_member)
  DS5_DBUS_FN(dbus_message_is_signal)
  DS5_DBUS_FN(dbus_message_iter_init)
  DS5_DBUS_FN(dbus_message_iter_init_append)
  DS5_DBUS_FN(dbus_message_iter_append_basic)
  DS5_DBUS_FN(dbus_message_iter_append_fixed_array)
  DS5_DBUS_FN(dbus_message_iter_open_container)
  DS5_DBUS_FN(dbus_message_iter_close_container)
  DS5_DBUS_FN(dbus_message_iter_get_arg_type)
  DS5_DBUS_FN(dbus_message_iter_get_basic)
  DS5_DBUS_FN(dbus_message_iter_recurse)
  DS5_DBUS_FN(dbus_message_iter_next)
  DS5_DBUS_FN(dbus_error_init)
  DS5_DBUS_FN(dbus_error_free)
  DS5_DBUS_FN(dbus_error_is_set)
#undef DS5_DBUS_FN
};

// ---- marshalling helpers -------------------------------------------------

void put_str(const DbusApi &d, DBusMessageIter *it, const std::string &s) {
  const char *p = s.c_str();
  d.dbus_message_iter_append_basic(it, DBUS_TYPE_STRING, &p);
}

void put_path(const DbusApi &d, DBusMessageIter *it, const char *path) {
  const char *p = path;
  d.dbus_message_iter_append_basic(it, DBUS_TYPE_OBJECT_PATH, &p);
}

void put_i32(const DbusApi &d, DBusMessageIter *it, int32_t v) {
  d.dbus_message_iter_append_basic(it, DBUS_TYPE_INT32, &v);
}

void put_u32(const DbusApi &d, DBusMessageIter *it, uint32_t v) {
  d.dbus_message_iter_append_basic(it, DBUS_TYPE_UINT32, &v);
}

void put_bool(const DbusApi &d, DBusMessageIter *it, bool v) {
  dbus_bool_t b = v ? 1 : 0;
  d.dbus_message_iter_append_basic(it, DBUS_TYPE_BOOLEAN, &b);
}

// Opens a container inside parent and returns its sub-iterator.
DBusMessageIter open_container(const DbusApi &d, DBusMessageIter *parent, int type, const char *sig) {
  DBusMessageIter sub{};
  d.dbus_message_iter_open_container(parent, type, sig, &sub);
  return sub;
}

void close_container(const DbusApi &d, DBusMessageIter *parent, DBusMessageIter *sub) {
  d.dbus_message_iter_close_container(parent, sub);
}

// Reading: each reader consumes one argument and returns false on a type mismatch.
bool read_string(const DbusApi &d, DBusMessageIter *it, std::string &out) {
  const int type = d.dbus_message_iter_get_arg_type(it);
  if (type != DBUS_TYPE_STRING && type != DBUS_TYPE_OBJECT_PATH) return false;
  const char *p = nullptr;
  d.dbus_message_iter_get_basic(it, &p);
  out = p ? p : "";
  d.dbus_message_iter_next(it);
  return true;
}

bool read_i32(const DbusApi &d, DBusMessageIter *it, int32_t &out) {
  if (d.dbus_message_iter_get_arg_type(it) != DBUS_TYPE_INT32) return false;
  d.dbus_message_iter_get_basic(it, &out);
  d.dbus_message_iter_next(it);
  return true;
}

bool read_i32_array(const DbusApi &d, DBusMessageIter *it, std::vector<int32_t> &out) {
  if (d.dbus_message_iter_get_arg_type(it) != DBUS_TYPE_ARRAY) return false;
  DBusMessageIter sub{};
  d.dbus_message_iter_recurse(it, &sub);
  while (d.dbus_message_iter_get_arg_type(&sub) == DBUS_TYPE_INT32) {
    int32_t v = 0;
    d.dbus_message_iter_get_basic(&sub, &v);
    out.push_back(v);
    d.dbus_message_iter_next(&sub);
  }
  d.dbus_message_iter_next(it);
  return true;
}

bool read_string_array(const DbusApi &d, DBusMessageIter *it, std::vector<std::string> &out) {
  if (d.dbus_message_iter_get_arg_type(it) != DBUS_TYPE_ARRAY) return false;
  DBusMessageIter sub{};
  d.dbus_message_iter_recurse(it, &sub);
  while (d.dbus_message_iter_get_arg_type(&sub) == DBUS_TYPE_STRING) {
    const char *p = nullptr;
    d.dbus_message_iter_get_basic(&sub, &p);
    out.emplace_back(p ? p : "");
    d.dbus_message_iter_next(&sub);
  }
  d.dbus_message_iter_next(it);
  return true;
}

const char *prop_sig(PropKind kind) {
  switch (kind) {
    case PropKind::Str: return "s";
    case PropKind::Bool: return "b";
    case PropKind::Int: return "i";
    case PropKind::UInt: return "u";
  }
  return "s";
}

void put_prop_value(const DbusApi &d, DBusMessageIter *it, const MenuProp &p) {
  switch (p.kind) {
    case PropKind::Str: put_str(d, it, p.text); break;
    case PropKind::Bool: put_bool(d, it, p.flag); break;
    case PropKind::Int: put_i32(d, it, p.num); break;
    case PropKind::UInt: put_u32(d, it, static_cast<uint32_t>(p.num)); break;
  }
}

// Appends a variant holding p to parent.
void put_prop_variant(const DbusApi &d, DBusMessageIter *parent, const MenuProp &p) {
  DBusMessageIter var = open_container(d, parent, DBUS_TYPE_VARIANT, prop_sig(p.kind));
  put_prop_value(d, &var, p);
  close_container(d, parent, &var);
}

// Appends a {sv} dict entry to the array iterator arr.
void put_prop_entry(const DbusApi &d, DBusMessageIter *arr, const MenuProp &p) {
  DBusMessageIter entry = open_container(d, arr, DBUS_TYPE_DICT_ENTRY, nullptr);
  put_str(d, &entry, p.key);
  put_prop_variant(d, &entry, p);
  close_container(d, arr, &entry);
}

// Appends one (ia{sv}av) struct, the dbusmenu layout of a node and its subtree.
void put_layout(const DbusApi &d, DBusMessageIter *parent, const MenuNode &node) {
  DBusMessageIter st = open_container(d, parent, DBUS_TYPE_STRUCT, nullptr);
  put_i32(d, &st, node.id);
  DBusMessageIter props = open_container(d, &st, DBUS_TYPE_ARRAY, "{sv}");
  for (const MenuProp &p : node.props) put_prop_entry(d, &props, p);
  close_container(d, &st, &props);
  DBusMessageIter kids = open_container(d, &st, DBUS_TYPE_ARRAY, "v");
  for (const MenuNode &child : node.children) {
    DBusMessageIter var = open_container(d, &kids, DBUS_TYPE_VARIANT, "(ia{sv}av)");
    put_layout(d, &var, child);
    close_container(d, &kids, &var);
  }
  close_container(d, &st, &kids);
  close_container(d, parent, &st);
}

// Appends the (ia{sv}) struct of GetGroupProperties for one node.
void put_group_entry(const DbusApi &d, DBusMessageIter *arr, const MenuNode &node,
                     const std::vector<std::string> &names) {
  DBusMessageIter st = open_container(d, arr, DBUS_TYPE_STRUCT, nullptr);
  put_i32(d, &st, node.id);
  DBusMessageIter props = open_container(d, &st, DBUS_TYPE_ARRAY, "{sv}");
  for (const MenuProp &p : node.props) {
    if (!names.empty() && std::find(names.begin(), names.end(), p.key) == names.end()) continue;
    put_prop_entry(d, &props, p);
  }
  close_container(d, &st, &props);
  close_container(d, arr, &st);
}

void put_int_array(const DbusApi &d, DBusMessageIter *parent, const std::vector<int32_t> &values) {
  DBusMessageIter arr = open_container(d, parent, DBUS_TYPE_ARRAY, "i");
  for (int32_t v : values) put_i32(d, &arr, v);
  close_container(d, parent, &arr);
}

const MenuNode *find_node(const MenuNode &node, int32_t id) {
  if (node.id == id) return &node;
  for (const MenuNode &child : node.children) {
    if (const MenuNode *found = find_node(child, id)) return found;
  }
  return nullptr;
}

const MenuProp *find_prop(const MenuNode &node, std::string_view key) {
  for (const MenuProp &p : node.props) {
    if (p.key == key) return &p;
  }
  return nullptr;
}

// ---- icons ---------------------------------------------------------------

// ARGB32 bytes (A,R,G,B per pixel, network order): anti-aliased filled circle
// in the state colour with a small white centre dot.
std::vector<uint8_t> render_icon(int size, Rgb base) {
  constexpr int kSamples = 4;  // kSamples x kSamples supersampling per pixel
  const double center = size / 2.0;
  const double radius = 0.42 * size;
  const double dot = 0.16 * size;
  std::vector<uint8_t> out(static_cast<size_t>(size) * static_cast<size_t>(size) * 4, 0);
  for (int y = 0; y < size; ++y) {
    for (int x = 0; x < size; ++x) {
      int inside = 0;
      unsigned sum_r = 0, sum_g = 0, sum_b = 0;
      for (int sy = 0; sy < kSamples; ++sy) {
        for (int sx = 0; sx < kSamples; ++sx) {
          const double px = x + (sx + 0.5) / kSamples - center;
          const double py = y + (sy + 0.5) / kSamples - center;
          const double d2 = px * px + py * py;
          if (d2 > radius * radius) continue;
          ++inside;
          const Rgb c = d2 <= dot * dot ? kWhite : base;
          sum_r += c.r;
          sum_g += c.g;
          sum_b += c.b;
        }
      }
      if (inside == 0) continue;
      const size_t o = (static_cast<size_t>(y) * static_cast<size_t>(size) + static_cast<size_t>(x)) * 4;
      out[o] = static_cast<uint8_t>(inside * 255 / (kSamples * kSamples));
      out[o + 1] = static_cast<uint8_t>(sum_r / inside);
      out[o + 2] = static_cast<uint8_t>(sum_g / inside);
      out[o + 3] = static_cast<uint8_t>(sum_b / inside);
    }
  }
  return out;
}

// Tray icon: the "playstation-gamepad" drawing of Iconoir (MIT licence,
// https://iconoir.com), as used by wsquashfs-manager, stroked in the state colour.
constexpr const char *kGamepadSvg =
    "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 24 24\">"
    "<path d=\"M0 0h24v24H0z\" fill=\"none\"/>"
    "<g fill=\"none\" stroke=\"%s\" stroke-linecap=\"round\" stroke-linejoin=\"round\" stroke-width=\"1.5\">"
    "<path d=\"M17.5 17.5c2.5 3.5 6.449.915 5.5-2.5c-1.425-5.129-2.2-7.984-2.603-9.492A2.03 2.03 0 0 0 18.438 4H5.562"
    "c-.918 0-1.718.625-1.941 1.515C2.78 8.863 2.033 11.802 1.144 15c-.948 3.415 3 6 5.5 2.5\"/>"
    "<path d=\"M16 4v2a2 2 0 0 1-2 2h-4a2 2 0 0 1-2-2V4m0 12a2 2 0 1 0 0-4a2 2 0 0 0 0 4m8 0a2 2 0 1 0 0-4a2 2 0 0 0 0 4\"/>"
    "</g></svg>";

const char *tone_slug(Tone tone) {
  switch (tone) {
    case Tone::Gray: return "gray";
    case Tone::Orange: return "orange";
    case Tone::Green: return "green";
  }
  return "gray";
}

std::string icon_name(Tone tone) {
  return std::string("ds5-usbip-client-") + tone_slug(tone);
}

// Directory given to the host as IconThemePath; filled by write_icon_theme().
std::string &icon_theme_path() {
  static std::string path;
  return path;
}

// Writes the three SVG icons under $XDG_RUNTIME_DIR (or /tmp), both at the
// root of the directory and in hicolor/scalable/apps, so hosts find them by name.
void write_icon_theme() {
  const char *rt = std::getenv("XDG_RUNTIME_DIR");
  std::string base = std::string(rt && *rt ? rt : "/tmp") + "/ds5-usbip-client-icons";
  std::error_code ec;
  const std::string apps = base + "/hicolor/scalable/apps";
  std::filesystem::create_directories(apps, ec);
  if (ec) return;
  std::ofstream(base + "/hicolor/index.theme")
      << "[Icon Theme]\nName=Hicolor\nDirectories=scalable/apps\n\n[scalable/apps]\nSize=24\nMinSize=8\nMaxSize=512\nType=Scalable\n";
  const std::pair<Tone, const char *> tones[] = {
      {Tone::Gray, "#8A8A8A"}, {Tone::Orange, "#F0A030"}, {Tone::Green, "#3CC060"}};
  for (const auto &[tone, colour] : tones) {
    char svg[1024];
    std::snprintf(svg, sizeof svg, kGamepadSvg, colour);
    for (const std::string &dir : {base, apps}) {
      std::ofstream(dir + "/" + icon_name(tone) + ".svg") << svg;
    }
  }
  icon_theme_path() = base;
}

Rgb tone_color(Tone tone) {
  switch (tone) {
    case Tone::Gray: return kGray;
    case Tone::Orange: return kOrange;
    case Tone::Green: return kGreen;
  }
  return kGray;
}

// ---- processes -----------------------------------------------------------

std::vector<char *> argv_of(const std::vector<std::string> &args) {
  std::vector<char *> argv;
  argv.reserve(args.size() + 1);
  for (const std::string &a : args) argv.push_back(const_cast<char *>(a.c_str()));
  argv.push_back(nullptr);
  return argv;
}

// Runs a command with fork/execvp (no shell) and waits for it. @return exit code, -1 on failure.
int run_command(const std::vector<std::string> &args, bool quiet) {
  std::vector<char *> argv = argv_of(args);
  const pid_t pid = fork();
  if (pid < 0) return -1;
  if (pid == 0) {
    if (quiet) {
      const int null_fd = open("/dev/null", O_WRONLY);
      if (null_fd >= 0) {
        dup2(null_fd, STDOUT_FILENO);
        dup2(null_fd, STDERR_FILENO);
        close(null_fd);
      }
    }
    execvp(argv[0], argv.data());
    _exit(127);
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR) return -1;
  }
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

// Starts a command in a new session without waiting for it (double fork).
void spawn_detached(const std::vector<std::string> &args) {
  std::vector<char *> argv = argv_of(args);
  const pid_t pid = fork();
  if (pid < 0) return;
  if (pid == 0) {
    setsid();
    const pid_t grandchild = fork();
    if (grandchild == 0) {
      const int null_fd = open("/dev/null", O_RDWR);
      if (null_fd >= 0) {
        dup2(null_fd, STDIN_FILENO);
        dup2(null_fd, STDOUT_FILENO);
        dup2(null_fd, STDERR_FILENO);
        close(null_fd);
      }
      execvp(argv[0], argv.data());
      _exit(127);
    }
    _exit(0);
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
}

bool in_path(const char *name) {
  const char *path = std::getenv("PATH");
  if (!path) return false;
  std::string_view rest = path;
  while (true) {
    const size_t colon = rest.find(':');
    std::string_view dir = rest.substr(0, colon);
    const std::string candidate = std::string(dir.empty() ? std::string_view(".") : dir) + "/" + name;
    if (access(candidate.c_str(), X_OK) == 0) return true;
    if (colon == std::string_view::npos) return false;
    rest.remove_prefix(colon + 1);
  }
}

// Path of this executable, for the test signal; "ds5-usbip-client" if unknown.
std::string self_path() {
  std::error_code ec;
  const auto path = std::filesystem::read_symlink("/proc/self/exe", ec);
  return ec ? std::string("ds5-usbip-client") : path.string();
}

// Opens journalctl in the first terminal found; does not wait for it.
void open_journal_terminal() {
  constexpr std::array<const char *, 7> kTerminals = {
      "x-terminal-emulator", "konsole", "gnome-terminal", "xfce4-terminal", "kitty", "alacritty", "xterm"};
  for (const char *term : kTerminals) {
    if (!in_path(term)) continue;
    const std::string_view name = term;
    std::vector<std::string> args{term};
    if (name == "gnome-terminal") {
      args.emplace_back("--");
    } else if (name != "kitty") {  // kitty takes the command as trailing arguments
      args.emplace_back("-e");
    }
    // --user-unit also finds the messages when journald keeps no per-user
    // journal file (Storage=volatile, as on AIBox), unlike --user -u.
    for (const char *word : {"journalctl", "-f", "--user-unit", kUnit}) args.emplace_back(word);
    spawn_detached(args);
    return;
  }
  std::fputs("ds5-usbip-client tray : aucun terminal trouvé ; lancez « journalctl -f --user-unit "
             "ds5-usbip-client.service » à la main.\n",
             stderr);
}

std::optional<std::string> read_file(const std::string &path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return std::nullopt;
  std::ostringstream text;
  text << in.rdbuf();
  return text.str();
}

int64_t unix_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// ---- menu and properties -------------------------------------------------

// "1,5" style, as in the labels.
std::string gain_text(float gain) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%g", static_cast<double>(gain));
  std::string text = buf;
  std::replace(text.begin(), text.end(), '.', ',');
  return text;
}

MenuNode submenu(int32_t id, const char *label) {
  MenuNode node;
  node.id = id;
  node.props.push_back(str_prop("label", label));
  node.props.push_back(str_prop("children-display", "submenu"));
  return node;
}

MenuNode radio_item(int32_t id, const std::string &label, bool checked) {
  MenuNode item;
  item.id = id;
  item.props.push_back(str_prop("label", label));
  item.props.push_back(str_prop("toggle-type", "radio"));
  item.props.push_back(int_prop("toggle-state", checked ? 1 : 0));
  return item;
}

MenuNode build_menu(const Snapshot &s) {
  MenuNode root;
  root.id = 0;
  root.props.push_back(str_prop("children-display", "submenu"));

  MenuNode status;
  status.id = kIdStatus;
  status.props.push_back(str_prop("label", s.status_line));
  status.props.push_back(bool_prop("enabled", false));

  MenuNode sep1;
  sep1.id = kIdSep1;
  sep1.props.push_back(str_prop("type", "separator"));

  MenuNode latency = submenu(kIdLatency, "Latence");
  for (size_t i = 0; i < kLatencies.size(); ++i) {
    latency.children.push_back(radio_item(kIdLatencyFirst + static_cast<int32_t>(i),
                                          std::to_string(kLatencies[i]) + " ms", kLatencies[i] == s.latency_ms));
  }

  MenuNode haptics = submenu(kIdHaptics, "Intensité des haptiques");
  for (size_t i = 0; i < kHapticsChoices.size(); ++i) {
    haptics.children.push_back(radio_item(kIdHapticsFirst + static_cast<int32_t>(i), kHapticsChoices[i].label,
                                          std::fabs(kHapticsChoices[i].gain - s.haptics_gain) < 0.01f));
  }

  MenuNode speaker = submenu(kIdSpeaker, "Haut-parleur de la manette");
  for (size_t i = 0; i < kSpeakerChoices.size(); ++i) {
    speaker.children.push_back(radio_item(kIdSpeakerFirst + static_cast<int32_t>(i), kSpeakerChoices[i].label,
                                          kSpeakerChoices[i].percent == s.speaker_volume));
  }

  MenuNode pause;
  pause.id = kIdPause;
  pause.props.push_back(str_prop("label", s.paused ? "Reprendre" : "Mettre en pause"));

  MenuNode test;
  test.id = kIdTest;
  test.props.push_back(str_prop("label", "Tester les vibrations"));

  MenuNode autostart;
  autostart.id = kIdAutostart;
  autostart.props.push_back(str_prop("label", "Démarrer avec la session"));
  autostart.props.push_back(str_prop("toggle-type", "checkmark"));
  autostart.props.push_back(int_prop("toggle-state", s.enabled ? 1 : 0));

  MenuNode service;
  service.id = kIdService;
  service.props.push_back(str_prop("label", s.running ? "Arrêter le client" : "Démarrer le client"));

  MenuNode journal;
  journal.id = kIdJournal;
  journal.props.push_back(str_prop("label", "Ouvrir le journal"));

  MenuNode advanced = submenu(kIdAdvanced, "Avancé");
  advanced.children = {std::move(autostart), std::move(service), std::move(journal)};

  MenuNode sep2;
  sep2.id = kIdSep2;
  sep2.props.push_back(str_prop("type", "separator"));

  MenuNode quit;
  quit.id = kIdQuit;
  quit.props.push_back(str_prop("label", "Quitter"));

  root.children = {std::move(status), std::move(sep1), std::move(latency), std::move(haptics),
                   std::move(speaker), std::move(pause), std::move(test), std::move(advanced),
                   std::move(sep2), std::move(quit)};
  return root;
}

struct PropDef {
  const char *name;
  const char *sig;
};
constexpr std::array<PropDef, 10> kSniProps = {{
    {"IconThemePath", "s"},
    {"Category", "s"},
    {"Id", "s"},
    {"Title", "s"},
    {"Status", "s"},
    {"IconName", "s"},
    {"IconPixmap", "a(iiay)"},
    {"ToolTip", "(sa(iiay)ss)"},
    {"Menu", "o"},
    {"ItemIsMenu", "b"},
}};
constexpr std::array<PropDef, 3> kMenuProps = {{
    {"Version", "u"},
    {"Status", "s"},
    {"TextDirection", "s"},
}};

const char *property_sig(bool sni, std::string_view name) {
  if (sni) {
    for (const PropDef &p : kSniProps) {
      if (name == p.name) return p.sig;
    }
  } else {
    for (const PropDef &p : kMenuProps) {
      if (name == p.name) return p.sig;
    }
  }
  return nullptr;
}

// Writes the value of a StatusNotifierItem or menu property into it (a variant body).
void put_property_value(const DbusApi &d, DBusMessageIter *it, bool sni, std::string_view name,
                        Tone tone, const std::string &tooltip) {
  if (!sni) {
    if (name == "Version") {
      put_u32(d, it, 3);
    } else if (name == "Status") {
      put_str(d, it, "normal");
    } else {
      put_str(d, it, "ltr");
    }
    return;
  }
  if (name == "Category") {
    put_str(d, it, "Hardware");
  } else if (name == "Id") {
    put_str(d, it, "ds5-usbip-client");
  } else if (name == "Title") {
    put_str(d, it, "DualSense haptiques");
  } else if (name == "Status") {
    put_str(d, it, "Active");
  } else if (name == "IconName") {
    put_str(d, it, icon_name(tone));
  } else if (name == "IconThemePath") {
    put_str(d, it, icon_theme_path());
  } else if (name == "IconPixmap") {
    DBusMessageIter arr = open_container(d, it, DBUS_TYPE_ARRAY, "(iiay)");
    for (int size : {22, 44}) {
      const std::vector<uint8_t> pixels = render_icon(size, tone_color(tone));
      DBusMessageIter st = open_container(d, &arr, DBUS_TYPE_STRUCT, nullptr);
      put_i32(d, &st, size);
      put_i32(d, &st, size);
      DBusMessageIter bytes = open_container(d, &st, DBUS_TYPE_ARRAY, "y");
      const uint8_t *data = pixels.data();
      d.dbus_message_iter_append_fixed_array(&bytes, DBUS_TYPE_BYTE, &data, static_cast<int>(pixels.size()));
      close_container(d, &st, &bytes);
      close_container(d, &arr, &st);
    }
    close_container(d, it, &arr);
  } else if (name == "ToolTip") {
    DBusMessageIter st = open_container(d, it, DBUS_TYPE_STRUCT, nullptr);
    put_str(d, &st, "");
    DBusMessageIter pixmaps = open_container(d, &st, DBUS_TYPE_ARRAY, "(iiay)");
    close_container(d, &st, &pixmaps);
    put_str(d, &st, "DualSense haptiques");
    put_str(d, &st, tooltip);
    close_container(d, it, &st);
  } else if (name == "Menu") {
    put_path(d, it, kMenuPath);
  } else if (name == "ItemIsMenu") {
    put_bool(d, it, true);
  }
}

// Introspection XML: enough for tools that inspect the object before calling it.
constexpr const char *kSniXml =
    "<node>"
    " <interface name=\"org.kde.StatusNotifierItem\">"
    "  <method name=\"Activate\"><arg name=\"x\" type=\"i\" direction=\"in\"/>"
    "<arg name=\"y\" type=\"i\" direction=\"in\"/></method>"
    "  <method name=\"SecondaryActivate\"><arg name=\"x\" type=\"i\" direction=\"in\"/>"
    "<arg name=\"y\" type=\"i\" direction=\"in\"/></method>"
    "  <method name=\"ContextMenu\"><arg name=\"x\" type=\"i\" direction=\"in\"/>"
    "<arg name=\"y\" type=\"i\" direction=\"in\"/></method>"
    "  <method name=\"Scroll\"><arg name=\"delta\" type=\"i\" direction=\"in\"/>"
    "<arg name=\"orientation\" type=\"s\" direction=\"in\"/></method>"
    "  <signal name=\"NewIcon\"/>"
    "  <signal name=\"NewToolTip\"/>"
    "  <signal name=\"NewStatus\"/>"
    "  <property name=\"Category\" type=\"s\" access=\"read\"/>"
    "  <property name=\"Id\" type=\"s\" access=\"read\"/>"
    "  <property name=\"Title\" type=\"s\" access=\"read\"/>"
    "  <property name=\"Status\" type=\"s\" access=\"read\"/>"
    "  <property name=\"IconName\" type=\"s\" access=\"read\"/>"
    "  <property name=\"IconThemePath\" type=\"s\" access=\"read\"/>"
    "  <property name=\"IconPixmap\" type=\"a(iiay)\" access=\"read\"/>"
    "  <property name=\"ToolTip\" type=\"(sa(iiay)ss)\" access=\"read\"/>"
    "  <property name=\"Menu\" type=\"o\" access=\"read\"/>"
    "  <property name=\"ItemIsMenu\" type=\"b\" access=\"read\"/>"
    " </interface>"
    "</node>";

constexpr const char *kMenuXml =
    "<node>"
    " <interface name=\"com.canonical.dbusmenu\">"
    "  <method name=\"GetLayout\">"
    "<arg name=\"parentId\" type=\"i\" direction=\"in\"/>"
    "<arg name=\"recursionDepth\" type=\"i\" direction=\"in\"/>"
    "<arg name=\"propertyNames\" type=\"as\" direction=\"in\"/>"
    "<arg name=\"revision\" type=\"u\" direction=\"out\"/>"
    "<arg name=\"layout\" type=\"(ia{sv}av)\" direction=\"out\"/></method>"
    "  <method name=\"GetGroupProperties\">"
    "<arg name=\"ids\" type=\"ai\" direction=\"in\"/>"
    "<arg name=\"propertyNames\" type=\"as\" direction=\"in\"/>"
    "<arg name=\"properties\" type=\"a(ia{sv})\" direction=\"out\"/></method>"
    "  <method name=\"Event\">"
    "<arg name=\"id\" type=\"i\" direction=\"in\"/>"
    "<arg name=\"eventId\" type=\"s\" direction=\"in\"/>"
    "<arg name=\"data\" type=\"v\" direction=\"in\"/>"
    "<arg name=\"timestamp\" type=\"u\" direction=\"in\"/></method>"
    "  <signal name=\"ItemsPropertiesUpdated\">"
    "<arg name=\"updatedProps\" type=\"a(ia{sv})\"/><arg name=\"removedProps\" type=\"a(ias)\"/></signal>"
    "  <signal name=\"LayoutUpdated\">"
    "<arg name=\"revision\" type=\"u\"/><arg name=\"parent\" type=\"i\"/></signal>"
    "  <property name=\"Version\" type=\"u\" access=\"read\"/>"
    "  <property name=\"Status\" type=\"s\" access=\"read\"/>"
    " </interface>"
    "</node>";

// ---- the tray ------------------------------------------------------------

class Tray {
public:
  Tray(std::string status_path, std::string settings_path)
      : status_path_(std::move(status_path)), settings_path_(std::move(settings_path)) {}

  int run();

private:
  bool load_api();
  bool connect();
  bool register_with_watcher();
  void try_register(Clock::time_point now);
  Snapshot make_snapshot() const;
  void refresh();
  void on_clicked(int32_t id);

  DBusHandlerResult handle_method(DBusMessage *msg);
  DBusHandlerResult handle_properties(DBusMessage *msg, bool sni, std::string_view member);
  DBusHandlerResult handle_menu(DBusMessage *msg, std::string_view member);
  DBusHandlerResult handle_filter(DBusMessage *msg);
  void reply_empty(DBusMessage *msg);
  void reply_error(DBusMessage *msg, const char *error_name);
  void send(DBusMessage *msg);
  void emit_signal(const char *path, const char *iface, const char *name);
  void emit_layout_updated();

  static DBusHandlerResult on_method(DBusConnection *, DBusMessage *msg, void *user);
  static DBusHandlerResult on_filter(DBusConnection *, DBusMessage *msg, void *user);
  static void on_unregister(DBusConnection *, void *) {}

  DynLib lib_{kDbusLib};
  DbusApi d_;
  DBusConnection *conn_ = nullptr;
  std::string bus_name_;
  std::string status_path_;
  std::string settings_path_;
  Snapshot snap_;
  bool have_snap_ = false;
  MenuNode menu_;
  uint32_t revision_ = 1;
  bool running_ = true;
  bool registered_ = false;
  bool warned_no_host_ = false;
  Clock::time_point next_register_{};
};

int Tray::run() {
  if (!load_api()) {
    std::fputs("ds5-usbip-client tray : libdbus-1.so.3 introuvable (paquet libdbus-1-3) ; "
               "pas d'icône de notification.\n",
               stderr);
    return 1;
  }
  if (!connect()) return 1;

  refresh();
  auto next_tick = Clock::now() + std::chrono::seconds(1);
  while (running_) {
    if (!d_.dbus_connection_read_write_dispatch(conn_, 250)) {
      std::fputs("ds5-usbip-client tray : connexion D-Bus fermée.\n", stderr);
      return 1;
    }
    const auto now = Clock::now();
    if (!registered_ && now >= next_register_) try_register(now);
    if (now >= next_tick) {
      next_tick += std::chrono::seconds(1);
      refresh();
    }
  }
  return 0;
}

bool Tray::load_api() {
  if (!lib_.ok()) return false;
#define DS5_LOAD(name)                                                                  \
  if (!lib_.get(d_.name, #name)) {                                                      \
    std::fprintf(stderr, "ds5-usbip-client tray : symbole D-Bus absent : %s\n", #name); \
    return false;                                                                       \
  }
  DS5_LOAD(dbus_bus_get)
  DS5_LOAD(dbus_bus_add_match)
  DS5_LOAD(dbus_bus_request_name)
  DS5_LOAD(dbus_connection_add_filter)
  DS5_LOAD(dbus_connection_register_object_path)
  DS5_LOAD(dbus_connection_read_write_dispatch)
  DS5_LOAD(dbus_connection_send)
  DS5_LOAD(dbus_connection_send_with_reply_and_block)
  DS5_LOAD(dbus_message_new_method_call)
  DS5_LOAD(dbus_message_new_method_return)
  DS5_LOAD(dbus_message_new_signal)
  DS5_LOAD(dbus_message_new_error)
  DS5_LOAD(dbus_message_unref)
  DS5_LOAD(dbus_message_get_type)
  DS5_LOAD(dbus_message_get_path)
  DS5_LOAD(dbus_message_get_interface)
  DS5_LOAD(dbus_message_get_member)
  DS5_LOAD(dbus_message_is_signal)
  DS5_LOAD(dbus_message_iter_init)
  DS5_LOAD(dbus_message_iter_init_append)
  DS5_LOAD(dbus_message_iter_append_basic)
  DS5_LOAD(dbus_message_iter_append_fixed_array)
  DS5_LOAD(dbus_message_iter_open_container)
  DS5_LOAD(dbus_message_iter_close_container)
  DS5_LOAD(dbus_message_iter_get_arg_type)
  DS5_LOAD(dbus_message_iter_get_basic)
  DS5_LOAD(dbus_message_iter_recurse)
  DS5_LOAD(dbus_message_iter_next)
  DS5_LOAD(dbus_error_init)
  DS5_LOAD(dbus_error_free)
  DS5_LOAD(dbus_error_is_set)
#undef DS5_LOAD
  return true;
}

bool Tray::connect() {
  DBusError err;
  d_.dbus_error_init(&err);
  conn_ = d_.dbus_bus_get(DBUS_BUS_SESSION, &err);
  if (!conn_) {
    std::fprintf(stderr, "ds5-usbip-client tray : bus de session D-Bus injoignable (%s).\n",
                 err.message ? err.message : "pas de message");
    d_.dbus_error_free(&err);
    return false;
  }

  bus_name_ = "org.kde.StatusNotifierItem-" + std::to_string(getpid()) + "-1";
  if (!d_.dbus_connection_add_filter(conn_, on_filter, this, nullptr)) return false;

  d_.dbus_bus_add_match(conn_,
                        "type='signal',sender='org.freedesktop.DBus',path='/org/freedesktop/DBus',"
                        "interface='org.freedesktop.DBus',member='NameOwnerChanged',"
                        "arg0='org.kde.StatusNotifierWatcher'",
                        &err);
  if (d_.dbus_error_is_set(&err)) d_.dbus_error_free(&err);

  // The vtable is copied by libdbus; a static keeps it alive regardless.
  static DBusObjectPathVTable vtable{};
  vtable.unregister_function = on_unregister;
  vtable.message_function = on_method;
  if (!d_.dbus_connection_register_object_path(conn_, kSniPath, &vtable, this) ||
      !d_.dbus_connection_register_object_path(conn_, kMenuPath, &vtable, this)) {
    std::fputs("ds5-usbip-client tray : impossible d'exporter les objets D-Bus.\n", stderr);
    return false;
  }

  const int reply = d_.dbus_bus_request_name(conn_, bus_name_.c_str(), 0, &err);
  if (d_.dbus_error_is_set(&err)) d_.dbus_error_free(&err);
  if (reply != DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER && reply != DBUS_REQUEST_NAME_REPLY_ALREADY_OWNER) {
    std::fprintf(stderr, "ds5-usbip-client tray : nom D-Bus %s non obtenu.\n", bus_name_.c_str());
    return false;
  }
  return true;
}

bool Tray::register_with_watcher() {
  DBusMessage *msg = d_.dbus_message_new_method_call(kWatcherService, kWatcherPath, kWatcherIface,
                                                     "RegisterStatusNotifierItem");
  if (!msg) return false;
  DBusMessageIter it{};
  d_.dbus_message_iter_init_append(msg, &it);
  put_str(d_, &it, bus_name_);

  DBusError err;
  d_.dbus_error_init(&err);
  DBusMessage *reply = d_.dbus_connection_send_with_reply_and_block(conn_, msg, 1000, &err);
  d_.dbus_message_unref(msg);
  const bool ok = reply && d_.dbus_message_get_type(reply) == DBUS_MESSAGE_TYPE_METHOD_RETURN;
  if (reply) d_.dbus_message_unref(reply);
  if (d_.dbus_error_is_set(&err)) d_.dbus_error_free(&err);
  return ok;
}

void Tray::try_register(Clock::time_point now) {
  if (register_with_watcher()) {
    registered_ = true;
    return;
  }
  if (!warned_no_host_) {
    std::fputs("ds5-usbip-client tray : aucun hôte de notification (system tray) sur ce bureau. "
               "Sous GNOME, installez l'extension AppIndicator. Nouvel essai toutes les 5 s.\n",
               stderr);
    warned_no_host_ = true;
  }
  next_register_ = now + std::chrono::seconds(5);
}

// Tooltip lines of the settings the tray controls (intensity, speaker volume).
std::string settings_tooltip(const Snapshot &s) {
  return "Intensité des haptiques : ×" + gain_text(s.haptics_gain) + "\n" +
         "Haut-parleur : " + std::to_string(s.speaker_volume) + " %";
}

// Everything the menu shows; a change rebuilds the menu.
bool same_menu(const Snapshot &a, const Snapshot &b) {
  return a.status_line == b.status_line && a.running == b.running && a.paused == b.paused &&
         a.enabled == b.enabled && a.latency_ms == b.latency_ms && a.haptics_gain == b.haptics_gain &&
         a.speaker_volume == b.speaker_volume;
}

Snapshot Tray::make_snapshot() const {
  Snapshot s;
  s.enabled = run_command({"systemctl", "--user", "is-enabled", "--quiet", kUnit}, true) == 0;
  const Settings settings = load_settings(settings_path_);
  s.latency_ms = settings.latency_ms.value_or(20);
  s.haptics_gain = settings.haptics_gain.value_or(1.0f);
  s.speaker_volume = settings.speaker_volume.value_or(100);
  s.paused = settings.paused.value_or(false);

  // The daemon rewrites its status file every second: a fresh file means it runs.
  std::optional<Status> status;
  if (const auto text = read_file(status_path_)) status = parse_status_json(*text);
  const bool fresh = status && (unix_ms() - status->updated_ms < kFreshMs);
  s.running = fresh;
  if (!fresh) {
    s.tone = Tone::Gray;
    s.status_line = "Client arrêté";
    s.tooltip = "Client arrêté\n" + settings_tooltip(s);
    return s;
  }

  const JitterStats &j = status->jitter;
  // Gray also when the controller is off (the DS5Dongle leaves USB with it).
  if (!status->device_found) {
    s.tone = Tone::Gray;
    s.status_line = "Manette éteinte ou débranchée";
  } else if (status->paused) {
    s.tone = Tone::Orange;
    s.status_line = "En pause";
  } else if (j.playing) {
    s.tone = Tone::Green;
    s.status_line = "Manette : " + status->device + " — flux " + std::to_string(j.channels) + " canaux";
  } else {
    s.tone = Tone::Orange;
    s.status_line = "Manette prête, en attente du flux";
  }

  const unsigned channels = j.channels;
  s.tooltip = "Backend : " + (status->backend.empty() ? std::string("aucun") : status->backend) + "\n" +
              "Manette : " + (status->device_found ? status->device : std::string("non détectée")) + "\n" +
              "Canaux : " + std::to_string(channels) + "\n" +
              "Pertes : " + std::to_string(j.lost) + ", sous-alimentations : " +
              std::to_string(j.underruns) + "\n" +
              "Cible / remplissage : " + std::to_string(j.target_ms) + " / " +
              std::to_string(j.fill_ms) + " ms\n" + settings_tooltip(s);
  return s;
}

void Tray::refresh() {
  const Snapshot s = make_snapshot();
  const bool first = !have_snap_;
  const bool tone_changed = first || s.tone != snap_.tone;
  const bool tooltip_changed = first || s.tooltip != snap_.tooltip;
  const bool menu_changed = first || !same_menu(s, snap_);
  snap_ = s;
  have_snap_ = true;

  if (menu_changed) {
    menu_ = build_menu(snap_);
    ++revision_;
    emit_layout_updated();
  }
  if (tone_changed) emit_signal(kSniPath, kSniIface, "NewIcon");
  if (tooltip_changed) emit_signal(kSniPath, kSniIface, "NewToolTip");
}

void Tray::on_clicked(int32_t id) {
  const auto save = [this](std::string_view key, std::string_view value) {
    if (!store_setting(settings_path_, key, value)) {
      std::fputs("ds5-usbip-client tray : écriture des réglages impossible.\n", stderr);
    }
  };
  if (id >= kIdLatencyFirst && id < kIdLatencyFirst + static_cast<int32_t>(kLatencies.size())) {
    save("latency_ms", std::to_string(kLatencies[static_cast<size_t>(id - kIdLatencyFirst)]));
    return;
  }
  if (id >= kIdHapticsFirst && id < kIdHapticsFirst + static_cast<int32_t>(kHapticsChoices.size())) {
    save("haptics_gain", kHapticsChoices[static_cast<size_t>(id - kIdHapticsFirst)].setting);
    return;
  }
  if (id >= kIdSpeakerFirst && id < kIdSpeakerFirst + static_cast<int32_t>(kSpeakerChoices.size())) {
    save("speaker_volume", std::to_string(kSpeakerChoices[static_cast<size_t>(id - kIdSpeakerFirst)].percent));
    return;
  }
  switch (id) {
    case kIdPause:
      save("paused", snap_.paused ? "0" : "1");
      break;
    case kIdTest:
      spawn_detached({self_path(), "test"});
      break;
    case kIdAutostart:
      if (run_command({"systemctl", "--user", snap_.enabled ? "disable" : "enable", kUnit}, false) != 0) {
        std::fputs("ds5-usbip-client tray : systemctl a échoué.\n", stderr);
      }
      break;
    case kIdService:
      if (run_command({"systemctl", "--user", snap_.running ? "stop" : "start", kUnit}, false) != 0) {
        std::fputs("ds5-usbip-client tray : systemctl a échoué.\n", stderr);
      }
      break;
    case kIdJournal:
      open_journal_terminal();
      break;
    case kIdQuit:
      running_ = false;
      break;
    default:
      break;
  }
  // Show the new check marks at once instead of at the next 1 s poll.
  if (running_) refresh();
}

void Tray::send(DBusMessage *msg) {
  d_.dbus_connection_send(conn_, msg, nullptr);
  d_.dbus_message_unref(msg);
}

void Tray::reply_empty(DBusMessage *msg) {
  if (DBusMessage *reply = d_.dbus_message_new_method_return(msg)) send(reply);
}

void Tray::reply_error(DBusMessage *msg, const char *error_name) {
  if (DBusMessage *reply = d_.dbus_message_new_error(msg, error_name, "méthode non prise en charge")) {
    send(reply);
  }
}

void Tray::emit_signal(const char *path, const char *iface, const char *name) {
  if (DBusMessage *sig = d_.dbus_message_new_signal(path, iface, name)) send(sig);
}

void Tray::emit_layout_updated() {
  DBusMessage *sig = d_.dbus_message_new_signal(kMenuPath, kMenuIface, "LayoutUpdated");
  if (!sig) return;
  DBusMessageIter it{};
  d_.dbus_message_iter_init_append(sig, &it);
  put_u32(d_, &it, revision_);
  put_i32(d_, &it, 0);
  send(sig);

  // Hosts (Plasma's dbusmenu importer) only re-read the level named in
  // LayoutUpdated, so submenu items keep stale toggle states. Send the
  // properties of every item, then a LayoutUpdated per submenu.
  if (DBusMessage *props = d_.dbus_message_new_signal(kMenuPath, kMenuIface, "ItemsPropertiesUpdated")) {
    DBusMessageIter pit{};
    d_.dbus_message_iter_init_append(props, &pit);
    DBusMessageIter updated = open_container(d_, &pit, DBUS_TYPE_ARRAY, "(ia{sv})");
    std::vector<const MenuNode *> stack {&menu_};
    std::vector<int32_t> submenus;
    while (!stack.empty()) {
      const MenuNode *n = stack.back();
      stack.pop_back();
      if (n != &menu_) {
        DBusMessageIter st = open_container(d_, &updated, DBUS_TYPE_STRUCT, nullptr);
        put_i32(d_, &st, n->id);
        DBusMessageIter dict = open_container(d_, &st, DBUS_TYPE_ARRAY, "{sv}");
        for (const MenuProp &p : n->props) put_prop_entry(d_, &dict, p);
        close_container(d_, &st, &dict);
        close_container(d_, &updated, &st);
        if (!n->children.empty()) submenus.push_back(n->id);
      }
      for (const MenuNode &c : n->children) stack.push_back(&c);
    }
    close_container(d_, &pit, &updated);
    DBusMessageIter removed = open_container(d_, &pit, DBUS_TYPE_ARRAY, "(ias)");
    close_container(d_, &pit, &removed);
    send(props);
    for (int32_t id : submenus) {
      if (DBusMessage *sub = d_.dbus_message_new_signal(kMenuPath, kMenuIface, "LayoutUpdated")) {
        DBusMessageIter sit{};
        d_.dbus_message_iter_init_append(sub, &sit);
        put_u32(d_, &sit, revision_);
        put_i32(d_, &sit, id);
        send(sub);
      }
    }
  }
}

DBusHandlerResult Tray::handle_method(DBusMessage *msg) {
  constexpr DBusHandlerResult kPass = DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
  if (d_.dbus_message_get_type(msg) != DBUS_MESSAGE_TYPE_METHOD_CALL) return kPass;
  const char *path = d_.dbus_message_get_path(msg);
  const char *iface = d_.dbus_message_get_interface(msg);
  const char *member = d_.dbus_message_get_member(msg);
  if (!path || !iface || !member) return kPass;
  const bool sni = std::strcmp(path, kSniPath) == 0;
  const bool menu = std::strcmp(path, kMenuPath) == 0;
  if (!sni && !menu) return kPass;

  const std::string_view i = iface;
  const std::string_view m = member;
  if (i == kIntroIface && m == "Introspect") {
    if (DBusMessage *reply = d_.dbus_message_new_method_return(msg)) {
      DBusMessageIter it{};
      d_.dbus_message_iter_init_append(reply, &it);
      const char *xml = sni ? kSniXml : kMenuXml;
      d_.dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &xml);
      send(reply);
    }
  } else if (i == kPropsIface) {
    return handle_properties(msg, sni, m);
  } else if (sni && i == kSniIface) {
    // Activate, SecondaryActivate, ContextMenu, Scroll: no-op.
    if (m == "Activate" || m == "SecondaryActivate" || m == "ContextMenu" || m == "Scroll") {
      reply_empty(msg);
    } else {
      reply_error(msg, "org.freedesktop.DBus.Error.UnknownMethod");
    }
  } else if (menu && i == kMenuIface) {
    return handle_menu(msg, m);
  } else {
    reply_error(msg, "org.freedesktop.DBus.Error.UnknownMethod");
  }
  return DBUS_HANDLER_RESULT_HANDLED;
}

DBusHandlerResult Tray::handle_properties(DBusMessage *msg, bool sni, std::string_view member) {
  DBusMessageIter in{};
  d_.dbus_message_iter_init(msg, &in);
  std::string iface_name;
  if (!read_string(d_, &in, iface_name)) {
    reply_error(msg, "org.freedesktop.DBus.Error.InvalidArgs");
    return DBUS_HANDLER_RESULT_HANDLED;
  }

  DBusMessage *reply = d_.dbus_message_new_method_return(msg);
  if (!reply) return DBUS_HANDLER_RESULT_HANDLED;
  DBusMessageIter out{};
  d_.dbus_message_iter_init_append(reply, &out);

  if (member == "Get") {
    std::string name;
    if (!read_string(d_, &in, name) || !property_sig(sni, name)) {
      d_.dbus_message_unref(reply);
      reply_error(msg, "org.freedesktop.DBus.Error.UnknownProperty");
      return DBUS_HANDLER_RESULT_HANDLED;
    }
    DBusMessageIter var = open_container(d_, &out, DBUS_TYPE_VARIANT, property_sig(sni, name));
    put_property_value(d_, &var, sni, name, snap_.tone, snap_.tooltip);
    close_container(d_, &out, &var);
  } else if (member == "GetAll") {
    DBusMessageIter dict = open_container(d_, &out, DBUS_TYPE_ARRAY, "{sv}");
    const auto write_entry = [&](std::string_view name, const char *sig) {
      DBusMessageIter entry = open_container(d_, &dict, DBUS_TYPE_DICT_ENTRY, nullptr);
      std::string key(name);
      put_str(d_, &entry, key);
      DBusMessageIter var = open_container(d_, &entry, DBUS_TYPE_VARIANT, sig);
      put_property_value(d_, &var, sni, name, snap_.tone, snap_.tooltip);
      close_container(d_, &entry, &var);
      close_container(d_, &dict, &entry);
    };
    if (sni) {
      for (const PropDef &p : kSniProps) write_entry(p.name, p.sig);
    } else {
      for (const PropDef &p : kMenuProps) write_entry(p.name, p.sig);
    }
    close_container(d_, &out, &dict);
  } else {
    d_.dbus_message_unref(reply);
    reply_error(msg, "org.freedesktop.DBus.Error.UnknownMethod");
    return DBUS_HANDLER_RESULT_HANDLED;
  }
  send(reply);
  return DBUS_HANDLER_RESULT_HANDLED;
}

DBusHandlerResult Tray::handle_menu(DBusMessage *msg, std::string_view member) {
  DBusMessageIter in{};
  d_.dbus_message_iter_init(msg, &in);

  if (member == "GetLayout") {
    // The host asks for the subtree of parentId (a submenu when it is opened).
    int32_t parent_id = 0;
    read_i32(d_, &in, parent_id);
    const MenuNode *root = find_node(menu_, parent_id);
    if (!root) root = &menu_;
    DBusMessage *reply = d_.dbus_message_new_method_return(msg);
    if (!reply) return DBUS_HANDLER_RESULT_HANDLED;
    DBusMessageIter out{};
    d_.dbus_message_iter_init_append(reply, &out);
    put_u32(d_, &out, revision_);
    put_layout(d_, &out, *root);
    send(reply);
  } else if (member == "GetGroupProperties") {
    std::vector<int32_t> ids;
    std::vector<std::string> names;
    if (!read_i32_array(d_, &in, ids) || !read_string_array(d_, &in, names)) {
      reply_error(msg, "org.freedesktop.DBus.Error.InvalidArgs");
      return DBUS_HANDLER_RESULT_HANDLED;
    }
    DBusMessage *reply = d_.dbus_message_new_method_return(msg);
    if (!reply) return DBUS_HANDLER_RESULT_HANDLED;
    DBusMessageIter out{};
    d_.dbus_message_iter_init_append(reply, &out);
    DBusMessageIter arr = open_container(d_, &out, DBUS_TYPE_ARRAY, "(ia{sv})");
    for (int32_t id : ids) {
      if (const MenuNode *node = find_node(menu_, id)) put_group_entry(d_, &arr, *node, names);
    }
    close_container(d_, &out, &arr);
    send(reply);
  } else if (member == "GetProperty") {
    int32_t id = 0;
    std::string name;
    if (!read_i32(d_, &in, id) || !read_string(d_, &in, name)) {
      reply_error(msg, "org.freedesktop.DBus.Error.InvalidArgs");
      return DBUS_HANDLER_RESULT_HANDLED;
    }
    DBusMessage *reply = d_.dbus_message_new_method_return(msg);
    if (!reply) return DBUS_HANDLER_RESULT_HANDLED;
    DBusMessageIter out{};
    d_.dbus_message_iter_init_append(reply, &out);
    const MenuNode *node = find_node(menu_, id);
    const MenuProp *prop = node ? find_prop(*node, name) : nullptr;
    if (prop) {
      put_prop_variant(d_, &out, *prop);
    } else {
      DBusMessageIter var = open_container(d_, &out, DBUS_TYPE_VARIANT, "s");
      put_str(d_, &var, "");
      close_container(d_, &out, &var);
    }
    send(reply);
  } else if (member == "Event") {
    int32_t id = 0;
    std::string event_id;
    if (!read_i32(d_, &in, id) || !read_string(d_, &in, event_id)) {
      reply_error(msg, "org.freedesktop.DBus.Error.InvalidArgs");
      return DBUS_HANDLER_RESULT_HANDLED;
    }
    reply_empty(msg);
    if (event_id == "clicked") on_clicked(id);
  } else if (member == "EventGroup") {
    // Group events are not used by this menu: answer with an empty id list.
    DBusMessage *reply = d_.dbus_message_new_method_return(msg);
    if (!reply) return DBUS_HANDLER_RESULT_HANDLED;
    DBusMessageIter out{};
    d_.dbus_message_iter_init_append(reply, &out);
    put_int_array(d_, &out, {});
    send(reply);
  } else if (member == "AboutToShow") {
    DBusMessage *reply = d_.dbus_message_new_method_return(msg);
    if (!reply) return DBUS_HANDLER_RESULT_HANDLED;
    DBusMessageIter out{};
    d_.dbus_message_iter_init_append(reply, &out);
    put_bool(d_, &out, false);
    send(reply);
  } else if (member == "AboutToShowGroup") {
    DBusMessage *reply = d_.dbus_message_new_method_return(msg);
    if (!reply) return DBUS_HANDLER_RESULT_HANDLED;
    DBusMessageIter out{};
    d_.dbus_message_iter_init_append(reply, &out);
    put_int_array(d_, &out, {});
    put_int_array(d_, &out, {});
    send(reply);
  } else {
    reply_error(msg, "org.freedesktop.DBus.Error.UnknownMethod");
  }
  return DBUS_HANDLER_RESULT_HANDLED;
}

DBusHandlerResult Tray::handle_filter(DBusMessage *msg) {
  if (!d_.dbus_message_is_signal(msg, "org.freedesktop.DBus", "NameOwnerChanged")) {
    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
  }
  DBusMessageIter it{};
  d_.dbus_message_iter_init(msg, &it);
  std::string name;
  if (read_string(d_, &it, name) && name == kWatcherService) {
    // Watcher appeared, changed or vanished: register again right away.
    registered_ = false;
    next_register_ = Clock::now();
  }
  return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

DBusHandlerResult Tray::on_method(DBusConnection *, DBusMessage *msg, void *user) {
  return static_cast<Tray *>(user)->handle_method(msg);
}

DBusHandlerResult Tray::on_filter(DBusConnection *, DBusMessage *msg, void *user) {
  return static_cast<Tray *>(user)->handle_filter(msg);
}

}  // namespace

// A tray started outside the graphical session (ssh, systemd unit) has no
// display: take DISPLAY / WAYLAND_DISPLAY from the systemd user manager so
// "Ouvrir le journal" can still open a terminal.
void import_display_environment() {
  if (std::getenv("WAYLAND_DISPLAY") || std::getenv("DISPLAY")) return;
  FILE *f = popen("systemctl --user show-environment 2>/dev/null", "r");
  if (!f) return;
  char line[4096];
  while (std::fgets(line, sizeof line, f)) {
    std::string l(line);
    while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
    for (const char *key : {"DISPLAY", "WAYLAND_DISPLAY", "XAUTHORITY"}) {
      const std::string prefix = std::string(key) + "=";
      if (l.rfind(prefix, 0) == 0) setenv(key, l.c_str() + prefix.size(), 0);
    }
  }
  pclose(f);
}

int run_tray(const std::string &status_path, const std::string &settings_path) {
  import_display_environment();
  write_icon_theme();
  Tray tray(status_path, settings_path);
  return tray.run();
}

}  // namespace ds5client

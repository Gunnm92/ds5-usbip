// SPDX-License-Identifier: MIT
// "ds5-usbip-client install | uninstall | doctor": per user, no root.
#include "install.hpp"

#include <dbus/dbus.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "device_finder.hpp"
#include "dynlib.hpp"
#include "settings.hpp"

namespace ds5client {
namespace {

namespace fs = std::filesystem;

constexpr const char *kUnitName = "ds5-usbip-client.service";
constexpr const char *kBinName = "ds5-usbip-client";

// Installed locations, resolved from $HOME and $XDG_CONFIG_HOME.
struct InstallPaths {
  fs::path bin;
  fs::path unit;
  fs::path desktop;
  fs::path rule;
};

InstallPaths installed_paths() {
  const char *home_env = std::getenv("HOME");
  const fs::path home = home_env && *home_env ? fs::path(home_env) : fs::path(".");
  const char *xdg = std::getenv("XDG_CONFIG_HOME");
  const fs::path config = xdg && *xdg ? fs::path(xdg) : home / ".config";
  InstallPaths p;
  p.bin = home / ".local" / "bin" / kBinName;
  p.unit = config / "systemd" / "user" / kUnitName;
  p.desktop = config / "autostart" / "ds5-usbip-tray.desktop";
  p.rule = config / "wireplumber" / "wireplumber.conf.d" / "52-ds5-usbip-latency.conf";
  return p;
}

// Quotes a path for an ExecStart= / Exec= line when it has characters that
// would split it; % is doubled (systemd and desktop specifier escape).
std::string exec_word(const std::string &path) {
  const bool plain = path.find_first_of(" \t\"'\\$`%") == std::string::npos;
  if (plain) return path;
  std::string out = "\"";
  for (char c : path) {
    if (c == '"' || c == '\\' || c == '$' || c == '`') out += '\\';
    if (c == '%') {
      out += "%%";
      continue;
    }
    out += c;
  }
  out += '"';
  return out;
}

// Runs a command with fork/execvp (no shell). @return exit code, -1 on failure.
int run_command(const std::vector<std::string> &args, bool quiet) {
  std::vector<char *> argv;
  argv.reserve(args.size() + 1);
  for (const std::string &a : args) argv.push_back(const_cast<char *>(a.c_str()));
  argv.push_back(nullptr);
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

// Starts bin with "tray" in a new session, without waiting for it.
void spawn_tray(const std::string &bin) {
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
      execl(bin.c_str(), bin.c_str(), "tray", static_cast<char *>(nullptr));
      _exit(127);
    }
    _exit(0);
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
}

// PIDs of running "ds5-usbip-client tray" processes (other than this one).
std::vector<pid_t> tray_pids() {
  std::vector<pid_t> pids;
  std::error_code ec;
  for (const fs::directory_entry &entry : fs::directory_iterator("/proc", ec)) {
    const std::string name = entry.path().filename().string();
    if (name.empty() || name.find_first_not_of("0123456789") != std::string::npos) continue;
    const pid_t pid = static_cast<pid_t>(std::stol(name));
    if (pid == getpid()) continue;
    std::string raw;
    {
      std::FILE *f = std::fopen((entry.path() / "cmdline").c_str(), "rb");
      if (!f) continue;
      char buf[256];
      size_t n = 0;
      while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) raw.append(buf, n);
      std::fclose(f);
    }
    // argv is NUL-separated: argv[0] must end with our binary name, argv[1] is "tray".
    std::vector<std::string> argv;
    std::string_view rest = raw;
    while (!rest.empty()) {
      const size_t nul = rest.find('\0');
      argv.emplace_back(rest.substr(0, nul));
      if (nul == std::string_view::npos) break;
      rest.remove_prefix(nul + 1);
    }
    if (argv.size() < 2) continue;
    const std::string &argv0 = argv[0];
    const bool ours = argv0.size() >= std::strlen(kBinName) &&
                      argv0.compare(argv0.size() - std::strlen(kBinName), std::string::npos, kBinName) == 0;
    if (ours && argv[1] == "tray") pids.push_back(pid);
  }
  return pids;
}

bool write_text(const fs::path &path, const std::string &text) {
  std::error_code ec;
  fs::create_directories(path.parent_path(), ec);
  if (ec) return false;
  return write_file_atomically(path.string(), text);
}

// Copies the running binary to bin (tmp + rename, mode 0755). Skips when they are the same file.
bool install_binary(const std::string &self, const fs::path &bin) {
  std::error_code ec;
  if (fs::exists(bin, ec) && fs::equivalent(self, bin, ec) && !ec) return true;
  ec.clear();
  fs::create_directories(bin.parent_path(), ec);
  if (ec) return false;
  fs::path tmp = bin;
  tmp += ".tmp";
  fs::copy_file(self, tmp, fs::copy_options::overwrite_existing, ec);
  if (ec) return false;
  fs::permissions(tmp,
                  fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                      fs::perms::others_read | fs::perms::others_exec,
                  fs::perm_options::replace, ec);
  if (ec) {
    fs::remove(tmp, ec);
    return false;
  }
  fs::rename(tmp, bin, ec);
  if (ec) {
    fs::remove(tmp, ec);
    return false;
  }
  return true;
}

// Minimal libdbus surface for the doctor's tray-host check (loaded with dlopen).
struct DbusCalls {
#define DS5_DBUS_FN(name) std::add_pointer_t<decltype(::name)> name = nullptr;
  DS5_DBUS_FN(dbus_bus_get)
  DS5_DBUS_FN(dbus_message_new_method_call)
  DS5_DBUS_FN(dbus_message_iter_init_append)
  DS5_DBUS_FN(dbus_message_iter_append_basic)
  DS5_DBUS_FN(dbus_message_iter_init)
  DS5_DBUS_FN(dbus_message_iter_get_basic)
  DS5_DBUS_FN(dbus_connection_send_with_reply_and_block)
  DS5_DBUS_FN(dbus_message_get_type)
  DS5_DBUS_FN(dbus_message_unref)
  DS5_DBUS_FN(dbus_error_init)
  DS5_DBUS_FN(dbus_error_free)
  DS5_DBUS_FN(dbus_error_is_set)
#undef DS5_DBUS_FN
};

// @return true/false when the session bus answers, nullopt when libdbus or the bus is missing.
std::optional<bool> name_has_owner(const char *name) {
  DynLib lib("libdbus-1.so.3");
  if (!lib.ok()) return std::nullopt;
  DbusCalls d;
#define DS5_LOAD(fn) \
  if (!lib.get(d.fn, #fn)) return std::nullopt;
  DS5_LOAD(dbus_bus_get)
  DS5_LOAD(dbus_message_new_method_call)
  DS5_LOAD(dbus_message_iter_init_append)
  DS5_LOAD(dbus_message_iter_append_basic)
  DS5_LOAD(dbus_message_iter_init)
  DS5_LOAD(dbus_message_iter_get_basic)
  DS5_LOAD(dbus_connection_send_with_reply_and_block)
  DS5_LOAD(dbus_message_get_type)
  DS5_LOAD(dbus_message_unref)
  DS5_LOAD(dbus_error_init)
  DS5_LOAD(dbus_error_free)
  DS5_LOAD(dbus_error_is_set)
#undef DS5_LOAD

  DBusError err;
  d.dbus_error_init(&err);
  // The shared session connection is kept by libdbus; it is not unreferenced here.
  DBusConnection *conn = d.dbus_bus_get(DBUS_BUS_SESSION, &err);
  if (!conn) {
    if (d.dbus_error_is_set(&err)) d.dbus_error_free(&err);
    return std::nullopt;
  }
  DBusMessage *msg = d.dbus_message_new_method_call("org.freedesktop.DBus", "/org/freedesktop/DBus",
                                                    "org.freedesktop.DBus", "NameHasOwner");
  if (!msg) return std::nullopt;
  DBusMessageIter it{};
  d.dbus_message_iter_init_append(msg, &it);
  const char *arg = name;
  d.dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &arg);
  DBusMessage *reply = d.dbus_connection_send_with_reply_and_block(conn, msg, 1000, &err);
  d.dbus_message_unref(msg);

  std::optional<bool> result;
  if (reply && d.dbus_message_get_type(reply) == DBUS_MESSAGE_TYPE_METHOD_RETURN) {
    DBusMessageIter out{};
    d.dbus_message_iter_init(reply, &out);
    dbus_bool_t owned = 0;
    d.dbus_message_iter_get_basic(&out, &owned);
    result = owned != 0;
  }
  if (reply) d.dbus_message_unref(reply);
  if (d.dbus_error_is_set(&err)) d.dbus_error_free(&err);
  return result;
}

bool unit_active() { return run_command({"systemctl", "--user", "is-active", "--quiet", kUnitName}, true) == 0; }
bool unit_enabled() { return run_command({"systemctl", "--user", "is-enabled", "--quiet", kUnitName}, true) == 0; }

bool dynlib_loadable(const char *soname) {
  DynLib lib(soname);
  return lib.ok();
}

void print_check(bool ok, const std::string &text) {
  std::printf("%s %s\n", ok ? "[ok]" : "[!!]", text.c_str());
}

// Latency rule: 128-frame blocks for the DualSense ALSA sink (see client/wireplumber).
constexpr const char *kLatencyRule = R"CONF(# ds5-usbip — latence de la sortie du DS5Dongle (PC client)
#
# Blocs de 128 échantillons (2,7 ms) au lieu de 512 (10,7 ms) par défaut, sans
# marge ALSA : le délai propre du dongle passe d'environ 20 ms à environ 5 ms,
# ce qui permet au récepteur RTP (ds5-usbip-haptics.conf) de descendre à
# sess.latency.msec = 20. Validé le 23/11/2026 sur AIBox (plusieurs jeux,
# aucune erreur dans pw-top). En cas de craquements : 256.
#
# Installé par « ds5-usbip-client install --latency-rule » dans
# ~/.config/wireplumber/wireplumber.conf.d/52-ds5-usbip-latency.conf.
# Appliquer (hors session Moonlight) : systemctl --user restart wireplumber pipewire

monitor.alsa.rules = [
  {
    matches = [
      { api.alsa.card.name = "DualSense Wireless Controller", media.class = "Audio/Sink" }
    ]
    actions = {
      update-props = {
        api.alsa.period-size = 128
        api.alsa.headroom    = 0
        node.latency         = "128/48000"
      }
    }
  }
]
)CONF";

}  // namespace

std::string service_unit_text(const std::string &exe_path) {
  return "[Unit]\n"
         "Description=ds5-usbip-client : haptiques DualSense reçues de SteamBox\n"
         "After=pipewire.service\n"
         "Wants=pipewire.service\n"
         "\n"
         "[Service]\n"
         "ExecStart=" +
         exec_word(exe_path) +
         " run\n"
         "Restart=on-failure\n"
         "RestartSec=2\n"
         "\n"
         "[Install]\n"
         "WantedBy=default.target\n";
}

std::string autostart_desktop_text(const std::string &exe_path) {
  return "[Desktop Entry]\n"
         "Type=Application\n"
         "Name=DualSense haptiques\n"
         "Comment=Icône de ds5-usbip-client\n"
         "Exec=" +
         exec_word(exe_path) +
         " tray\n"
         "Icon=input-gaming\n"
         "X-GNOME-Autostart-enabled=true\n"
         "NoDisplay=false\n"
         "Terminal=false\n";
}

std::string latency_rule_text() { return kLatencyRule; }

int run_install(const InstallOptions &options) {
  const InstallPaths p = installed_paths();
  const std::string bin = p.bin.string();
  bool ok = true;

  if (!install_binary(options.self_path, p.bin)) {
    std::fprintf(stderr, "[!!] copie impossible vers %s\n", bin.c_str());
    return 1;
  }
  std::printf("[ok] binaire installé : %s\n", bin.c_str());

  if (write_text(p.unit, service_unit_text(bin))) {
    std::printf("[ok] service utilisateur : %s\n", p.unit.c_str());
  } else {
    std::fprintf(stderr, "[!!] écriture impossible : %s\n", p.unit.c_str());
    ok = false;
  }

  if (write_text(p.desktop, autostart_desktop_text(bin))) {
    std::printf("[ok] lancement automatique de l'icône : %s\n", p.desktop.c_str());
  } else {
    std::fprintf(stderr, "[!!] écriture impossible : %s\n", p.desktop.c_str());
    ok = false;
  }

  if (options.latency_rule) {
    if (write_text(p.rule, latency_rule_text())) {
      std::printf("[ok] règle de latence WirePlumber : %s\n", p.rule.c_str());
      std::puts("     Pour l'appliquer, hors session Moonlight : systemctl --user restart wireplumber pipewire");
    } else {
      std::fprintf(stderr, "[!!] écriture impossible : %s\n", p.rule.c_str());
      ok = false;
    }
  }

  if (options.start) {
    if (run_command({"systemctl", "--user", "daemon-reload"}, false) != 0) {
      std::fputs("[!!] systemctl --user daemon-reload a échoué\n", stderr);
      ok = false;
    }
    if (run_command({"systemctl", "--user", "enable", "--now", kUnitName}, false) == 0) {
      std::printf("[ok] service démarré et activé au lancement de la session\n");
    } else {
      std::fputs("[!!] activation du service impossible (voir systemctl --user status)\n", stderr);
      ok = false;
    }
    if (tray_pids().empty()) {
      spawn_tray(bin);
      std::puts("[ok] icône de notification lancée");
    } else {
      std::puts("[ok] icône de notification déjà en cours d'exécution");
    }
  } else {
    std::puts("Service non démarré (--no-start) : systemctl --user enable --now ds5-usbip-client.service");
  }

  std::puts("");
  std::puts("Ouvrez le port UDP 46100 dans le pare-feu, puis lancez « ds5-usbip-client doctor ».");
  return ok ? 0 : 1;
}

int run_uninstall() {
  const InstallPaths p = installed_paths();
  run_command({"systemctl", "--user", "disable", "--now", kUnitName}, true);

  for (pid_t pid : tray_pids()) kill(pid, SIGTERM);

  bool rule_removed = false;
  for (const fs::path &path : {p.unit, p.desktop, p.rule, p.bin}) {
    std::error_code ec;
    if (fs::remove(path, ec)) {
      std::printf("[ok] supprimé : %s\n", path.c_str());
      if (path == p.rule) rule_removed = true;
    }
  }
  run_command({"systemctl", "--user", "daemon-reload"}, true);

  std::puts("");
  std::puts("Désinstallation terminée. Le fichier de réglages (ds5-usbip-client.conf) est conservé.");
  if (rule_removed) {
    std::puts("Pour retirer la règle de latence : systemctl --user restart wireplumber pipewire");
  }
  return 0;
}

int run_doctor(unsigned port) {
  bool card_ok = false;
  bool backend_ok = false;
  bool port_ok = false;
  const bool active = unit_active();

  // Controller card.
  if (const auto card = find_controller_card()) {
    card_ok = true;
    print_check(true, "manette : carte ALSA hw:" + std::to_string(card->index) + " (" + card->name + ")");
  } else {
    print_check(false, "manette DS5Dongle / DualSense (usbid 054c:0ce6) ou DualSense Edge (054c:0df2) non détectée");
  }

  // PipeWire socket (informational) and libraries.
  const char *runtime = std::getenv("XDG_RUNTIME_DIR");
  if (runtime && *runtime && fs::exists(fs::path(runtime) / "pipewire-0")) {
    print_check(true, "socket PipeWire présent");
  } else {
    print_check(false, "socket PipeWire absent ($XDG_RUNTIME_DIR/pipewire-0)");
  }
  const bool pipewire_lib = dynlib_loadable("libpipewire-0.3.so.0");
  const bool alsa_lib = dynlib_loadable("libasound.so.2");
  print_check(pipewire_lib, "libpipewire-0.3.so.0 " + std::string(pipewire_lib ? "chargeable" : "absente"));
  print_check(alsa_lib, "libasound.so.2 " + std::string(alsa_lib ? "chargeable" : "absente"));
  backend_ok = pipewire_lib || alsa_lib;
  const bool dbus_lib = dynlib_loadable("libdbus-1.so.3");
  print_check(dbus_lib, "libdbus-1.so.3 " + std::string(dbus_lib ? "chargeable" : "absente"));

  // UDP port: free, or held by the running service.
  const int sock = socket(AF_INET, SOCK_DGRAM, 0);
  if (sock >= 0) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    const int bound = bind(sock, reinterpret_cast<sockaddr *>(&addr), sizeof addr);
    const int bind_errno = errno;
    close(sock);
    if (bound == 0) {
      port_ok = true;
      print_check(true, "port UDP " + std::to_string(port) + " libre");
    } else if (bind_errno == EADDRINUSE && active) {
      port_ok = true;
      print_check(true, "port UDP " + std::to_string(port) + " utilisé (sans doute par le service)");
    } else if (bind_errno == EADDRINUSE) {
      print_check(false, "port UDP " + std::to_string(port) + " occupé par un autre processus");
    } else {
      print_check(false, "port UDP " + std::to_string(port) + " inutilisable : " + std::strerror(bind_errno));
    }
  } else {
    print_check(false, "socket UDP impossible à créer");
  }

  // Service and tray host.
  print_check(active, std::string("service ") + kUnitName + (active ? " actif" : " inactif"));
  const bool enabled = unit_enabled();
  print_check(enabled, std::string("service ") + (enabled ? "activé" : "non activé") +
                           " au lancement de la session");
  const auto host = name_has_owner("org.kde.StatusNotifierWatcher");
  if (host) {
    print_check(*host, std::string("hôte d'icônes de notification ") +
                           (*host ? "présent" : "absent (GNOME : extension AppIndicator requise)"));
  } else {
    print_check(false, "hôte d'icônes de notification : bus de session injoignable");
  }

  std::puts("");
  std::puts("Rappels :");
  std::printf("  - le DS5Dongle doit être en mode « Off » pour les haptiques natives ;\n");
  std::printf("  - le port UDP %u doit être ouvert dans le pare-feu.\n", port);

  return (card_ok && backend_ok && port_ok) ? 0 : 1;
}

}  // namespace ds5client

// SPDX-License-Identifier: MIT
#include "device_finder.hpp"

#include <alsa/asoundlib.h>

#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>

#include "dynlib.hpp"

namespace ds5client {
namespace {

// DualSense (0ce6, also DS5Dongle) and DualSense Edge (0df2).
constexpr std::string_view kControllerUsbIds[] = {"054c:0ce6", "054c:0df2"};
constexpr int kMaxCards = 32;

// Reads a small text file (sysfs or procfs entry) and strips surrounding blanks.
std::optional<std::string> read_trimmed(const std::string &path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return std::nullopt;
  std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  constexpr std::string_view blanks = " \t\r\n";
  const auto first = text.find_first_not_of(blanks);
  if (first == std::string::npos) return std::string();
  const auto last = text.find_last_not_of(blanks);
  return text.substr(first, last - first + 1);
}

bool is_controller_usbid(const std::string &usbid) {
  for (const std::string_view id : kControllerUsbIds) {
    if (usbid == id) return true;
  }
  return false;
}

// alsa-lib mixer entry points, resolved by name (no link dependency).
struct MixerApi {
  int (*mixer_open)(snd_mixer_t **, int) = nullptr;
  int (*mixer_attach)(snd_mixer_t *, const char *) = nullptr;
  int (*selem_register)(snd_mixer_t *, struct snd_mixer_selem_regopt *, snd_mixer_class_t **) = nullptr;
  int (*mixer_load)(snd_mixer_t *) = nullptr;
  snd_mixer_elem_t *(*first_elem)(snd_mixer_t *) = nullptr;
  snd_mixer_elem_t *(*elem_next)(snd_mixer_elem_t *) = nullptr;
  int (*has_playback_volume)(snd_mixer_elem_t *) = nullptr;
  int (*has_playback_switch)(snd_mixer_elem_t *) = nullptr;
  int (*get_playback_volume_range)(snd_mixer_elem_t *, long *, long *) = nullptr;
  int (*set_playback_volume_all)(snd_mixer_elem_t *, long) = nullptr;
  int (*set_playback_switch_all)(snd_mixer_elem_t *, int) = nullptr;
  int (*mixer_close)(snd_mixer_t *) = nullptr;
};

const DynLib &alsa_lib() {
  static const DynLib lib("libasound.so.2");
  return lib;
}

bool load_mixer_api(const DynLib &lib, MixerApi &api) {
  return lib.get(api.mixer_open, "snd_mixer_open") &&
         lib.get(api.mixer_attach, "snd_mixer_attach") &&
         lib.get(api.selem_register, "snd_mixer_selem_register") &&
         lib.get(api.mixer_load, "snd_mixer_load") &&
         lib.get(api.first_elem, "snd_mixer_first_elem") &&
         lib.get(api.elem_next, "snd_mixer_elem_next") &&
         lib.get(api.has_playback_volume, "snd_mixer_selem_has_playback_volume") &&
         lib.get(api.has_playback_switch, "snd_mixer_selem_has_playback_switch") &&
         lib.get(api.get_playback_volume_range, "snd_mixer_selem_get_playback_volume_range") &&
         lib.get(api.set_playback_volume_all, "snd_mixer_selem_set_playback_volume_all") &&
         lib.get(api.set_playback_switch_all, "snd_mixer_selem_set_playback_switch_all") &&
         lib.get(api.mixer_close, "snd_mixer_close");
}

}  // namespace

std::optional<AlsaCard> find_controller_card(const std::string &proc_root) {
  for (int n = 0; n < kMaxCards; ++n) {
    const std::string card = proc_root + "/card" + std::to_string(n);
    const auto usbid = read_trimmed(card + "/usbid");
    if (!usbid || !is_controller_usbid(*usbid)) continue;
    AlsaCard found;
    found.index = n;
    found.name = read_trimmed(card + "/id").value_or("");
    return found;
  }
  return std::nullopt;
}

bool set_card_volume_max(int index) {
  MixerApi api;
  if (!alsa_lib().ok() || !load_mixer_api(alsa_lib(), api)) return false;

  const std::string device = "hw:" + std::to_string(index);
  snd_mixer_t *mixer = nullptr;
  if (api.mixer_open(&mixer, 0) < 0) return false;

  bool ok = api.mixer_attach(mixer, device.c_str()) >= 0 &&
            api.selem_register(mixer, nullptr, nullptr) >= 0 &&
            api.mixer_load(mixer) >= 0;
  if (ok) {
    for (snd_mixer_elem_t *elem = api.first_elem(mixer); elem; elem = api.elem_next(elem)) {
      if (api.has_playback_volume(elem)) {
        long low = 0;
        long high = 0;
        if (api.get_playback_volume_range(elem, &low, &high) >= 0) {
          api.set_playback_volume_all(elem, high);
        }
      }
      if (api.has_playback_switch(elem)) {
        api.set_playback_switch_all(elem, 1);
      }
    }
  }
  api.mixer_close(mixer);
  return ok;
}

}  // namespace ds5client

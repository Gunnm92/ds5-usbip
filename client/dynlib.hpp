// SPDX-License-Identifier: MIT
// Loads a shared library at run time so the binary has no hard dependency on
// PipeWire, ALSA or D-Bus.
#pragma once

#include <dlfcn.h>

#include <string>

namespace ds5client {

  class DynLib {
  public:
    explicit DynLib(const char *soname) : handle_(dlopen(soname, RTLD_NOW | RTLD_LOCAL)) {}
    ~DynLib() { if (handle_) dlclose(handle_); }
    DynLib(const DynLib &) = delete;
    DynLib &operator=(const DynLib &) = delete;
    bool ok() const { return handle_ != nullptr; }
    /** @brief Looks up name and stores it in fn; returns false (fn = nullptr) if missing. */
    template<typename F>
    bool get(F &fn, const char *name) const {
      fn = handle_ ? reinterpret_cast<F>(dlsym(handle_, name)) : nullptr;
      return fn != nullptr;
    }

  private:
    void *handle_;
  };

}  // namespace ds5client

#pragma once
// The GLib half of plugins on Linux, built into libflutter_linux_gtk.so
// (plugins_glib.cc) and opened by the runner when an app has native
// plugins: the runner itself links no GLib, so it starts where there is
// none (a container, the iPad's Linux). The library is the runner's own,
// from the same build, beside it; plugins link against it by its soname.
#if RACCOON_HAS_PLUGINS && !defined(__APPLE__) && !defined(_WIN32)
#include <poll.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "flutter_embedder.h"
#include "plugins.h"

namespace raccoon::linux_plugins {

// The plugins' registrar, over the runner's bridge.
class Host {
 public:
  virtual ~Host() = default;
  // Opens |library| into the process's global scope and calls |symbol| on
  // the registrar. False with the loader's reason.
  virtual bool Load(const std::string& library, const std::string& symbol,
                    std::string* error) = 0;
  virtual bool HandleMessage(const std::string& channel, const uint8_t* data, size_t size,
                             const FlutterPlatformMessageResponseHandle* handle) = 0;
  virtual bool PopulateTexture(int64_t texture_id, size_t width, size_t height,
                               FlutterOpenGLTexture* out) = 0;
};

// GLib's default main context, pumped from the runner's loop (glib_pump.h).
class Pump {
 public:
  virtual ~Pump() = default;
  virtual void Prepare(std::vector<pollfd>& fds, int& timeout_ms) = 0;
  virtual void Dispatch(const pollfd* fds, size_t count) = 0;
  virtual void SetModalTurn(std::function<void()> turn) = 0;
  // Quits those of |loops| (GMainLoops, innermost last) that run on the
  // pump's context, innermost first.
  virtual void EndNestedLoops(const std::vector<void*>& loops) = 0;
};

// Raised when the table changes; a library from another build is refused.
constexpr uint32_t kApiVersion = 1;

struct Api {
  uint32_t version;
  Host* (*new_host)(PluginHost::Bridge bridge);
  Pump* (*new_pump)();
};

// The library's table, opened once; null, with why, when the library or
// what it needs (GLib) is not there.
const Api* Open(std::string* error);

}  // namespace raccoon::linux_plugins

// What the library exports, and the runner looks up.
#define RACCOON_LINUX_PLUGINS_SYMBOL "raccoon_linux_plugins"
#endif  // RACCOON_HAS_PLUGINS && !__APPLE__ && !_WIN32

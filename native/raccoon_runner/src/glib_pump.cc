#if RACCOON_HAS_PLUGINS && !defined(__APPLE__) && !defined(_WIN32)
#include "glib_pump.h"

#include <dlfcn.h>

#include <cstdio>
#include <cstdlib>

#include "plugins_linux_api.h"

namespace {

// The GLib loops running on this thread, innermost last.
thread_local std::vector<void*> running_loops;

}  // namespace

// The runner's g_main_loop_run comes before GLib's, for plugins and the
// libraries they call (gtk_dialog_run and gtk_native_dialog_run run one):
// GLib gives no other way to the loop a dialog runs, which a stop must end.
// The runner links no GLib: GLib's own is found once a plugin runs a loop,
// GLib loaded by then.
extern "C" void g_main_loop_run(void* loop) {
  using Run = void (*)(void*);
  static const Run run = reinterpret_cast<Run>(dlsym(RTLD_NEXT, "g_main_loop_run"));
  if (run == nullptr) {
    std::fprintf(stderr, "🦝 GLib's g_main_loop_run not found: %s\n", dlerror());
    std::abort();
  }
  running_loops.push_back(loop);
  run(loop);
  running_loops.pop_back();
}

namespace raccoon {

GlibPump::GlibPump(EventLoop& loop) : loop_(loop) {
  const linux_plugins::Api* api = linux_plugins::Open(nullptr);
  if (api == nullptr) return;
  impl_.reset(api->new_pump());
  loop_.SetExternal(
      [this](std::vector<pollfd>& fds, int& timeout_ms) { impl_->Prepare(fds, timeout_ms); },
      [this](const pollfd* fds, size_t count) { impl_->Dispatch(fds, count); });
}

GlibPump::~GlibPump() {
  if (!impl_) return;
  loop_.SetExternal(nullptr, nullptr);
}

void GlibPump::SetModalTurn(std::function<void()> turn) {
  if (impl_) impl_->SetModalTurn(std::move(turn));
}

void GlibPump::EndNestedLoops() {
  if (impl_) impl_->EndNestedLoops(running_loops);
}

}  // namespace raccoon
#endif  // RACCOON_HAS_PLUGINS && !__APPLE__ && !_WIN32

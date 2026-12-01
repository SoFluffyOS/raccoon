#pragma once
// GLib's main context, pumped from the runner's own loop: plugins post
// idles, run GTasks and talk GDBus on it. The context's descriptors and
// timeout join each poll of the loop; its sources are dispatched after.
//
// A plugin's nested main loop (gtk_dialog_run, gtk_native_dialog_run, a
// g_main_loop_run of its own) iterates the context itself until it ends,
// which holds the runner's loop. A source of the pump's, which wants to
// run only in an iteration the pump did not start, takes the loop's turns
// meanwhile.
#if RACCOON_HAS_PLUGINS && !defined(__APPLE__) && !defined(_WIN32)
#include <functional>
#include <memory>
#include <vector>

#include "event_loop.h"

namespace raccoon {

namespace linux_plugins {
class Pump;
}  // namespace linux_plugins

class GlibPump {
 public:
  // Takes the default context for the calling thread and hooks |loop|;
  // does nothing where libflutter_linux_gtk.so or GLib is missing.
  explicit GlibPump(EventLoop& loop);
  ~GlibPump();
  GlibPump(const GlibPump&) = delete;
  GlibPump& operator=(const GlibPump&) = delete;

  // What a turn of the runner's loop is, for while a nested loop holds it:
  // its work, then a look at the descriptors without waiting.
  void SetModalTurn(std::function<void()> turn);

  // Told to stop while nested loops hold the runner's: each loop of the
  // context running on this thread is asked to end, innermost first, and
  // the runner's own loop acts on the stop once they have. A loop the
  // plugin turns by hand (g_main_context_iteration) isn't one of them.
  void EndNestedLoops();

 private:
  EventLoop& loop_;
  // libflutter_linux_gtk.so's, over GLib (plugins_glib.cc).
  std::unique_ptr<linux_plugins::Pump> impl_;
};

}  // namespace raccoon
#else
namespace raccoon {
// Without plugins there is nothing to pump; the type stays so main names
// it either way.
class GlibPump {};
}  // namespace raccoon
#endif  // RACCOON_HAS_PLUGINS && !__APPLE__ && !_WIN32

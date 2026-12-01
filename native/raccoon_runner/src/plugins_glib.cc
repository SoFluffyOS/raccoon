// The GLib half of plugins on Linux (plugins_linux_api.h): built into
// libflutter_linux_gtk.so, hidden but for its table, and opened by the
// runner. GObject plugins on the vendored flutter_linux, and GLib's main
// context pumped from the runner's loop.
#include "plugins_linux_api.h"

#include <dlfcn.h>
#include <glib-object.h>
#include <glib.h>

#include <cstdio>

#include "flutter/shell/platform/linux/fl_binary_messenger_private.h"
#include "flutter/shell/platform/linux/fl_engine_private.h"
#include "flutter/shell/platform/linux/fl_pixel_buffer_texture_private.h"
#include "flutter/shell/platform/linux/fl_plugin_registrar_private.h"
#include "flutter/shell/platform/linux/fl_texture_gl_private.h"
#include "flutter/shell/platform/linux/fl_texture_registrar_private.h"
#include "flutter/shell/platform/linux/public/flutter_linux/fl_plugin_registrar.h"

namespace raccoon::linux_plugins {

namespace {

// GTK, set up once a plugin's library has brought it in, before that
// plugin registers: plugins that open dialogs want it up. The runner itself
// does not link it, so an app whose plugins don't use it never loads it
// (#223).
void InitGtkIfLoaded() {
  static bool done = false;
  if (done) return;
  void* gtk = dlopen("libgtk-3.so.0", RTLD_NOW | RTLD_NOLOAD);
  if (gtk == nullptr) return;
  done = true;
  using InitCheck = int (*)(int*, char***);
  auto init = reinterpret_cast<InitCheck>(dlsym(gtk, "gtk_init_check"));
  if (init == nullptr || !init(nullptr, nullptr)) {
    std::fprintf(stderr, "🦝 no display for GTK; plugins that open windows will not\n");
  }
}

class GlibHost final : public Host {
 public:
  explicit GlibHost(PluginHost::Bridge bridge) : bridge_(std::move(bridge)) {
    c_bridge_.send_platform_message = SendPlatformMessage;
    c_bridge_.send_platform_message_response = SendPlatformMessageResponse;
    c_bridge_.register_external_texture = RegisterExternalTexture;
    c_bridge_.mark_texture_frame_available = MarkTextureFrameAvailable;
    c_bridge_.unregister_external_texture = UnregisterExternalTexture;
    engine_ = fl_engine_new_raccoon(&c_bridge_, this);
    messenger_ = FL_BINARY_MESSENGER(g_object_ref(fl_engine_get_binary_messenger(engine_)));
    textures_ = FL_TEXTURE_REGISTRAR(g_object_ref(fl_engine_get_texture_registrar(engine_)));
    // No view: the app's window is the client's pane.
    registrar_ = fl_plugin_registrar_new(nullptr, messenger_, textures_);
  }

  ~GlibHost() override {
    // The libraries stay mapped: a plugin's objects may outlive this, and
    // the engine with them, which a plugin thread or a reply still to come
    // can keep. What they call on it from now on does nothing.
    fl_engine_raccoon_detach(engine_);
    g_clear_object(&registrar_);
    g_clear_object(&textures_);
    g_clear_object(&messenger_);
    g_clear_object(&engine_);
  }

  bool Load(const std::string& library, const std::string& symbol,
            std::string* error) override {
    // Global, as a desktop app's executable links its plugins: their
    // symbols are the process's. sqlite3 looks for sqlite3_flutter_libs'
    // build there (DynamicLibrary.executable()), and with RTLD_LOCAL fell
    // back to a libsqlite3.so the system may not have (#363).
    void* handle = dlopen(library.c_str(), RTLD_NOW | RTLD_GLOBAL);
    if (handle == nullptr) {
      *error = dlerror();
      return false;
    }
    using Register = void (*)(FlPluginRegistrar*);
    auto register_plugin = reinterpret_cast<Register>(dlsym(handle, symbol.c_str()));
    if (register_plugin == nullptr) {
      *error = "no " + symbol + " in " + library;
      return false;
    }
    InitGtkIfLoaded();
    register_plugin(registrar_);
    return true;
  }

  bool HandleMessage(const std::string& channel, const uint8_t* data, size_t size,
                     const FlutterPlatformMessageResponseHandle* handle) override {
    return fl_engine_raccoon_handle_platform_message(engine_, channel.c_str(), data, size,
                                                     handle);
  }

  bool PopulateTexture(int64_t texture_id, size_t width, size_t height,
                       FlutterOpenGLTexture* out) override {
    // A reference of the populate's own: the plugin may let the texture go
    // on its thread meanwhile. Until it is taken the registrar's holds, as
    // an unregister takes one of ours before the registrar drops its own
    // (UnregisterExternalTexture), so the pointer the lookup gave stays
    // good (#123).
    FlTexture* found = fl_texture_registrar_lookup_texture(textures_, texture_id);
    if (found == nullptr) return false;
    g_autoptr(FlTexture) texture = FL_TEXTURE(g_object_ref(found));
    g_autoptr(GError) error = nullptr;
    gboolean ok = FALSE;
    if (FL_IS_TEXTURE_GL(texture)) {
      ok = fl_texture_gl_populate(FL_TEXTURE_GL(texture), static_cast<uint32_t>(width),
                                  static_cast<uint32_t>(height), out, &error);
    } else if (FL_IS_PIXEL_BUFFER_TEXTURE(texture)) {
      ok = fl_pixel_buffer_texture_populate(FL_PIXEL_BUFFER_TEXTURE(texture),
                                            static_cast<uint32_t>(width),
                                            static_cast<uint32_t>(height), out, &error);
    }
    if (!ok && error != nullptr) {
      std::fprintf(stderr, "🦝 texture %ld: %s\n", static_cast<long>(texture_id),
                   error->message);
    }
    return ok;
  }

 private:
  static void SendPlatformMessage(gpointer user_data, const gchar* channel,
                                  const uint8_t* data, size_t size, FlRaccoonReply reply,
                                  gpointer reply_data) {
    auto* self = static_cast<GlibHost*>(user_data);
    std::function<void(const uint8_t*, size_t)> on_reply;
    if (reply != nullptr) {
      on_reply = [reply, reply_data](const uint8_t* answer, size_t answer_size) {
        reply(answer, answer_size, reply_data);
      };
    }
    self->bridge_.send(channel, data, size, std::move(on_reply));
  }

  static gboolean SendPlatformMessageResponse(gpointer user_data,
                                              const FlutterPlatformMessageResponseHandle* handle,
                                              const uint8_t* data, size_t size) {
    static_cast<GlibHost*>(user_data)->bridge_.respond(handle, data, size);
    return TRUE;
  }

  static gboolean RegisterExternalTexture(gpointer user_data, int64_t texture_id) {
    return static_cast<GlibHost*>(user_data)->bridge_.register_texture(texture_id);
  }

  static gboolean MarkTextureFrameAvailable(gpointer user_data, int64_t texture_id) {
    return static_cast<GlibHost*>(user_data)->bridge_.mark_texture_frame_available(texture_id);
  }

  static gboolean UnregisterExternalTexture(gpointer user_data, int64_t texture_id) {
    auto* self = static_cast<GlibHost*>(user_data);
    // Still the registrar's here: it drops its reference once this
    // returns. One of ours keeps the texture to the raster thread, after
    // what the engine has queued there: a populate under way finishes with
    // it, and the texture goes there, the GL context current, so a
    // pixel-buffer texture's GL name is deleted in it rather than wherever
    // the plugin let go (#123). fl_texture_registrar_unregister_texture
    // calls this before it takes the texture out of its table.
    FlTexture* texture = fl_texture_registrar_lookup_texture(self->textures_, texture_id);
    if (texture != nullptr) g_object_ref(texture);
    const gboolean ok = self->bridge_.unregister_texture(texture_id);
    if (texture != nullptr &&
        !(self->bridge_.post_render_task &&
          self->bridge_.post_render_task([texture] { g_object_unref(texture); }))) {
      // No engine to run it, and none to draw the texture either.
      g_object_unref(texture);
    }
    return ok;
  }

  PluginHost::Bridge bridge_;
  FlRaccoonBridge c_bridge_{};
  FlEngine* engine_ = nullptr;
  FlBinaryMessenger* messenger_ = nullptr;
  FlTextureRegistrar* textures_ = nullptr;
  FlPluginRegistrar* registrar_ = nullptr;
};

// How often a nested loop's source takes a turn: under a 60 Hz frame.
constexpr gint64 kModalTurnMicros = 8000;

class GlibPump final : public Pump {
 public:
  GlibPump() : context_(g_main_context_default()) {
    g_main_context_acquire(context_);
    static GSourceFuncs funcs = {ModalPrepare, ModalCheck, ModalDispatch, nullptr, nullptr,
                                 nullptr};
    modal_ = g_source_new(&funcs, sizeof(ModalSource));
    reinterpret_cast<ModalSource*>(modal_)->pump = this;
    reinterpret_cast<ModalSource*>(modal_)->due = 0;
    // GLib holds back a source while it is dispatched; this one must run
    // in a loop started inside its own turn.
    g_source_set_can_recurse(modal_, TRUE);
    g_source_attach(modal_, context_);
  }

  ~GlibPump() override {
    g_source_destroy(modal_);
    g_source_unref(modal_);
    g_main_context_release(context_);
  }

  void SetModalTurn(std::function<void()> turn) override { turn_ = std::move(turn); }

  void EndNestedLoops(const std::vector<void*>& loops) override {
    for (auto it = loops.rbegin(); it != loops.rend(); ++it) {
      auto* loop = static_cast<GMainLoop*>(*it);
      if (g_main_loop_get_context(loop) == context_) g_main_loop_quit(loop);
    }
  }

  void Prepare(std::vector<pollfd>& fds, int& timeout_ms) override {
    // A turn from the modal source: the descriptors only, the context is
    // the nested loop's.
    if (turning_ > 0) return;
    own_ = true;
    g_main_context_prepare(context_, &priority_);
    gint glib_timeout = -1;
    if (fds_.empty()) fds_.resize(8);
    gint count = g_main_context_query(context_, priority_, &glib_timeout, fds_.data(),
                                      static_cast<gint>(fds_.size()));
    if (static_cast<size_t>(count) > fds_.size()) {
      fds_.resize(count);
      count = g_main_context_query(context_, priority_, &glib_timeout, fds_.data(),
                                   static_cast<gint>(fds_.size()));
    }
    own_ = false;
    fds_.resize(count);
    for (const GPollFD& fd : fds_) {
      fds.push_back({fd.fd, static_cast<short>(fd.events), 0});
    }
    if (glib_timeout >= 0 && (timeout_ms < 0 || glib_timeout < timeout_ms)) {
      timeout_ms = glib_timeout;
    }
  }

  void Dispatch(const pollfd* fds, size_t count) override {
    if (turning_ > 0) return;
    for (size_t i = 0; i < count && i < fds_.size(); ++i) {
      fds_[i].revents = static_cast<gushort>(fds[i].revents);
    }
    own_ = true;
    const bool ready =
        g_main_context_check(context_, priority_, fds_.data(), static_cast<gint>(fds_.size()));
    own_ = false;
    // A source dispatched here may run a nested loop: its iterations are
    // not the pump's.
    if (ready) g_main_context_dispatch(context_);
  }

 private:
  struct ModalSource {
    GSource source;
    GlibPump* pump;
    gint64 due;
  };

  // Ready only in an iteration the pump did not start, every few
  // milliseconds; in the pump's own it neither runs nor shortens the wait.
  static gboolean ModalPrepare(GSource* source, gint* timeout) {
    auto* modal = reinterpret_cast<ModalSource*>(source);
    *timeout = -1;
    if (modal->pump->own_ || !modal->pump->turn_) return FALSE;
    const gint64 left = modal->due - g_source_get_time(source);
    if (left <= 0) return TRUE;
    *timeout = static_cast<gint>((left + 999) / 1000);
    return FALSE;
  }

  static gboolean ModalCheck(GSource* source) {
    auto* modal = reinterpret_cast<ModalSource*>(source);
    return !modal->pump->own_ && modal->pump->turn_ &&
           g_source_get_time(source) >= modal->due;
  }

  // A turn's own look at the descriptors leaves the context alone, so the
  // source runs inside a turn only from a nested loop the turn started: a
  // second dialog, opened by a call the first one's loop took, holds that
  // turn as the first held the runner's loop, and takes turns of its own
  // meanwhile.
  static gboolean ModalDispatch(GSource* source, GSourceFunc, gpointer) {
    auto* modal = reinterpret_cast<ModalSource*>(source);
    GlibPump* pump = modal->pump;
    modal->due = g_source_get_time(source) + kModalTurnMicros;
    ++pump->turning_;
    pump->turn_();
    --pump->turning_;
    return G_SOURCE_CONTINUE;
  }

  GMainContext* context_;
  int priority_ = 0;
  std::vector<GPollFD> fds_;
  std::function<void()> turn_;
  GSource* modal_ = nullptr;
  // In the pump's own prepare or check: an iteration of the runner's loop,
  // not a nested one.
  bool own_ = false;
  // How many turns taken from the modal source are under way, one inside
  // another when a dialog opens over a dialog: the loop's look at its
  // descriptors then leaves the context to the nested loop.
  int turning_ = 0;
};

Host* NewHost(PluginHost::Bridge bridge) { return new GlibHost(std::move(bridge)); }

Pump* NewPump() { return new GlibPump(); }

const Api kApi{kApiVersion, NewHost, NewPump};

}  // namespace

}  // namespace raccoon::linux_plugins

extern "C" __attribute__((visibility("default"))) const raccoon::linux_plugins::Api*
raccoon_linux_plugins() {
  // Plugins that draw GL textures call epoxy without always linking it, as
  // Flutter's own library brings it in. Opened into the global scope where
  // it is installed, as linking it did; without it those plugins fail to
  // load and say so, and the rest load.
  static const bool epoxy = dlopen("libepoxy.so.0", RTLD_NOW | RTLD_GLOBAL) != nullptr;
  (void)epoxy;
  return &raccoon::linux_plugins::kApi;
}

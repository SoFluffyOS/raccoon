// Two plugins for the tests, from this one file. raccoon_plain calls no GTK
// and doesn't link it; raccoon_gtk (RACCOON_TEST_GTK) asks GTK its version
// as it registers, so it needs GTK to load. Where there is none (or
// RACCOON_GTK=off) the first loads and the second is left out. Each answers
// "ping" on its own channel with "pong".
#include <flutter_linux/flutter_linux.h>
#if RACCOON_TEST_GTK
#include <gtk/gtk.h>
#define RACCOON_TEST_NAME "raccoon_gtk"
#define RACCOON_TEST_REGISTER raccoon_gtk_plugin_register_with_registrar
#else
#define RACCOON_TEST_NAME "raccoon_plain"
#define RACCOON_TEST_REGISTER raccoon_plain_plugin_register_with_registrar
#endif

namespace {

void OnCall(FlMethodChannel*, FlMethodCall* call, gpointer) {
  g_autoptr(FlMethodResponse) response = nullptr;
  if (g_strcmp0(fl_method_call_get_name(call), "ping") == 0) {
    g_autoptr(FlValue) pong = fl_value_new_string("pong");
    response = FL_METHOD_RESPONSE(fl_method_success_response_new(pong));
  } else {
    response = FL_METHOD_RESPONSE(fl_method_not_implemented_response_new());
  }
  fl_method_call_respond(call, response, nullptr);
}

}  // namespace

extern "C" __attribute__((visibility("default"))) void RACCOON_TEST_REGISTER(
    FlPluginRegistrar* registrar) {
#if RACCOON_TEST_GTK
  g_message("raccoon_gtk: GTK %u", gtk_get_major_version());
#endif
  g_autoptr(FlStandardMethodCodec) codec = fl_standard_method_codec_new();
  // Kept for the process's life, as the plugin is.
  FlMethodChannel* channel =
      fl_method_channel_new(fl_plugin_registrar_get_messenger(registrar), RACCOON_TEST_NAME,
                            FL_METHOD_CODEC(codec));
  fl_method_channel_set_method_call_handler(channel, OnCall, nullptr, nullptr);
}

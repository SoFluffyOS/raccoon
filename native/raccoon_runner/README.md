# raccoon_runner

[![CI](https://github.com/SoFluffyOS/raccoon/actions/workflows/runner-ci.yml/badge.svg)](https://github.com/SoFluffyOS/raccoon/actions/workflows/runner-ci.yml)

The Raccoon runtime's runner: hosts a Flutter app on the C embedder API, for
Lumide. Part of the [raccoon](https://github.com/SoFluffyOS/raccoon) repository at `native/raccoon_runner`; Lumide and the simulator take that repository as a git submodule.

## What it does

- Loads the prebuilt debug embedder for the active SDK's engine revision at
  run time (`tool/engine_dir.sh` downloads it: `libflutter_engine.so` on
  Linux, `FlutterEmbedder.framework` on macOS, `flutter_engine.dll` on
  Windows), so one runner binary serves several runtimes. Once per engine
  revision: on Linux and macOS the device's ping starts the download when
  the engine is missing, so on a first run it overlaps the tool's compile
  (#368); `tool/raccoon-device install` waits for that download, or makes
  its own while the plugins build, and `run` when install didn't (#352).
  One download of an engine goes at a time.
- Runs an app bundle (`build/flutter_assets`, no native build needed) with a
  GPU renderer where the host has one, else the software renderer, on a
  pumped platform task runner. At idle the loop wakes once a second, to see
  whether its parent is gone or a later run took its socket: about 0.01% of
  a core on Linux, the engine's and Mesa's threads asleep (#398).
- `serve`: speaks runner protocol v1 (`proto/raccoon/v1/runner.proto`) over a
  Unix socket (Windows has them too): length-prefixed protobuf; frames out as
  pixels, each saying its byte order (BGRA read back from a GPU renderer; the
  software renderer's BGRA on Linux and Windows, RGBA on macOS), through
  shared buffers when the client takes them, inline on Windows; resize, pointer and key events in; the app's platform
  channel messages out and the client's answers back; the VM service URI;
  shutdown. A frame with a side over 8,192 pixels is scaled down to fit,
  its pixel ratio with it: the app keeps its logical size (#117).
  The app sees `RACCOON_ENDPOINT=unix:<socket>`, which `package:raccoon`'s
  `Raccoon().isPresent` reads (#150).
- Headless (`--headless`, or `RACCOON_HEADLESS=1` through the Flutter tool):
  no client is expected, for tests and CI. `serve` never needs one: the
  engine renders at 60 Hz with nobody on the socket, each frame read back
  and kept, and the VM service answers. Headless says so: what the app asks
  of the client's plugins before one connects gets "no plugin" at once
  instead of after a second's wait, and the runner prints how many frames
  it presented as it stops. A client may still connect and is served as
  usual, the current frame first. On Linux, spin at a phone's 1170 × 2532
  presents 587 frames in 10 s on GL through EGL's surfaceless platform,
  589 in software; a client connecting 3 s in has its first frame in 21 ms.
  `raccoon_runner --help` says it all.
- Views mode (`--views`, or `RACCOON_VIEWS=1` through the Flutter tool)
  shows one app in several views, each with its own size and pixel ratio,
  all from one engine, so one hot reload updates them all (#182).
  - The engine draws through a compositor. Each view has a target of its
    own beside the renderer: a Metal or GL ring and readback, or a buffer
    in software. Vulkan has no such target yet, so views mode on Windows
    rasterizes in software.
  - Clients:
    - The first client keeps the runner's socket and shows view 0.
    - Each connection to `<socket>.views` (`.views` in place of `.sock`) is a
      view of its own. It is added at the client's first resize and removed
      when the client hangs up.
    - A view's client speaks the same protocol. It gets frames inline, through
      shared buffers, or as GPU buffers served on `<socket>.v<N>.gpu`, and its
      pointer events go to its view.
    - One vsync serves every view, and it waits only while no view's GPU
      ring has room. A view whose client holds its whole ring (a frame off
      screen) skips frames, with one read back about every 100 ms, and slows
      no other view (#229).
    - Keys and text go to the app. The text field follows the client the user
      last pressed in. Platform messages, logs and plugins stay with the
      first client.
    - `RunnerHello.views` says whether a runner takes views.
  - `runApp` draws into the first view only. The app needs a binding that lays
    its root out in every view; `example/views` has one, and raccoon_runtime's
    `ViewsEntrypoint` writes an entry with one around the app's own `main`.
  - Each view builds its own instance of the app, so a global key the app
    holds (an app-wide navigator key) can't be in two. The entry then shows
    the views beside the first as refused, and says which on `raccoon/views`
    to the first client (`RefusedViews`). The first view goes on.
  - `render --view WxH@DPR` adds views and writes each beside `--out` as
    `NAME.view<N>.ppm`.
- Answers some plugins' channels itself, in both commands and with or
  without a client, because apps call them at startup (Wonderous before its
  first frame) and an unanswered call throws:
  - the window plugins (`desktop_window`, `window_manager`, `window_size`):
    the app's window is the client's pane, so sizes come from the view and
    requests to resize, move or go full screen are recorded, not applied;
  - `screen_retriever`: the pane is the one display, at the view's logical
    size and pixel ratio, on 0.2's channel and 0.1's (#156);
  - `shared_preferences_foundation`, which a Mac host's Dart VM picks (it
    reports macOS), kept in `--data-dir` when given (`tool/raccoon-device`
    passes one per app), in memory otherwise.
  On Linux the app's Dart VM picks the Dart-only `path_provider_linux` and
  `shared_preferences_linux`, which name their directories after the
  executable: with `--data-dir` the runner points `XDG_DATA_HOME` and
  `XDG_CACHE_HOME` into it, so apps do not share one.
  `tool/raccoon-device` runs each app on Linux as an executable of its
  own, `$APPS/<app>/bin/<app>`: a hard link to the runner (a copy across
  file systems, remade when the runner changes), with the runner's
  `libflutter_linux_gtk.so` beside it for `$ORIGIN` and
  `data/flutter_assets` leading to the installed bundle, whose
  `version.json` install writes from the pubspec as `flutter build linux`
  does. `package_info_plus` reads it there, beside `/proc/self/exe`, and
  `path_provider` names the app's directories after the app; what it kept
  under `raccoon_runner` before moves once (#358).
  `example/channels` checks the answers.
- Answers the `camera` plugin from a test pattern: `camera` ships no desktop
  implementation, so the app falls back to its method channel one. There are
  two cameras, back and front; the resolution preset picks the size, up to
  1920×1080. Colour bars cover the top three quarters, and a white block moves
  along the bottom quarter. `--camera-source` or `RACCOON_CAMERA_SOURCE` names
  a PNG or JPEG to show instead. It is decoded once with the vendored
  stb_image (`third_party/stb`), scaled to cover the camera's size and cropped
  to its centre. On Windows the source can also be a video, such as an MP4.
  Media Foundation decodes it a frame at a time as each comes due, and it
  plays in a loop. Other hosts refuse a video for now. A file that doesn't
  decode is reported, and the pattern stays. The variable works from a
  terminal too: `RACCOON_CAMERA_SOURCE=qr.png flutter run -d raccoon`.
  `takePicture` writes the current frame as a JPEG to the temp directory.
  Image streams run at up to 30 fps, as I420 (`yuv420`), BGRA (`bgra8888`, the
  default) or JPEG. On Windows, video recordings encode what the camera shows
  to an H.264 MP4 with Media Foundation, at the camera's size and fps. Pause
  and resume leave the paused time out, and `enableStream` streams while
  recording. Other hosts refuse to record for now. The preview is a `Texture`
  by camera id, filled at the camera's frame rate through the GL or Metal
  renderer's external textures. It is the camera's size turned to portrait
  (288×352 for `low`), because `CameraPreview` draws a portrait box while the
  device is portrait up. `pausePreview` stops it, and while nothing draws the
  texture it drops to a probe four times a second, so a camera nobody shows
  keeps no app drawing. Camera ids start at 2^48 + 1, so they stay clear of
  plugins' textures. The software and Vulkan renderers take no external
  textures, so the preview is blank there, which includes Windows.
  `CameraController`'s `startImageStream` asserts in a debug build, because
  the method channel implementation reports no streaming.
  `CameraPlatform.instance. onStreamedFrameAvailable` streams without that
  check. `example/camera` takes a picture and streams each format: 352×288
  frames at 30.0 fps, each format's colours checked. It then records 600 ms,
  pauses for 400 ms and records 400 ms more, which gives 31 frames and 1033 ms
  of video.
- Tells the app the host's locales and appearance after the engine starts,
  as a desktop embedding does: on macOS the preferred languages, light or
  dark, and the locale's 12- or 24-hour clock; on Linux the locales of
  `LANGUAGE`, `LC_ALL`, `LC_MESSAGES` and `LANG`. Without it an app saw no
  locales and a light host. It also says the app is resumed
  (`flutter/lifecycle`), as desktop embeddings do once the engine runs;
  before, `lifecycleState` stayed null. A client shows the app as a device
  rather than the host: its `Settings` replace the locales, text scale
  (otherwise 1), dark mode and hour format it sets, and `Resize.view_inset_*`
  is what covers the view's edges, an on-screen keyboard, as the app's
  `viewInsets` (#193). An `AppMessage` goes to the app as a platform
  message, as a device's own controls send one: the background and back
  (`flutter/lifecycle`), a link opened or the back button pressed
  (`flutter/navigation`) (#199, #209).
- Delivers keys the way the framework expects: the key data, then the
  legacy `flutter/keyevent` message it waits for before dispatching. Without
  the second, no key ever reaches the app.
- Types: it answers `flutter/textinput` and keeps the active field's editing
  state, so the keys the framework leaves unhandled insert text, delete,
  move and act; `example/text` shows it. On a Mac they go back as the
  selectors AppKit's key bindings name (`deleteWordBackward:`,
  `moveToLeftEndOfLine:`, ...), as a Mac app's framework expects. Enter
  inserts a newline only in a multiline field whose action is newline, and
  always sends the action. A client with an input method says so in its
  hello (`composes`), mirrors the field and types through it (#151).
- Reads the app's semantics tree for a client that asks
  (`SemanticsRequest`), as an accessibility service does: each node's
  label, value, hint, tooltip, test id (`Semantics(identifier:)`), flags,
  actions and bounds in the view, in the client's pixels, every transform
  above it applied. Semantics cost the app every frame, so they go on at
  the first ask and off after a quiet spell, 30 s unless the ask names
  another. An ask right after input waits up to half a second for the tree
  that input brings. `SemanticsAction` taps, long presses, scrolls, focuses
  or sets a field's text by node; a field takes text only while focused.
  `example/semantics` shows it.
- Rasterizes on the GPU where the host offers one without a window: through
  EGL on Linux (Mesa: the surfaceless platform or a render node), through
  Metal on macOS, through Vulkan on Windows. By default each frame is read back as pixels in the
  order the GPU drew it (BGRA), which the frame says, so clients show it as
  a frame from the software renderer; at 2400×1600 that halves the
  runner's CPU. A client that asks
  for `gpu_buffers` gets a ring of four textures instead, exported as DRM
  dmabufs on Linux, backed by IOSurfaces on macOS and shared D3D11
  textures on Windows: the engine draws
  straight into them and a frame is the index of its buffer, no pixels. The
  ring is described over a second socket, the main one's path with `.gpu`
  in place of `.sock` (its layout is in `main.cc`). On Linux the
  descriptors ride along, and a native fence goes ahead of every frame
  where EGL has them. On macOS a client that asks ('RPRT') gets the name of
  a Mach service of the runner's own and a token, and takes each ring's
  surfaces from it by port. The runner announces the ring in use once more,
  the client asks for it, and once an ask has reached the service the rings
  are not global, so no other process can open them by ID. A client that
  never asks, or whose lookup of the service fails, keeps global surfaces
  named by ID, and so does the next client once it has gone. A frame leaves once the GPU has drawn it:
  a cross-process fence would save 0.6-0.8 ms at the median (measured, #60),
  and Metal shares none without XPC. A buffer goes back on either
  socket, with a fence of its own on the second where there are fences. The
  raccoon_view plugin does this on Linux, macOS and Windows. On Linux the GL
  renderer makes the readback target (a texture, its framebuffer, the buffer
  the pixels land in) while the app starts, on a raster thread with nothing
  else to do yet: hello's first frame, headless, 234 → 223 ms (#387). Once
  frames go into the ring it lets the target go: at once when no frame was
  read back into it, 11.5 MiB of the runner's memory at a phone's
  1170 × 2532 (#388), else after 100 ms with no frame drawn into it (#396). A
  client that says hello late to an idle app still gets a frame in its ring
  (#397). A capture's pixel frames keep the ring: frames go by readback
  while it lasts, the client gets the same set back, and the frame after
  goes straight into the ring; a ring unwanted for 10 s, or at another size,
  goes (#400). `--renderer
  auto|gl|metal|vulkan|software`, or `RACCOON_RENDERER` in the environment: `auto`
  falls back to software, a named GPU renderer is that one or the runner
  says why not, and a name that is none of these is taken as `auto`; the
  start-up log says which is in use, and
  `RACCOON_TRACE=1` traces every frame's buffer. On Linux, built when `egl`
  and `glesv2` are found by pkg-config (`libegl1-mesa-dev
  libgles2-mesa-dev` on Debian), and not linked: `libEGL.so.1` and
  `libGLESv2.so.2` are opened as the renderer starts. Without them (a
  container, a server, Linux on the iPad under iSH) the runner draws in
  software and says why: `🦝 renderer software (no GL: libEGL.so.1: cannot
  open shared object file ...)`. The GL renderer takes Mesa's surfaceless
  platform when it draws on a GPU, else the first EGL device with a render
  node that starts (a GPU with no Mesa driver, NVIDIA's, leaves the
  surfaceless platform on software GL), else software GL. A display that
  fails to start is said in the log, and the next is tried.
  `RACCOON_GL_DEVICE` narrows the choice: `surfaceless`, `device` (EGL
  devices only) or a render node, such as `/dev/dri/renderD128`.
  Skia draws by default. `RACCOON_IMPELLER=1` (`--impeller`) tries Impeller,
  on Linux's GL renderer only; software stays Skia, as Impeller has no
  software backend. `RACCOON_IMPELLER=sdf` adds the distance-field shapes
  Flutter's Linux embedder draws with, which on 3.50 draw a linear gradient
  wrong. `RACCOON_FLUTTER_GPU=1` (`--flutter-gpu`) adds Flutter GPU,
  Impeller with it, for flutter_scene. The renderer line ends `, Skia` or
  `, Impeller`. On an RX 7600M XT Impeller costs no first-frame time, up
  to 4 MiB of RSS and 6 MiB of VRAM (#379).
- Loads the project's native plugins on Linux, instead of answering their
  channels itself. A plugin binary links against `libflutter_linux_gtk.so`;
  the runner ships one of its own with the plugin-facing half of Flutter's
  Linux embedding vendored (`third_party/flutter_linux`: `FlValue`, the
  codecs and channels, the messenger, registrar and texture interfaces),
  and behind it the engine is this runner. The runner opens that library,
  and GLib with it, as it starts rather than linking it: where either is
  missing the runner still runs, and each plugin of an app says why it
  didn't load. GTK is a plugin's own: one that links it, where there is
  none, isn't loaded, `🦝 plugin <name> not loaded: it needs GTK, and
  there is none here (...)`, and is told to a client and answered as one
  that wants the view below; plugins that don't link GTK load, and the
  helper links GTK into a plugin only as needed, so one that calls none
  of it doesn't (sqlite3_flutter_libs, say). epoxy is
  opened where it is installed, for plugins that call it without linking
  it. `--plugins MANIFEST` names the
  libraries and their register symbols; `tool/raccoon-device install`
  writes that manifest after building the plugins the project resolves
  (`.dart_tool/package_config.json`, every package with a Linux
  `pluginClass` or `ffiPlugin`), each in a CMake project of its own with
  what the desktop template gives a plugin, a few at once, and `run`
  passes it. Up to eight at once share half the cores through a jobserver
  with ninja 1.13 (eight plugins cold: 3.1 s, 4.0 s before);
  `RACCOON_PLUGIN_JOBS=N` builds N at once, `1` one at a time (9.1 s for
  the eight) (#393). The project's source is a desktop app's `linux/` folder as a
  plugin sees it, made in the app's `.dart_tool` for the build and removed
  after: the plugin reached as `flutter/ephemeral/.plugin_symlinks/<name>/linux`,
  `generated_config.cmake` beside it as `flutter build linux` writes it,
  and `${CMAKE_SOURCE_DIR}/..` the app's folder, where a plugin's
  `dart run <plugin>:setup` resolves it (#364). A plugin that links another's
  target by name (livekit_client links `flutter_webrtc_plugin` for its
  headers) gets that plugin added to its project first, as a desktop
  build has every plugin's targets in one (#371). What a plugin's build gives the app goes beside its library,
  as the template installs it: what its targets made (`.so.N` too), what
  `<name>_bundled_libraries` names, every name of a link's chain
  (`libonnxruntime.so`, `.so.1`, `.so.1.28.3`), a library's SONAME, and
  what those need from elsewhere in the build tree (a FetchContent
  library), which a desktop build finds through the build tree's RUNPATH.
  Its own install rules run after it builds, into a bundle in its build
  folder, as a desktop build's install step runs them: what they put in
  `lib/` goes with its libraries (flutter_js's QuickJS bridge, #376), and
  what they put beside the executable is cached with them and linked
  beside the app's (serious_python's Python standard library, #377).
  Plugins are opened globally, as an app's executable links them, so
  sqlite3 finds `sqlite3_flutter_libs`' build in the process. The app gets
  a `lib/` beside its executable, as Flutter's bundle has, with links to
  the plugins' libraries and the native assets': some plugins open a
  library there by its full path (#363). Needs cmake, ninja,
  pkg-config and the GTK development files, as the desktop target does,
  and builds with clang as Flutter's Linux build does (`$CC` and `$CXX`
  when set; without clang, the system's compiler);
  what built is cached by plugin version and runner version (not by
  engine: a plugin builds against the runner's own library), and by
  whatever its CMake reads from the environment, so each app's
  `SERIOUS_PYTHON_APP` gets serious_python an entry of its own (#381),
  each entry
  stamped with a digest of the helper's build code, so one an older
  helper built is built again once that code changes (#380), and a
  release's archive of the common plugins (`tool/plugins`, built by CI)
  drops into that cache on the first install, whatever the Flutter
  version, so those cost nothing and a machine without a toolchain still
  gets them. It is fetched on a thread from the first plugin it may hold
  (a hosted one at a version `tool/plugins`' lock names), and only those
  wait for it: the rest build meanwhile, and an app with none of them
  fetches nothing (#352). Without a toolchain for the rest, or when a
  plugin fails to build, it says so and the app sees no plugin; one a
  `-dev` package is missing for names it, any of `pkg_search_module`'s
  list too (#385), with the distro's package to install, as `/etc/os-release`
  says (`sudo apt install libjson-glib-dev`; apt, dnf, pacman, zypper), which
  `flutter run -d linux` needs too (#392); one that
  wants Rust (cargokit's, with no precompiled library) says that, and
  builds again once rustup is on the PATH (#378). A
  loaded plugin's channels are answered before a client sees them, GLib's
  main context is pumped from the runner's loop, and a plugin's textures
  draw through the GL renderer. A texture a plugin lets go while a frame
  draws it stays until the raster thread is done with it, and goes there
  with the GL context current, a pixel-buffer texture's GL name with it
  (#123). While a dialog's nested GLib loop runs, a
  source of the pump's takes the runner's turns, a dialog opened over it
  too; a stop then quits those loops, which the runner knows because its
  own `g_main_loop_run`, exported, stands in for GLib's (#337). The registrar hands out no view;
  the view's getters are there for a plugin that names them, answering as
  for none, so desktop_drop loads (#369). The
  window plugins (`desktop_window`, `window_manager`, `window_size`,
  `screen_retriever` and its `_macos`, `_linux` and `_windows` halves)
  stay the runner's own, above. `example/plugins/echo`
  is a plugin as the template makes one; `example/plugins_app` calls it.
  What a Linux user can expect, measured on #16 (2026-11-16, Flutter
  3.50.0, one call per plugin): of 33 of pub.dev's most used plugins that
  declare Linux, 26 load and answer, Dart only, built here or from the
  release's archive. Others need what a desktop build of the app needs
  too: libsecret's development files for flutter_secure_storage (the next
  release's archive carries it), `pactl` for record, a JDK for jni,
  libcurl's development files for sentry_flutter's native half.
  package_info_plus answers the pubspec's name, version and build number
  since #358. window_manager 0.7 and screen_retriever 0.4 go through FFI,
  which the runner doesn't answer (#361); 0.5 and 0.2 work. A plugin with
  no Linux implementation (Firebase, permission_handler, webview_flutter,
  video_player, ...) is reported as such and its calls fail within a
  second, as under `flutter run -d linux`; an app that awaits one before
  `runApp` stops with the exception and the plugin named. One that acts
  on the view's GTK window (flutter_window_close, bitsdojo_window,
  yaru_window, `VIEW_PLUGINS_LINUX` in `tool/raccoon-device`) killed the
  runner on its first call: it isn't loaded, `🦝 plugin <name> not loaded:
  it wants the view (#365)`, and its calls fail the same way, bitsdojo's
  FFI lookup with an `ArgumentError`, until the view (#365, #386).
  Of 13 plugins that bundle or open a library of their own (#363,
  2026-11-16), these answer, built here: sqlite3_flutter_libs,
  isar_community_flutter_libs, objectbox_flutter_libs,
  flutter_libserialport, flutter_onnxruntime, fvp, and pdfrx and
  sqlite3 through their build hooks; since #364 realm (20.2.0: a realm
  opened, an object written and read back) and rive_native (0.1.11, under
  `rive` 0.14: a `.riv` drawn through `Factory.flutter`). Both download
  their native half at configure, into the pub cache, as on desktop.
  `Factory.rive`, rive's own GPU renderer, makes its GL context from the
  view's GdkWindow, which the registrar doesn't hand out (#365). As on desktop,
  sqlcipher_flutter_libs needs OpenSSL's development files, media_kit
  libmpv's, and tflite_flutter its library under `blobs/` beside the
  executable.
  Tier 2 (#16, 2026-11-16: 44 more that declare Linux, most with 100k to
  300k downloads a month): these answer, Dart only, built here or through
  a build hook: window_to_front, flutter_web_auth_2,
  flutter_keyboard_visibility_temp_fork, posthog_flutter,
  quill_native_bridge (since #370), file_saver, background_downloader,
  emoji_picker_flutter, livekit_client (since #371),
  sqlite3_connection_pool, syncfusion_flutter_pdfviewer, pasteboard,
  cross_file, map_launcher, restart_app, flutter_soloud,
  irondash_engine_context, super_native_extensions (under
  super_clipboard), flutter_email_sender, amplify_db_common,
  serverpod_argon2, flutter_udid, devicelocale, no_screenshot,
  universal_ble, awesome_notifications, sherpa_onnx, bonsoir,
  hotkey_manager, flutter_zxing, large_file_handler and llamadart. As on
  desktop, desktop_webview_window needs WebKitGTK's development files,
  flutter_inappwebview_linux WPE WebKit's, volume_controller and
  flutter_volume_controller ALSA's, media_kit_video libmpv, and the
  amplify packages libsecret's (`libsecret-1.so`); location waits on
  GeoClue, here as under `flutter run -d linux`. desktop_drop loads since
  #369, but drops and dynamic_color's accent from the theme want the view
  (#365); desktop_multi_window makes windows of its own and doesn't load.
  Tier 3 (#375, 2026-11-16: the 27 that declare Linux with 30k to 100k
  downloads a month): these answer, Dart only, built here or through a
  build hook: flutter_js (since #376), powersync, dart_ping, zstandard,
  flutter_google_places_sdk, webcrypto, flutter_custom_cursor,
  flutter_onnxruntime, fvp (as video_player's backend: a video opened),
  charset_converter, disk_space_2, flutter_libserialport, pty2,
  serious_python (since #377), mmkv, gamepads and oidc. As on desktop,
  stream_thumbnail and fc_native_video_thumbnail need FFmpeg's
  development files, pro_video_editor GStreamer's plugins-base,
  ffmpeg_kit_flutter_new json-glib's, desktop_webview_auth WebKitGTK
  4.0's, local_notifier libnotify's, biometric_storage libsecret's, and
  flutter_vodozemac Rust, which the helper names (#378).
  fullscreen_window's screen size is garbage under `flutter run -d linux`
  too, and its fullscreen wants the view (#365). flutter_scene needs
  Flutter GPU, which needs Impeller: it draws with `RACCOON_FLUTTER_GPU=1`
  (#379).
  Tier 4 (#384, 2026-11-16: the 47 that declare Linux with 10k to 30k
  downloads a month): these answer, Dart only, built here or through a
  build hook: sodium, flutter_doc_scanner, system_date_time_format,
  unifiedpush_linux, flutter_edge_ai, dartcv4, lib_llama_cpp,
  onnxruntime, flutter_litert, cryptography_flutter_plus, device_region,
  window_size (the runner's own), realm, forge2d, opentype_shaper,
  audio_service_mpris, flutter_midi_command, platform_device_id_linux,
  bluetooth_low_energy, fast_rsa, spine_flutter, maps_launcher,
  ditto_live, uri_content, dotlottie_flutter, universal_gamepad,
  flutter_pty, flutter_platform_alert, dart_smb2, flutter_avif,
  google_places_sdk_plus and awesome_notifications_core. As on desktop,
  the four ffmpeg_kit_flutter_new variants need json-glib's development
  files, webview_all, webview_win_floating (named since #385) and
  crisp_chat's desktop_webview_window WebKitGTK's, desktop_updater
  OpenSSL's, camera_desktop GStreamer's app and video libraries', and
  system_tray AppIndicator's. The window plugins want the view (#365):
  flutter_window_close's `closeWindow`, bitsdojo_window's size and
  yaru_window's state go through the window the registrar doesn't hand
  out, so those three aren't loaded (#386); flutter_acrylic and
  handy_window load and have no window to change.
- Loads the project's native plugins on macOS too. A plugin framework links
  against `FlutterMacOS.framework` and uses its channel and codec classes;
  the runner opens the Flutter SDK's copy at run time, before the plugins,
  and implements the protocols they are handed (`FlutterBinaryMessenger`,
  background task queues included, `FlutterPluginRegistrar` with no view,
  `FlutterTextureRegistry`) over its own engine, from the public headers
  alone (`third_party/flutter_macos`). The manifest names that framework
  and each plugin's binary and class (`module.Class` for Swift);
  `tool/raccoon-device install` builds the plugins the project resolves
  (every package with a macOS `pluginClass`, in `macos/` or a shared
  `darwin/`) as CocoaPods does for a macOS app, but without the app's Xcode
  project: one scratch Pods project for what the cache misses, every pod
  a dynamic framework, each plugin's target built on its own. Needs Xcode
  and CocoaPods, as the macOS target does; cached the same way as on Linux,
  and by engine too (a pod builds against the SDK's FlutterMacOS), and the release's archive of the common plugins for the SDK's engine
  (both Mac architectures; for the Flutter versions the release builds
  for) drops into that cache on the first install: the fifteen of `tool/plugins`
  in under a second instead of 2 min.
  A plugin with a Swift package (`macos/<name>/Package.swift`, or under
  `darwin/`) builds through it instead, as Flutter builds it (#187). All
  of an app's Swift packages go into one framework, `RaccoonPlugins`, so
  what they share (FirebaseCore) is loaded once. The helper lays the
  packages out as Flutter does (each plugin by its name beside an empty
  `FlutterFramework` package) and builds a package of its own, a dynamic
  library depending on every plugin's product, with `xcodebuild`. Needs
  Xcode only. It is cached by the plugins' keys together and kept failed
  like a pod. The plugins its errors name (a package that does not
  resolve, a source that does not compile) are left out and the rest built
  again, as for pods (#191). Two that pin versions of a third no one
  version gives (FlutterFire 13 and Google Sign-In 9, through
  `gtm-session-fetcher`): the side with fewer plugins tied to it by their
  pubspecs goes (#192). A plugin left out is kept out while the app's set
  of Swift packages stays the same, and tried again when it changes, the
  other side of a conflict gone, say (#203). A plugin goes with those it is tied to, so a family
  never loads its SDK twice, half package and half pod. What the two sides
  share below that loads twice (Google Sign-In's pod links its own
  `GTMSessionFetcher` 3 and `GoogleUtilities`: 25 classes "implemented in
  both", which the runner says in one line for each two libraries, #198);
  each library calls its own copy.
  Flutter's own build refuses the pair. When it fails otherwise, the plugins that
  have a podspec too go through CocoaPods. When every one of them is a pod in the cache already
  (the release's prebuilt plugins), those load instead of a build. `RACCOON_NO_SWIFT_PACKAGES=1` builds them all through
  CocoaPods. On an M1 Pro: FlutterFire's core, Auth, Firestore and
  Analytics in 89 s cold into one 33 MB framework (13 min and 266 MB
  through CocoaPods, whose trunk lacks the Analytics SDK they pin), and
  0.1 s from the cache.
  `run` starts the runner of an app with plugins through a bundle of the
  app's own (`<app>.app`, identifier `dev.raccoon.app.<app>`, a symlink to
  the runner), because some of Apple's APIs throw without one. While
  plugins are loaded the runner waits in the main run loop instead of
  poll(2), so the main queue, timers and AppKit's events run (it starts as
  an accessory application, no Dock icon); a plugin's textures, BGRA or
  bi-planar YUV pixel buffers, draw through the Metal renderer. An
  Objective-C exception from a plugin's registration or handler fails that
  plugin, not the run; one thrown through Swift code cannot be caught.
  `shared_preferences_foundation` stays the runner's own, above.
  `flutter_secure_storage` gets the login keychain: the runner drops the
  options an unsigned process can't have (the data protection keychain,
  an access group, iCloud sync) on the way to it. On an
  M1 Pro: `url_launcher` built in 12 s cold, 0.2 s from the cache; the
  fifteen of `tool/plugins` in 2 min cold, all loaded; `firebase_core`
  and its pods in 47 s cold, and `Firebase.initializeApp` answers.
  A plugin that fails to build is kept failed, its log beside it in the
  cache, so the next install skips it instead of spending its pod install
  and build again. It is kept for a day, by the same key a build would have
  and by the Xcode and CocoaPods versions (CMake and the compiler on
  Linux, which keeps failures the same way), so a new version of the plugin,
  an edit to a path plugin, a new runner or a new toolchain tries again.
  `RACCOON_RETRY_PLUGINS=1` tries again at once (#136). A build the
  machine stopped is not kept: a full disk, an interrupted build, a
  compiler killed for memory, no network for a fetch (#255), nor on Linux
  a CMake configure that failed, a missing `-dev` package (#246). A plugin
  that built nothing is kept the same way, so it isn't built again each
  install. On macOS an entry is kept per set of dependencies it was built
  against (#274).
  `RACCOON_PLUGINS` says how much of this an install does, on every host:
  `build` (the default) as above; `cached` takes the cache and the
  release's prebuilt plugins but compiles nothing, and a client is told
  what it left out, as skipped; `off` has no native plugins at all
  (`RACCOON_PLUGINS=off flutter run -d raccoon`). The app's calls to a
  plugin it lacks fail as for a plugin with no implementation. Unset, the
  app's own setting says (`<data>/raccoon/data/<app>/plugins`), else the
  host's default (`<data>/raccoon/data/.plugins`), both as raccoon_runtime's `AppPlugins` saves them;
  build otherwise (#214). Native assets (build hooks) follow it too: `cached` reuses their last build while its inputs are unchanged and otherwise builds none, reporting each hook package as skipped, as a plugin is; `off` has none (#349).
  Loading FlutterMacOS adds about 17 MB of resident memory and no
  measurable time to the first frame (184 to 188 ms, median of five); the
  run loop costs nothing at idle. The Objective-C runtime notes, once per
  run, the classes FlutterMacOS and the engine library both carry. FFI
  plugins (`ffiPlugin: true`) are built the same way and have no class:
  the runner opens their frameworks to the whole process, and `run` puts
  them on `DYLD_FRAMEWORK_PATH`, so Dart finds their symbols whether it
  looks in the process (`DynamicLibrary.process()`, as `flutter_pty2`
  does) or opens `<name>.framework/<name>`.
- Loads the project's native plugins on Windows as well. A plugin DLL
  imports the C API of Flutter's Windows embedding from
  `flutter_windows.dll` (through the C++ client wrapper compiled into it);
  the runner ships a DLL of that name beside itself, built from the public
  headers alone (`third_party/flutter_windows`), and opens it before any
  plugin, so their imports land on it and the engine behind it is this
  runner: the messenger, a registrar per plugin, a view that is a hidden
  top-level window (a real `HWND` to parent dialogs to, whose messages
  reach the plugins' window proc delegates), no textures yet. The manifest
  names each DLL and its `<PluginClass>RegisterWithRegistrar`.
  `tool/raccoon-device install` builds the plugins the project resolves
  (every package with a Windows `pluginClass` or `ffiPlugin`) each in its
  own CMake project with what Flutter's Windows template gives a plugin,
  against the SDK's import library and C++ client wrapper, with Visual
  Studio's own generator, as the Flutter tool builds a Windows app; that
  half of the helper is `tool/plugins_windows.dart`, run with the SDK's
  `dart`, since Windows has no python3. Needs Visual Studio with the C++
  workload, as the Windows target does; cached as on the other hosts.
  A plugin built as a static library, as FlutterFire's are, is meant to be
  linked into an app's `.exe`, which the runner has no part of. So an
  app's static plugins are built together in one project, each after the
  plugins whose targets it links, and linked into one
  `raccoon_static_plugins.dll`. A `.def` file exports their registrars from
  it. Being one module, they share state as they would in the `.exe`:
  `firebase_auth` sees the app `firebase_core` initialized.
  `example/plugins_static` checks this with two small plugins.
  While plugins are loaded the runner waits in `MsgWaitForMultipleObjectsEx`
  and dispatches the platform thread's messages, so dialogs, COM and
  messages posted to windows work. While a modal dialog's own loop runs,
  a thread timer takes the runner's turns, so frames keep coming (#72).
  FFI plugins' DLLs go on the runner's PATH.
  The runner carries a version resource, which `package_info_plus` reads.
  On a Ryzen 9 7945HX: the eleven of `tool/plugins` with Windows code in
  88 s cold, 2 s from the cache, all loaded; `connectivity_plus`,
  `url_launcher` and `flutter_secure_storage` answer from the runner.
- Builds native assets (packages with build hooks, such as `objective_c`
  under `path_provider_foundation`) for macOS. The tool builds the bundle
  for the Linux device it believes Raccoon to be, whose manifest names no
  code assets for a Mac; `tool/raccoon-device install` runs the tool's
  macOS bundle target for this machine (`flutter assemble ...
  debug_macos_bundle_flutter_assets`, no `macos/` directory needed), puts
  the code assets beside the app and names them by absolute path in the
  installed `NativeAssetsManifest.json`, under the host's key, whether the
  SDK named them relative to its build or by install name
  (`@rpath/native_add.framework/native_add` on macOS, as newer SDKs do). They link
  each other as in an app's bundle: their folder is on the runner's
  `DYLD_FRAMEWORK_PATH` (`LD_LIBRARY_PATH` on Linux). Only for
  projects with hook packages: on an M1 Pro, 9 s the first time for a new
  project, about 1.7 s after any change; it runs beside the native plugins'
  build, since it compiles the app's kernel again (6.5 s for the
  `tool/plugins` set on a Ryzen 9, #352). While nothing changes, the next
  install reuses that build: the inputs are the package config, the
  pubspecs, the SDK's engine, the target, and the files of each hook
  package and of the local packages it depends on, so a hook or a header
  edited in a path dependency builds again. Such an app runs in its own bundle too, so
  `path_provider` names its directories after it
  (`~/Library/Application Support/dev.raccoon.app.<app>`). On Linux the
  tool's build of the run already ran the hooks for this host, the device's
  platform, so install takes the code assets from the bundle it was given
  (`native_assets/linux`) and builds nothing (#367). Only a bundle built
  for another platform builds them with the Linux bundle target
  (`debug_bundle_linux-x64_assets`); it unpacks the GTK engine into
  `linux/flutter/ephemeral`, and the helper takes away a `linux/` that
  holds nothing else, so a project without a Linux app gets none, even
  after an install cut short. `example/native_assets_app`
  calls a C function from a hook (`example/native_add`) and prints
  `NATIVE:42`.
- Adds to the installed bundle the assets the app and its packages give
  this host alone (`platforms: [linux]` or `[macos]` on an entry of
  `flutter: assets:`). The tool filters a custom device's assets as for
  Android, whatever its platform, and left them out:
  quill_native_bridge_linux's `xclip`, which it loads with `rootBundle`
  (#370). Each lands at its key (`packages/<name>/<path>`); the step runs
  beside the plugins' build, and a cached install of `example/plugins_app`
  took 61 ms, 60 ms without it. Not on Windows, which has no python3 here.
- Never leaves the app waiting on a plugin nobody serves. A channel no one
  answers gets an empty reply, which the app sees as
  `MissingPluginException` (Pigeon's `channel-error`), as on a desktop the
  plugin does not support; the first time a channel goes unanswered, for
  each reason, stderr says `🦝 nothing answered CHANNEL (WHY); the app
  sees no plugin`. The engine's own `flutter/` channels are
  left out: a null reply there is normal. A message the client takes and
  does not answer within 5 seconds gets the same empty reply. One sent
  before any client has come waits up to 1 second for the first, which an
  IDE polling for runners may be later than an app's first call in
  `main()` (#196). The runner fakes no plugin: a made-up success would
  break Pigeon plugins worse. The answers a phone gives come from the
  client, typed per plugin (`PluginStubs` in `raccoon_view`, #195).
- `serve` relays the app's log to the client as `LogLine` messages: the
  engine's lines, and stderr, where the engine prints what `main()` died of
  (`Unhandled Exception: ...`). Stderr passes through a pipe the runner
  reads, still copied to the real one as it comes, and drained on a crash.
  The lines from before the first frame, the last 200, go again to a
  client that arrives later, so a host can show why an app stopped before
  it drew anything (`StartupFailure` in `raccoon_runtime`). An app the
  engine won't start, one built with another Flutter, is said in the
  runner's words, `🦝 the app did not start: built with another Flutter
  (...); flutter run -d raccoon builds it again`, the fix a hint, and the
  run ends with 1: once its client goes, at once headless, after 5 s with
  none (#408).
  `example/no_plugin` dies in `main()` of a call nobody serves;
  `example/no_plugin_late` makes the same call after its first frame and
  goes on.
- Never lets a client hold up the app. What goes to the client queues,
  written as far as its socket takes it, the rest when it can take more;
  frames wait while anything is queued, the newest replacing the rest. A
  client paused in a debugger keeps its place for as long as it likes; one
  that leaves more than 16 MB unread behind the message being written is
  let go. A client that says hello again without shared buffers gets
  frames inline from then on.
- `render`: writes one frame to a PPM file, for tests and a quick look.
- `tool/raccoon-device`: ping, install, uninstall and run for the Flutter
  tool's custom device, so a stock `flutter run -d raccoon` works, and
  `prebuild`, which CI uses to pack the common plugins.
  `--instance KEY` names everything `<app>@KEY`, which is how the
  `raccoon-2`, `raccoon-phone`, `raccoon-tablet` and `raccoon-desktop`
  devices keep their runs of the same project apart. Without one, a second
  run of an app takes its socket and the first runner stops (`🦝 a later
  run took <socket>; stopping`), ending the run before it as an IDE's
  re-run does; `--size 820x1180@2`
  starts the runner at a device's logical size and pixel ratio (one that
  isn't a size is said and left out), and without it the run starts at the
  size a host's board last gave the app
  (`<data>/raccoon/data/<app>/size`, raccoon_runtime's `AppSizes`); each run's
  output lands timestamped in the app's data directory as `runner.log`,
  copied through fifos rather than bash's process substitution, which iSH
  can't open. Under iSH the run leaves `--enable-dart-profiling` out of the
  engine switches: with the VM's sampling profiler on, the app never draws
  its first frame under iSH's interpreter (`RACCOON_DART_PROFILER`). A
  runner that ends badly is said so in the run's output: `🦝 raccoon_runner
  exited with code N`, or `🦝 raccoon_runner died of signal SEGV (11)`. So is
  a run that can't start: an app not installed, no runner binary, or an
  engine that can't be downloaded (#119); an install that couldn't
  download it says so too, and goes on. Each run's socket is
  `<socket dir>/<app>.sock`; a key too long for a socket path (104 bytes
  on macOS) gets as much of it as fits, in whole characters, and
  `~<checksum>`, with the key in a `.name` file beside the socket, which
  `RunnerDiscovery` reads (#118, #340). Installs of one project go one at
  a time (#341).

## Knobs

Every `RACCOON_` variable the runner, `tool/raccoon-device` and the
packages read, one row each; the paragraphs above say more where a knob needs its context. A
variable set for `flutter run -d raccoon` reaches the helper and the runner
it starts: the Flutter tool passes the runner none of its flags, so these
stand in for them.

| Variable | Read by | Values (default) | What it does | Since |
| --- | --- | --- | --- | --- |
| `RACCOON_HEADLESS` | runner (`serve`) | `1` (unset) | `--headless`: no client is expected. `RaccoonTestDevice.launch` sets it unless `headless: false` | #47 |
| `RACCOON_RENDERER` | runner | `auto`, `gl`, `metal`, `vulkan`, `software` (`auto`) | `--renderer`, taken while the flag is `auto` | #18 |
| `RACCOON_VIEWS` | runner | `1` (unset) | `--views`: views mode | #182 |
| `RACCOON_IMPELLER` | runner | `1`, `sdf` (unset: Skia) | `--impeller`: Impeller on the GL renderer; `sdf` adds `--impeller-use-sdfs` | #379 |
| `RACCOON_FLUTTER_GPU` | runner | `1` (unset) | `--flutter-gpu`: Flutter GPU, with Impeller | #379 |
| `RACCOON_EGL_LIBRARY` | runner, Linux | a library name or path (`libEGL.so.1`) | The EGL the GL renderer opens; one that isn't there acts as a machine without EGL | — |
| `RACCOON_GTK` | runner, Linux | `off` (unset) | Acts as on a machine without GTK: a plugin that links it is left out, told to a client as no host | — |
| `RACCOON_GL_DEVICE` | runner, Linux | `auto`, `surfaceless`, `device`, a render node such as `/dev/dri/renderD128` (`auto`) | Which EGL displays the GL renderer tries: `auto` is Mesa's surfaceless platform, then the EGL devices | #123 |
| `RACCOON_CAMERA_SOURCE` | runner | a PNG or JPEG, a video on Windows (unset: the test pattern) | `--camera-source`: what the camera shows; the flag wins | #96 |
| `RACCOON_DART_PROFILER` | helper (`run`) | `on`, `off` (unset: off under iSH, else as the Flutter tool asks) | Whether `--enable-dart-profiling` reaches the runner | — |
| `RACCOON_PARENT_PID` | runner | a pid (the helper's `run` sets the Flutter tool's) | The run stops when that process is gone, as when its parent is | #50 |
| `RACCOON_TRACE` | runner | any value (unset) | Prints the client's resize, pointer and key messages, the window, camera and shared_preferences calls the runner answers, and the GL and Metal renderers' buffer events | — |
| `RACCOON_PTRACE_ANY` | runner, Linux | any value (unset) | Lets any process of the user attach a debugger, for a runner a test harness started | — |
| `RACCOON_ENDPOINT` | the app, through `package:raccoon` | `unix:<socket>` (set by the runner) | What `Raccoon().isPresent` reads; the runner sets it, not the user | — |
| `RACCOON_RUNNER` | helper, raccoon_runtime | a runner binary (`build/raccoon_runner` in a checkout, else the release archive's) | The runner the helper starts; `RaccoonTestDevice.launchBundle`'s when no `runnerBinary` is passed | — |
| `RACCOON_ENGINE_CACHE` | helper (`ping`, `tool/engine_dir.sh`), raccoon_runtime (`RuntimeStore`) | a directory (`$XDG_CACHE_HOME/raccoon/engines`, else `~/.cache/raccoon/engines`) | Where the engines are kept, one folder per engine revision | — |
| `RACCOON_PLUGINS` | helper (`install`), `tool/plugins_windows.dart` | `build`, `cached`, `off` (unset: the app's setting, the host's default, else `build`) | How much an install does with native plugins and native assets | #214 |
| `RACCOON_PLUGIN_CACHE` | helper | a directory (`$XDG_CACHE_HOME/raccoon/plugins/linux` on Linux, `.../plugins/<engine revision>` on macOS and Windows; `~/.cache` without `XDG_CACHE_HOME`) | Where built plugins and kept failures go | #40 |
| `RACCOON_PREBUILT_PLUGINS` | helper, Linux and macOS | a URL (the release's `plugins-linux-<arch>.tar.gz`, or `plugins-<engine>-macos-<arch>.tar.gz`, for this runner's version) | The prebuilt plugin archive an install fetches. Set on Linux, any hosted plugin may come from it, not only those `tool/plugins`' lock names | #40 |
| `RACCOON_NO_PREBUILT` | helper, Linux and macOS | any value (unset) | Fetches no prebuilt archive: what the cache lacks builds | #40 |
| `RACCOON_PLUGIN_JOBS` | helper, Linux | N > 0 (up to eight sharing half the cores through a jobserver, with ninja 1.13; else up to four) | How many plugins build at once; `1` one at a time | #393 |
| `RACCOON_RETRY_PLUGINS` | helper, `tool/plugins_windows.dart` | `1` (unset: a failure is kept a day) | Builds a plugin kept failed again at once | #136 |
| `RACCOON_NO_SWIFT_PACKAGES` | helper, macOS | `1` (unset) | Builds every plugin through CocoaPods, none through its Swift package | #187 |
| `RACCOON_PREBUILD_ALL` | helper (`prebuild`) | `1` (unset) | Fails the prebuild when any plugin failed to build, as CI's check | #237 |
| `RACCOON_PROTOC_DIR` | `tool/protoc.sh` | a directory (`~/.local/raccoon/protoc`) | Where protoc is installed. Elsewhere, pass CMake `-DRACCOON_PROTOC=` its binary: CMake looks in the default | — |
| `RACCOON_ENGINE_DIR` | raccoon_runtime (`RaccoonTestDevice.launchBundle`) | an engine directory (the runtime store's, for the SDK on the PATH) | The engine when no `engineDir` is passed. Also the CMake variable of the same name, the directory with the embedder header | — |
| `RACCOON_ICU` | raccoon_runtime (`RaccoonTestDevice.launchBundle`) | an `icudtl.dat` (the SDK's) | The ICU data when no `icuData` is passed | — |
| `RACCOON_UPDATE_GOLDENS` | raccoon_runtime | `1` (unset) | Writes every golden again | #47 |
| `RACCOON_CONTROL` | raccoon_mcp, through raccoon_runtime's `RaccoonControlClient` | a host's control file (unset: the newest live host) | Which host's control endpoint raccoon_mcp takes | #48 |
| `RACCOON_MCP_HEADLESS` | raccoon_mcp's tests | `1` (unset) | Runs the device tests headless too | #48 |

The runner's flags (`raccoon_runner --help`):

| Flag | Command | Default | What it does |
| --- | --- | --- | --- |
| `--engine-dir DIR`, `--assets DIR`, `--icu FILE` | both | required | The engine (`tool/engine_dir.sh` prints it), the app's `flutter_assets`, the SDK's `icudtl.dat` |
| `--socket PATH` | `serve` | required | The client's Unix socket |
| `--headless` | `serve` | off | No client is expected |
| `--out F` | `render` | `frame.ppm` | Where the frame goes, each view beside it |
| `--frames N` | `render` | 1 | Frames to wait for before writing |
| `--timeout-ms N` | `render` | 10000 | How long to wait for them |
| `--rgba` | `render` | off | Reads the frame as RGBA whatever it says |
| `--view WxH@DPR` | `render` | none | A view beside the first, once for each; views mode |
| `--width N`, `--height N`, `--dpr X` | both | 800, 600, 1 | The size in physical pixels and the pixel ratio |
| `--data-dir DIR` | both | in memory | Where the app's data persists |
| `--renderer NAME` | both | `auto` | `auto`, `gl`, `metal`, `vulkan` or `software` |
| `--views` | both | off | Views mode |
| `--impeller`, `--flutter-gpu` | both | off | Impeller on the GL renderer; Flutter GPU with it |
| `--plugins MANIFEST` | both | none | The native plugins to load; the helper's install writes it |
| `--camera-source FILE` | both | the test pattern | What the camera shows |
| `-- SWITCHES` | both | none | Engine switches, after the runner's own |
| `--version`, `--help` | | | The version; the usage, with the runner's main variables |

The helper's verbs (`tool/raccoon-device`):
`ping`, `install [--instance KEY] <localPath> <appName>`, `uninstall
[--instance KEY] <appName>`, `run [--instance KEY] [--size WxH@R] <appName>
[engine switches]` and `prebuild <project> <archive.tar.gz>`.

## Build

Linux needs a C++17 compiler, CMake and Ninja; macOS the Xcode command-line
tools plus `brew install cmake ninja`; Windows Visual Studio's C++ workload
(MSVC, with its own CMake and Ninja) and Git Bash, from which the commands
below run once the MSVC environment is loaded (`vcvars64.bat`).

```sh
tool/protoc.sh                       # user-local protoc 21.12, once
cmake -S . -B build -G Ninja -DRACCOON_ENGINE_DIR="$(tool/engine_dir.sh)"
ninja -C build                       # first build also compiles protobuf-lite
```

After a Flutter upgrade, run the `cmake` line again: the engine revision,
and its folder, changed. After an Xcode update, start a new build folder:
CMake keeps the path of the SDK it first found, which the update removes.

Without `-DCMAKE_BUILD_TYPE` the build is RelWithDebInfo: optimised, with
symbols. Unoptimised, the pixel path costs about four times the CPU (#159).

CI (`.github/workflows/runner-ci.yml`) does the same on Linux x64, both Mac
architectures and Windows x64, each on Flutter 3.50 and 3.47, bundles the
examples, renders a frame, and runs `raccoon_runtime`'s tests, whose
integration tests drive the built runner. It runs when started by hand,
from the Actions tab or with `gh workflow run runner-ci.yml --ref main`,
not on every push.

## Prebuilt binaries

Every tag `runner-v<VERSION>` publishes
`raccoon_runner-<version>-<platform>.tar.gz` for `linux-x64`, `linux-arm64`, `macos-arm64`,
`macos-x64` and `windows-x64` (with `raccoon_runner.exe`; its helper runs in
Git Bash) on the [releases
page](https://github.com/SoFluffyOS/raccoon/releases), packed by
`tool/package.sh`: the binary, `tool/raccoon-device` with `engine_dir.sh`,
`package_scope.dart`, `plugins_windows.dart` and `plugins/pubspec.lock`, `VERSION` and `LICENSE`,
with the plugin library and its headers on Linux and `flutter_windows.dll`
on Windows. The common plugins are assets of their own:
`plugins-linux-<arch>.tar.gz`, and `plugins-<engine>-macos-<arch>.tar.gz`
for each Flutter version the release builds for. The Mac
binaries run on macOS 12 and later, as the engine does; the Linux ones are
built on Ubuntu 22.04, for its glibc and later, and need neither GL nor
GTK: without EGL they draw in software, and without GLib they load no
plugins. Unpacked into a folder it works as a runtime
on its own, and the Raccoon Simulator fetches the archive for its host
itself.

```sh
mkdir raccoon_runner && tar xzf raccoon_runner-<version>-<platform>.tar.gz -C raccoon_runner
raccoon_runner/raccoon_runner --version
raccoon_runner/tool/raccoon-device ping    # finds the binary beside it
```

The binaries are not notarized. macOS quarantines a browser download, so
clear that before the first run: `xattr -d com.apple.quarantine
raccoon_runner/raccoon_runner`. A download by a tool carries no quarantine
attribute.

`VERSION` holds the version, which `--version` prints; a `-pre.N` suffix
marks a prerelease. To release, bump `VERSION`, commit, and push the tag
`runner-v$(cat VERSION)`: `.github/workflows/runner-release.yml` refuses a tag
that does not match. Plain `v*` tags are the `raccoon` package's. Run by
hand, the workflow builds and keeps the archives as artifacts without
publishing them.

Without a checkout, the device is registered with `raccoon_runtime`
from the repository (2.5 s, a fresh pub cache):

```sh
flutter config --enable-custom-devices
dart pub global activate --source git https://github.com/SoFluffyOS/raccoon.git --git-path packages/raccoon_runtime
dart pub global run raccoon_runtime:raccoon_device setup --helper "$PWD/raccoon_runner/tool/raccoon-device"
flutter run -d raccoon
```

First run, measured (2026-11-16, Flutter 3.50.0, Linux x64 on a Ryzen 9
7945HX, nothing of Raccoon on the machine, median of 3, over IPv4). The
runner archive is 554 KB, 0.3 s; the engine 15.3 MB, 2.5-2.8 s, 0.19 s of
it the unzip; the Linux plugin archive 164 KB, 0.2 s. Registering the
device takes 0.2-0.7 s. From `flutter run -d raccoon` to the first frame,
since #367 and #368: `example/hello` 3.4 s, an app with
flutter_libserialport to build 4.4 s, one with url_launcher,
shared_preferences, path_provider, sqlite3_flutter_libs and file_selector
from the plugin archive 5.1 s. The engine downloads during the tool's
kernel compile, and the install takes 0.1-1.0 s; the rest is the tool's:
kernel 1.9-3.2 s, bundle 0.8-1.0 s, 0.4 s to launch. The 0.3.0-pre.31
release takes 6.2, 7.2 and 39 s for the same three; there sqlite3_flutter_libs
builds, 26 s. A slow resolver adds its stall to each GitHub download:
12 s for the archive, whose download redirects to a second host.

## Try it

```sh
tool/render_example.sh               # build/frame.png of example/hello
```

Serve the example and look at it from `packages/raccoon_view/example`,
run with `--dart-define=RACCOON_SOCKET=<the socket>` (it looks for
`raccoon/runner.sock` otherwise):

```sh
build/raccoon_runner serve \
  --engine-dir "$(tool/engine_dir.sh)" \
  --assets example/hello/build/flutter_assets \
  --icu "$FLUTTER_SDK/bin/cache/artifacts/engine/linux-x64/icudtl.dat" \
  --socket "$XDG_RUNTIME_DIR/raccoon/hello.sock"
```

On macOS the ICU data is under `engine/darwin-x64` and the sockets live in
`$TMPDIR/raccoon`, which is where `tool/raccoon-device` puts them; on
Windows under `engine/windows-x64` and in `%TEMP%\raccoon`.

Run `build/raccoon_runner --help` for every option. The size is
in pixels: `--width 1170 --height 2532 --dpr 3` is a 390 × 844 phone at 3x.

Register the custom device and run any project on it:

```sh
flutter config --enable-custom-devices
HELPER="$PWD/tool/raccoon-device"
(cd ../../packages/raccoon_runtime && dart run raccoon_runtime:raccoon_device setup --helper "$HELPER")
flutter run -d raccoon
```

The integration tests in `packages/raccoon_runtime` drive the real runner,
a file per subject in `test/integration/`. `dart test` runs them side by
side. The two files tagged `timing` bound frame rates and waits, or starve a
GPU ring when the test is held up, so CI runs them after the rest, one at a
time:

```sh
dart test -x timing && dart test -t timing --concurrency=1
```

## Benchmark: clean build to first frame

Compares the host's desktop device with Raccoon on Flutter Wonderous:

```sh
P="$(tool/bench/wonderous.sh)"           # clone, add the first-frame probe, add the platform folder
python3 tool/bench/first_frame.py "$P"   # 3 rounds each, flutter clean before every run
python3 tool/bench/first_frame.py "$P" --warm   # the same without flutter clean
```

The Raccoon device must be registered first (see above).

## Protocol changes

Edit `proto/raccoon/v1/runner.proto`, rebuild (CMake regenerates the C++),
and run `packages/raccoon/tool/gen_proto.sh` for the Dart side. Bump
`RaccoonProtocol.version` on incompatible changes.

## Hosts

Linux, macOS and Windows, from the same sources; the per-host seams are the
wake descriptor (eventfd, a pipe, or a pair of sockets for Windows'
`WSAPoll`), socket flags, the shared buffers' backing (a memfd, or an
unlinked temporary file on macOS, whose POSIX shared memory cannot be read
with `read()`; none on Windows, where no handle crosses a socket), the GPU
renderer (EGL and dmabufs, Metal and IOSurfaces, or Vulkan and D3D11
textures), the engine library's
name, the pixel order, how the runner notices its parent is gone, and the
native plugins' object model and main loop (GObject and GLib, or
FlutterMacOS and the main run loop).

Windows has no shared memory across a socket, so pixel frames come inline;
GPU frames go through the Vulkan renderer's shared D3D11 textures, and
native plugins load as above. Those textures are shared the legacy way
(`D3D11_RESOURCE_MISC_SHARED`), the only kind Flutter's texture registrar
takes on the client's side: such a handle has no access list, so another
process of the same user that guesses it can read the frames (#126). A
client that would rather not takes pixel frames. The custom device starts the helper with Git for Windows' `bash.exe`, and the
runner stops when any process from its parent up through Git Bash to the
tool ends. Measured on a Ryzen 9 7945HX: `flutter run -d raccoon` in
example/hello reaches the VM service 4.4 s after Launching, hot reload
takes 71 ms; example/spin draws at 58 fps in a 1200x800 pane (runner 29%,
client 47% of a core) and 56 fps at 2400x1600 (99%, 130%), where copying
inline frames is the cost.

## Issues

Report here: [SoFluffyOS/raccoon](https://github.com/SoFluffyOS/raccoon/issues). One tracker for every piece of Raccoon, whichever the bug is in.

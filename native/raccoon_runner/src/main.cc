// raccoon_runner: hosts a Flutter app on the C embedder API.
//
//   raccoon_runner render --engine-dir DIR --assets DIR --icu FILE [--renderer auto|gl|metal|vulkan|software] [--out F] [--view WxH@DPR...]
//   raccoon_runner serve  --engine-dir DIR --assets DIR --icu FILE --socket P
//   raccoon_runner --version

#include <signal.h>
#if defined(_WIN32)
#include <io.h>
#include <windows.h>
#include <objbase.h>
#include <timeapi.h>
#include <tlhelp32.h>
// A windows.h macro that would rename the embedder's GetCurrentTime.
#undef GetCurrentTime
#else
#include <unistd.h>
#endif
#if defined(__linux__)
#include <sys/prctl.h>
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <cmath>
#include <unordered_map>
#include <utility>
#include <vector>

#include "engine_host.h"
#include "glib_pump.h"
#include "message_pump.h"
#include "run_loop_pump.h"
#include "event_loop.h"
#include "flutter_embedder.h"
#include "server.h"
#include "shared_buffers.h"
#include "standard_codec.h"
#if RACCOON_HAS_METAL
#include "surface_port_server.h"
#endif
#include "stderr_capture.h"

namespace {

// Buffers in the GPU ring: one being drawn, one on screen, one on its way
// back, and one of slack for the round trip.
constexpr size_t kGpuRing = 4;

struct Options {
  std::string command;
  raccoon::EngineOptions engine;
  std::string out = "frame.ppm";
  std::string socket;
  size_t frames = 1;
  int timeout_ms = 10000;
  // render: the frame read as RGBA whatever it says (--rgba).
  bool rgba = false;
  // serve: no client is expected (--headless, or RACCOON_HEADLESS=1).
  bool headless = false;
  // A manifest of native plugins to load (see plugins.h), or empty.
  std::string plugins;
  // render: views beside the app's own, each written beside --out as
  // NAME.view<N>.ppm (#182).
  struct ViewSize {
    size_t width = 0;
    size_t height = 0;
    double pixel_ratio = 1.0;
  };
  std::vector<ViewSize> views;
};

// How long the client may take to answer a platform message before the app
// gets "no plugin" instead: a reply that never comes must not hang it.
constexpr auto kReplyTimeout = std::chrono::seconds(5);
const std::string kNoReplyWhy =
    "the client did not answer in " + std::to_string(kReplyTimeout.count()) + " s";
// How long a platform message the app sends before any client came waits
// for the first one (#196): an IDE finds a new runner by polling its
// socket directory, and an app calls its plugins from the top of main().
constexpr auto kFirstClientWait = std::chrono::seconds(1);

// The log lines kept from before the first frame, the latest, for a client
// that arrives after them: an app that dies in main() has said why by then.
constexpr size_t kStartupLines = 200;
// How long a run whose app the engine would not start waits for a client
// to tell (#408): a host takes a run of a project it does not have open
// after 2 s.
constexpr auto kRefusedWait = std::chrono::seconds(5);

constexpr uint32_t kProtocolVersion = 1;
// How long a first SemanticsRequest waits for the app's tree, and how long
// semantics stay on without another ask or action when it names no time.
constexpr auto kSemanticsFirstTreeWait = std::chrono::seconds(3);
constexpr auto kSemanticsKeepOn = std::chrono::seconds(30);
// The longest a client may keep them on without asking again.
constexpr auto kSemanticsKeepOnMost = std::chrono::minutes(10);
// How long an ask right after input waits for the tree that input brings:
// a tap's new state comes with the app's next frame.
constexpr auto kSemanticsSettle = std::chrono::milliseconds(500);
constexpr uint64_t kSemanticsActionSetText = uint64_t{1} << 21;
// A frame's byte order as its message says it: the software renderer's,
// or the one a GPU renderer read it back in.
raccoon::v1::PixelFormat FormatOf(bool bgra) {
  return bgra ? raccoon::v1::PIXEL_FORMAT_BGRA8888 : raccoon::v1::PIXEL_FORMAT_RGBA8888;
}

void Usage(FILE* to) {
  std::fprintf(to,
               "usage: raccoon_runner render --engine-dir DIR --assets DIR"
               " --icu FILE [--out F] [--frames N] [--timeout-ms N] [--rgba]\n"
               "       raccoon_runner serve --engine-dir DIR --assets DIR"
               " --icu FILE --socket PATH [--headless]\n"
               "       raccoon_runner --version | --help\n"
               "       render takes [--view WxH@DPR] for each view beside the first\n"
               "common: [--width N] [--height N] [--dpr X] [--data-dir DIR] [--renderer auto|gl|metal|vulkan|software]"
               " [--views] [--impeller] [--flutter-gpu]"
               " [--plugins MANIFEST] [--camera-source PNG|JPEG]"
               " [-- engine switches...]\n");
}

void Help() {
  Usage(stdout);
  std::fprintf(stdout,
               "\n"
               "serve runs the app until it is stopped, with or without a client on the\n"
               "socket. Without one the engine renders at 60 Hz all the same, each frame\n"
               "read back and kept, the VM service is reachable, and a client that\n"
               "connects later gets the current frame first.\n"
               "\n"
               "--headless   says no client is expected, for tests and CI: what the app\n"
               "             asks of the client's plugins before one connects is answered\n"
               "             \"no plugin\" at once rather than after a second's wait, and\n"
               "             the runner says how many frames it presented as it stops.\n"
               "             A client may still connect, and is served as usual.\n"
               "\n"
               "environment:\n"
               "  RACCOON_HEADLESS=1   --headless, for a run through the Flutter tool\n"
               "  RACCOON_RENDERER     --renderer\n"
               "  RACCOON_VIEWS=1      --views\n"
               "  RACCOON_IMPELLER=1   --impeller: Impeller on the GL renderer, else Skia;\n"
               "                       sdf adds the distance-field shapes Flutter's Linux\n"
               "                       embedder draws with\n"
               "  RACCOON_FLUTTER_GPU=1  --flutter-gpu: Flutter GPU (flutter_scene), with Impeller\n"
               "  RACCOON_PARENT_PID   a process whose end stops the run, as the parent's does\n"
               "  RACCOON_TRACE=1      prints what the client sends\n");
}

bool ParseOptions(int argc, char** argv, Options* options) {
  if (argc < 2) return false;
  options->command = argv[1];
  for (int i = 2; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--") {
      for (int j = i + 1; j < argc; ++j) options->engine.extra_args.emplace_back(argv[j]);
      break;
    }
    if (arg == "--rgba") {
      options->rgba = true;
      continue;
    }
    if (arg == "--views") {
      options->engine.views = true;
      continue;
    }
    if (arg == "--headless") {
      options->headless = true;
      continue;
    }
    if (arg == "--impeller") {
      options->engine.impeller = true;
      continue;
    }
    if (arg == "--flutter-gpu") {
      options->engine.flutter_gpu = true;
      continue;
    }
    if (i + 1 >= argc) return false;
    const char* v = argv[++i];
    if (arg == "--engine-dir") options->engine.engine_dir = v;
    else if (arg == "--assets") options->engine.assets = v;
    else if (arg == "--icu") options->engine.icu = v;
    else if (arg == "--width") options->engine.width = std::strtoul(v, nullptr, 10);
    else if (arg == "--height") options->engine.height = std::strtoul(v, nullptr, 10);
    else if (arg == "--dpr") {
      // As a client's Resize: a ratio that is no number, or none above 0,
      // is 1 rather than one the engine refuses on every metrics event.
      const double ratio = std::strtod(v, nullptr);
      options->engine.pixel_ratio = std::isfinite(ratio) && ratio > 0 ? ratio : 1.0;
    }
    else if (arg == "--data-dir") options->engine.data_dir = v;
    else if (arg == "--plugins") options->plugins = v;
    else if (arg == "--renderer") options->engine.renderer = v;
    else if (arg == "--camera-source") options->engine.camera_source = v;
    else if (arg == "--out") options->out = v;
    else if (arg == "--socket") options->socket = v;
    else if (arg == "--frames") options->frames = std::strtoul(v, nullptr, 10);
    else if (arg == "--timeout-ms") options->timeout_ms = std::atoi(v);
    else if (arg == "--view") {
      Options::ViewSize view;
      char* end = nullptr;
      view.width = std::strtoul(v, &end, 10);
      if (*end != 'x') return false;
      view.height = std::strtoul(end + 1, &end, 10);
      if (*end == '@') view.pixel_ratio = std::strtod(end + 1, &end);
      if (*end != '\0' || view.width == 0 || view.height == 0 || view.pixel_ratio <= 0) {
        return false;
      }
      options->views.push_back(view);
      options->engine.views = true;
    }
    else return false;
  }
  const bool engine_ok = !options->engine.engine_dir.empty() &&
                         !options->engine.assets.empty() &&
                         !options->engine.icu.empty();
  if (options->command == "render") return engine_ok;
  if (options->command == "serve") return engine_ok && !options->socket.empty();
  return false;
}

// When the process started, near enough: before main, as globals are made.
const auto kLaunched = std::chrono::steady_clock::now();

long MillisBetween(std::chrono::steady_clock::time_point from,
                   std::chrono::steady_clock::time_point to) {
  return static_cast<long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count());
}

raccoon::EventLoop* g_loop = nullptr;
volatile std::sig_atomic_t g_stop = 0;

void OnSignal(int) {
  g_stop = 1;
  if (g_loop != nullptr) g_loop->Wake();
}

#if defined(_WIN32)

uint32_t ThisProcessId() { return GetCurrentProcessId(); }

// When the process |pid| started, or false when this one may not ask.
bool StartOf(uint32_t pid, FILETIME* start) {
  const HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (handle == nullptr) return false;
  FILETIME exit, kernel, user;
  const bool known = GetProcessTimes(handle, start, &exit, &kernel, &user) != 0;
  CloseHandle(handle);
  return known;
}

// The runner's ancestors whose end ends the run, nearest first: its parent,
// and on through Git Bash's processes to the first that is not one. Windows
// has no getppid, so they are found once, in a snapshot of the process
// table. The device helper runs in Git Bash, where the tool starts a
// launcher, the launcher the shell, and a forked copy of the shell waits
// on the runner; the tool stops a run by killing the launcher, which none
// of the others notice, and the shell has no pid of the tool to pass on.
std::vector<uint32_t> AncestorsToWatch() {
  struct Entry {
    uint32_t parent;
    std::string exe;
  };
  std::unordered_map<uint32_t, Entry> table;
  const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) return {};
  PROCESSENTRY32 entry{};
  entry.dwSize = sizeof(entry);
  for (BOOL more = Process32First(snapshot, &entry); more;
       more = Process32Next(snapshot, &entry)) {
    std::string exe = entry.szExeFile;
    for (char& c : exe) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    table[entry.th32ProcessID] = {entry.th32ParentProcessID, exe};
  }
  CloseHandle(snapshot);
  std::vector<uint32_t> ancestors;
  uint32_t pid = GetCurrentProcessId();
  FILETIME child_start;
  bool child_known = StartOf(pid, &child_start);
  // A bound, in case a reused pid makes a loop of the table.
  for (int depth = 0; depth < 16; ++depth) {
    const auto found = table.find(pid);
    if (found == table.end() || found->second.parent == 0) break;
    pid = found->second.parent;
    // A parent that started after its child is a pid handed out again
    // after the parent's exit, maybe before this runner started (#221).
    FILETIME start;
    const bool known = StartOf(pid, &start);
    if (known && child_known && CompareFileTime(&start, &child_start) > 0) break;
    ancestors.push_back(pid);
    // One that may not be asked is watched, but not walked past.
    if (!known) break;
    child_start = start;
    child_known = true;
    const auto parent = table.find(pid);
    if (parent == table.end() ||
        (parent->second.exe != "bash.exe" && parent->second.exe != "sh.exe")) {
      break;
    }
  }
  return ancestors;
}

// Whether the process behind |handle| started after this one: no ancestor
// can, so its pid was handed out again after the ancestor's exit.
bool StartedAfterThis(HANDLE handle) {
  FILETIME theirs, ours, exit, kernel, user;
  if (!GetProcessTimes(handle, &theirs, &exit, &kernel, &user) ||
      !GetProcessTimes(GetCurrentProcess(), &ours, &exit, &kernel, &user)) {
    return false;
  }
  return CompareFileTime(&theirs, &ours) > 0;
}

// Says when a process has exited. Its handle is opened up front, so a pid
// the system hands out again later is not taken for it; one handed out
// again before is told by its start, after this process's (#126).
class ProcessWatch {
 public:
  // A pid of 0 or 1 is no process, as on the other hosts.
  explicit ProcessWatch(uint32_t pid) : pid_(pid) {
    if (pid <= 1) return;
    handle_ = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    // One this process may not query (an elevated tool) is watched as
    // before, without its start.
    const bool queried = handle_ != nullptr;
    if (handle_ == nullptr && GetLastError() == ERROR_ACCESS_DENIED) {
      handle_ = OpenProcess(SYNCHRONIZE, FALSE, pid);
    }
    gone_ = (handle_ == nullptr && GetLastError() == ERROR_INVALID_PARAMETER) ||
            (queried && StartedAfterThis(handle_));
  }
  ~ProcessWatch() {
    if (handle_ != nullptr) CloseHandle(handle_);
  }
  ProcessWatch(const ProcessWatch&) = delete;
  ProcessWatch& operator=(const ProcessWatch&) = delete;

  uint32_t pid() const { return pid_; }
  bool Exited() const {
    return gone_ || (handle_ != nullptr && WaitForSingleObject(handle_, 0) == WAIT_OBJECT_0);
  }

 private:
  uint32_t pid_;
  HANDLE handle_ = nullptr;
  bool gone_ = false;
};

#else

uint32_t ThisProcessId() { return static_cast<uint32_t>(getpid()); }

#endif

// Engine log lines go to stdout unchanged: the Flutter tool reads the VM
// service line from there.
void PrintEngineLog(const std::string&, const std::string& message) {
  std::fprintf(stdout, "%s\n", message.c_str());
  std::fflush(stdout);
}

// What the engine says when it will not start the app: after
// FlutterEngineRun returned success, on its UI thread, only in its log
// (`Could not launch engine with configuration.`), the Dart error before it
// saying why. A kernel from another Flutter is the usual one: an app
// installed before the SDK was upgraded (#408).
class EngineRefusal {
 public:
  // True for the line that says the engine gave up; once.
  bool Read(const std::string& line) {
    if (said_) return false;
    static constexpr char kDartError[] = "Dart Error: ";
    if (const size_t at = line.find(kDartError); at != std::string::npos) {
      why_ = line.substr(at + sizeof(kDartError) - 1);
    }
    said_ = line.find("Could not launch engine with configuration") != std::string::npos;
    return said_;
  }

  // What the runner says: `the app did not start: WHAT; FIX`, FIX left out
  // when there is none. StartupFailure in raccoon_runtime reads it.
  std::string Message() const {
    static constexpr char kKernel[] = "Can't load Kernel binary: ";
    std::string why = why_;
    // The runner's "; " is the last: the engine's own become commas.
    for (size_t at; (at = why.find("; ")) != std::string::npos;) why.replace(at, 1, ",");
    if (why.rfind(kKernel, 0) == 0) {
      std::string detail = why.substr(sizeof(kKernel) - 1);
      if (!detail.empty() && detail.back() == '.') detail.pop_back();
      // Another Dart's kernel: its format version, or the same format and
      // another SDK hash.
      const bool other_sdk = detail.find("format version") != std::string::npos ||
                             detail.find("SDK hash") != std::string::npos;
      return std::string("the app did not start: ") +
             (other_sdk ? "built with another Flutter (" : "its kernel does not load (") +
             detail + "); flutter run -d raccoon builds it again";
    }
    if (!why.empty()) return "the app did not start: " + why;
    return "the app did not start: the engine could not launch it";
  }

 private:
  std::string why_;
  bool said_ = false;
};

// Log lines on their way to the client: the engine's, from its thread, and
// stderr's, from the capture's. The loop takes them.
class LogQueue {
 public:
  explicit LogQueue(raccoon::EventLoop& loop) : loop_(loop) {}

  void Push(const std::string& tag, const std::string& message) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      lines_.emplace_back(tag, message);
    }
    loop_.Wake();
  }

  std::vector<std::pair<std::string, std::string>> Take() {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::exchange(lines_, {});
  }

 private:
  raccoon::EventLoop& loop_;
  std::mutex mutex_;
  std::vector<std::pair<std::string, std::string>> lines_;
};

// |text| with every byte that is not part of valid UTF-8 replaced by '?':
// protobuf strings must be UTF-8, and a plugin may print anything.
std::string ValidUtf8(const std::string& text) {
  std::string out;
  out.reserve(text.size());
  size_t i = 0;
  while (i < text.size()) {
    // The sequence's length, from its lead byte; 0 for a byte that leads
    // none.
    const auto lead = static_cast<unsigned char>(text[i]);
    size_t length = 0;
    if (lead < 0x80) length = 1;
    else if ((lead >> 5) == 0x6) length = 2;
    else if ((lead >> 4) == 0xE) length = 3;
    else if ((lead >> 3) == 0x1E) length = 4;
    bool ok = length > 0 && i + length <= text.size();
    for (size_t k = 1; ok && k < length; ++k) {
      ok = (static_cast<unsigned char>(text[i + k]) >> 6) == 0x2;
    }
    if (!ok) {
      out.push_back('?');
      ++i;
      continue;
    }
    out.append(text, i, length);
    i += length;
  }
  return out;
}

// The runner's socket path without its .sock.
std::string SocketStem(const std::string& socket) {
  const std::string suffix = ".sock";
  if (socket.size() > suffix.size() &&
      socket.compare(socket.size() - suffix.size(), suffix.size(), suffix) == 0) {
    return socket.substr(0, socket.size() - suffix.size());
  }
  return socket;
}

// Where the GPU buffers' descriptors are served: the runner's socket path
// with .gpu in place of .sock, so discovery, which lists .sock files, does
// not take it for a runner.
std::string GpuSocketPath(const std::string& socket) { return SocketStem(socket) + ".gpu"; }

// Views mode (#182): where clients connect for a view of their own, and
// where view N's GPU buffers are served. Neither ends in .sock.
std::string ViewsSocketPath(const std::string& socket) { return SocketStem(socket) + ".views"; }

std::string ViewGpuSocketPath(const std::string& socket, FlutterViewId view) {
  return SocketStem(socket) + ".v" + std::to_string(view) + ".gpu";
}

// The engine's options with what the environment adds: RACCOON_RENDERER=
// gl|metal|software|auto stands in for --renderer, and RACCOON_VIEWS=1 for
// --views, so a run through the Flutter tool can ask for them.
raccoon::EngineOptions EngineOptionsFromEnvironment(raccoon::EngineOptions engine) {
  if (const char* env = std::getenv("RACCOON_RENDERER");
      env != nullptr && engine.renderer == "auto") {
    engine.renderer = env;
  }
  if (const char* env = std::getenv("RACCOON_VIEWS"); env != nullptr && std::strcmp(env, "1") == 0) {
    engine.views = true;
  }
  // The Flutter tool hands a custom device neither --enable-impeller nor
  // --enable-flutter-gpu: these ask for them through it (#379).
  if (const char* env = std::getenv("RACCOON_IMPELLER"); env != nullptr) {
    if (std::strcmp(env, "1") == 0) engine.impeller = true;
    if (std::strcmp(env, "sdf") == 0) engine.impeller = engine.impeller_sdfs = true;
  }
  if (const char* env = std::getenv("RACCOON_FLUTTER_GPU");
      env != nullptr && std::strcmp(env, "1") == 0) {
    engine.flutter_gpu = true;
  }
  return engine;
}

// How long the loop may sleep: until the next platform task or frame, at
// most |cap| milliseconds.
int NextWait(raccoon::EngineHost& host, int cap, bool inline_due = true) {
  int wait = cap;
  for (int next : {host.platform().MillisUntilNextTask(), host.MillisUntilVsync(),
                   host.MillisUntilCamera(),
                   inline_due ? host.frame().MillisUntilInline() : -1}) {
    if (next >= 0 && next < wait) wait = next;
  }
  return wait;
}

// What plugins' main loop is: GLib's on Linux, the main run loop on macOS,
// the thread's Win32 messages on Windows.
#if defined(__APPLE__)
using PluginPump = raccoon::RunLoopPump;
#elif defined(_WIN32)
using PluginPump = raccoon::MessagePump;
#else
using PluginPump = raccoon::GlibPump;
#endif

// Loads the plugins of |manifest|, if any, and keeps their main loop turning
// while the returned pump lives.
std::unique_ptr<PluginPump> LoadPlugins(raccoon::EngineHost& host, raccoon::EventLoop& loop,
                                        const std::string& manifest) {
  if (manifest.empty()) return nullptr;
#if RACCOON_HAS_PLUGINS
  auto pump = std::make_unique<PluginPump>(loop);
  std::string error;
  if (!host.LoadPlugins(manifest, &error)) {
    std::fprintf(stderr, "🦝 plugins: %s\n", error.c_str());
    return nullptr;
  }
  std::fprintf(stderr, "🦝 %zu plugins loaded\n", host.plugins_loaded());
  return pump;
#else
  (void)host;
  (void)loop;
  std::fprintf(stderr, "🦝 this runner was built without native plugins\n");
  return nullptr;
#endif
}

uint32_t Read32(const uint8_t* at) {
  return static_cast<uint32_t>(at[0]) | (static_cast<uint32_t>(at[1]) << 8) |
         (static_cast<uint32_t>(at[2]) << 16) | (static_cast<uint32_t>(at[3]) << 24);
}

// What the GPU socket carries, so a native client needs no protobuf: little
// endian, 'RGPU', generation, count, width, height, fourcc, modifier (64
// bits), then count pairs of stride and offset. On Linux one descriptor per
// buffer rides along, in index order; on macOS count IOSurface IDs follow
// the pairs instead, and nothing rides along.
//
// Then, ahead of each frame that has one, 'RFEN', generation, index, with
// the frame's fence riding along: signalled when the draw is done. And the
// client sends 'RREL', generation, index, fenced (1 when a fence rides
// along, signalled when its last use of the buffer is done) to give a
// buffer back.
//
// macOS: a client that takes surfaces by Mach port sends 'RPRT'. The runner
// answers 'RSVC', the length of a Mach service name, the name, then a
// 16-byte token, and announces the ring in use again; the client asks that
// service for each set's surfaces (surface_port_server.h), and once an ask
// has reached it the rings are built without global surfaces. A client
// that never sends 'RPRT', or never reaches the service, keeps looking
// surfaces up by ID.
std::vector<uint8_t> GpuSocketPayload(const raccoon::GpuBufferSet& set) {
  std::vector<uint8_t> out;
  auto put32 = [&out](uint32_t value) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(value >> (8 * i)));
  };
  auto put64 = [&out](uint64_t value) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<uint8_t>(value >> (8 * i)));
  };
  out.insert(out.end(), {'R', 'G', 'P', 'U'});
  put32(set.generation);
  put32(static_cast<uint32_t>(set.strides.size()));
  put32(static_cast<uint32_t>(set.width));
  put32(static_cast<uint32_t>(set.height));
  put32(set.fourcc);
  put64(set.modifier);
  for (size_t i = 0; i < set.strides.size(); ++i) {
    put32(set.strides[i]);
    put32(set.offsets[i]);
  }
  for (const uint32_t id : set.surface_ids) put32(id);
  return out;
}

std::vector<uint8_t> FencePayload(const raccoon::SoftwareFrame::Gpu& gpu) {
  std::vector<uint8_t> out = {'R', 'F', 'E', 'N'};
  for (uint32_t value : {gpu.generation, static_cast<uint32_t>(gpu.index)}) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(value >> (8 * i)));
  }
  return out;
}

void FillGpuBuffers(const raccoon::GpuBufferSet& set, const std::string& socket,
                    raccoon::v1::GpuBuffers* out) {
  out->set_generation(set.generation);
  out->set_count(static_cast<uint32_t>(set.strides.size()));
  out->set_width(static_cast<uint32_t>(set.width));
  out->set_height(static_cast<uint32_t>(set.height));
  out->set_fourcc(set.fourcc);
  out->set_modifier(set.modifier);
  for (const uint32_t stride : set.strides) out->add_strides(stride);
  for (const uint32_t offset : set.offsets) out->add_offsets(offset);
  out->set_socket(socket);
}

FlutterPointerPhase ToPhase(raccoon::v1::PointerPhase phase) {
  switch (phase) {
    case raccoon::v1::POINTER_PHASE_ADD: return kAdd;
    case raccoon::v1::POINTER_PHASE_REMOVE: return kRemove;
    case raccoon::v1::POINTER_PHASE_HOVER: return kHover;
    case raccoon::v1::POINTER_PHASE_DOWN: return kDown;
    case raccoon::v1::POINTER_PHASE_MOVE: return kMove;
    case raccoon::v1::POINTER_PHASE_UP: return kUp;
    case raccoon::v1::POINTER_PHASE_PAN_ZOOM_START: return kPanZoomStart;
    case raccoon::v1::POINTER_PHASE_PAN_ZOOM_UPDATE: return kPanZoomUpdate;
    case raccoon::v1::POINTER_PHASE_PAN_ZOOM_END: return kPanZoomEnd;
    // Named, and any phase this runner doesn't know: both a cancel.
    case raccoon::v1::POINTER_PHASE_CANCEL:
    default: return kCancel;
  }
}

FlutterPointerEvent ToFlutterPointer(const raccoon::v1::PointerEvent& event,
                                     uint64_t now_micros) {
  FlutterPointerEvent out{};
  out.struct_size = sizeof(FlutterPointerEvent);
  out.phase = ToPhase(event.phase());
  out.timestamp = event.timestamp_micros() == 0 ? now_micros : event.timestamp_micros();
  out.x = event.x();
  out.y = event.y();
  out.device = event.pointer_id();
  switch (event.device()) {
    case raccoon::v1::POINTER_DEVICE_TOUCH: out.device_kind = kFlutterPointerDeviceKindTouch; break;
    case raccoon::v1::POINTER_DEVICE_TRACKPAD: out.device_kind = kFlutterPointerDeviceKindTrackpad; break;
    default: out.device_kind = kFlutterPointerDeviceKindMouse; break;
  }
  out.buttons = event.buttons();
  // A gesture's pan, scale and rotation; a scale of 0 was never meant.
  out.pan_x = event.pan_x();
  out.pan_y = event.pan_y();
  out.scale = event.scale() == 0 ? 1.0 : event.scale();
  out.rotation = event.rotation();
  if (event.scroll_delta_x() != 0 || event.scroll_delta_y() != 0) {
    out.signal_kind = kFlutterPointerSignalKindScroll;
    out.scroll_delta_x = event.scroll_delta_x();
    out.scroll_delta_y = event.scroll_delta_y();
  }
  return out;
}

FlutterKeyEvent ToFlutterKey(const raccoon::v1::KeyEvent& event,
                             uint64_t now_micros) {
  FlutterKeyEvent out{};
  out.struct_size = sizeof(FlutterKeyEvent);
  out.timestamp = event.timestamp_micros() == 0
                      ? static_cast<double>(now_micros)
                      : static_cast<double>(event.timestamp_micros());
  switch (event.kind()) {
    case raccoon::v1::KEY_KIND_UP: out.type = kFlutterKeyEventTypeUp; break;
    case raccoon::v1::KEY_KIND_REPEAT: out.type = kFlutterKeyEventTypeRepeat; break;
    default: out.type = kFlutterKeyEventTypeDown; break;
  }
  out.physical = event.physical();
  out.logical = event.logical();
  out.character = event.character().empty() ? nullptr : event.character().c_str();
  out.synthesized = event.synthesized();
  out.device_type = kFlutterKeyEventDeviceTypeKeyboard;
  return out;
}

int Render(const Options& options) {
  raccoon::EventLoop loop;
  // The engine says it will not start the app only on stderr, after it
  // returned success (#408): read there, the run ends at once rather than
  // at its timeout.
  LogQueue logs(loop);
  raccoon::StderrCapture capture;
  capture.Start([&logs](const std::string& line) { logs.Push("stderr", line); });
  EngineRefusal refusal;
  bool refused = false;
  raccoon::EngineHost host;
  std::string error;
  const raccoon::EngineOptions engine = EngineOptionsFromEnvironment(options.engine);
  if (!host.Start(engine, PrintEngineLog, [&loop] { loop.Wake(); },
                  &error)) {
    std::fprintf(stderr, "🦝 %s\n", error.c_str());
    return 1;
  }
  const auto plugins = LoadPlugins(host, loop, options.plugins);
  std::vector<FlutterViewId> views;
  for (const Options::ViewSize& size : options.views) {
    const FlutterViewId view = host.AddView();
    if (view == 0) break;
    host.Resize(view, size.width, size.height, size.pixel_ratio);
    views.push_back(view);
  }
  // Every view has its frames.
  auto Done = [&]() {
    if (host.frame().FrameCount() < options.frames) return false;
    for (const FlutterViewId view : views) {
      if (host.frame(view)->FrameCount() < options.frames) return false;
    }
    return true;
  };
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(options.timeout_ms);
  bool reported_first = false;
  while (!Done() && std::chrono::steady_clock::now() < deadline) {
    for (const auto& [tag, text] : logs.Take()) {
      if (refusal.Read(text)) refused = true;
    }
    if (refused) break;
    host.platform().RunDueTasks();
    host.ServiceViews();
    host.ServiceVsync();
    host.ServiceCamera();
    if (!reported_first && host.frame().FrameCount() > 0) {
      reported_first = true;
      std::fprintf(stderr, "🦝 first frame after %ld ms\n",
                   MillisBetween(host.started(), std::chrono::steady_clock::now()));
    }
    // An idle app posts no tasks, so never wait past the deadline.
    const long remaining = MillisBetween(std::chrono::steady_clock::now(), deadline);
    const int cap = static_cast<int>(remaining < 0 ? 0 : remaining);
    loop.RunOnce(NextWait(host, cap));
  }
  if (refused) {
    std::fprintf(stderr, "🦝 %s\n", refusal.Message().c_str());
    host.Shutdown();
    capture.Stop();
    return 1;
  }
  std::fprintf(stderr, "🦝 %zu frames presented, %zux%zu\n",
               host.frame().FrameCount(), host.frame().width(),
               host.frame().height());
  int exit_code = 0;
  if (host.frame().WritePpm(options.out, options.rgba)) {
    std::fprintf(stderr, "🦝 wrote %s\n", options.out.c_str());
  } else {
    std::fprintf(stderr, "🦝 no frame written\n");
    exit_code = 1;
  }
  // Each view beside --out: frame.ppm, frame.view1.ppm, ...
  const size_t dot = options.out.rfind('.');
  const std::string stem = dot == std::string::npos ? options.out : options.out.substr(0, dot);
  const std::string extension = dot == std::string::npos ? "" : options.out.substr(dot);
  for (const FlutterViewId view : views) {
    raccoon::SoftwareFrame& frame = *host.frame(view);
    const std::string out = stem + ".view" + std::to_string(view) + extension;
    std::fprintf(stderr, "🦝 view %lld: %zu frames presented, %zux%zu\n",
                 static_cast<long long>(view), frame.FrameCount(), frame.width(),
                 frame.height());
    if (frame.WritePpm(out, options.rgba)) {
      std::fprintf(stderr, "🦝 wrote %s\n", out.c_str());
    } else {
      std::fprintf(stderr, "🦝 no frame written for view %lld\n", static_cast<long long>(view));
      exit_code = 1;
    }
  }
  host.Shutdown();
  capture.Stop();
  return exit_code;
}

// What a client of the runner is: the first, on its socket, showing the
// app's first view, or one on the views socket, showing a view of its own
// (#182). How it takes frames, and how far it has.
struct Client {
  FlutterViewId view = 0;
  std::unique_ptr<raccoon::RunnerServer> server;
  // Where it takes GPU buffers' descriptors; empty when there is none.
  std::unique_ptr<raccoon::RunnerServer> gpu_server;
  std::string gpu_socket;
  size_t last_sent = 0;
  bool vm_sent = false;
  bool shared = false;
  std::unique_ptr<raccoon::SharedBufferPool> pool;
  // Which set pool is, as the client was told (#135).
  uint32_t shared_generation = 0;
  // GPU buffers: the client asked for them in its hello, the set it was
  // told about on its socket, and the set whose descriptors went out on the
  // GPU socket.
  bool gpu = false;
  uint32_t gpu_told = 0;
  uint32_t gpu_fds_sent = 0;
  // It has an input method (ClientHello.composes).
  bool composes = false;
  // A view's client that hung up, let go after the turn.
  bool gone = false;
  // Its pointers down now, by id: what it leaves down is cancelled when it
  // goes, or the next client's taps meet a press that never ended
  // (raccoon#244).
  std::unordered_map<int64_t, raccoon::v1::PointerEvent> down;
};

#if !defined(_WIN32)
pid_t g_parent_at_start = 0;
#endif

int Serve(const Options& options) {
#if defined(_WIN32)
  // The ancestors to watch, first: a watch holds its process's handle, so
  // its pid isn't handed out again while the runner lives. Taken after the
  // engine and plugins started, a launcher gone meanwhile could already
  // have its pid reused, and the runner would watch nothing, as the parent
  // at the start of main is taken on the other hosts (#244, #345).
  std::vector<std::unique_ptr<ProcessWatch>> watches;
  for (const uint32_t pid : AncestorsToWatch()) {
    watches.push_back(std::make_unique<ProcessWatch>(pid));
  }
  if (const char* tool = std::getenv("RACCOON_PARENT_PID"); tool != nullptr) {
    watches.push_back(std::make_unique<ProcessWatch>(static_cast<uint32_t>(std::atoi(tool))));
  }
#endif
  raccoon::EventLoop loop;
  g_loop = &loop;
  std::signal(SIGINT, OnSignal);
  std::signal(SIGTERM, OnSignal);
#if defined(_WIN32)
  std::signal(SIGBREAK, OnSignal);
#endif

  // What package:raccoon's Raccoon().isPresent reads. Set before any thread
  // starts, since setenv races getenv.
  const std::string endpoint = "unix:" + options.socket;
#if defined(_WIN32)
  _putenv_s("RACCOON_ENDPOINT", endpoint.c_str());
#else
  setenv("RACCOON_ENDPOINT", endpoint.c_str(), 1);
#endif

  // The app's log reaches the client too: the engine's lines, and stderr,
  // where the engine prints what main() died of and the runner what went
  // unanswered. A client is often not there yet when that happens.
  LogQueue logs(loop);
  raccoon::StderrCapture capture;
  if (!capture.Start([&logs](const std::string& line) { logs.Push("stderr", line); })) {
    std::fprintf(stderr, "🦝 stderr stays the client's blind spot\n");
  }

  raccoon::EngineHost host;
  std::string error;
  raccoon::EngineOptions engine = EngineOptionsFromEnvironment(options.engine);
  auto on_log = [&logs](const std::string& tag, const std::string& message) {
    PrintEngineLog(tag, message);
    logs.Push(tag, message);
  };
  if (!host.Start(engine, on_log, [&loop] { loop.Wake(); }, &error)) {
    std::fprintf(stderr, "🦝 %s\n", error.c_str());
    return 1;
  }
  const auto plugins = LoadPlugins(host, loop, options.plugins);

  bool stop = false;
  // The first client, and the views' clients.
  Client first;
  std::vector<std::unique_ptr<Client>> views;
  // Where text goes: the client the user last pressed in. Its input method
  // takes the active field.
  Client* focus = &first;
  // What became of the plugins, for a client that just arrived.
  auto SendPlugins = [&first, &host]() {
    if (!first.server->has_client()) return;
#if RACCOON_HAS_PLUGINS
    raccoon::v1::RunnerMessage message;
    auto* plugins = message.mutable_plugins();
    for (const raccoon::PluginStatus& status : host.plugin_statuses()) {
      auto* entry = plugins->add_plugins();
      entry->set_name(status.name);
      entry->set_detail(status.detail);
      entry->set_state(
          status.state == "loaded"          ? raccoon::v1::PLUGIN_STATE_LOADED
          : status.state == "failed"        ? raccoon::v1::PLUGIN_STATE_FAILED
          : status.state == "built_nothing" ? raccoon::v1::PLUGIN_STATE_BUILT_NOTHING
          : status.state == "no_host"       ? raccoon::v1::PLUGIN_STATE_NO_HOST
          : status.state == "wants_view"    ? raccoon::v1::PLUGIN_STATE_NO_HOST
          : status.state == "wants_gtk"     ? raccoon::v1::PLUGIN_STATE_NO_HOST
          : status.state == "built_in"      ? raccoon::v1::PLUGIN_STATE_BUILT_IN
          : status.state == "skipped"       ? raccoon::v1::PLUGIN_STATE_SKIPPED
                                            : raccoon::v1::PLUGIN_STATE_UNSPECIFIED);
    }
    if (plugins->plugins_size() > 0) first.server->Send(message);
#endif
  };
  // The active text field, to the client in focus; a client with an input
  // method mirrors it there.
  auto SendTextField = [&focus](const raccoon::TextFieldState& state) {
    if (!focus->server->has_client()) return;
    raccoon::v1::RunnerMessage message;
    auto* field = message.mutable_text_field();
    field->set_active(state.active);
    field->set_text(state.text);
    field->set_selection_base(state.selection_base);
    field->set_selection_extent(state.selection_extent);
    field->set_composing_base(state.composing_base);
    field->set_composing_extent(state.composing_extent);
    field->set_multiline(state.multiline);
    field->set_input_action(state.input_action);
    field->set_obscure(state.obscure);
    focus->server->Send(message);
  };
  // The user pressed in |client|'s view: the app's focus and the text field
  // go there.
  auto Focus = [&](Client& client) {
    if (focus == &client) return;
    focus = &client;
    host.FocusView(client.view);
    host.text_input().SetComposer(client.composes);
    SendTextField(host.text_input().state());
  };
  // Platform messages waiting for the client's answer, by response id,
  // with when the app gets "no plugin" instead.
  struct Pending {
    const FlutterPlatformMessageResponseHandle* handle;
    std::string channel;
    std::chrono::steady_clock::time_point deadline;
  };
  std::unordered_map<uint64_t, Pending> pending;
  uint64_t next_response_id = 1;

  // What the app sent before any client came, for the first one, until
  // its wait is over.
  struct Early {
    std::string channel;
    std::string data;
    const FlutterPlatformMessageResponseHandle* handle;
    std::chrono::steady_clock::time_point deadline;
  };
  std::vector<Early> early;
  bool had_client = false;
  // A client put the app in the background or back (#199): the next one
  // must not find it with its frames off (#201).
  // The clients that last set the app's lifecycle and its settings: each
  // goes back to the host's when that client goes, not another (raccoon#244).
  Client* lifecycle_from = nullptr;
  Client* settings_from = nullptr;

  // Semantics are on while clients ask for them: building the tree costs
  // the app every frame. Asks made as they went on wait for the view's
  // first tree.
  struct SemanticsAsk {
    Client* client;
    uint32_t request_id;
    std::chrono::steady_clock::time_point deadline;
  };
  std::vector<SemanticsAsk> semantics_asks;
  auto semantics_keep_on = std::chrono::milliseconds(kSemanticsKeepOn);
  auto semantics_off_at = std::chrono::steady_clock::time_point{};
  auto KeepSemanticsOn = [&]() {
    semantics_off_at = std::chrono::steady_clock::now() + semantics_keep_on;
  };
  // When the app was last sent input, and how many trees had come by then.
  auto semantics_input_at = std::chrono::steady_clock::time_point{};
  uint64_t trees_at_input = 0;
  auto NoteInput = [&]() {
    if (!host.semantics_enabled()) return;
    semantics_input_at = std::chrono::steady_clock::now();
    trees_at_input = host.semantics_updates();
  };
  // Whether |view| has a tree, and one that came after the latest input or
  // as long after it as the app gets to send one.
  auto TreeSettled = [&](FlutterViewId view, std::chrono::steady_clock::time_point now) {
    return host.ReadSemantics(view, [](const auto&) {}) &&
           (host.semantics_updates() != trees_at_input ||
            now >= semantics_input_at + kSemanticsSettle);
  };
  auto AnswerSemantics = [&host](Client& client, uint32_t request_id) {
    raccoon::v1::RunnerMessage message;
    auto* tree = message.mutable_semantics_tree();
    tree->set_request_id(request_id);
    host.ReadSemantics(client.view, [tree](const std::vector<raccoon::SemanticsTree::Placed>& nodes) {
      for (const raccoon::SemanticsTree::Placed& placed : nodes) {
        const raccoon::SemanticsTree::Node& node = *placed.node;
        auto* out = tree->add_nodes();
        out->set_id(node.id);
        out->set_label(ValidUtf8(node.label));
        out->set_value(ValidUtf8(node.value));
        out->set_hint(ValidUtf8(node.hint));
        out->set_tooltip(ValidUtf8(node.tooltip));
        out->set_identifier(ValidUtf8(node.identifier));
        out->set_flags(node.flags);
        out->set_actions(node.actions);
        out->set_left(placed.left);
        out->set_top(placed.top);
        out->set_right(placed.right);
        out->set_bottom(placed.bottom);
        for (const int32_t child : node.children) out->add_children(child);
      }
    });
    client.server->Send(message);
  };
  // Answers the asks whose tree came or whose wait is over, and turns
  // semantics off after their quiet spell.
  auto ServiceSemantics = [&]() {
    const auto now = std::chrono::steady_clock::now();
    for (auto ask = semantics_asks.begin(); ask != semantics_asks.end();) {
      if (!TreeSettled(ask->client->view, now) && now < ask->deadline) {
        ++ask;
        continue;
      }
      const SemanticsAsk answered = *ask;
      ask = semantics_asks.erase(ask);
      AnswerSemantics(*answered.client, answered.request_id);
    }
    if (host.semantics_enabled() && semantics_asks.empty() && now >= semantics_off_at &&
        host.SetSemanticsEnabled(false)) {
      std::fprintf(stderr, "🦝 semantics off, %lld s without an ask\n",
                   static_cast<long long>(
                       std::chrono::duration_cast<std::chrono::seconds>(semantics_keep_on).count()));
    }
  };

  // The app's platform messages go to the first client, which serves them
  // for every view.
  auto Forward = [&](const std::string& channel, const uint8_t* data, size_t size,
                     const FlutterPlatformMessageResponseHandle* handle) {
        raccoon::v1::RunnerMessage message;
        raccoon::v1::PlatformMessage* out = message.mutable_platform_message();
        out->set_channel(channel);
        out->set_data(data, size);
        if (handle != nullptr) {
          const uint64_t id = next_response_id++;
          pending[id] = {handle, channel, std::chrono::steady_clock::now() + kReplyTimeout};
          out->set_response_id(id);
        }
        // A send that fails closes the client, and closing answers what is
        // pending, this one included: answered twice, the engine's handle
        // would be used after it freed it (#138).
        if (!first.server->Send(message) && handle != nullptr &&
            pending.erase(out->response_id()) == 1) {
          host.RespondNoPlugin(channel, handle, "no client");
        }
  };
  host.SetPlatformMessageCallback(
      [&](const std::string& channel, const uint8_t* data, size_t size,
          const FlutterPlatformMessageResponseHandle* handle) {
        if (first.server->has_client()) {
          Forward(channel, data, size, handle);
          return;
        }
        if (had_client || handle == nullptr || options.headless) {
          host.RespondNoPlugin(channel, handle, "no client");
          return;
        }
        early.push_back({channel, std::string(reinterpret_cast<const char*>(data), size),
                         handle, std::chrono::steady_clock::now() + kFirstClientWait});
      });
  // Answers what the client left too long; how long the loop may sleep
  // before the next one is due, at most |cap|.
  auto ExpireReplies = [&](int cap) {
    const auto now = std::chrono::steady_clock::now();
    int wait = cap;
    while (!early.empty() && early.front().deadline <= now) {
      host.RespondNoPlugin(early.front().channel, early.front().handle, "no client");
      early.erase(early.begin());
    }
    if (!early.empty()) {
      const long left = MillisBetween(now, early.front().deadline) + 1;
      if (left < wait) wait = static_cast<int>(left);
    }
    for (auto it = pending.begin(); it != pending.end();) {
      if (it->second.deadline <= now) {
        host.RespondNoPlugin(it->second.channel, it->second.handle, kNoReplyWhy.c_str());
        it = pending.erase(it);
        continue;
      }
      const long left = MillisBetween(now, it->second.deadline) + 1;
      if (left < wait) wait = static_cast<int>(left);
      ++it;
    }
    return wait;
  };

  // The lines from before the first frame, for a client that comes later.
  std::deque<raccoon::v1::RunnerMessage> startup_lines;
  bool startup_over = false;
  // When the engine would not start the app, if it would not (#408).
  EngineRefusal refusal;
  std::optional<std::chrono::steady_clock::time_point> refused_at;
  auto SendLogs = [&]() {
    for (auto& [tag, text] : logs.Take()) {
      if (!startup_over && !refused_at && tag == "stderr" && refusal.Read(text)) {
        refused_at = std::chrono::steady_clock::now();
        // Through the capture: the client gets it with the engine's lines.
        std::fprintf(stderr, "🦝 %s\n", refusal.Message().c_str());
      }
      raccoon::v1::RunnerMessage message;
      message.mutable_log()->set_tag(ValidUtf8(tag));
      message.mutable_log()->set_message(ValidUtf8(text));
      if (first.server->has_client()) first.server->Send(message);
      if (startup_over) continue;
      startup_lines.push_back(std::move(message));
      if (startup_lines.size() > kStartupLines) startup_lines.pop_front();
    }
    if (!startup_over && host.frame().FrameCount() > 0) {
      startup_over = true;
      startup_lines.clear();
      std::fprintf(stderr, "🦝 first frame %ld ms after launch\n",
                   MillisBetween(kLaunched, std::chrono::steady_clock::now()));
    }
  };

  // RACCOON_TRACE=1 prints what the client sends, for debugging a client.
  const bool trace = std::getenv("RACCOON_TRACE") != nullptr;
  // The Flutter tool started this runner; when it is gone, so is the run.
  // Through the device helper, the helper is the parent and
  // RACCOON_PARENT_PID names the tool. On Windows the runner watches its
  // ancestors through Git Bash instead (see AncestorsToWatch), and the
  // variable too where it names a process.
  const char* tool_env = std::getenv("RACCOON_PARENT_PID");
#if defined(_WIN32)
  // The watches, taken at the start (see the top of Serve).
  // The pid that is gone, or 0.
  auto GonePid = [&watches]() -> int {
    for (const auto& watch : watches) {
      if (watch->Exited()) return static_cast<int>(watch->pid());
    }
    return 0;
  };
#else
  // The parent at the start of main: taken here, after the engine and the
  // plugins started, a parent gone meanwhile was init already (raccoon#244).
  const pid_t parent = g_parent_at_start;
  const pid_t tool = tool_env == nullptr ? 0 : static_cast<pid_t>(std::atoi(tool_env));
  auto GonePid = [parent, tool]() -> int {
    if (getppid() != parent) return static_cast<int>(parent);
    return tool > 1 && kill(tool, 0) != 0 && errno == ESRCH ? static_cast<int>(tool) : 0;
  };
#endif

#if RACCOON_HAS_METAL
  // Surfaces by Mach port, for a client that asks: the service starts at the
  // first ask and stays; each client's ask gets the name and a token of its
  // own. A request with a client's token reached the service: that client
  // can take surfaces by port, so its ring stops being global. Until then a
  // client whose lookup fails still sees global surfaces by ID.
  raccoon::SurfacePortServer ports;
  std::mutex ports_mutex;
  std::vector<FlutterViewId> ports_asked;
  auto SharePorts = [&](Client* client) {
    std::string why;
    const bool started = ports.Start(
        [&host, &loop, &ports_mutex, &ports_asked](uint64_t view, uint32_t generation,
                                                   std::vector<uint32_t>* out) {
          {
            std::lock_guard<std::mutex> lock(ports_mutex);
            ports_asked.push_back(static_cast<FlutterViewId>(view));
          }
          loop.Wake();
          return host.GpuBufferPorts(static_cast<FlutterViewId>(view), generation, out);
        },
        &why);
    if (!started || !host.can_share_gpu_buffers_by_port()) {
      std::fprintf(stderr, "🦝 no surfaces by port (%s); by ID as before\n",
                   started ? "no Metal renderer" : why.c_str());
      return;
    }
    std::vector<uint8_t> answer = {'R', 'S', 'V', 'C'};
    const uint32_t length = static_cast<uint32_t>(ports.name().size());
    for (int i = 0; i < 4; ++i) answer.push_back(static_cast<uint8_t>(length >> (8 * i)));
    answer.insert(answer.end(), ports.name().begin(), ports.name().end());
    const auto token = ports.RenewToken(static_cast<uint64_t>(client->view));
    answer.insert(answer.end(), token.begin(), token.end());
    client->gpu_server->SendBytesWithFds(answer, {});
    // The ring in use again, global still: the client asks the service for
    // it, and that ask turns the next ring's surfaces private.
    client->gpu_fds_sent = 0;
  };
#endif

  // Whether the views socket listens: a hello says views only then, or a
  // client would open them on a socket that is not there.
  bool views_listening = false;

  // What every client's socket does with what it is sent; the first
  // client's adds the app's own channels below.
  auto ClientHandler = [&](Client* client) {
    raccoon::RunnerServer::Handler handler;
    handler.on_resize = [&host, client](const raccoon::v1::Resize& resize) {
      // Not Infinity or NaN: a ratio that is no number is the host's own.
      const double ratio = std::isfinite(resize.pixel_ratio()) && resize.pixel_ratio() > 0
                               ? resize.pixel_ratio()
                               : 1.0;
      if (std::getenv("RACCOON_TRACE") != nullptr) {
        std::fprintf(stderr, "🦝 resize view %lld %ux%u @%.2f\n",
                     static_cast<long long>(client->view), resize.width(), resize.height(),
                     resize.pixel_ratio());
      }
      host.Resize(client->view, resize.width(), resize.height(), ratio,
                  {resize.view_inset_top(), resize.view_inset_right(),
                   resize.view_inset_bottom(), resize.view_inset_left()});
    };
    handler.on_app_message = [&host, &lifecycle_from, &NoteInput, client](
                                 const raccoon::v1::AppMessage& message) {
      NoteInput();
      if (message.channel() == "flutter/lifecycle") lifecycle_from = client;
      host.SendPlatformMessage(message.channel(),
                               reinterpret_cast<const uint8_t*>(message.data().data()),
                               message.data().size());
    };
    handler.on_settings = [&host, &settings_from, client](const raccoon::v1::Settings& settings) {
      settings_from = client;
      raccoon::SettingsOverride device;
      for (const std::string& tag : settings.locales()) {
        raccoon::HostLocale locale = raccoon::ParseLocale(tag);
        if (!locale.language.empty()) device.locales.push_back(std::move(locale));
      }
      // A scale that is no number would reach the app as null and fail the
      // whole update (raccoon#244).
      if (settings.has_text_scale_factor() && std::isfinite(settings.text_scale_factor()) &&
          settings.text_scale_factor() > 0) {
        device.text_scale = settings.text_scale_factor();
      }
      if (settings.has_dark()) device.dark = settings.dark();
      if (settings.has_always_use_24_hour_format()) {
        device.always_24_hour = settings.always_use_24_hour_format();
      }
      host.ApplySettings(std::move(device));
    };
    handler.on_semantics_request = [&, client](const raccoon::v1::SemanticsRequest& request) {
      semantics_keep_on = request.keep_on_millis() == 0
                              ? std::chrono::milliseconds(kSemanticsKeepOn)
                              : std::min(std::chrono::milliseconds(request.keep_on_millis()),
                                         std::chrono::milliseconds(kSemanticsKeepOnMost));
      KeepSemanticsOn();
      if (!host.semantics_enabled() && host.SetSemanticsEnabled(true)) {
        std::fprintf(stderr, "🦝 semantics on\n");
      }
      const auto now = std::chrono::steady_clock::now();
      if (!host.semantics_enabled() || TreeSettled(client->view, now)) {
        AnswerSemantics(*client, request.request_id());
        return;
      }
      semantics_asks.push_back({client, request.request_id(), now + kSemanticsFirstTreeWait});
    };
    handler.on_semantics_action = [&, client](const raccoon::v1::SemanticsAction& action) {
      KeepSemanticsOn();
      NoteInput();
      std::vector<uint8_t> data;
      if (action.action() == kSemanticsActionSetText) {
        data = raccoon::EncodeValue(raccoon::CodecValue::String(action.text()));
      }
      if (trace) {
        std::fprintf(stderr, "🦝 semantics action %llx on node %d\n",
                     static_cast<unsigned long long>(action.action()), action.node_id());
      }
      host.SendSemanticsAction(client->view, action.node_id(), action.action(), data);
    };
    handler.on_pointer = [&host, client, &Focus, &NoteInput, trace](
                             const raccoon::v1::PointerEvent& pointer) {
      if (trace) {
        std::fprintf(stderr, "🦝 pointer view=%lld phase=%d x=%.1f y=%.1f buttons=%lld device=%d\n",
                     static_cast<long long>(client->view), static_cast<int>(pointer.phase()),
                     pointer.x(), pointer.y(), static_cast<long long>(pointer.buttons()),
                     pointer.pointer_id());
      }
      switch (pointer.phase()) {
        case raccoon::v1::POINTER_PHASE_DOWN:
          Focus(*client);
          NoteInput();
          client->down[pointer.pointer_id()] = pointer;
          break;
        case raccoon::v1::POINTER_PHASE_MOVE:
          if (auto held = client->down.find(pointer.pointer_id()); held != client->down.end()) {
            held->second = pointer;
          }
          break;
        case raccoon::v1::POINTER_PHASE_UP:
        case raccoon::v1::POINTER_PHASE_CANCEL:
        case raccoon::v1::POINTER_PHASE_REMOVE:
          NoteInput();
          client->down.erase(pointer.pointer_id());
          break;
        default:
          if (pointer.scroll_delta_x() != 0 || pointer.scroll_delta_y() != 0) NoteInput();
          break;
      }
      host.SendPointer(client->view, ToFlutterPointer(pointer, host.NowMicros()));
    };
    handler.on_key = [&host, &Focus, &NoteInput, client, trace](const raccoon::v1::KeyEvent& key) {
      NoteInput();
      // Typed in this client's view: it takes the focus a press would have
      // given it, or the keys went to whichever view was pressed last
      // (raccoon#244).
      Focus(*client);
      if (trace) {
        std::fprintf(stderr, "🦝 key kind=%d logical=%llx character=%s\n",
                     static_cast<int>(key.kind()),
                     static_cast<unsigned long long>(key.logical()),
                     key.character().c_str());
      }
      // Flutter takes no key without both codes; a debug app asserts on
      // each. The view always sends both.
      if (key.physical() == 0 || key.logical() == 0) {
        if (trace) std::fprintf(stderr, "🦝 key with no code dropped\n");
        return;
      }
      host.SendKey(ToFlutterKey(key, host.NowMicros()));
    };
    handler.on_text_editing = [&host, &Focus, &NoteInput,
                               client](const raccoon::v1::TextEditing& editing) {
      NoteInput();
      Focus(*client);
      host.text_input().ApplyEditing(editing.text(), editing.selection_base(),
                                     editing.selection_extent(),
                                     editing.composing_base(),
                                     editing.composing_extent());
    };
    handler.on_hello = [&, client](const raccoon::v1::ClientHello& hello) {
      raccoon::SoftwareFrame* frame = host.frame(client->view);
      client->shared = hello.shared_buffers();
      // A client that says hello again without shared buffers, one whose
      // set came short of its descriptors, takes frames inline from here
      // (#145).
      if (!client->shared && client->pool) {
        if (frame != nullptr) frame->SetSharedPool(nullptr);
        client->pool.reset();
      }
      client->gpu = false;
      if (hello.gpu_buffers()) {
        std::string gpu_error = "no GPU socket";
        if (!client->gpu_socket.empty() &&
            host.EnableGpuBuffers(client->view, kGpuRing, &gpu_error)) {
          client->gpu = true;
        } else {
          std::fprintf(stderr, "🦝 no GPU buffers: %s; frames by readback\n",
                       gpu_error.c_str());
        }
      }
      // A client that says hello again without GPU buffers takes pixels.
      if (!client->gpu) host.DisableGpuBuffers(client->view);
      client->gpu_told = 0;
      client->composes = hello.composes();
      if (focus == client) {
        host.text_input().SetComposer(client->composes);
        // A client that arrives mid-run learns which field is active.
        SendTextField(host.text_input().state());
      }
      if (client == &first) SendPlugins();
      // Its own first frame: after a client that took frames as GPU
      // buffers, the latest is in one, and an idle app sends no other.
      host.Redraw(client->view);
    };
    handler.on_release_buffer = [&host, client](const raccoon::v1::ReleaseBuffer& release) {
      if (release.generation() != 0) {
        host.ReleaseGpuBuffer(client->view, release.generation(),
                              static_cast<int>(release.index()));
        return;
      }
      // A release meant for a set since replaced would free the same index
      // in this one while its frame is read; 0 is a client that predates it.
      const uint32_t meant_for = release.shared_generation();
      if (meant_for != 0 && meant_for != client->shared_generation) return;
      if (client->pool) client->pool->Release(static_cast<int>(release.index()));
    };
    handler.on_client_connected = [&host, &views_listening, client]() {
      raccoon::v1::RunnerMessage hello;
      hello.mutable_hello()->set_protocol_version(kProtocolVersion);
      hello.mutable_hello()->set_pid(ThisProcessId());
      hello.mutable_hello()->set_views(host.views() && views_listening);
      hello.mutable_hello()->set_view_id(client->view);
      hello.mutable_hello()->set_semantics(true);
      client->server->Send(hello);
      client->last_sent = 0;
      client->vm_sent = false;
    };
    // What both sockets' clients leave behind when they go.
    handler.on_client_disconnected = [&, client]() {
      for (const auto& [id, pressed] : client->down) {
        raccoon::v1::PointerEvent cancel = pressed;
        cancel.set_phase(raccoon::v1::POINTER_PHASE_CANCEL);
        cancel.set_buttons(0);
        cancel.set_timestamp_micros(0);
        host.SendPointer(client->view, ToFlutterPointer(cancel, host.NowMicros()));
      }
      client->down.clear();
      semantics_asks.erase(std::remove_if(semantics_asks.begin(), semantics_asks.end(),
                                          [client](const SemanticsAsk& ask) {
                                            return ask.client == client;
                                          }),
                           semantics_asks.end());
      // What it showed the app as goes with it (#201), and only with it.
      if (settings_from == client) {
        host.ApplySettings({});
        settings_from = nullptr;
      }
      if (lifecycle_from == client) {
        static constexpr char kResumed[] = "AppLifecycleState.resumed";
        host.SendPlatformMessage("flutter/lifecycle",
                                 reinterpret_cast<const uint8_t*>(kResumed),
                                 sizeof(kResumed) - 1);
        lifecycle_from = nullptr;
      }
      if (focus == client) {
        focus = &first;
        host.text_input().SetComposer(first.composes);
      }
      if (raccoon::SoftwareFrame* frame = host.frame(client->view)) {
        frame->SetSharedPool(nullptr);
      }
      client->pool.reset();
      client->shared = false;
      host.DisableGpuBuffers(client->view);
      client->gpu = false;
      client->gpu_told = 0;
      // Its GPU socket goes with it: kept, it would refuse the next
      // client's and take that client's buffers and fences (#144).
      if (client->gpu_server) client->gpu_server->Disconnect();
    };
    return handler;
  };
  // A client's GPU socket.
  auto GpuHandler = [&](Client* client) {
    raccoon::RunnerServer::Handler handler;
    handler.on_client_connected = [&host, client] {
      client->gpu_fds_sent = 0;
      // A new view holds none of the ring. Frames named while none was
      // there (a tab hidden, its view gone) kept their buffers, and with the
      // ring full every frame went by readback, at the hold's 10 a second.
      host.ReleaseAllGpuBuffers(client->view);
    };
    handler.on_client_disconnected = [&, client] {
      client->gpu_fds_sent = 0;
      // Whatever it held, nothing samples now.
      host.ReleaseAllGpuBuffers(client->view);
#if RACCOON_HAS_METAL
      // The next client may not ask for ports, and a request the one gone
      // left queued must not count as its ask.
      ports.ForgetToken(static_cast<uint64_t>(client->view));
      {
        std::lock_guard<std::mutex> lock(ports_mutex);
        ports_asked.erase(std::remove(ports_asked.begin(), ports_asked.end(), client->view),
                          ports_asked.end());
      }
      host.ShareGpuBuffersByPort(client->view, false);
#endif
    };
    handler.on_raw = [&, client](const uint8_t* payload, size_t size, std::vector<int>& fds) {
#if RACCOON_HAS_METAL
      if (size >= 4 && std::memcmp(payload, "RPRT", 4) == 0) {
        SharePorts(client);
        return;
      }
#endif
      if (size >= 16 && std::memcmp(payload, "RREL", 4) == 0) {
        int fence = -1;
        if (Read32(payload + 12) != 0 && !fds.empty()) {
          fence = fds.front();
          fds.erase(fds.begin());
        }
        host.ReleaseGpuBuffer(client->view, Read32(payload + 4),
                              static_cast<int>(Read32(payload + 8)), fence);
        return;
      }
      // Not a message this runner knows: whatever it brought is let go.
      for (int fd : fds) close(fd);
      fds.clear();
    };
    return handler;
  };

  raccoon::RunnerServer::Handler handler = ClientHandler(&first);
  handler.on_shutdown = [&stop] { stop = true; };
  handler.on_platform_response = [&](const raccoon::v1::PlatformResponse& response) {
    const auto found = pending.find(response.response_id());
    if (found == pending.end()) return;
    const Pending waiting = std::move(found->second);
    pending.erase(found);
    if (response.handled()) {
      host.Respond(waiting.handle,
                   reinterpret_cast<const uint8_t*>(response.data().data()),
                   response.data().size());
    } else {
      host.RespondNoPlugin(waiting.channel, waiting.handle, "the client has no handler");
    }
  };
  handler.on_client_connected = [&, connected = handler.on_client_connected] {
    connected();
    // What the app said before it drew anything, why it stopped if it did.
    for (const auto& line : startup_lines) first.server->Send(line);
    std::fprintf(stderr, "🦝 client connected\n");
    had_client = true;
    for (const Early& waiting : early) {
      Forward(waiting.channel, reinterpret_cast<const uint8_t*>(waiting.data.data()),
              waiting.data.size(), waiting.handle);
    }
    early.clear();
  };
  handler.on_client_disconnected = [&, disconnected = handler.on_client_disconnected] {
    // Nobody will answer these now; let the app see "no plugin".
    for (const auto& [id, waiting] : pending) {
      host.RespondNoPlugin(waiting.channel, waiting.handle, "the client went away");
    }
    pending.clear();
    disconnected();
    if (focus == &first) host.text_input().SetComposer(false);
    std::fprintf(stderr, "🦝 client disconnected\n");
  };
  host.text_input().SetStateListener(
      [&](const raccoon::TextFieldState& state) { SendTextField(state); });

  first.server = std::make_unique<raccoon::RunnerServer>(loop, handler);
  if (!first.server->Listen(options.socket, &error)) {
    std::fprintf(stderr, "🦝 %s\n", error.c_str());
    // The engine runs already: its threads post to objects about to go.
    host.Shutdown();
    return 1;
  }
  // The GPU socket: a native client takes the buffers' descriptors here,
  // which Dart cannot. Named without .sock, so discovery does not list it.
  first.gpu_socket = GpuSocketPath(options.socket);
  first.gpu_server = std::make_unique<raccoon::RunnerServer>(loop, GpuHandler(&first));
  if (!first.gpu_server->Listen(first.gpu_socket, &error)) {
    std::fprintf(stderr, "🦝 %s\n", error.c_str());
    // The engine runs already: its threads post to objects about to go.
    host.Shutdown();
    return 1;
  }
  // The views socket: each connection is a view of its own (#182).
  std::unique_ptr<raccoon::RunnerServer> views_server;
  if (host.views()) {
    raccoon::RunnerServer::Handler views_handler;
    views_handler.on_accept = [&](int fd) {
      const FlutterViewId view = host.AddView();
      if (view == 0) {
        raccoon::RunnerServer::Refuse(fd);
        return;
      }
      auto client = std::make_unique<Client>();
      client->view = view;
      raccoon::RunnerServer::Handler view_handler = ClientHandler(client.get());
      Client* added = client.get();
      // A view's client that asks to stop stops only its view.
      view_handler.on_shutdown = [added] { added->server->Disconnect(); };
      view_handler.on_client_disconnected = [&, added,
                                             disconnected = view_handler.on_client_disconnected] {
        disconnected();
        host.RemoveView(added->view);
        added->gone = true;
        std::fprintf(stderr, "🦝 view %lld closed\n", static_cast<long long>(added->view));
      };
      client->server = std::make_unique<raccoon::RunnerServer>(loop, view_handler);
      client->gpu_server = std::make_unique<raccoon::RunnerServer>(loop, GpuHandler(client.get()));
      std::string gpu_error;
      const std::string gpu_socket = ViewGpuSocketPath(options.socket, view);
      if (client->gpu_server->Listen(gpu_socket, &gpu_error)) {
        client->gpu_socket = gpu_socket;
      } else {
        std::fprintf(stderr, "🦝 view %lld takes no GPU buffers: %s\n",
                     static_cast<long long>(view), gpu_error.c_str());
      }
      views.push_back(std::move(client));
      added->server->Adopt(fd);
      std::fprintf(stderr, "🦝 view %lld opened\n", static_cast<long long>(view));
    };
    views_server = std::make_unique<raccoon::RunnerServer>(loop, views_handler);
    views_listening = views_server->Listen(ViewsSocketPath(options.socket), &error);
    if (!views_listening) {
      std::fprintf(stderr, "🦝 no views: %s\n", error.c_str());
      views_server.reset();
    }
  }
  std::fprintf(stdout, "🦝 listening on unix:%s\n",
               options.socket.c_str());
  std::fflush(stdout);
  if (options.headless) {
    std::fprintf(stderr, "🦝 headless: no client expected; frames go on at 60 Hz\n");
  }

  // Sends |client| what is new for its view: the VM service, its GPU
  // buffers, and the latest frame.
  auto SendFrames = [&](Client& client) {
    raccoon::RunnerServer& server = *client.server;
    raccoon::RunnerServer& gpu_server = *client.gpu_server;
    raccoon::SoftwareFrame* frame = host.frame(client.view);
    if (frame == nullptr) return;
    // Nothing the client is sent blocks the loop, the app's platform
    // thread: messages queue while its socket is full (#144), and frames
    // wait in the renderer until the queue is empty, the newest replacing
    // the rest. A client paused in a debugger keeps its place; one that
    // leaves too much unread is let go by the server.
    // The GPU socket's too: a frame must not reach the client before the
    // fence it waits on (#146).
    const bool frames_held = server.backlog() > 0 || gpu_server.backlog() > 0;
    if (!client.vm_sent) {
      const std::string uri = host.vm_service_uri();
      if (!uri.empty()) {
        raccoon::v1::RunnerMessage message;
        message.mutable_vm_service()->set_uri(uri);
        server.Send(message);
        client.vm_sent = true;
      }
    }
    if (client.gpu) {
      raccoon::GpuBufferSet set;
      // The set is copied, its descriptors with it, only when the client
      // hasn't had it yet: not at every turn of the loop (#398).
      const uint32_t generation = host.GpuPoolGeneration(client.view);
      const bool told = generation != 0 && generation == client.gpu_told &&
                        (!gpu_server.has_client() || generation == client.gpu_fds_sent);
      if (!told && host.GpuBufferSetNow(client.view, &set)) {
        if (set.generation != client.gpu_told) {
          raccoon::v1::RunnerMessage message;
          FillGpuBuffers(set, client.gpu_socket, message.mutable_gpu_buffers());
          if (server.Send(message)) client.gpu_told = set.generation;
        }
        if (gpu_server.has_client() && set.generation != client.gpu_fds_sent) {
          if (gpu_server.SendBytesWithFds(GpuSocketPayload(set), set.fds)) {
            client.gpu_fds_sent = set.generation;
          }
        }
      }
      // A send that failed let the client go, and a view's client takes
      // its view, |frame| with it (#228).
      if (!server.has_client()) return;
      raccoon::SoftwareFrame::Gpu gpu;
      if (!frames_held && frame->TakeGpu(&gpu)) {
        // The fence goes first, to a client holding this set's buffers.
        if (gpu.fence_fd >= 0) {
          if (gpu_server.has_client() && client.gpu_fds_sent == gpu.generation) {
            gpu_server.SendBytesWithFds(FencePayload(gpu), {gpu.fence_fd});
          }
          close(gpu.fence_fd);
        }
        raccoon::v1::RunnerMessage message;
        auto* out = message.mutable_frame();
        out->set_sequence(gpu.sequence);
        out->set_width(static_cast<uint32_t>(gpu.width));
        out->set_height(static_cast<uint32_t>(gpu.height));
        out->set_row_bytes(static_cast<uint32_t>(gpu.width * 4));
        out->set_format(raccoon::v1::PIXEL_FORMAT_UNSPECIFIED);
        out->set_in_gpu_buffer(true);
        out->set_buffer_index(static_cast<uint32_t>(gpu.index));
        out->set_gpu_generation(gpu.generation);
        out->set_timestamp_micros(host.NowMicros());
        if (!server.Send(message)) {
          host.ReleaseGpuBuffer(client.view, gpu.generation, gpu.index);
        }
        client.last_sent = gpu.sequence;
      }
    }
    if (!server.has_client()) return;
    raccoon::SoftwareFrame::Shared shared;
    // A frame that waited for a buffer goes in the one given back.
    frame->PromoteInline();
    if (!frames_held && frame->TakeShared(&shared)) {
      raccoon::v1::RunnerMessage message;
      raccoon::v1::Frame* out = message.mutable_frame();
      out->set_sequence(shared.sequence);
      out->set_width(static_cast<uint32_t>(shared.width));
      out->set_height(static_cast<uint32_t>(shared.height));
      out->set_row_bytes(static_cast<uint32_t>(shared.row_bytes));
      out->set_format(FormatOf(shared.bgra));
      out->set_in_shared_buffer(true);
      out->set_buffer_index(static_cast<uint32_t>(shared.index));
      out->set_timestamp_micros(host.NowMicros());
      if (!server.Send(message) && client.pool) client.pool->Release(shared.index);
      client.last_sent = shared.sequence;
    }
    if (!server.has_client()) return;
    raccoon::SoftwareFrame::Copy copy;
    if (!frames_held && frame->CopyLatest(&copy, client.last_sent)) {
      raccoon::v1::RunnerMessage message;
      raccoon::v1::Frame* out = message.mutable_frame();
      out->set_sequence(copy.sequence);
      out->set_width(static_cast<uint32_t>(copy.width));
      out->set_height(static_cast<uint32_t>(copy.height));
      out->set_row_bytes(static_cast<uint32_t>(copy.row_bytes));
      out->set_format(FormatOf(copy.bgra));
      out->set_pixels(std::move(copy.pixels));
      out->set_timestamp_micros(host.NowMicros());
      server.Send(message);
      client.last_sent = copy.sequence;
    }
    // Resize the shared buffers only after the pending frame went out:
    // replacing the pool releases it, and that frame would be lost.
    // Shared buffers with room to grow: a frame that fits goes through
    // them. Sized to the frame exactly, every frame of a pane being
    // dragged larger missed them and went inline, a copy of its pixels
    // through the socket, while the buffers were made anew each time.
    // They grow by a quarter when a frame no longer fits, and shrink when
    // more than twice what a frame needs.
    if (!server.has_client()) return;
    const size_t need = frame->LatestSizeBytes();
    if (client.shared && !client.gpu && need > 0 && !frames_held &&
        (!client.pool || client.pool->size() < need || client.pool->size() / 2 > need)) {
      frame->SetSharedPool(nullptr);
      auto fresh = std::make_unique<raccoon::SharedBufferPool>();
      std::string pool_error;
      const size_t room = (need + need / 4 + 4095) / 4096 * 4096;
      if (fresh->Allocate(2, room, &pool_error)) {
        raccoon::v1::RunnerMessage message;
        message.mutable_shared_buffers()->set_count(2);
        message.mutable_shared_buffers()->set_size(room);
        message.mutable_shared_buffers()->set_generation(client.shared_generation + 1);
        if (server.SendWithFds(message, fresh->fds())) {
          ++client.shared_generation;
          client.pool = std::move(fresh);
          frame->SetSharedPool(client.pool.get());
        }
      } else {
        std::fprintf(stderr, "🦝 %s; frames stay inline\n",
                     pool_error.c_str());
        client.shared = false;
      }
    }
  };

  // One turn of the loop's work: platform tasks, vsync, and what goes to
  // the clients. The loop below takes one between waits; a plugin's modal
  // dialog takes them while its own loop holds ours (MessagePump on
  // Windows, RunLoopPump on macOS, GlibPump on Linux).
  auto next_path_check = std::chrono::steady_clock::now();
  auto Turn = [&]() {
#if RACCOON_HAS_METAL
    {
      std::vector<FlutterViewId> asked;
      {
        std::lock_guard<std::mutex> lock(ports_mutex);
        asked.swap(ports_asked);
      }
      for (const FlutterViewId view : asked) host.ShareGpuBuffersByPort(view, true);
    }
#endif
    host.platform().RunDueTasks();
    host.ServiceViews();
    host.RedrawIfMissed();
    host.ServiceVsync();
    host.ServiceCamera();
    SendLogs();
    ServiceSemantics();
    // A view's client that went is let go here, outside its socket's calls.
    views.erase(std::remove_if(views.begin(), views.end(),
                               [](const std::unique_ptr<Client>& client) {
                                 return client->gone;
                               }),
                views.end());
    if (first.server->has_client()) SendFrames(first);
    for (const auto& client : views) {
      if (client->server->has_client()) SendFrames(*client);
    }
    if (const int gone = GonePid(); gone != 0) {
      std::fprintf(stderr, "🦝 parent %d is gone; stopping\n", gone);
      stop = true;
    }
    // A later run of the app bound its socket at this one's path: nobody
    // reaches this one any more, so it goes, as an IDE's re-run ends the
    // run before it (#324). Looked at twice a second at most.
    const auto now = std::chrono::steady_clock::now();
    if (now >= next_path_check) {
      next_path_check = now + std::chrono::milliseconds(500);
      if (first.server->PathTaken()) {
        std::fprintf(stderr, "🦝 a later run took %s; stopping\n", options.socket.c_str());
        stop = true;
      }
    }
    // An app the engine would not start never will: the run ends once a
    // client that came has gone, the lines told it; at once headless; and
    // after kRefusedWait when none came.
    if (refused_at && (options.headless || (had_client && !first.server->has_client()) ||
                       (!had_client && now - *refused_at >= kRefusedWait))) {
      stop = true;
    }
  };
  // How long the loop may sleep: until the next platform task, frame or
  // reply due, at most a second.
  // A client whose socket is full has its frames held (SendFrames): its
  // inline deadline, past, would spin the loop until it reads again;
  // its socket's room wakes the loop instead (raccoon#244).
  auto Held = [](const Client& client) {
    return (client.server && client.server->backlog() > 0) ||
           (client.gpu_server && client.gpu_server->backlog() > 0);
  };
  auto Wait = [&]() {
    int wait = NextWait(host, ExpireReplies(1000), !Held(first));
    const auto now = std::chrono::steady_clock::now();
    const auto settled_at = semantics_input_at + kSemanticsSettle;
    for (const SemanticsAsk& ask : semantics_asks) {
      const auto due = settled_at > now ? std::min(ask.deadline, settled_at) : ask.deadline;
      wait = std::min(wait, static_cast<int>(std::max(0L, MillisBetween(now, due) + 1)));
    }
    for (const auto& client : views) {
      if (Held(*client)) continue;
      raccoon::SoftwareFrame* frame = host.frame(client->view);
      const int next = frame == nullptr ? -1 : frame->MillisUntilInline();
      if (next >= 0 && next < wait) wait = next;
    }
    return wait;
  };
#if RACCOON_HAS_PLUGINS
  if (plugins) plugins->SetModalTurn([&] {
    Turn();
    loop.RunOnce(0);
#if defined(_WIN32)
    // Told to stop while a plugin's dialog holds the loop that would: the
    // dialog's loop is asked to end, as at a session's end, and each loop
    // under it passes WM_QUIT on to the next until the runner's own.
    if (stop || g_stop != 0) PostQuitMessage(0);
#elif !defined(__APPLE__)
    // On Linux the dialogs' GLib loops are ended, each of them.
    if (stop || g_stop != 0) plugins->EndNestedLoops();
#endif
  });
#endif
  while (!stop && g_stop == 0) {
    Turn();
    // Frames held for the queue go once it drains: the socket's readiness
    // wakes the loop.
    loop.RunOnce(Wait());
  }

  // An app that never started is a run that failed.
  const int code = refused_at ? 1 : 0;
  if (first.server->has_client()) {
    raccoon::v1::RunnerMessage exited;
    exited.mutable_exited()->set_code(code);
    first.server->Send(exited);
    first.server->Drain(2000);
  }
  for (const auto& client : views) {
    if (!client->server->has_client()) continue;
    raccoon::v1::RunnerMessage exited;
    exited.mutable_exited()->set_code(code);
    client->server->Send(exited);
    client->server->Drain(500);
  }
  // Read before the engine goes: its frames go with it.
  const size_t presented = host.frame().FrameCount();
  host.Shutdown();
  capture.Stop();
  if (options.headless) {
    std::fprintf(stderr, "🦝 %zu frames presented in %ld ms\n", presented,
                 MillisBetween(kLaunched, std::chrono::steady_clock::now()));
  }
  std::fprintf(stderr, "🦝 stopped\n");
  return code;
}

}  // namespace

int main(int argc, char** argv) {
#if !defined(_WIN32)
  g_parent_at_start = getppid();
#endif
#if defined(__linux__)
  // RACCOON_PTRACE_ANY=1 lets any process of this user attach a debugger,
  // for a backtrace of a runner that a test harness started.
  if (std::getenv("RACCOON_PTRACE_ANY") != nullptr) {
    prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
  }
#endif
#if defined(_WIN32)
  // Windows wakes waits on a 15.6 ms tick by default, so a loop paced at
  // 60 Hz would sleep two ticks a frame and draw at 32 fps. A millisecond,
  // for this process alone, while it runs.
  timeBeginPeriod(1);
  // The platform thread in a single-threaded apartment, as Flutter's
  // Windows runner puts it: shell dialogs (file_selector, image_picker)
  // need one, and a plugin's COM calls assume it (#126).
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
#endif
  if (argc == 2 && std::strcmp(argv[1], "--version") == 0) {
    std::printf("%s\n", RACCOON_RUNNER_VERSION);
    return 0;
  }
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--") == 0) break;
    if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
      Help();
      return 0;
    }
  }
  Options options;
  if (!ParseOptions(argc, argv, &options)) {
    Usage(stderr);
    return 2;
  }
  if (const char* env = std::getenv("RACCOON_HEADLESS");
      env != nullptr && std::strcmp(env, "1") == 0) {
    options.headless = true;
  }
  if (options.command == "render") return Render(options);
  return Serve(options);
}

#if RACCOON_HAS_PLUGINS && !defined(__APPLE__) && !defined(_WIN32)
// The Linux half of plugins.h: GObject plugins on the vendored flutter_linux,
// through the GLib half in libflutter_linux_gtk.so (plugins_linux_api.h).
#include "plugins.h"

#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <mutex>

#include "plugins_linux_api.h"

namespace raccoon {

namespace linux_plugins {

const Api* Open(std::string* error) {
  static std::once_flag once;
  static const Api* api = nullptr;
  static std::string why;
  std::call_once(once, [] {
    // Beside the runner, by the RUNPATH ($ORIGIN), and global: plugins
    // name it by its soname and take this one.
    void* library = dlopen("libflutter_linux_gtk.so", RTLD_NOW | RTLD_GLOBAL);
    if (library == nullptr) {
      const char* reason = dlerror();
      why = reason != nullptr ? reason : "no libflutter_linux_gtk.so";
      return;
    }
    using Table = const Api* (*)();
    auto table = reinterpret_cast<Table>(dlsym(library, RACCOON_LINUX_PLUGINS_SYMBOL));
    if (table == nullptr) {
      why = "libflutter_linux_gtk.so is another runner's: it has no " RACCOON_LINUX_PLUGINS_SYMBOL;
      return;
    }
    const Api* opened = table();
    if (opened == nullptr || opened->version != kApiVersion) {
      why = "libflutter_linux_gtk.so is another runner's build";
      return;
    }
    api = opened;
  });
  if (api == nullptr && error != nullptr) *error = why;
  return api;
}

}  // namespace linux_plugins

namespace {

// RACCOON_GTK=off: the runner acts as on a machine without GTK, for the
// plugins that link it themselves.
bool GtkTurnedOff() {
  const char* gtk = std::getenv("RACCOON_GTK");
  return gtk != nullptr && std::strcmp(gtk, "off") == 0;
}

bool IsGtk(const char* name) {
  return std::strncmp(name, "libgtk-3.so", 11) == 0 || std::strncmp(name, "libgdk-3.so", 11) == 0;
}

// Whether the 64-bit ELF library at |path| names GTK 3 among the libraries
// it needs; false when it can't be read.
bool NeedsGtk(const std::string& path) {
  const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  struct stat info {};
  const bool sized = fstat(fd, &info) == 0 && info.st_size >= static_cast<off_t>(sizeof(Elf64_Ehdr));
  void* mapped = sized ? mmap(nullptr, info.st_size, PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
  close(fd);
  if (mapped == MAP_FAILED) return false;
  const auto* bytes = static_cast<const uint8_t*>(mapped);
  const size_t size = static_cast<size_t>(info.st_size);
  const auto within = [size](uint64_t offset, uint64_t length) {
    return offset <= size && length <= size - offset;
  };
  bool needs = false;
  const auto* header = reinterpret_cast<const Elf64_Ehdr*>(bytes);
  if (std::memcmp(header->e_ident, ELFMAG, SELFMAG) == 0 &&
      header->e_ident[EI_CLASS] == ELFCLASS64 &&
      within(header->e_phoff, uint64_t{header->e_phnum} * sizeof(Elf64_Phdr))) {
    const auto* segments = reinterpret_cast<const Elf64_Phdr*>(bytes + header->e_phoff);
    // The string table is named by its address once loaded: the segment
    // that holds it says where that is in the file.
    const auto file_offset = [&](uint64_t address, uint64_t* out) {
      for (int i = 0; i < header->e_phnum; ++i) {
        const Elf64_Phdr& segment = segments[i];
        if (segment.p_type == PT_LOAD && address >= segment.p_vaddr &&
            address - segment.p_vaddr < segment.p_filesz) {
          *out = segment.p_offset + (address - segment.p_vaddr);
          return true;
        }
      }
      return false;
    };
    for (int i = 0; i < header->e_phnum && !needs; ++i) {
      const Elf64_Phdr& segment = segments[i];
      if (segment.p_type != PT_DYNAMIC || !within(segment.p_offset, segment.p_filesz)) continue;
      const auto* entries = reinterpret_cast<const Elf64_Dyn*>(bytes + segment.p_offset);
      const size_t count = segment.p_filesz / sizeof(Elf64_Dyn);
      uint64_t strings = 0;
      for (size_t e = 0; e < count && entries[e].d_tag != DT_NULL; ++e) {
        if (entries[e].d_tag == DT_STRTAB) strings = entries[e].d_un.d_ptr;
      }
      uint64_t table = 0;
      if (strings == 0 || !file_offset(strings, &table)) continue;
      for (size_t e = 0; e < count && entries[e].d_tag != DT_NULL && !needs; ++e) {
        if (entries[e].d_tag != DT_NEEDED) continue;
        const uint64_t at = table + entries[e].d_un.d_val;
        if (!within(at, 1)) continue;
        const char* name = reinterpret_cast<const char*>(bytes + at);
        needs = memchr(name, '\0', size - at) != nullptr && IsGtk(name);
      }
    }
  }
  munmap(mapped, size);
  return needs;
}

// Whether the loader's reason is GTK 3 missing: a library the plugin
// needs, or one of theirs.
bool GtkMissing(const std::string& why) {
  for (const char* name : {"libgtk-3.so.0: cannot open", "libgdk-3.so.0: cannot open"}) {
    if (why.find(name) != std::string::npos) return true;
  }
  return false;
}

}  // namespace

PluginHost::PluginHost(Bridge bridge) : bridge_(std::move(bridge)) {}

PluginHost::~PluginHost() = default;

bool PluginHost::Prepare(const std::string&, std::string* error) {
  if (impl_) return true;
  const linux_plugins::Api* api = linux_plugins::Open(error);
  if (api == nullptr) return false;
  impl_.reset(api->new_host(bridge_));
  return true;
}

bool PluginHost::Load(const PluginEntry& entry, std::string* error) {
  if (entry.library.empty() || entry.symbol.empty()) {
    *error = "no library or symbol";
    return false;
  }
  if (!Prepare("", error)) return false;
  if (GtkTurnedOff() && NeedsGtk(entry.library)) {
    *error = std::string(kNeedsGtk) + ": RACCOON_GTK=off";
    return false;
  }
  if (!impl_->Load(entry.library, entry.symbol, error)) {
    if (GtkMissing(*error)) *error = std::string(kNeedsGtk) + ": " + *error;
    return false;
  }
  names_.push_back(entry.name);
  return true;
}

bool PluginHost::HandleMessage(const std::string& channel, const uint8_t* data, size_t size,
                               const FlutterPlatformMessageResponseHandle* handle) {
  return impl_ && impl_->HandleMessage(channel, data, size, handle);
}

bool PluginHost::PopulateTexture(int64_t texture_id, size_t width, size_t height,
                                 FlutterOpenGLTexture* out) {
  return impl_ && impl_->PopulateTexture(texture_id, width, height, out);
}

}  // namespace raccoon
#endif  // RACCOON_HAS_PLUGINS && !__APPLE__ && !_WIN32

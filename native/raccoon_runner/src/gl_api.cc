#define RACCOON_GL_API_IMPLEMENTATION
#include "gl_api.h"

#include <dlfcn.h>

#include <cstdlib>
#include <mutex>

namespace raccoon::gl {

Api api;

namespace {

void* Open(const char* name, std::string* error) {
  void* library = dlopen(name, RTLD_NOW | RTLD_GLOBAL);
  if (library == nullptr) {
    const char* why = dlerror();
    *error = why != nullptr ? why : std::string(name) + " not found";
  }
  return library;
}

template <typename Function>
bool Find(void* library, const char* name, Function* out, std::string* error) {
  *out = reinterpret_cast<Function>(dlsym(library, name));
  if (*out == nullptr) *error = std::string("no ") + name;
  return *out != nullptr;
}

bool LoadOnce(std::string* error) {
  const char* asked = std::getenv("RACCOON_EGL_LIBRARY");
  const char* egl_name = asked != nullptr && *asked != '\0' ? asked : "libEGL.so.1";
  void* egl = Open(egl_name, error);
  if (egl == nullptr) return false;
  void* gles = Open("libGLESv2.so.2", error);
  if (gles == nullptr) return false;
#define RACCOON_GL_FIND_EGL(name) \
  if (!Find(egl, #name, &api.name, error)) return false;
#define RACCOON_GL_FIND_GLES(name) \
  if (!Find(gles, #name, &api.name, error)) return false;
  RACCOON_EGL_FUNCTIONS(RACCOON_GL_FIND_EGL)
  RACCOON_GLES_FUNCTIONS(RACCOON_GL_FIND_GLES)
#undef RACCOON_GL_FIND_EGL
#undef RACCOON_GL_FIND_GLES
  return true;
}

}  // namespace

bool Load(std::string* error) {
  static std::once_flag once;
  static bool loaded = false;
  static std::string why;
  std::call_once(once, [] { loaded = LoadOnce(&why); });
  if (!loaded) *error = why;
  return loaded;
}

}  // namespace raccoon::gl

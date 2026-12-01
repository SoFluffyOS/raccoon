#pragma once
// Raccoon's stand-in for <epoxy/gl.h>, for the vendored sources alone: the
// few GL calls a pixel-buffer texture makes, found in the process when
// first made. They are made on the GL renderer's raster thread, which
// opened GLES (src/gl_api.h), so the library needs no epoxy and loads where
// there is none. Without GLES a call does nothing.
#include <dlfcn.h>
#include <stdint.h>

typedef unsigned int GLenum;
typedef unsigned int GLuint;
typedef int GLint;
typedef int GLsizei;

#define GL_NO_ERROR 0
#define GL_TEXTURE_2D 0x0DE1
#define GL_UNSIGNED_BYTE 0x1401
#define GL_RGBA 0x1908
#define GL_LINEAR 0x2601
#define GL_TEXTURE_MAG_FILTER 0x2800
#define GL_TEXTURE_MIN_FILTER 0x2801
#define GL_TEXTURE_WRAP_S 0x2802
#define GL_TEXTURE_WRAP_T 0x2803
#define GL_RGBA8 0x8058
#define GL_CLAMP_TO_BORDER 0x812D

template <typename Function>
static inline Function raccoon_gl_find(const char* name) {
  return reinterpret_cast<Function>(dlsym(RTLD_DEFAULT, name));
}

#define RACCOON_GL_VOID(name, params, args)                             \
  static inline void raccoon_##name params {                            \
    using Function = void (*) params;                                   \
    static const Function function = raccoon_gl_find<Function>(#name); \
    if (function != nullptr) function args;                             \
  }

RACCOON_GL_VOID(glGenTextures, (GLsizei n, GLuint* textures), (n, textures))
RACCOON_GL_VOID(glDeleteTextures, (GLsizei n, const GLuint* textures), (n, textures))
RACCOON_GL_VOID(glBindTexture, (GLenum target, GLuint texture), (target, texture))
RACCOON_GL_VOID(glTexParameteri, (GLenum target, GLenum name, GLint value),
                (target, name, value))
RACCOON_GL_VOID(glTexImage2D,
                (GLenum target, GLint level, GLint internal_format, GLsizei width,
                 GLsizei height, GLint border, GLenum format, GLenum type,
                 const void* pixels),
                (target, level, internal_format, width, height, border, format, type, pixels))
#undef RACCOON_GL_VOID

static inline GLenum raccoon_glGetError() {
  using Function = GLenum (*)();
  static const Function function = raccoon_gl_find<Function>("glGetError");
  return function != nullptr ? function() : GL_NO_ERROR;
}

#define glGenTextures raccoon_glGenTextures
#define glDeleteTextures raccoon_glDeleteTextures
#define glBindTexture raccoon_glBindTexture
#define glTexParameteri raccoon_glTexParameteri
#define glTexImage2D raccoon_glTexImage2D
#define glGetError raccoon_glGetError

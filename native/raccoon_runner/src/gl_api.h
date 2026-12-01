#pragma once
// EGL and GLES 2, opened when the GL renderer starts rather than linked: a
// runner on a machine without them (a container, a server, the iPad's
// Linux) still starts, and rasterizes in software. The renderer calls them
// by their own names, which stand for this table's entries.
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#include <string>

#define RACCOON_EGL_FUNCTIONS(X) \
  X(eglBindAPI)                  \
  X(eglChooseConfig)             \
  X(eglCreateContext)            \
  X(eglDestroyContext)           \
  X(eglGetCurrentContext)        \
  X(eglGetProcAddress)           \
  X(eglInitialize)               \
  X(eglMakeCurrent)              \
  X(eglQueryString)              \
  X(eglTerminate)

#define RACCOON_GLES_FUNCTIONS(X) \
  X(glBindFramebuffer)            \
  X(glBindTexture)                \
  X(glCheckFramebufferStatus)     \
  X(glDeleteFramebuffers)         \
  X(glDeleteTextures)             \
  X(glFinish)                     \
  X(glFlush)                      \
  X(glFramebufferTexture2D)       \
  X(glGenFramebuffers)            \
  X(glGenTextures)                \
  X(glGetIntegerv)                \
  X(glGetString)                  \
  X(glPixelStorei)                \
  X(glReadPixels)                 \
  X(glTexImage2D)                 \
  X(glTexParameteri)              \
  X(glTexSubImage2D)

namespace raccoon::gl {

struct Api {
#define RACCOON_GL_ENTRY(name) decltype(&::name) name = nullptr;
  RACCOON_EGL_FUNCTIONS(RACCOON_GL_ENTRY)
  RACCOON_GLES_FUNCTIONS(RACCOON_GL_ENTRY)
#undef RACCOON_GL_ENTRY
};

extern Api api;

// Opens libEGL.so.1 and libGLESv2.so.2, once, into the process's global
// scope, as linking them did. RACCOON_EGL_LIBRARY names another EGL in
// place of libEGL.so.1. False, with the loader's reason, when either is
// missing or lacks a function the renderer calls.
bool Load(std::string* error);

}  // namespace raccoon::gl

#ifndef RACCOON_GL_API_IMPLEMENTATION
#define RACCOON_GL_CALL(name) raccoon::gl::api.name
#define eglBindAPI RACCOON_GL_CALL(eglBindAPI)
#define eglChooseConfig RACCOON_GL_CALL(eglChooseConfig)
#define eglCreateContext RACCOON_GL_CALL(eglCreateContext)
#define eglDestroyContext RACCOON_GL_CALL(eglDestroyContext)
#define eglGetCurrentContext RACCOON_GL_CALL(eglGetCurrentContext)
#define eglGetProcAddress RACCOON_GL_CALL(eglGetProcAddress)
#define eglInitialize RACCOON_GL_CALL(eglInitialize)
#define eglMakeCurrent RACCOON_GL_CALL(eglMakeCurrent)
#define eglQueryString RACCOON_GL_CALL(eglQueryString)
#define eglTerminate RACCOON_GL_CALL(eglTerminate)
#define glBindFramebuffer RACCOON_GL_CALL(glBindFramebuffer)
#define glBindTexture RACCOON_GL_CALL(glBindTexture)
#define glCheckFramebufferStatus RACCOON_GL_CALL(glCheckFramebufferStatus)
#define glDeleteFramebuffers RACCOON_GL_CALL(glDeleteFramebuffers)
#define glDeleteTextures RACCOON_GL_CALL(glDeleteTextures)
#define glFinish RACCOON_GL_CALL(glFinish)
#define glFlush RACCOON_GL_CALL(glFlush)
#define glFramebufferTexture2D RACCOON_GL_CALL(glFramebufferTexture2D)
#define glGenFramebuffers RACCOON_GL_CALL(glGenFramebuffers)
#define glGenTextures RACCOON_GL_CALL(glGenTextures)
#define glGetIntegerv RACCOON_GL_CALL(glGetIntegerv)
#define glGetString RACCOON_GL_CALL(glGetString)
#define glPixelStorei RACCOON_GL_CALL(glPixelStorei)
#define glReadPixels RACCOON_GL_CALL(glReadPixels)
#define glTexImage2D RACCOON_GL_CALL(glTexImage2D)
#define glTexParameteri RACCOON_GL_CALL(glTexParameteri)
#define glTexSubImage2D RACCOON_GL_CALL(glTexSubImage2D)
#endif

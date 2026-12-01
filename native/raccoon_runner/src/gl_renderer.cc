#include "gl_renderer.h"

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>

#include <algorithm>
#include <chrono>
#include <cstring>

namespace raccoon {
namespace {

const bool kTrace = std::getenv("RACCOON_TRACE") != nullptr;

// How long the readback target goes without a frame before a frame into a
// pool buffer lets it go: the ring's hold. A view whose ring is full draws
// each frame into it, so a client that falls behind goes back and forth
// between the two every frame or so (#396).
constexpr std::chrono::milliseconds kTargetIdle{100};

// How long a pool the client stopped wanting stays for it to want back: a
// capture asks for pixels for 250 ms, up to the 5 s it waits for an app
// that never settles, then wants the same ring again (#400).
constexpr std::chrono::seconds kPoolKept{10};

// A display to try, and how it was reached: "surfaceless", or a device's
// render node, "device" for one without.
struct Candidate {
  EGLDisplay display = EGL_NO_DISPLAY;
  std::string how;
};

// The displays to try, in order. RACCOON_GL_DEVICE narrows them:
// "surfaceless", "device" (EGL devices only, render nodes first), or a
// render node's path; otherwise the surfaceless platform, then each device
// with a render node, then those without (software GL).
std::vector<Candidate> Candidates() {
  std::vector<Candidate> out;
  const auto get_platform_display =
      reinterpret_cast<PFNEGLGETPLATFORMDISPLAYEXTPROC>(
          eglGetProcAddress("eglGetPlatformDisplayEXT"));
  if (get_platform_display == nullptr) return out;
  const char* asked = std::getenv("RACCOON_GL_DEVICE");
  const std::string wanted = asked == nullptr ? "" : asked;
  const char* extensions = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
  if ((wanted.empty() || wanted == "auto" || wanted == "surfaceless") &&
      extensions != nullptr &&
      std::strstr(extensions, "EGL_MESA_platform_surfaceless") != nullptr) {
    const EGLDisplay display = get_platform_display(
        EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
    if (display != EGL_NO_DISPLAY) out.push_back({display, "surfaceless"});
  }
  if (wanted == "surfaceless") return out;
  const auto query_devices = reinterpret_cast<PFNEGLQUERYDEVICESEXTPROC>(
      eglGetProcAddress("eglQueryDevicesEXT"));
  const auto query_device_string =
      reinterpret_cast<PFNEGLQUERYDEVICESTRINGEXTPROC>(
          eglGetProcAddress("eglQueryDeviceStringEXT"));
  if (query_devices == nullptr) return out;
  EGLDeviceEXT devices[16];
  EGLint count = 0;
  if (!query_devices(16, devices, &count)) return out;
  const bool named = !wanted.empty() && wanted != "auto" && wanted != "device";
  std::vector<Candidate> software;
  for (EGLint i = 0; i < count; ++i) {
    const char* node =
        query_device_string == nullptr
            ? nullptr
            : query_device_string(devices[i], EGL_DRM_RENDER_NODE_FILE_EXT);
    if (named && (node == nullptr || wanted != node)) continue;
    const EGLDisplay display =
        get_platform_display(EGL_PLATFORM_DEVICE_EXT, devices[i], nullptr);
    if (display == EGL_NO_DISPLAY) continue;
    // A device with a render node is a GPU; the rest is software GL.
    if (node != nullptr) {
      out.push_back({display, node});
    } else {
      software.push_back({display, "device"});
    }
  }
  out.insert(out.end(), software.begin(), software.end());
  return out;
}

bool Has(const char* extensions, const char* name) {
  return extensions != nullptr && std::strstr(extensions, name) != nullptr;
}

}  // namespace

bool GlRenderer::Init(std::string* error) {
  if (!gl::Load(error)) return false;
  const std::vector<Candidate> candidates = Candidates();
  // The first that rasterizes on a GPU. Mesa's surfaceless platform falls
  // to software GL when no driver of its own takes the GPU (NVIDIA's,
  // beside Mesa), where the GPU's own EGL device would draw; a display
  // that fails to start leaves the next to try (#123). Software GL when no
  // GPU's display starts.
  const auto is_gpu = [](const Candidate& candidate) { return candidate.how[0] == '/'; };
  std::string failed;
  int fallback = -1;
  for (size_t i = 0; i < candidates.size(); ++i) {
    const Candidate& candidate = candidates[i];
    bool software = false;
    std::string why;
    if (!InitDisplay(candidate.display, candidate.how, &software, &why)) {
      std::fprintf(stderr, "🦝 EGL %s: %s\n", candidate.how.c_str(), why.c_str());
      failed += (failed.empty() ? "" : "; ") + candidate.how + ": " + why;
      continue;
    }
    if (!software ||
        std::none_of(candidates.begin() + static_cast<std::ptrdiff_t>(i) + 1,
                     candidates.end(), is_gpu)) {
      return true;
    }
    std::fprintf(stderr, "🦝 EGL %s draws in software (%s); trying the GPU's devices\n",
                 candidate.how.c_str(), description_.c_str());
    if (fallback < 0) fallback = static_cast<int>(i);
    Shutdown();
  }
  if (fallback >= 0) {
    bool software = false;
    std::string why;
    if (InitDisplay(candidates[fallback].display, candidates[fallback].how, &software, &why)) {
      return true;
    }
    failed += (failed.empty() ? "" : "; ") + candidates[fallback].how + ": " + why;
  }
  *error = failed.empty() ? "no EGL display without a window" : failed;
  return false;
}

bool GlRenderer::InitDisplay(EGLDisplay display, const std::string& how, bool* software,
                             std::string* error) {
  display_ = display;
  EGLint major = 0;
  EGLint minor = 0;
  if (!eglInitialize(display_, &major, &minor)) {
    *error = "eglInitialize failed";
    display_ = EGL_NO_DISPLAY;
    return false;
  }
  eglBindAPI(EGL_OPENGL_ES_API);
  // Without a surface type named, EGL assumes a window; configs without a
  // window offer pbuffers, or nothing at all on the surfaceless platform.
  const EGLint pbuffer[] = {EGL_SURFACE_TYPE,    EGL_PBUFFER_BIT,
                            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                            EGL_RED_SIZE,        8,
                            EGL_GREEN_SIZE,      8,
                            EGL_BLUE_SIZE,       8,
                            EGL_ALPHA_SIZE,      8,
                            EGL_NONE};
  const EGLint any_surface[] = {EGL_SURFACE_TYPE,    0,
                                EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                                EGL_NONE};
  EGLint configs = 0;
  if ((!eglChooseConfig(display_, pbuffer, &config_, 1, &configs) ||
       configs == 0) &&
      (!eglChooseConfig(display_, any_surface, &config_, 1, &configs) ||
       configs == 0)) {
    *error = "no EGL config for OpenGL ES 2";
    Shutdown();
    return false;
  }
  const EGLint context_attributes[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
  context_ =
      eglCreateContext(display_, config_, EGL_NO_CONTEXT, context_attributes);
  if (context_ == EGL_NO_CONTEXT) {
    *error = "eglCreateContext failed";
    Shutdown();
    return false;
  }
  resource_context_ =
      eglCreateContext(display_, config_, context_, context_attributes);
  if (!MakeCurrent()) {
    *error = "eglMakeCurrent failed";
    Shutdown();
    return false;
  }
  const char* renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
  const char* version = reinterpret_cast<const char*>(glGetString(GL_VERSION));
  const char* gl_extensions =
      reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
  reads_bgra_ = Has(gl_extensions, "GL_EXT_read_format_bgra");
  const char* egl_extensions = eglQueryString(display_, EGL_EXTENSIONS);
  create_image_ = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(
      eglGetProcAddress("eglCreateImageKHR"));
  destroy_image_ = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(
      eglGetProcAddress("eglDestroyImageKHR"));
  export_query_ = reinterpret_cast<PFNEGLEXPORTDMABUFIMAGEQUERYMESAPROC>(
      eglGetProcAddress("eglExportDMABUFImageQueryMESA"));
  export_image_ = reinterpret_cast<PFNEGLEXPORTDMABUFIMAGEMESAPROC>(
      eglGetProcAddress("eglExportDMABUFImageMESA"));
  can_export_ = Has(egl_extensions, "EGL_MESA_image_dma_buf_export") &&
                Has(egl_extensions, "EGL_KHR_gl_texture_2D_image") &&
                create_image_ != nullptr && destroy_image_ != nullptr &&
                export_query_ != nullptr && export_image_ != nullptr;
  create_sync_ = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(
      eglGetProcAddress("eglCreateSyncKHR"));
  destroy_sync_ = reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(
      eglGetProcAddress("eglDestroySyncKHR"));
  client_wait_sync_ = reinterpret_cast<PFNEGLCLIENTWAITSYNCKHRPROC>(
      eglGetProcAddress("eglClientWaitSyncKHR"));
  wait_sync_ = reinterpret_cast<PFNEGLWAITSYNCKHRPROC>(
      eglGetProcAddress("eglWaitSyncKHR"));
  dup_fence_ = reinterpret_cast<PFNEGLDUPNATIVEFENCEFDANDROIDPROC>(
      eglGetProcAddress("eglDupNativeFenceFDANDROID"));
  has_fences_ = Has(egl_extensions, "EGL_KHR_fence_sync") &&
                Has(egl_extensions, "EGL_ANDROID_native_fence_sync") &&
                create_sync_ != nullptr && destroy_sync_ != nullptr &&
                client_wait_sync_ != nullptr && dup_fence_ != nullptr;
  has_wait_sync_ = Has(egl_extensions, "EGL_KHR_wait_sync") && wait_sync_ != nullptr;
  // Mesa marks its software device; the renderer's name says it elsewhere.
  *software = false;
  const auto query_display = reinterpret_cast<PFNEGLQUERYDISPLAYATTRIBEXTPROC>(
      eglGetProcAddress("eglQueryDisplayAttribEXT"));
  const auto query_device_string = reinterpret_cast<PFNEGLQUERYDEVICESTRINGEXTPROC>(
      eglGetProcAddress("eglQueryDeviceStringEXT"));
  EGLAttrib device = 0;
  if (query_display != nullptr && query_device_string != nullptr &&
      query_display(display_, EGL_DEVICE_EXT, &device) && device != 0) {
    *software = Has(query_device_string(reinterpret_cast<EGLDeviceEXT>(device), EGL_EXTENSIONS),
                    "EGL_MESA_device_software");
  }
  for (const char* name : {"llvmpipe", "softpipe", "SwiftShader"}) {
    if (Has(renderer, name)) *software = true;
  }
  description_ = std::string(renderer == nullptr ? "?" : renderer) + ", " +
                 (version == nullptr ? "?" : version) + ", EGL " + how +
                 (can_export_ ? ", exports dmabufs" : "") +
                 (has_fences_ ? ", native fences" : "");
  ClearCurrent();
  return true;
}

void GlRenderer::InitSibling(const GlRenderer& of) {
  display_ = of.display_;
  sibling_ = true;
  config_ = of.config_;
  context_ = of.context_;
  reads_bgra_ = of.reads_bgra_;
  description_ = of.description_;
  can_export_ = of.can_export_;
  create_image_ = of.create_image_;
  destroy_image_ = of.destroy_image_;
  export_query_ = of.export_query_;
  export_image_ = of.export_image_;
  has_fences_ = of.has_fences_;
  has_wait_sync_ = of.has_wait_sync_;
  create_sync_ = of.create_sync_;
  destroy_sync_ = of.destroy_sync_;
  client_wait_sync_ = of.client_wait_sync_;
  wait_sync_ = of.wait_sync_;
  dup_fence_ = of.dup_fence_;
}

void GlRenderer::Shutdown() {
  if (display_ == EGL_NO_DISPLAY) return;
  if (sibling_) {
    // On the raster thread the context is current already; elsewhere the
    // engine has stopped, and nothing else holds it.
    const bool current = eglGetCurrentContext() == context_;
    if (current || MakeCurrent()) {
      std::lock_guard<std::mutex> lock(mutex_);
      DestroyPool();
      if (fbo_ != 0) glDeleteFramebuffers(1, &fbo_);
      if (texture_ != 0) glDeleteTextures(1, &texture_);
      fbo_ = texture_ = 0;
      if (!current) ClearCurrent();
    }
    display_ = EGL_NO_DISPLAY;
    context_ = EGL_NO_CONTEXT;
    return;
  }
  if (MakeCurrent()) {
    std::lock_guard<std::mutex> lock(mutex_);
    DestroyPool();
  } else {
    // No context for the GL names, but the descriptors need none.
    std::lock_guard<std::mutex> lock(mutex_);
    for (Buffer& buffer : pool_) {
      if (buffer.fence >= 0) close(buffer.fence);
      if (buffer.fd >= 0) close(buffer.fd);
      buffer.fence = buffer.fd = -1;
    }
  }
  eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  if (resource_context_ != EGL_NO_CONTEXT) {
    eglDestroyContext(display_, resource_context_);
  }
  if (context_ != EGL_NO_CONTEXT) eglDestroyContext(display_, context_);
  eglTerminate(display_);
  display_ = EGL_NO_DISPLAY;
  context_ = resource_context_ = EGL_NO_CONTEXT;
}

bool GlRenderer::MakeCurrent() {
  if (eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, context_) != EGL_TRUE) {
    return false;
  }
  // The engine makes the context current as each frame starts.
  if (choose_at_start_) ChooseBuffer();
  return true;
}

bool GlRenderer::EnsureCurrent() {
  return eglGetCurrentContext() == context_ || MakeCurrent();
}

bool GlRenderer::ClearCurrent() {
  return eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE,
                        EGL_NO_CONTEXT) == EGL_TRUE;
}

bool GlRenderer::MakeResourceCurrent() {
  if (resource_context_ == EGL_NO_CONTEXT) return false;
  return eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE,
                        resource_context_) == EGL_TRUE;
}

void* GlRenderer::ProcAddress(const char* name) const {
  return reinterpret_cast<void*>(eglGetProcAddress(name));
}

namespace {

// The texture and framebuffer bound before, bound again on the way out: the
// engine's context is Skia's, whose cache of what is bound is not told, and
// without views mode nothing resets it around the framebuffer callback; a
// texture left bound here could be sampled for another (raccoon#241).
class BindingsKept {
 public:
  BindingsKept() {
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture_);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &framebuffer_);
  }
  ~BindingsKept() {
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(texture_));
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(framebuffer_));
  }
  BindingsKept(const BindingsKept&) = delete;
  BindingsKept& operator=(const BindingsKept&) = delete;

 private:
  GLint texture_ = 0;
  GLint framebuffer_ = 0;
};

// Whether the GPU takes a texture of |width| by |height|: past its most,
// glTexImage2D fails and leaves the old storage, which the frame's size
// would then overrun on readback (raccoon#241).
bool FitsTexture(size_t width, size_t height) {
  GLint most = 0;
  glGetIntegerv(GL_MAX_TEXTURE_SIZE, &most);
  return most <= 0 ||
         (width <= static_cast<size_t>(most) && height <= static_cast<size_t>(most));
}

}  // namespace

bool GlRenderer::EnsureSize(size_t width, size_t height) {
  // A frame has it now: PrepareReadback marks its own afterwards.
  target_used_ = std::chrono::steady_clock::now();
  if (fbo_ != 0 && width == width_ && height == height_) return true;
  if (!FitsTexture(width, height)) return false;
  BindingsKept kept;
  if (fbo_ == 0) {
    glGenTextures(1, &texture_);
    glGenFramebuffers(1, &fbo_);
  }
  glBindTexture(GL_TEXTURE_2D, texture_);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(width),
               static_cast<GLsizei>(height), 0, GL_RGBA, GL_UNSIGNED_BYTE,
               nullptr);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                         texture_, 0);
  if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
    return false;
  }
  width_ = width;
  height_ = height;
  readback_.resize(width * height * 4);
  if (kTrace) std::fprintf(stderr, "🦝 gl readback target %zux%zu\n", width, height);
  return true;
}

void GlRenderer::DropTarget(std::vector<uint8_t>* memory) {
  // Neither is bound: EnsureSize binds back what was.
  if (fbo_ != 0) glDeleteFramebuffers(1, &fbo_);
  if (texture_ != 0) glDeleteTextures(1, &texture_);
  fbo_ = texture_ = 0;
  width_ = height_ = 0;
  readback_.swap(*memory);
  if (kTrace) std::fprintf(stderr, "🦝 gl readback target let go\n");
}

bool GlRenderer::PixelTexture(int64_t texture_id, size_t width, size_t height, uint64_t number,
                              const uint8_t* bgra, FlutterOpenGLTexture* out) {
  if (width == 0 || height == 0) return false;
  std::lock_guard<std::mutex> lock(pixels_mutex_);
  DeleteForgotten();
  if (forgotten_ids_.count(texture_id) != 0) return false;
  Pixels& kept = pixels_[texture_id];
  const bool fresh = kept.name == 0;
  if (fresh) {
    glGenTextures(1, &kept.name);
    glBindTexture(GL_TEXTURE_2D, kept.name);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  } else {
    glBindTexture(GL_TEXTURE_2D, kept.name);
  }
  const bool resized = kept.width != width || kept.height != height;
  if (fresh || resized || kept.number != number) {
    // GLES 2 takes RGBA everywhere, BGRA only with an extension.
    rgba_.resize(width * height * 4);
    for (size_t i = 0; i < rgba_.size(); i += 4) {
      rgba_[i] = bgra[i + 2];
      rgba_[i + 1] = bgra[i + 1];
      rgba_[i + 2] = bgra[i];
      rgba_[i + 3] = bgra[i + 3];
    }
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    if (fresh || resized) {
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(width),
                   static_cast<GLsizei>(height), 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba_.data());
    } else {
      glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(width),
                      static_cast<GLsizei>(height), GL_RGBA, GL_UNSIGNED_BYTE, rgba_.data());
    }
    kept.width = width;
    kept.height = height;
    kept.number = number;
  }
  glBindTexture(GL_TEXTURE_2D, 0);
  out->target = GL_TEXTURE_2D;
  out->name = kept.name;
  out->format = GL_RGBA8_OES;
  out->user_data = nullptr;
  out->destruction_callback = nullptr;
  out->width = width;
  out->height = height;
  return true;
}

// pixels_mutex_ held, the context current. The engine lets a texture go
// with a task on this thread, and a frame queued before it may still draw
// the texture's cached image, which borrows the name: three frames on, none
// can (#114).
void GlRenderer::DeleteForgotten() {
  constexpr uint64_t kFramesKept = 3;
  std::vector<GLuint> names;
  auto kept = forgotten_.begin();
  for (const auto& [name, frame] : forgotten_) {
    if (frame + kFramesKept <= frames_) {
      names.push_back(name);
    } else {
      *kept++ = {name, frame};
    }
  }
  forgotten_.erase(kept, forgotten_.end());
  if (!names.empty()) glDeleteTextures(static_cast<GLsizei>(names.size()), names.data());
}

void GlRenderer::ForgetPixelTexture(int64_t texture_id) {
  std::lock_guard<std::mutex> lock(pixels_mutex_);
  forgotten_ids_.insert(texture_id);
  const auto found = pixels_.find(texture_id);
  if (found == pixels_.end()) return;
  forgotten_.emplace_back(found->second.name, frames_);
  pixels_.erase(found);
}

bool GlRenderer::EnablePool(size_t count, std::string* error) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!can_export_) {
    *error = "this EGL display does not export textures as dmabufs";
    return false;
  }
  pool_wanted_ = true;
  pool_count_ = count;
  ring_owed_ = false;
  // A new client tries every size afresh.
  failed_width_ = failed_height_ = 0;
  return true;
}

void GlRenderer::DisablePool() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (pool_wanted_) pool_unwanted_ = std::chrono::steady_clock::now();
  pool_wanted_ = false;
}

uint32_t GlRenderer::pool_generation() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return pool_.empty() ? 0 : generation_;
}

bool GlRenderer::pool_set(GpuBufferSet* out) const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (pool_.empty()) return false;
  // The descriptors are copied under the lock: a pool rebuilt on the raster
  // thread closes its own, and the numbers go to the next one's buffers.
  std::vector<int> fds;
  for (const Buffer& buffer : pool_) {
    const int fd = fcntl(buffer.fd, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) {
      for (const int taken : fds) close(taken);
      return false;
    }
    fds.push_back(fd);
  }
  out->generation = generation_;
  out->width = pool_width_;
  out->height = pool_height_;
  out->fourcc = fourcc_;
  out->modifier = modifier_;
  out->strides.clear();
  out->offsets.clear();
  for (const int fd : out->fds) close(fd);
  out->fds = std::move(fds);
  for (const Buffer& buffer : pool_) {
    out->strides.push_back(buffer.stride);
    out->offsets.push_back(buffer.offset);
  }
  return true;
}

bool GlRenderer::TakeMissedFrame() {
  std::lock_guard<std::mutex> lock(mutex_);
  const bool missed = missed_;
  missed_ = false;
  return missed;
}

bool GlRenderer::FrameMissesRing() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return current_ < 0 && pool_wanted_ && !pool_.empty();
}

bool GlRenderer::HasFreeBuffer() const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!pool_wanted_ || pool_.empty()) return true;
  for (const Buffer& buffer : pool_) {
    if (!buffer.busy) return true;
  }
  return false;
}

void GlRenderer::Release(uint32_t generation, int index, int fence_fd) {
  std::lock_guard<std::mutex> lock(mutex_);
  // The buffer being drawn was never handed out: a release naming it is
  // late or a duplicate, and freeing it would let the next frame draw into
  // what the client shows (#124).
  if (generation != generation_ || index < 0 ||
      static_cast<size_t>(index) >= pool_.size() || index == current_ ||
      index == presenting_) {
    if (fence_fd >= 0) close(fence_fd);
    return;
  }
  Buffer& buffer = pool_[index];
  if (buffer.fence >= 0) close(buffer.fence);
  buffer.fence = fence_fd;
  buffer.busy = false;
  if (kTrace) {
    std::fprintf(stderr, "🦝 gl release pool %d%s\n", index,
                 fence_fd >= 0 ? " (fenced)" : "");
  }
}

void GlRenderer::ReleaseAll() {
  std::lock_guard<std::mutex> lock(mutex_);
  for (size_t i = 0; i < pool_.size(); ++i) {
    Buffer& buffer = pool_[i];
    if (buffer.fence >= 0) close(buffer.fence);
    buffer.fence = -1;
    // The one being drawn stays taken until it is presented, and one being
    // presented until it is handed on.
    if (static_cast<int>(i) == current_ || static_cast<int>(i) == presenting_) continue;
    buffer.busy = false;
  }
  if (kTrace) std::fprintf(stderr, "🦝 gl release pool all\n");
}

int GlRenderer::ExportFence() {
  if (!has_fences_) return -1;
  const EGLSyncKHR sync =
      create_sync_(display_, EGL_SYNC_NATIVE_FENCE_ANDROID, nullptr);
  if (sync == EGL_NO_SYNC_KHR) return -1;
  // The fence is only submitted with the commands before it.
  glFlush();
  const int fd = dup_fence_(display_, sync);
  destroy_sync_(display_, sync);
  return fd;
}

void GlRenderer::WaitFence(int fence_fd) {
  // Without native fences here, the client's is still a sync file, which
  // polls readable once signalled: waited on so, bounded as below, rather
  // than dropped while the client may still be reading the buffer
  // (raccoon#241).
  const auto poll_fence = [fence_fd] {
    pollfd ready{fence_fd, POLLIN, 0};
    poll(&ready, 1, 100);
    close(fence_fd);
  };
  if (!has_fences_) {
    poll_fence();
    return;
  }
  const EGLint attributes[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, fence_fd, EGL_NONE};
  // The sync owns the descriptor from here.
  const EGLSyncKHR sync =
      create_sync_(display_, EGL_SYNC_NATIVE_FENCE_ANDROID, attributes);
  if (sync == EGL_NO_SYNC_KHR) {
    poll_fence();
    return;
  }
  if (has_wait_sync_) {
    wait_sync_(display_, sync, 0);
  } else {
    // On the CPU, so bounded: a host whose GPU hangs reading the buffer
    // must not hold the app's raster thread for good (raccoon#157).
    constexpr EGLTimeKHR kFenceWaitNs = 100 * 1000 * 1000;
    client_wait_sync_(display_, sync, 0, kFenceWaitNs);
  }
  destroy_sync_(display_, sync);
}

void GlRenderer::DestroyPool() {
  for (Buffer& buffer : pool_) {
    if (buffer.fence >= 0) close(buffer.fence);
    if (buffer.fd >= 0) close(buffer.fd);
    if (buffer.image != EGL_NO_IMAGE_KHR) destroy_image_(display_, buffer.image);
    if (buffer.texture != 0) glDeleteTextures(1, &buffer.texture);
  }
  if (pool_fbo_ != 0) {
    glDeleteFramebuffers(1, &pool_fbo_);
    pool_fbo_ = 0;
  }
  pool_.clear();
  pool_width_ = pool_height_ = 0;
  last_taken_ = -1;
}

bool GlRenderer::BuildPool(size_t width, size_t height) {
  DestroyPool();
  if (!FitsTexture(width, height)) return false;
  BindingsKept kept;
  glGenFramebuffers(1, &pool_fbo_);
  std::vector<Buffer> buffers(pool_count_);
  for (Buffer& buffer : buffers) {
    glGenTextures(1, &buffer.texture);
    glBindTexture(GL_TEXTURE_2D, buffer.texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(width),
                 static_cast<GLsizei>(height), 0, GL_RGBA, GL_UNSIGNED_BYTE,
                 nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glBindFramebuffer(GL_FRAMEBUFFER, pool_fbo_);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           buffer.texture, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      break;
    }
    buffer.image = create_image_(
        display_, context_, EGL_GL_TEXTURE_2D_KHR,
        reinterpret_cast<EGLClientBuffer>(static_cast<uintptr_t>(buffer.texture)),
        nullptr);
    if (buffer.image == EGL_NO_IMAGE_KHR) break;
    int fourcc = 0;
    int planes = 0;
    EGLuint64KHR modifier = 0;
    if (!export_query_(display_, buffer.image, &fourcc, &planes, &modifier) ||
        planes != 1) {
      break;
    }
    int fds[4] = {-1, -1, -1, -1};
    EGLint strides[4] = {0, 0, 0, 0};
    EGLint offsets[4] = {0, 0, 0, 0};
    if (!export_image_(display_, buffer.image, fds, strides, offsets)) break;
    buffer.fd = fds[0];
    buffer.stride = static_cast<uint32_t>(strides[0]);
    buffer.offset = static_cast<uint32_t>(offsets[0]);
    fourcc_ = static_cast<uint32_t>(fourcc);
    modifier_ = modifier;
  }
  const bool complete =
      !buffers.empty() && buffers.back().fd >= 0 &&
      static_cast<size_t>(std::count_if(buffers.begin(), buffers.end(),
                                        [](const Buffer& b) { return b.fd >= 0; })) ==
          buffers.size();
  pool_ = std::move(buffers);
  if (!complete) {
    DestroyPool();
    return false;
  }
  pool_width_ = width;
  pool_height_ = height;
  ++generation_;
  if (kTrace) {
    std::fprintf(stderr, "🦝 gl pool %zu x %zux%zu generation %u\n",
                 pool_.size(), width, height, generation_);
  }
  return true;
}

void GlRenderer::CountFrame() {
  std::lock_guard<std::mutex> lock(pixels_mutex_);
  ++frames_;
  DeleteForgotten();
}

bool GlRenderer::TakeFreeBuffer(int* fence) {
  *fence = -1;
  // Round the ring from the one taken last: chosen as a frame starts, the
  // first free one is often the one given back just now.
  for (size_t n = 1; n <= pool_.size(); ++n) {
    const size_t i = (static_cast<size_t>(last_taken_ + 1) + n - 1) % pool_.size();
    if (pool_[i].busy) continue;
    last_taken_ = static_cast<int>(i);
    pool_[i].busy = true;
    current_ = static_cast<int>(i);
    *fence = pool_[i].fence;
    pool_[i].fence = -1;
    glBindFramebuffer(GL_FRAMEBUFFER, pool_fbo_);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           pool_[i].texture, 0);
    if (kTrace) std::fprintf(stderr, "🦝 gl fbo -> pool %zu\n", i);
    return true;
  }
  return false;
}

void GlRenderer::ChooseBuffer() {
  int fence = -1;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    in_frame_ = true;
    if (!choose_) return;
    choose_ = false;
    if (pool_fbo_ == 0) return;
    BindingsKept kept;
    if (!pool_wanted_ || !TakeFreeBuffer(&fence)) {
      // Every buffer is with the client, or the pool went off: the frame
      // draws into the readback texture, through the framebuffer the engine
      // holds, and goes by readback.
      if (kTrace && pool_wanted_) std::fprintf(stderr, "🦝 gl fbo -> readback\n");
      if (EnsureSize(pool_width_, pool_height_)) {
        glBindFramebuffer(GL_FRAMEBUFFER, pool_fbo_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture_,
                               0);
      }
    }
  }
  // The client may still be reading the buffer: draw after that.
  if (fence >= 0) WaitFence(fence);
}

uint32_t GlRenderer::Fbo(size_t width, size_t height) {
  if (width == 0 || height == 0) return 0;
  CountFrame();
  int fence = -1;
  uint32_t fbo = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    // A buffer the engine took and never presented (a frame it dropped) was
    // never handed out.
    if (current_ >= 0 && static_cast<size_t>(current_) < pool_.size()) {
      pool_[current_].busy = false;
    }
    current_ = -1;
    choose_ = false;
    // A pool the client stopped wanting stays a while: a screenshot takes
    // pixels and then wants the same ring back, not a new one to import
    // (#400). One at another size, or unwanted for longer, goes.
    if (!pool_wanted_ && !pool_.empty() &&
        (pool_width_ != width || pool_height_ != height ||
         std::chrono::steady_clock::now() - pool_unwanted_ >= kPoolKept)) {
      DestroyPool();
    }
    if (pool_wanted_ && can_export_) {
      const bool stale = pool_.empty() || pool_width_ != width || pool_height_ != height;
      // One that can't be built at a size is tried again at the next:
      // turned off for good, a window back at a size that works stayed on
      // readback (raccoon#241). Back at the size that failed, a pool of
      // another size goes, as a failed build left none.
      if (stale && width == failed_width_ && height == failed_height_) {
        if (!pool_.empty()) DestroyPool();
      } else if (stale) {
        if (!BuildPool(width, height)) {
          failed_width_ = width;
          failed_height_ = height;
          std::fprintf(stderr,
                       "🦝 no GPU buffers at %zux%zu: the pool could not be "
                       "built; frames by readback\n",
                       width, height);
        } else if (ring_owed_) {
          // The frame before went by readback, with no pool to go into
          // yet: the ring has nothing of the app's until it draws again,
          // which an idle one doesn't (#397).
          missed_ = true;
        }
        if (!pool_.empty()) ring_owed_ = false;
      }
      if (!pool_.empty() && choose_at_start_ && !in_frame_) {
        // Asked at the present before: the frame starts later, and takes
        // whichever buffer is free then. Nothing is attached till then.
        BindingsKept kept;
        glBindFramebuffer(GL_FRAMEBUFFER, pool_fbo_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
        choose_ = true;
        fbo = pool_fbo_;
      } else if (TakeFreeBuffer(&fence)) {
        fbo = pool_fbo_;
      }
      // Every buffer is with the client: this frame goes by readback.
    } else if (!pool_.empty() && choose_at_start_ && !in_frame_) {
      // The ring kept, unwanted: the frame chooses as it starts as well,
      // the readback target while pixels are wanted, a ring buffer once
      // the client wants the ring again. Chosen here, the frame after a
      // screenshot went by readback and the ring got its frame only from
      // a redraw after it.
      BindingsKept kept;
      glBindFramebuffer(GL_FRAMEBUFFER, pool_fbo_);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
      choose_ = true;
      fbo = pool_fbo_;
    }
    if (fbo == 0) {
      if (kTrace && pool_wanted_) std::fprintf(stderr, "🦝 gl fbo -> readback\n");
      fbo = EnsureSize(width, height) ? fbo_ : 0;
    }
  }
  // The client may still be reading the buffer: draw after that. Outside
  // the lock, so a wait on the CPU does not hold up releases.
  if (fence >= 0) WaitFence(fence);
  return fbo;
}

void GlRenderer::PrepareReadback(size_t width, size_t height) {
  if (width == 0 || height == 0) return;
  // Not MakeCurrent: that starts a frame.
  const bool current = eglGetCurrentContext() == context_;
  if (!current &&
      eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, context_) != EGL_TRUE) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    // Made for a frame already: that frame's, not a spare. One made here
    // no frame has had yet.
    if (fbo_ == 0 && EnsureSize(width, height)) target_used_ = {};
  }
  if (!current) ClearCurrent();
}

bool GlRenderer::Present(const FrameCallback& callback) {
  // What DropTarget let go, freed after the lock.
  std::vector<uint8_t> unused;
  int index = -1;
  uint32_t generation = 0;
  size_t width = 0;
  size_t height = 0;
  bool pooled = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    index = current_;
    generation = generation_;
    width = pool_width_;
    height = pool_height_;
    pooled = pool_wanted_;
    current_ = -1;
    in_frame_ = false;
    presenting_ = pooled ? index : -1;
    // A buffer whose frame goes by readback, the pool turned off as it was
    // drawn, was never handed out: free for the pool kept (#400). Read
    // below, on this thread, before any frame draws there again.
    if (index >= 0 && !pooled && static_cast<size_t>(index) < pool_.size()) {
      pool_[index].busy = false;
    }
    // A frame going by readback while a client takes the ring: it never
    // sees it. Marked here, where it goes, not where Skia took the
    // framebuffer for it a frame before.
    // One before the pool is built (a client that said hello as the app
    // drew, or after) is owed by the pool built next.
    if (index < 0 && pool_wanted_) {
      if (!pool_.empty()) {
        missed_ = true;
      } else {
        ring_owed_ = true;
      }
    }
  }
  if (index >= 0 && pooled) {
    // The client reads the buffer from its own context: it gets a fence for
    // the draw, or, without fences, the draw is waited for here.
    int fence = ExportFence();
    if (fence < 0) glFinish();
    if (kTrace) {
      std::fprintf(stderr, "🦝 gl present pool %d%s\n", index,
                   fence >= 0 ? " (fenced)" : "");
    }
    if (gpu_frame_) {
      gpu_frame_(generation, index, width, height, fence);
    } else if (fence >= 0) {
      close(fence);
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      presenting_ = -1;
      // Frames go into the ring, and none has drawn into the target for a
      // while, or ever: a client on GPU buffers may never read back, and
      // the target is 24 MB at phone size. Let go once the frame is on its
      // way, whether it served a frame or not (a client that said hello
      // late); a readback later makes it again (#388, #396).
      if (fbo_ != 0 && std::chrono::steady_clock::now() - target_used_ >= kTargetIdle) {
        DropTarget(&unused);
      }
    }
    return true;
  }
  if (!callback) return true;
  // The pool went off while this frame was drawn into one of its buffers
  // (Skia's GL surface takes the next frame's buffer at present): nobody
  // takes buffers now, so its pixels go as a readback frame.
  GLuint source = fbo_;
  if (index >= 0) {
    if (!EnsureSize(width, height)) return false;
    source = pool_fbo_;
  }
  if (fbo_ == 0) return false;
  glBindFramebuffer(GL_FRAMEBUFFER, source);
  glReadPixels(0, 0, static_cast<GLsizei>(width_), static_cast<GLsizei>(height_),
               reads_bgra_ ? GL_BGRA_EXT : GL_RGBA, GL_UNSIGNED_BYTE,
               readback_.data());
  // GL's rows come bottom first; the frame path wants the top row first.
  // They are turned over in place: a second buffer of the frame's size cost
  // its pages on the first frame and a copy on every one (#387). The byte
  // order stays as read: the frame says which it is.
  const size_t row_bytes = width_ * 4;
  row_.resize(row_bytes);
  for (size_t top = 0; top < height_ / 2; ++top) {
    uint8_t* const upper = readback_.data() + top * row_bytes;
    uint8_t* const lower = readback_.data() + (height_ - 1 - top) * row_bytes;
    std::memcpy(row_.data(), upper, row_bytes);
    std::memcpy(upper, lower, row_bytes);
    std::memcpy(lower, row_.data(), row_bytes);
  }
  callback(readback_.data(), row_bytes, height_, reads_bgra_);
  return true;
}

}  // namespace raccoon

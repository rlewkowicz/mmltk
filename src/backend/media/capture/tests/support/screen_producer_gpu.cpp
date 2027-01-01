#include "screen_producer_gpu.h"
#include "backend/media/capture/screen_capture_session.h"
#include "screen_capture_fixture.h"
#include "backend/media/screen_egl.h"
#include "common/io/scoped_fd.h"
#define GL_GLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <gbm.h>
#include <drm_fourcc.h>
#include <algorithm>
#include <array>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace mmltk::backend::media::capture::test_support {
namespace {
void require_gpu(bool success, const char* operation) {
  if (!success)
    throw std::runtime_error(std::string("screen producer GPU: ") + operation);
}

void require_egl(screen_egl::Failure failure, const char* operation,
                 screen_egl::Failure restore_failure = {}) {
  if (!failure)
    return;
  std::string message = std::string("screen producer GPU: ") + operation;
  for (const auto cause : {failure, restore_failure}) {
    if (cause)
      message += " (" + std::string(cause.operation) + ": " + std::to_string(cause.error) + ")";
  }
  throw std::runtime_error(message);
}

class Binding final {
public:
  Binding(EGLDisplay display, EGLContext context) : thread_(display) {
    require_egl(screen_egl::select_gl(), "bind GL API");
    if (const auto failure = thread_.bind(context))
      require_egl(failure, "bind surfaceless context", thread_.restore_api());
  }

  screen_egl::Failure restore() noexcept {
    if (!needs_restore_)
      return {};
    const auto failure = thread_.restore(screen_egl::AfterApiFailure::AttemptContextRestore);
    needs_restore_ = static_cast<bool>(failure);
    return failure;
  }

  ~Binding() { restore(); }

private:
  screen_egl::ThreadBinding thread_;
  bool needs_restore_ = true;
};

constexpr char vertex[] = R"(#version 330 core
void main() {
 vec2 uv = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
 gl_Position = vec4(uv * 2.0 - 1.0, 0, 1);
})";
constexpr char fragment[] = R"(#version 330 core
uniform bool tiled;
out vec4 color;
void main() {
 ivec2 p = ivec2(gl_FragCoord.xy);
 if (tiled) p = (p / 32) * ivec2(17,13) + ivec2(5,7);
 color = vec4((7*p.x+3*p.y)%239, (p.x+5*p.y)%241, (3*p.x+p.y)%251, 255) / 255.0;
})";
}  // namespace

struct ScreenProducerGpu::Impl {
  gbm_device* gbm;
  EGLDisplay display{EGL_NO_DISPLAY};
  EGLContext context{EGL_NO_CONTEXT};
  GLuint program{}, vao{}, framebuffer{}, texture{};
  using BindImage = void (*)(GLenum, void*);
  BindImage bind{};
  PFNEGLQUERYDMABUFMODIFIERSEXTPROC query{};

  explicit Impl(gbm_device* device) : gbm(device) {}

  void initialize() {
    display = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, gbm, nullptr);
    if (display == EGL_NO_DISPLAY || !eglInitialize(display, nullptr, nullptr))
      throw FixtureDmaUnavailable("no EGL display for the producer GBM device");
    const auto previous_api = eglQueryAPI();
    EGLConfig config{};
    EGLint count{};
    const EGLint config_attrs[]{EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_SURFACE_TYPE,
                                EGL_WINDOW_BIT, EGL_NONE};
    if (!eglChooseConfig(display, config_attrs, &config, 1, &count) || !count ||
        !eglBindAPI(EGL_OPENGL_API))
      throw FixtureDmaUnavailable("no GL configuration on producer GBM device");
    const EGLint attrs[]{EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 3, EGL_NONE};
    context = eglCreateContext(display, config, EGL_NO_CONTEXT, attrs);
    eglBindAPI(previous_api);
    if (context == EGL_NO_CONTEXT)
      throw FixtureDmaUnavailable("no OpenGL 3.3 context on producer GBM device");
    Binding current(display, context);
    bind = reinterpret_cast<BindImage>(eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    query = reinterpret_cast<PFNEGLQUERYDMABUFMODIFIERSEXTPROC>(
        eglGetProcAddress("eglQueryDmaBufModifiersEXT"));
    if (!bind || !query)
      throw FixtureDmaUnavailable("producer lacks EGL DMA-BUF import/modifier capabilities");
    program = glCreateProgram();
    const auto attach = [&](GLenum stage, const char* source) {
      const auto shader = glCreateShader(stage);
      glShaderSource(shader, 1, &source, nullptr);
      glCompileShader(shader);
      glAttachShader(program, shader);
      glDeleteShader(shader);
    };
    attach(GL_VERTEX_SHADER, vertex);
    attach(GL_FRAGMENT_SHADER, fragment);
    glLinkProgram(program);
    GLint linked{};
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    require_gpu(linked, "link monitor pattern shaders");
    glGenVertexArrays(1, &vao);
    glGenFramebuffers(1, &framebuffer);
    glGenTextures(1, &texture);
    require_egl(current.restore(), "restore context after producer initialization");
  }

  std::vector<EGLuint64KHR> shared_modifiers(unsigned fourcc) const {
    const auto device_query = reinterpret_cast<PFNEGLQUERYDISPLAYATTRIBEXTPROC>(
        eglGetProcAddress("eglQueryDisplayAttribEXT"));
    EGLAttrib device{};
    if (!device_query || !device_query(display, EGL_DEVICE_EXT, &device))
      return {};
    const auto sampled_display =
        eglGetPlatformDisplay(EGL_PLATFORM_DEVICE_EXT, reinterpret_cast<void*>(device), nullptr);
    if (sampled_display == EGL_NO_DISPLAY)
      return {};
    const auto initialized = eglQueryString(sampled_display, EGL_VERSION) != nullptr;
    if (!initialized && !eglInitialize(sampled_display, nullptr, nullptr))
      return {};

    struct SampleDisplay {
      EGLDisplay display;
      bool release;

      ~SampleDisplay() {
        if (release)
          eglTerminate(display);
      }
    } sample{sampled_display, !initialized};

    auto modifiers = screen_egl::texture_modifiers(query, display, fourcc);
    const auto sampled = screen_egl::texture_modifiers(query, sampled_display, fourcc);
    std::erase_if(modifiers, [&](auto modifier) {
      return std::ranges::find(sampled, modifier) == sampled.end();
    });
    return modifiers;
  }

  ~Impl() {
    if (context != EGL_NO_CONTEXT)
      eglDestroyContext(display, context);
    if (display != EGL_NO_DISPLAY)
      eglTerminate(display);
  }

  void attach(EGLImageKHR image) {
    glBindTexture(GL_TEXTURE_2D, texture);
    bind(GL_TEXTURE_2D, image);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
  }
};

struct ScreenProducerGpu::Image::Storage {
  Impl& owner;
  gbm_bo* bo{};
  EGLImageKHR image{EGL_NO_IMAGE_KHR};
  ScreenFrame frame{};
  std::array<common::io::ScopedFd, 4> fds{};

  explicit Storage(Impl& producer) : owner(producer) {}

  ~Storage() {
    if (image != EGL_NO_IMAGE_KHR)
      eglDestroyImage(owner.display, image);
    if (bo)
      gbm_bo_destroy(bo);
  }
};

ScreenProducerGpu::ScreenProducerGpu(gbm_device* device) : impl_(std::make_unique<Impl>(device)) {
  impl_->initialize();
}

ScreenProducerGpu::~ScreenProducerGpu() = default;

ScreenProducerGpu::Image::Image(std::unique_ptr<Storage> storage) : storage_(std::move(storage)) {
}

ScreenProducerGpu::Image::~Image() = default;

const ScreenFrame& ScreenProducerGpu::Image::layout() const {
  return storage_->frame;
}

std::unique_ptr<ScreenProducerGpu::Image> ScreenProducerGpu::allocate(
    const MonitorPattern& p, std::optional<std::uint64_t> required) {
  Binding current(impl_->display, impl_->context);
  const auto fourcc = p.layout().fourcc;
  const auto modifiers =
      required ? std::vector<EGLuint64KHR>{*required} : impl_->shared_modifiers(fourcc);
  for (std::uint64_t modifier : modifiers) {
    if (p.require_non_linear_modifier &&
        (modifier == DRM_FORMAT_MOD_LINEAR || modifier == DRM_FORMAT_MOD_INVALID))
      continue;
    auto storage = std::make_unique<Image::Storage>(*impl_);
    storage->bo = gbm_bo_create_with_modifiers2(impl_->gbm, p.width, p.height, fourcc, &modifier, 1,
                                                GBM_BO_USE_RENDERING);
    if (!storage->bo || gbm_bo_get_modifier(storage->bo) != modifier)
      continue;
    const auto count = gbm_bo_get_plane_count(storage->bo);
    if (count < 1 || count > 4)
      continue;
    auto& frame = storage->frame;
    frame.geometry.buffer_width = p.width;
    frame.geometry.buffer_height = p.height;
    frame.format = {gbm_bo_get_format(storage->bo), modifier};
    frame.plane_count = static_cast<unsigned>(count);
    for (int i = 0; i < count; ++i) {
      storage->fds[i].reset(gbm_bo_get_fd_for_plane(storage->bo, i));
      require_gpu(storage->fds[i].get() >= 0, "export modifier plane FD");
      frame.planes[i] = {storage->fds[i].get(), gbm_bo_get_offset(storage->bo, i),
                         static_cast<int>(gbm_bo_get_stride_for_plane(storage->bo, i))};
    }
    const auto attributes = screen_egl::dma_attributes<EGLAttrib>(frame);
    storage->image = eglCreateImage(impl_->display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr,
                                    attributes.data());
    if (storage->image == EGL_NO_IMAGE_KHR)
      continue;
    impl_->attach(storage->image);
    const bool complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    if (glGetError() != GL_NO_ERROR || !complete)
      continue;
    glDisable(GL_DITHER);
    glDisable(GL_SCISSOR_TEST);
    glViewport(0, 0, p.width, p.height);
    glUseProgram(impl_->program);
    glUniform1i(glGetUniformLocation(impl_->program, "tiled"), p.tiled);
    glBindVertexArray(impl_->vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glFinish();
    require_gpu(glGetError() == GL_NO_ERROR, "render independent monitor pattern");
    require_egl(current.restore(), "restore context after monitor rendering");
    return std::unique_ptr<Image>(new Image(std::move(storage)));
  }
  throw FixtureDmaUnavailable("no renderable GBM/EGL modifier for the requested monitor on " +
                              p.render_node);
}

void ScreenProducerGpu::marker(const Image& image, const MonitorPattern& p,
                               std::uint64_t sequence) {
  Binding current(impl_->display, impl_->context);
  impl_->attach(image.storage_->image);
  const auto bgr = MonitorPattern::marker_color(sequence);
  glEnable(GL_SCISSOR_TEST);
  const auto position = p.marker_position();
  glScissor(position[0], position[1], p.marker_size, p.marker_size);
  glClearColor(bgr[2] / 255.0F, bgr[1] / 255.0F, bgr[0] / 255.0F, 1);
  glClear(GL_COLOR_BUFFER_BIT);
  glDisable(GL_SCISSOR_TEST);
  glFinish();
  require_gpu(glGetError() == GL_NO_ERROR, "finish sequence marker");
  require_egl(current.restore(), "restore context after sequence marker");
}
}  // namespace mmltk::backend::media::capture::test_support

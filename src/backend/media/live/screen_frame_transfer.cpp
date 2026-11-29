#include "detail/screen_frame_transfer.h"
#include "detail/screen_transfer_cuda.h"
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <cuda_gl_interop.h>
#include <drm_fourcc.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>

namespace mmltk::backend::media::live {
namespace {
using capture::CaptureRegion;
using capture::ScreenFrame;
using capture::Status;
using capture::StatusCode;
template<class Function> Function egl_function(const char* name) { return reinterpret_cast<Function>(eglGetProcAddress(name)); }
Status cuda_status(cudaError_t result, const char* action) {
 return result == cudaSuccess ? Status::Ok() : Status{StatusCode::kCudaError, std::string(action) + ": " + cudaGetErrorString(result)};
}
struct Point { int x, y; };
struct Sampling {
 Point origin, dx, dy;
 Sampling(const capture::ScreenGeometry& g, CaptureRegion crop) {
  const int w = static_cast<int>(g.visible.width), h = static_cast<int>(g.visible.height);
  switch (g.transform % 4U) {
   case 0: origin={0,0}; dx={1,0}; dy={0,1}; break;
   case 1: origin={w-1,0}; dx={0,1}; dy={-1,0}; break;
   case 2: origin={w-1,h-1}; dx={-1,0}; dy={0,-1}; break;
   default: origin={0,h-1}; dx={0,-1}; dy={1,0}; break;
  }
  if (g.transform & 4U) { origin.x=w-1-origin.x; dx.x=-dx.x; dy.x=-dy.x; }
  origin.x += static_cast<int>(g.visible.x) + dx.x*static_cast<int>(crop.x) + dy.x*static_cast<int>(crop.y);
  origin.y += static_cast<int>(g.visible.y) + dx.y*static_cast<int>(crop.x) + dy.y*static_cast<int>(crop.y);
 }
};
constexpr char vertex[] = R"(#version 330 core
void main() {
 vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
 gl_Position = vec4(2.0*p-1.0,0.0,1.0);
})";
constexpr char fragment[] = R"(#version 330 core
uniform sampler2D source;
uniform ivec2 origin, dx, dy, region, extent;
out vec4 pixel;
void main() {
 ivec2 p = ivec2(gl_FragCoord.xy)*region/extent;
 pixel = texelFetch(source, origin+dx*p.x+dy*p.y, 0);
})";
GLuint shader(GLenum type, const char* text) {
 GLuint result = glCreateShader(type);
 glShaderSource(result, 1, &text, nullptr);
 glCompileShader(result);
 GLint ok{};
 glGetShaderiv(result, GL_COMPILE_STATUS, &ok);
 if (!ok) { glDeleteShader(result); return 0; }
 return result;
}
struct Current {
 EGLDisplay display, previous_display = eglGetCurrentDisplay();
 EGLenum api=eglQueryAPI();
 EGLContext previous = eglGetCurrentContext();
 EGLSurface draw = eglGetCurrentSurface(EGL_DRAW), read = eglGetCurrentSurface(EGL_READ);
 bool bound;
 Current(EGLDisplay d, EGLContext c) : display(d), bound(d != EGL_NO_DISPLAY && c != EGL_NO_CONTEXT && eglBindAPI(EGL_OPENGL_API) && eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, c)) {}
 ~Current() {
  if (bound) eglMakeCurrent(display,EGL_NO_SURFACE,EGL_NO_SURFACE,EGL_NO_CONTEXT);
  eglBindAPI(api);
  if (previous!=EGL_NO_CONTEXT) eglMakeCurrent(previous_display,draw,read,previous);
 }
};
}
struct ScreenFrameTransfer::Impl {
 int device;
 EGLDisplay display = EGL_NO_DISPLAY;
 EGLContext context = EGL_NO_CONTEXT;
 bool initialized{};
 PFNEGLCREATEIMAGEKHRPROC create_image{};
 PFNEGLDESTROYIMAGEKHRPROC destroy_image{};
 using BindImage = void (*)(GLenum, void*);
 BindImage bind_image{};
 GLuint program{}, vao{}, framebuffer{}, input{}, destination{};
 int origin_uniform{}, dx_uniform{}, dy_uniform{}, region_uniform{}, extent_uniform{};
 unsigned width{}, height{};
 cudaGraphicsResource_t graphics{};
 cudaTextureObject_t reader{};
 cudaEvent_t done{};
 cudaStream_t submitted{};
 bool pending{}, recorded{}, mapped{}, drew{};
 capture::ScreenFrameLease held;
 std::shared_ptr<const capture::detail::ScreenBuffer> unsafe_source;
 cudaError_t last_error=cudaSuccess;
 std::uint8_t* pinned{};
 std::size_t capacity{};
 std::vector<capture::ScreenDmaFormat> formats;

 Status checked(cudaError_t value,const char* action) {
  if (value!=cudaSuccess) last_error=value;
  return cuda_status(value,action);
 }
 explicit Impl(int selected) : device(selected) {
  int active{};
  if (cudaGetDevice(&active) != cudaSuccess || active != selected) throw std::runtime_error("screen transfer requires the active Live CUDA device");
  const auto status = cudaEventCreateWithFlags(&done, cudaEventDisableTiming);
  if (status != cudaSuccess) throw std::runtime_error(cuda_status(status, "create screen completion event").message);
 }
 void probe() {
  auto devices = egl_function<PFNEGLQUERYDEVICESEXTPROC>("eglQueryDevicesEXT");
  auto attribute = egl_function<PFNEGLQUERYDEVICEATTRIBEXTPROC>("eglQueryDeviceAttribEXT");
  auto platform = egl_function<PFNEGLGETPLATFORMDISPLAYEXTPROC>("eglGetPlatformDisplayEXT");
  auto query_formats = egl_function<PFNEGLQUERYDMABUFFORMATSEXTPROC>("eglQueryDmaBufFormatsEXT");
  auto query_modifiers = egl_function<PFNEGLQUERYDMABUFMODIFIERSEXTPROC>("eglQueryDmaBufModifiersEXT");
  create_image = egl_function<PFNEGLCREATEIMAGEKHRPROC>("eglCreateImageKHR");
  destroy_image = egl_function<PFNEGLDESTROYIMAGEKHRPROC>("eglDestroyImageKHR");
  bind_image = egl_function<BindImage>("glEGLImageTargetTexture2DOES");
  if (!devices || !attribute || !platform || !query_formats || !query_modifiers || !create_image || !destroy_image || !bind_image) return;
  EGLint count{};
  if (!devices(0, nullptr, &count) || !count) return;
  std::vector<EGLDeviceEXT> inventory(count);
  if (!devices(count, inventory.data(), &count)) return;
  for (auto d : inventory) {
   EGLAttrib index{};
   if (attribute(d, EGL_CUDA_DEVICE_NV, &index) && index == device) { display = platform(EGL_PLATFORM_DEVICE_EXT, d, nullptr); break; }
  }
  if (display == EGL_NO_DISPLAY || !eglInitialize(display, nullptr, nullptr)) return;
  initialized=true;
  const EGLenum previous_api = eglQueryAPI();
  if (!eglBindAPI(EGL_OPENGL_API)) return;
  EGLConfig config{};
  const EGLint config_attributes[]{EGL_RENDERABLE_TYPE,EGL_OPENGL_BIT,EGL_SURFACE_TYPE,EGL_PBUFFER_BIT,EGL_NONE};
  if (eglChooseConfig(display, config_attributes, &config, 1, &count) && count) {
   const EGLint attributes[]{EGL_CONTEXT_MAJOR_VERSION,3,EGL_CONTEXT_MINOR_VERSION,3,EGL_CONTEXT_OPENGL_PROFILE_MASK,EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,EGL_NONE};
   context = eglCreateContext(display, config, EGL_NO_CONTEXT, attributes);
  }
  eglBindAPI(previous_api);
  Current current(display, context);
  if (!current.bound) return;
  std::array<int,16> linked{};
  unsigned linked_count{};
  if (cudaGLGetDevices(&linked_count, linked.data(), linked.size(), cudaGLDeviceListAll) != cudaSuccess ||
      std::find(linked.begin(), linked.begin()+linked_count, device) == linked.begin()+linked_count) return;
  GLuint vs = shader(GL_VERTEX_SHADER,vertex), fs = shader(GL_FRAGMENT_SHADER,fragment);
  if (vs && fs) {
   program = glCreateProgram();
   glAttachShader(program,vs); glAttachShader(program,fs); glLinkProgram(program);
  }
  glDeleteShader(vs); glDeleteShader(fs);
  GLint linked_program{};
  if (program) glGetProgramiv(program,GL_LINK_STATUS,&linked_program);
  if (!linked_program) return;
  origin_uniform = glGetUniformLocation(program,"origin");
  dx_uniform = glGetUniformLocation(program,"dx");
  dy_uniform = glGetUniformLocation(program,"dy");
  region_uniform = glGetUniformLocation(program,"region");
  extent_uniform = glGetUniformLocation(program,"extent");
  glGenVertexArrays(1,&vao); glGenFramebuffers(1,&framebuffer); glGenTextures(1,&input);
  // Check actual registration before advertising any producer-side allocation.
  if (!resize(1,1).ok()) return;
  if (!query_formats(display,0,nullptr,&count) || count <= 0) return;
  std::vector<EGLint> fourcc(count);
  if (!query_formats(display,count,fourcc.data(),&count)) return;
  for (const EGLint format : fourcc) {
   EGLint n{};
   if (!query_modifiers(display,format,0,nullptr,nullptr,&n) || n <= 0) continue;
   std::vector<EGLuint64KHR> values(n);
   std::vector<EGLBoolean> external(n);
   if (!query_modifiers(display,format,n,values.data(),external.data(),&n)) continue;
   for (int i=0;i<n;++i) if (!external[i]) formats.push_back({static_cast<unsigned>(format),values[i]});
  }
 }
 Status resize(unsigned w, unsigned h) {
  if (w <= width && h <= height && graphics) return {};
  if (graphics) {
   auto s = checked(cudaGraphicsUnregisterResource(graphics), "retire screen GL storage");
   if (!s.ok()) return s;
   graphics = nullptr;
  }
  glDeleteTextures(1,&destination);
  glGenTextures(1,&destination); glBindTexture(GL_TEXTURE_2D,destination);
  width = w; height = h;
  glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,width,height,0,GL_RGBA,GL_UNSIGNED_BYTE,nullptr);
  glBindFramebuffer(GL_FRAMEBUFFER,framebuffer);
  glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,destination,0);
  if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE || glGetError()!=GL_NO_ERROR)
   return {StatusCode::kUnsupported,"screen GL output framebuffer unavailable"};
  return checked(cudaGraphicsGLRegisterImage(&graphics,destination,GL_TEXTURE_2D,cudaGraphicsRegisterFlagsReadOnly),"register screen GL output with CUDA");
 }
 Status shm(const ScreenFrame& frame, CaptureRegion crop, ScreenCopyTarget dst, const Sampling& map) {
  const std::size_t row = static_cast<std::size_t>(dst.width)*3, required = row*dst.height;
  if (capacity < required) {
   if (pinned) {
    auto s = checked(cudaFreeHost(pinned),"retire pinned screen storage");
    if (!s.ok()) return s;
    pinned = nullptr; capacity = 0;
   }
   auto s = checked(cudaMallocHost(reinterpret_cast<void**>(&pinned),required),"allocate pinned screen storage");
   if (!s.ok()) return s;
   capacity = required;
  }
  const auto& plane = frame.planes[0];
  const auto step = [&](Point p) -> std::ptrdiff_t { return static_cast<std::ptrdiff_t>(p.y)*plane.stride + static_cast<std::ptrdiff_t>(p.x)*frame.bytes_per_pixel; };
  const auto dx = step(map.dx), dy = step(map.dy);
  const auto* origin = plane.first_row + step(map.origin);
  for (unsigned y=0;y<dst.height;++y) {
   const auto* line = origin + dy * static_cast<std::ptrdiff_t>(y*crop.height/dst.height);
   auto* output = pinned + y*row;
   if (dx == 3 && frame.bgr && crop.width == dst.width) { std::memcpy(output,line,row); continue; }
   for (unsigned x=0;x<dst.width;++x) {
    const auto* pixel = line + dx*static_cast<std::ptrdiff_t>(x*crop.width/dst.width);
    output[3*x] = pixel[frame.bgr ? 0 : 2];
    output[3*x+1] = pixel[1];
    output[3*x+2] = pixel[frame.bgr ? 2 : 0];
   }
  }
  pending = true;
  return checked(cudaMemcpy2DAsync(dst.bgr,dst.pitch,pinned,row,row,dst.height,cudaMemcpyHostToDevice,dst.stream),"upload sampled screen");
 }
 Status draw(const ScreenFrame& frame, CaptureRegion crop, ScreenCopyTarget dst, const Sampling& map) {
  constexpr std::array fd{EGL_DMA_BUF_PLANE0_FD_EXT,EGL_DMA_BUF_PLANE1_FD_EXT,EGL_DMA_BUF_PLANE2_FD_EXT,EGL_DMA_BUF_PLANE3_FD_EXT};
  constexpr std::array offset{EGL_DMA_BUF_PLANE0_OFFSET_EXT,EGL_DMA_BUF_PLANE1_OFFSET_EXT,EGL_DMA_BUF_PLANE2_OFFSET_EXT,EGL_DMA_BUF_PLANE3_OFFSET_EXT};
  constexpr std::array pitch{EGL_DMA_BUF_PLANE0_PITCH_EXT,EGL_DMA_BUF_PLANE1_PITCH_EXT,EGL_DMA_BUF_PLANE2_PITCH_EXT,EGL_DMA_BUF_PLANE3_PITCH_EXT};
  constexpr std::array low{EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT,EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT};
  constexpr std::array high{EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT,EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT,EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT,EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT};
  std::array<EGLint,48> attributes{};
  std::size_t n{};
  auto add = [&](int key,int value){ attributes[n++]=key; attributes[n++]=value; };
  add(EGL_WIDTH,frame.geometry.buffer_width); add(EGL_HEIGHT,frame.geometry.buffer_height); add(EGL_LINUX_DRM_FOURCC_EXT,frame.format.fourcc);
  for (unsigned i=0;i<frame.plane_count;++i) {
   const auto& p = frame.planes[i];
   add(fd[i],p.fd); add(offset[i],p.offset); add(pitch[i],p.stride);
   if (frame.format.modifier != DRM_FORMAT_MOD_INVALID) { add(low[i],static_cast<int>(frame.format.modifier)); add(high[i],static_cast<int>(frame.format.modifier >> 32)); }
  }
  attributes[n]=EGL_NONE;
  Current current(display,context);
  if (!current.bound) return {StatusCode::kUnsupported,"screen GL context unavailable"};
  if (auto s=resize(dst.width,dst.height); !s.ok()) return s;
  EGLImageKHR image = create_image(display,EGL_NO_CONTEXT,EGL_LINUX_DMA_BUF_EXT,nullptr,attributes.data());
  if (image == EGL_NO_IMAGE_KHR) return {StatusCode::kUnsupported,"import screen DMA-BUF: EGL error " + std::to_string(eglGetError())};
  glBindTexture(GL_TEXTURE_2D,input);
  bind_image(GL_TEXTURE_2D,image);
  destroy_image(display,image);
  glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
  if (glGetError()!=GL_NO_ERROR) return {StatusCode::kUnsupported,"bind screen DMA-BUF to 2D texture"};
  glBindFramebuffer(GL_FRAMEBUFFER,framebuffer);
  glDisable(GL_DITHER);
  glViewport(0,0,dst.width,dst.height);
  glUseProgram(program);
  glUniform2i(origin_uniform,map.origin.x,map.origin.y); glUniform2i(dx_uniform,map.dx.x,map.dx.y); glUniform2i(dy_uniform,map.dy.x,map.dy.y);
  glUniform2i(region_uniform,crop.width,crop.height); glUniform2i(extent_uniform,dst.width,dst.height);
  glBindVertexArray(vao); glDrawArrays(GL_TRIANGLES,0,3);
  drew = true;
  if (glGetError()!=GL_NO_ERROR) return {StatusCode::kUnsupported,"sample imported DMA-BUF"};
  // The producer and EGL use implicit DMA-BUF fences. CUDA mapping orders the
  // consuming stream after the GL draw. No explicit-sync metadata is negotiated.
  pending = true;
  auto s = checked(cudaGraphicsMapResources(1,&graphics,dst.stream),"map screen GL storage");
  if (!s.ok()) return s;
  mapped = true;
  cudaArray_t array{};
  s = checked(cudaGraphicsSubResourceGetMappedArray(&array,graphics,0,0),"access screen array");
  if (!s.ok()) return s;
  cudaResourceDesc resource{};
  resource.resType=cudaResourceTypeArray; resource.res.array.array=array;
  cudaTextureDesc sampling{}; sampling.readMode=cudaReadModeElementType;
  s=checked(cudaCreateTextureObject(&reader,&resource,&sampling,nullptr),"create screen texel reader");
  if (!s.ok()) return s;
  s=checked(pack_screen_bgr(reader,dst.bgr,dst.pitch,dst.width,dst.height,dst.stream),"pack screen BGR");
  if (!s.ok()) return s;
  s=checked(cudaGraphicsUnmapResources(1,&graphics,dst.stream),"unmap screen GL storage");
  mapped = !s.ok();
  return s;
 }
 Status settle(const Status* rejected=nullptr) {
  Status status{};
  if (pending) status=checked(recorded ? cudaEventSynchronize(done) : cudaStreamSynchronize(submitted),"settle screen transfer");
  if (drew && (!recorded || !status.ok())) {
   Current current(display,context);
   if (!current.bound) return {StatusCode::kCudaError,"cannot settle screen GL source read"};
   glFinish();
   if (glGetError()!=GL_NO_ERROR) return {StatusCode::kCudaError,"failed to settle screen GL source read"};
  }
  // GL has finished with the producer here, even if retirement of a CUDA
  // destination handle subsequently fails. Only an unproved source read above
  // leaves held installed for terminal quarantine.
  auto completed=std::move(held);
  drew=false;
  if (!status.ok()) return status;
  if (reader) {
   status=checked(cudaDestroyTextureObject(reader),"release screen texel reader");
   if (!status.ok()) return status;
   reader=0;
  }
  if (mapped) {
   Current current(display,context);
   if (!current.bound) return {StatusCode::kCudaError,"cannot settle mapped screen GL storage"};
   status=checked(cudaGraphicsUnmapResources(1,&graphics,submitted),"retire mapped screen storage");
   if (!status.ok()) return status;
   mapped=false;
   status=checked(cudaStreamSynchronize(submitted),"settle screen unmap");
   if (!status.ok()) return status;
  }
  if (rejected) completed.reject_dma(*rejected);
  else if (recorded) completed.confirm_transfer();
  pending=false; recorded=false; submitted=nullptr;
  return {};
 }
 Status close() {
  auto status=settle();
  if (!status.ok()) return status;
  {
   Current current(display,context);
   if (graphics && !current.bound) return {StatusCode::kCudaError,"cannot retire registered screen storage"};
   if (current.bound) {
    if (graphics) {
     status=checked(cudaGraphicsUnregisterResource(graphics),"retire registered screen storage");
     if (!status.ok()) return status;
     graphics=nullptr;
    }
    glDeleteTextures(1,&destination); glDeleteTextures(1,&input);
    glDeleteFramebuffers(1,&framebuffer); glDeleteVertexArrays(1,&vao); glDeleteProgram(program);
   }
  }
  if (context!=EGL_NO_CONTEXT) eglDestroyContext(display,context);
  if (initialized) eglTerminate(display);
  if (pinned) {
   status=checked(cudaFreeHost(pinned),"release pinned screen storage");
   if (!status.ok()) return status;
   pinned=nullptr;
  }
  if (done) {
   status=checked(cudaEventDestroy(done),"release screen completion event");
   if (!status.ok()) return status;
   done=nullptr;
  }
  return {};
 }
};
ScreenFrameTransfer::ScreenFrameTransfer(int device,frameworks::gpu::TerminalCudaRetirementAuthority& retirement)
 : retirement_(frameworks::gpu::ReserveTerminalCudaLease(retirement)), impl_(std::make_shared<Impl>(device)) {
 try { impl_->probe(); impl_->last_error=cudaSuccess; }
 catch (...) {
  auto status=impl_->close();
  if (!status.ok()) quarantine(std::move(status));
  throw;
 }
}
void ScreenFrameTransfer::quarantine(Status failure) {
 failure_=std::move(failure);
 if (impl_->held) impl_->unsafe_source=std::move(impl_->held).quarantine(failure_);
 auto cause=impl_->last_error==cudaSuccess ? cudaErrorUnknown : impl_->last_error;
 std::fprintf(stderr,"Live screen transfer retirement failed: %s\n",failure_.message.c_str());
 std::move(retirement_).Install(frameworks::gpu::TerminalCudaCustody::Share(std::move(impl_)),cause);
}
ScreenFrameTransfer::~ScreenFrameTransfer() {
 if (impl_) {
  auto status=impl_->close();
  if (!status.ok()) quarantine(std::move(status));
 }
}
const std::vector<capture::ScreenDmaFormat>& ScreenFrameTransfer::dma_formats() const { static const std::vector<capture::ScreenDmaFormat> empty; return impl_ ? impl_->formats : empty; }
capture::Status ScreenFrameTransfer::settle() {
 if (!impl_) return failure_;
 auto status=impl_->settle();
 if (!status.ok()) quarantine(status);
 return status;
}
capture::Status ScreenFrameTransfer::submit(capture::ScreenFrameLease lease, CaptureRegion crop, ScreenCopyTarget dst) {
 if (auto s=settle(); !s.ok()) return s;
 if (!lease || !dst.bgr || !dst.stream || !dst.width || !dst.height || dst.width>32768 || dst.height>32768 || dst.pitch<static_cast<std::size_t>(dst.width)*3 || dst.pitch>std::numeric_limits<std::size_t>::max()/dst.height)
  return {StatusCode::kInvalidArgument,"invalid screen transfer destination"};
 const auto& frame=lease.frame();
 const auto& geometry=frame.geometry;
 if (!crop.width || !crop.height || crop.x>geometry.width() || crop.y>geometry.height() || crop.width>geometry.width()-crop.x || crop.height>geometry.height()-crop.y)
  return {StatusCode::kInvalidArgument,"screen crop exceeds source geometry"};
 Sampling mapping(geometry,crop);
 impl_->submitted=dst.stream;
 Status status;
 impl_->held=std::move(lease);
 if (frame.neutral) {
  impl_->pending=true;
  status=impl_->checked(cudaMemset2DAsync(dst.bgr,dst.pitch,0,static_cast<std::size_t>(dst.width)*3,dst.height,dst.stream),"publish neutral screen");
 } else if (frame.storage==capture::ScreenStorage::SharedMemory) status=impl_->shm(frame,crop,dst,mapping);
 else status=impl_->draw(frame,crop,dst,mapping);
 if (status.ok()) {
  status=impl_->checked(cudaEventRecord(impl_->done,dst.stream),"record screen completion");
  impl_->recorded=status.ok();
 }
 if (!status.ok()) {
  // Keep the issuing lease until the last device read settles. Only then
  // remove its failed combination from the source's future offers.
  auto settlement=impl_->settle(status.code==StatusCode::kUnsupported ? &status : nullptr);
  if (!settlement.ok()) {
   quarantine(settlement);
   if (status.code==StatusCode::kUnsupported) return settlement;
  }
 }
 return status;
}
}  // namespace mmltk::backend::media::live

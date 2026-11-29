#include "src/backend/media/live/detail/screen_frame_transfer.h"
#include "src/backend/media/capture/tests/support/observed_screen.h"
#include "src/test_support/cuda_test_utils.hpp"
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <drm_fourcc.h>
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
#include <string>

namespace mmltk::backend::media::live {
namespace {
using namespace capture::test_support;
using capture::CaptureRegion;
void verify(ScreenFrameTransfer& transfer, capture::ScreenFrameLease input, const MonitorPattern& pattern, CaptureRegion crop, unsigned width, unsigned height, bool neutral=false) {
 testsupport::ScopedTestStream stream;
 constexpr unsigned pitch=64;
 auto pixels=testsupport::allocate_cuda_test_object<std::array<std::uint8_t,pitch*16>>();
 auto* device=reinterpret_cast<std::uint8_t*>(pixels.get());
 REQUIRE(cudaMemsetAsync(device,0xaa,pitch*16,stream.get())==cudaSuccess);
 const auto status=transfer.submit(std::move(input),crop,{device,pitch,width,height,stream.get()});
 INFO(status.message);
 REQUIRE(status.ok());
 REQUIRE(transfer.settle().ok());
 std::array<std::uint8_t,pitch*16> readback{};
 REQUIRE(cudaMemcpy(readback.data(),device,readback.size(),cudaMemcpyDeviceToHost)==cudaSuccess);
 const unsigned w=pattern.width-2*pattern.inset,h=pattern.height-2*pattern.inset;
 // Forward-transform the producer grid to independently establish the expected
 // oriented pixels, then sample the requested crop at the destination extent.
 std::vector<std::array<std::uint8_t,3>> oriented(w*h);
 const auto rotated_width=(pattern.transform&1) ? h : w;
 for (unsigned y=0;y<h;++y) for (unsigned x=0;x<w;++x) {
  unsigned u=(pattern.transform&4) ? w-1-x : x,v=y,rw=w,rh=h;
  for (unsigned turn=0;turn<(pattern.transform&3);++turn) {
   const auto previous=u; u=v; v=rw-1-previous; std::swap(rw,rh);
  }
  if (!neutral) oriented[v*rotated_width+u]=MonitorPattern::bgr(x+pattern.inset,y+pattern.inset);
 }
 for (unsigned y=0;y<height;++y) {
  for (unsigned x=0;x<width;++x) {
   const auto sx=crop.x+x*crop.width/width, sy=crop.y+y*crop.height/height;
   const auto& expected=oriented[sy*rotated_width+sx];
   REQUIRE(std::equal(expected.begin(),expected.end(),readback.begin()+y*pitch+3*x));
  }
  REQUIRE(readback[y*pitch+width*3]==0xaa);
 }
}
std::string render_node(int device) {
 char pci[32]{};
 REQUIRE(cudaDeviceGetPCIBusId(pci,sizeof(pci),device)==cudaSuccess);
 std::string bus=pci;
 std::ranges::transform(bus,bus.begin(),[](unsigned char c){return static_cast<char>(std::tolower(c));});
 std::error_code error;
 for (const auto& entry:std::filesystem::directory_iterator("/sys/class/drm",error)) {
  const auto name=entry.path().filename().string();
  if (!name.starts_with("renderD")) continue;
  const auto path=std::filesystem::canonical(entry.path()/"device",error);
  if (!error && path.filename()==bus) return "/dev/dri/"+name;
 }
 return {};
}
}
TEST_CASE("Pinned screen transfer samples exact pitched BGR crops and previews for every orientation") {
 if (!testsupport::checked_cuda_device_count()) SKIP("CUDA device unavailable for pinned screen transfer");
 const unsigned transform=GENERATE(0U,1U,2U,3U,4U,5U,6U,7U);
 const bool reverse=GENERATE(false,true);
 const MonitorPattern pattern{.width=17,.height=13,.transform=transform,.rgb=reverse,.bottom_up=reverse,.inset=1};
 CAPTURE(transform,reverse);
 REQUIRE(cudaSetDevice(0)==cudaSuccess);
 frameworks::gpu::TerminalCudaRetirementOwner retirement(1);
 ScreenFrameTransfer transfer(0,retirement);
 ScreenCaptureFixture fixture({.pattern=pattern});
 ObservedScreen source(fixture,transfer.dma_formats());
 auto first=source.frame();
 REQUIRE(first.frame().storage==capture::ScreenStorage::SharedMemory);
 const auto geometry=first.frame().geometry;
 verify(transfer,std::move(first),pattern,{2,3,7,5},7,5);
 verify(transfer,source.source.acquire(),pattern,{0,0,geometry.width(),geometry.height()},6,4);
 REQUIRE_FALSE(fixture.observations().dma);
}
TEST_CASE("Header GAP and empty chunks publish black crop and preview over a nonblack retained monitor") {
 if (!testsupport::checked_cuda_device_count()) SKIP("CUDA device unavailable for neutral screen transfer");
 const auto signal=GENERATE(NeutralSignal::HeaderGap,NeutralSignal::EmptyChunk);
 REQUIRE(cudaSetDevice(0)==cudaSuccess);
 frameworks::gpu::TerminalCudaRetirementOwner retirement(1);
 ScreenFrameTransfer transfer(0,retirement);
 const MonitorPattern pattern{.width=15,.height=13,.transform=1,.inset=1};
 ScreenCaptureFixture fixture({.pattern=pattern});
 ObservedScreen source(fixture);
 auto color=source.frame();
 const auto geometry=color.frame().geometry;
 const auto previous=color.frame().sequence;
 verify(transfer,std::move(color),pattern,{1,2,5,4},5,4);
 fixture.set_neutral(signal);
 capture::ScreenFrameLease neutral;
 source.wait([&] {
  auto next=source.source.acquire(previous);
  if (!next || !next.frame().neutral) return false;
  neutral=std::move(next); return true;
 });
 REQUIRE(neutral.frame().geometry.identity==geometry.identity);
 verify(transfer,std::move(neutral),pattern,{1,2,5,4},5,4,true);
 verify(transfer,source.source.acquire(),pattern,{0,0,geometry.width(),geometry.height()},5,4,true);
}
TEST_CASE("Device-compatible linear DMA-BUF traverses EGL and CUDA then renegotiates SHM on its existing remote") {
 if (!testsupport::checked_cuda_device_count()) SKIP("CUDA device unavailable for actual DMA-BUF transfer");
 REQUIRE(cudaSetDevice(0)==cudaSuccess);
 frameworks::gpu::TerminalCudaRetirementOwner retirement(1);
 ScreenFrameTransfer transfer(0,retirement);
 const capture::ScreenDmaFormat pair{DRM_FORMAT_XRGB8888,DRM_FORMAT_MOD_LINEAR};
 if (std::ranges::find(transfer.dma_formats(),pair)==transfer.dma_formats().end()) SKIP("CUDA-matched EGL context does not admit linear XRGB8888");
 MonitorPattern pattern{.width=16,.height=12,.transform=5,.render_node=render_node(0)};
 if (pattern.render_node.empty() || !std::filesystem::exists(pattern.render_node)) SKIP("CUDA device has no accessible matching DRM render node");
 std::unique_ptr<ScreenCaptureFixture> producer;
 try { producer=std::make_unique<ScreenCaptureFixture>(ScreenFixtureOptions{.pattern=pattern}); }
 catch (const FixtureDmaUnavailable& unavailable) { SKIP(unavailable.what()); }
 auto& fixture=*producer;
 ObservedScreen source(fixture,{pair});
 auto first=source.frame();
 REQUIRE(first.frame().storage==capture::ScreenStorage::DmaBuf);
 const auto geometry=first.frame().geometry;
 verify(transfer,std::move(first),pattern,{1,2,7,6},7,6);
 verify(transfer,source.source.acquire(),pattern,{0,0,geometry.width(),geometry.height()},5,4);
 auto rejected=source.source.acquire();
 REQUIRE(rejected);
 rejected.reject_dma({capture::StatusCode::kUnsupported,"fixture requests removal of the negotiated modifier"});
 rejected={};
 auto fallback=source.frame(geometry.identity.generation);
 REQUIRE(fallback.frame().storage==capture::ScreenStorage::SharedMemory);
 REQUIRE(fallback.frame().geometry.identity.session==geometry.identity.session);
 verify(transfer,std::move(fallback),pattern,{2,3,5,4},5,4);
 REQUIRE(fixture.observations().monitor_selections==1);
 fixture.remove_source();
 const auto subsequent=source.terminal();
 REQUIRE(subsequent.code==capture::StatusCode::kStreamError);
 REQUIRE(subsequent.message.find("fixture requests removal")==std::string::npos);
}
}  // namespace mmltk::backend::media::live

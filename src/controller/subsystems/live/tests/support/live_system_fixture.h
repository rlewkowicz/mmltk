#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <utility>
#include <catch2/catch_test_macros.hpp>
#include "test_support/async/async_test_utils.hpp"
#include "frameworks/gpu/tests/fake_image_backend.h"
#include "controller/presentation/runtime/visual_runtime_owner.h"
#include "backend/media/live/analysis/live_analysis_product.h"
#include "controller/subsystems/live/live_algorithm.h"
#include "controller/subsystems/live/live_system.h"

namespace mmltk::controller::visual_test_support {
using mmltk::frameworks::gpu::test_support::FakeImageBackend;
using mmltk::frameworks::gpu::test_support::Fill;
using mmltk::frameworks::gpu::test_support::RuntimeFactory;
using namespace std::chrono_literals;

class CameraTestAlgorithm : public LiveAlgorithm {
public:
  void RefreshFollowing() override {}

  void SetRateCap(backend::media::capture::SourceRate) override {}

  void ConfigureModel(bool, backend::media::live::LiveDisplaySettings, bool) override {}

  void RejectModel(std::uint64_t, std::string) override {}

  void ReplaceModel(std::shared_ptr<const LiveAnalysisConfiguration>) override {}

  LiveModelState ModelState() const override { return {}; }

  void OpenCapture(const LiveCaptureStart& request,
                   std::shared_ptr<const LiveAnalysisConfiguration>, std::stop_token) override {
    extent_ = request.extent;
  }

  std::optional<LiveCaptureFacts> CaptureFacts() const override {
    return LiveCaptureFacts{.source = LiveSource::VideoDevice, .mode = LiveCaptureMode::Processing};
  }

  backend::media::capture::Status Edit(LiveCropCommand, std::stop_token) override {
    return {backend::media::capture::StatusCode::kNotReady, "Camera has no crop editor"};
  }

  std::optional<LiveOutputGeometry> AcquireOutput(LiveFrameId*) override {
    return LiveOutputGeometry{
      extent_,
      {LiveSource::VideoDevice, {1, 1}, extent_, {0, 0, extent_.width, extent_.height}, false}};
  }

private:
  VisualExtent extent_{};
};

class TestLiveAlgorithm final : public CameraTestAlgorithm {
public:
  explicit TestLiveAlgorithm(std::shared_ptr<std::atomic<std::uint64_t>> captures,
                             std::shared_ptr<std::atomic_bool> token_changed = {})
      : captures_(std::move(captures)), token_changed_(std::move(token_changed)) {}

  void SetOutputAvailableSink(std::function<void()> sink) override { ready_ = std::move(sink); }

  bool EnqueueCapture(const mmltk::frameworks::gpu::ImagePlaneView target,
                      mmltk::frameworks::gpu::ImagePlaneView semantic, std::uintptr_t,
                      mmltk::backend::media::live::LiveCompositeOutputLease&,
                      mmltk::backend::media::live::LiveAnalysisProduct& analysis,
                      const std::stop_token stop, bool) override {
    if (!first_stop_)
      first_stop_ = stop;
    else if (*first_stop_ != stop && token_changed_)
      token_changed_->store(true, std::memory_order_release);
    if (stop.stop_requested())
      return false;
    const auto value = captures_->fetch_add(1U, std::memory_order_acq_rel) + 1U;
    Fill(target, static_cast<std::uint8_t>(value));
    Fill(semantic, 0);
    analysis.Reset({1U, value});
    ready_();
    return true;
  }

  LiveStopResult CloseCapture() noexcept override { return {}; }

private:
  std::shared_ptr<std::atomic<std::uint64_t>> captures_;
  std::shared_ptr<std::atomic_bool> token_changed_;
  std::optional<std::stop_token> first_stop_;
  std::function<void()> ready_;
};

[[nodiscard]] inline LiveRuntimeFactory fixture_live_factory(
    std::shared_ptr<FakeImageBackend> backend,
    std::function<std::unique_ptr<frameworks::gpu::SystemImageModel>()> model,
    std::size_t count = 1, frameworks::gpu::ImageWorkspaceFinalize finalize = {},
    std::function<void(VisualDeviceSettings, const LiveNativeConfiguration&)> observe = {}) {
  return [backend = std::move(backend), model = std::move(model), count,
          finalize = std::move(finalize), observe = std::move(observe)](
             VisualDeviceSettings device, const LiveNativeConfiguration& config, auto revisions) {
    if (observe)
      observe(device, config);
    return RuntimeFactory(device.device, backend,
                          frameworks::gpu::ImageProductLayout::CleanAndSemantic, model, count,
                          finalize)(std::move(revisions));
  };
}

[[nodiscard]] inline VisualRuntimeFactory test_live_runtime_factory(
    std::shared_ptr<FakeImageBackend> backend, std::shared_ptr<std::atomic<std::uint64_t>> captures,
    std::shared_ptr<std::atomic_bool> token_changed = {},
    const std::size_t output_buffer_count = 2U) {
  return RuntimeFactory(
      0, std::move(backend), mmltk::frameworks::gpu::ImageProductLayout::CleanAndSemantic,
      [captures = std::move(captures), token_changed = std::move(token_changed)] {
        return std::make_unique<TestLiveAlgorithm>(captures, token_changed);
      },
      output_buffer_count);
}
}  // namespace mmltk::controller::visual_test_support

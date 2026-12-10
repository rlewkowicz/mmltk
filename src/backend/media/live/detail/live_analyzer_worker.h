#pragma once
#include "analysis_frame.h"
#include "live_device_types.h"
#include "../live_decision.h"
#include "src/backend/media/live/live_session_controller.h"
#include "src/frameworks/gpu/cuda/cuda_device_scope.h"
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <stop_token>
#include <memory>
#include <string>
#include <span>
#include <vector>
namespace mmltk::backend::media::live {
class LivePerformanceTracker;
class LiveAnalyzerWorker final {
public:
 LiveAnalyzerWorker(const LiveDataPlaneConfig&, std::function<void()> changed, gpu::CudaDeviceOwner, LivePerformanceTracker* performance = nullptr);
 ~LiveAnalyzerWorker();
 void replace(LiveAnalysisProviderFactory, std::shared_ptr<LiveCudaReleaseStatus>);
 bool reject(std::uint64_t generation, std::string error);
 void refuse(std::uint64_t, std::string);
 void configure_policy(std::shared_ptr<const LivePolicyRead>, LiveViewRequest = {});
 void configure(bool enabled, LiveDisplaySettings);
 void reset_input();
 void configure_regions(std::span<const VisualRegion>, VisualRegion bounds);
 void offer(DeviceFrameLease);
 void cancel();
 void stop();
 [[nodiscard]] LiveModelState state() const;
 [[nodiscard]] LiveAnalyzedInput latest_completed() const;
 [[nodiscard]] bool display(const LiveAnalyzedInput&, bool publish = false);

private:
 struct ResultStorage;
 struct DecisionQueue;
 void evaluate_decisions(DecisionQueue&, std::stop_token, std::stop_token, const std::shared_ptr<LiveCudaReleaseStatus>&);
 void run(std::stop_token, const std::shared_ptr<LiveCudaReleaseStatus>&);
 const LiveDataPlaneConfig& config_;
 std::function<void()> changed_;
 gpu::CudaDeviceOwner device_;
 LivePerformanceTracker* performance_;
 mutable std::mutex mutex_;
 std::condition_variable_any work_;
 std::stop_source installation_, admission_;
 void InvalidateAdmission();
 std::uint64_t generation_{1};
 std::uint64_t display_revision_{};
 LiveDisplaySettings display_{};
 LiveViewRequest view_{};
 std::shared_ptr<const LivePolicyRead> policy_ = std::make_shared<LivePolicyRead>();
 bool revisit_{};
 bool enabled_ = true;
 bool replace_{}, revalidate_{}, paired_{}, worker_finished_{};
 std::shared_ptr<LiveCudaReleaseStatus> release_;
 std::unique_ptr<ResultStorage> results_;
 LiveAnalysisProviderFactory factory_;
 DeviceFrameLease latest_, pending_;
 std::vector<ml::runtime::AnalysisRegion> regions_;
 LiveAnalyzedInput completed_;
 LiveModelState state_;
 std::jthread worker_;
};
}  // namespace mmltk::backend::media::live

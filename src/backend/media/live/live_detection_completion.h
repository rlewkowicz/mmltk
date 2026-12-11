#pragma once
#include "live_analysis_product.h"
#include "live_capture.h"
#include "src/backend/ml/runtime/detector_execution.h"
#include "src/backend/media/capture/capture_types.h"
#include "live_decision.h"
#include "src/backend/imaging/raster/image_assist.h"
#include "src/backend/ml/runtime/analysis_catalog.h"
#include <cstdint>
#include <functional>
#include "src/frameworks/gpu/cuda/device_execution.h"
#include <memory>
#include <string>
#include <vector>
namespace mmltk::backend::media::live {
struct DeviceFrameView;
struct LiveAnalysisOrigin;
// Published once per completed inference, before display coalescing. The image
// read has independent custody and must live until its consumer's work settles.
class LiveDetectionCompletion final {
public:
 [[nodiscard]] LiveFrameId frame() const noexcept;
 [[nodiscard]] LiveFrameId capture_frame() const noexcept;
 [[nodiscard]] capture::SourceArrival arrival() const noexcept;
 [[nodiscard]] const ml::runtime::DetectorExecution& detector() const noexcept { return detector_; }
 [[nodiscard]] std::uint64_t produced_ns() const noexcept;
 [[nodiscard]] const LiveFrameGeometry& capture() const noexcept;
 [[nodiscard]] imaging::raster::AssistImage image() const;
 [[nodiscard]] const frameworks::gpu::DeviceExecution& execution() const noexcept;
 [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }
 [[nodiscard]] const ml::runtime::AnalysisCatalog& catalog() const noexcept { return catalog_; }
 [[nodiscard]] const std::shared_ptr<const LiveCandidateProduct>& candidates() const noexcept { return candidates_; }
 [[nodiscard]] const std::shared_ptr<const LiveFrameDecisions>& initial() const noexcept { return initial_; }
 [[nodiscard]] const std::string& refusal() const noexcept { return refusal_; }

private:
 LiveDetectionCompletion(std::shared_ptr<const DeviceFrameView>, std::shared_ptr<const std::vector<ml::runtime::AnalysisAnnotationStorage>>, std::shared_ptr<const LiveAnalysisOrigin>,
  std::uint64_t generation, ml::runtime::AnalysisCatalog);
 std::shared_ptr<const DeviceFrameView> pixels_;
 std::shared_ptr<const std::vector<ml::runtime::AnalysisAnnotationStorage>> annotations_;
 std::shared_ptr<const LiveAnalysisOrigin> origin_;
 std::uint64_t generation_;
 ml::runtime::AnalysisCatalog catalog_;
 ml::runtime::DetectorExecution detector_{};
 std::shared_ptr<const LiveCandidateProduct> candidates_;
 std::shared_ptr<const LiveFrameDecisions> initial_;
 std::string refusal_;
 friend struct LiveAnalyzedInput;
 friend class LiveAnalyzerWorker;
 friend struct test_support::LiveAnalysisFixture;
};
using LiveDetectionCallback = std::function<void(std::shared_ptr<const LiveDetectionCompletion>)>;
}  // namespace mmltk::backend::media::live

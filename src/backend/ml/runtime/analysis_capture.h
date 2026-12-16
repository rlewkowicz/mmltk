#pragma once
#include "src/backend/ml/runtime/analysis_storage.h"
#include "src/backend/ml/runtime/backend_factory.h"
#include <array>
#include <cstdint>
#include <memory>
#include <string>
namespace mmltk::backend::ml::runtime {
// A retained model input belongs to one exclusively installed lane. The Live
// worker settles every branch before borrowing any of these destinations again.
struct AnalysisInput final {
 RuntimeTensorBuffer tensor{};
 std::array<float, 3> mean{}, stddev{};
};
struct CapturedAnalysis final {
 std::uintptr_t inference{}, selection{};
 std::shared_ptr<void> scratch{};
 AnalysisAnnotationStorage product{};
 std::string refusal{};
 // Enqueue after selection. Settle a copy of the product only after stream completion.
 [[nodiscard]] RuntimeStatus EnqueueCountReadback(std::uintptr_t stream) const noexcept;
};
}  // namespace mmltk::backend::ml::runtime

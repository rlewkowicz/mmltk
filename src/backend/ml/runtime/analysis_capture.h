#pragma once
#include "analysis_storage.h"
#include "backend_factory.h"
#include <array>
#include <cstdint>
#include <memory>
#include <string>

namespace mmltk::backend::ml::runtime {
/// Describes a retained model destination on one exclusive lane, reusable after every borrowing
/// branch settles.
struct AnalysisInput final {
  /// Identifies the final device tensor that preprocessing must fill.
  RuntimeTensorBuffer tensor{};
  /// Provides the per-channel means subtracted during normalization.
  std::array<float, 3> mean{};
  /// Provides the per-channel divisors applied to centered input values.
  std::array<float, 3> stddev{};
};

/// Pairs captured inference and selection work with scratch custody or a reason capture was
/// refused.
struct CapturedAnalysis final {
  /// Identifies the captured model execution used before selection.
  std::uintptr_t inference{};
  /// Identifies the captured output selection stage that supplies the product.
  std::uintptr_t selection{};
  /// Keeps intermediate resources alive for execution of the captured operations.
  std::shared_ptr<void> scratch{};
  /// Describes the retained annotation planes and count readback locations.
  AnalysisAnnotationStorage product{};
  /// Explains why this provider could not supply executable captured work.
  std::string refusal{};
  /// Queue the survivor count copy after selection and settle a product copy only after stream
  /// completion.
  [[nodiscard]] RuntimeStatus EnqueueCountReadback(std::uintptr_t stream) const noexcept;
};
}  // namespace mmltk::backend::ml::runtime

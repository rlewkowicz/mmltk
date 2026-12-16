#pragma once
#include "prediction_count.h"
#include <cstddef>
#include "src/backend/ml/runtime/analysis_storage.h"
#include "src/backend/ml/runtime/backend_factory.h"
namespace mmltk::backend::models::rfdetr {
class ResolvedClassLayout;
struct PostprocessedSelection;
// Check the caller's writable prefix using only supplied plane descriptors.
void validate_analysis_output(const ml::runtime::AnalysisAnnotationStorage&, std::size_t candidates);
void reset_analysis_output(ml::runtime::AnalysisAnnotationStorage&, const ResolvedClassLayout&) noexcept;
// Native initializes each result before checking its writable prefix.
void prepare_analysis_output(ml::runtime::AnalysisAnnotationStorage&, const ResolvedClassLayout&, std::size_t candidates);
// Called on the borrowed inference stream. Deferred selections keep model-resolution masks.
void deliver_analysis_output(const PostprocessedSelection&, const ResolvedClassLayout&, ml::runtime::AnalysisAnnotationStorage&, ml::runtime::BorrowedCommandStream, PredictionCountStorage&,
 std::size_t image, bool defer_masks, float confidence_threshold, CountReadback = CountReadback::Immediate);
}  // namespace mmltk::backend::models::rfdetr

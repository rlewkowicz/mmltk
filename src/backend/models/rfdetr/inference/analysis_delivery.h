#pragma once
#include <cstddef>
#include "src/backend/ml/runtime/analysis_storage.h"
#include "src/backend/ml/runtime/backend_factory.h"

namespace mmltk::backend::models::rfdetr {
class PredictionCountStorage;
class ResolvedClassLayout;
struct PostprocessedSelection;

// Admit the writable prefix and initialize the result, including an empty class layout.
void prepare_analysis_output(ml::runtime::AnalysisAnnotationStorage&, const ResolvedClassLayout&, std::size_t candidates);
// Called on the borrowed inference stream. Deferred selections keep model-resolution masks.
void deliver_analysis_output(const PostprocessedSelection&, const ResolvedClassLayout&, ml::runtime::AnalysisAnnotationStorage&, ml::runtime::BorrowedCommandStream,
 PredictionCountStorage&, std::size_t image, bool defer_masks, float confidence_threshold);
}  // namespace mmltk::backend::models::rfdetr

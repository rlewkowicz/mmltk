#pragma once
#include "src/backend/ml/runtime/analysis_storage.h"
namespace mmltk::backend::models::rfdetr {
struct PostprocessedSelection;
// The caller supplies reusable storage; every write remains on its inference stream.
void write_analysis_keypoints(const PostprocessedSelection&, mmltk::backend::ml::runtime::AnalysisAnnotationStorage&);
}  // namespace mmltk::backend::models::rfdetr

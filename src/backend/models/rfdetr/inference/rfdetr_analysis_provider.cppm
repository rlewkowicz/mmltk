module;
#include <memory>
#include "backend/ml/runtime/analysis_provider.h"
/// Exports the factory attaching RF-DETR execution to the runtime analysis interface.
export module mmltk.backend.models.rfdetr.inference.analysis_provider;
import mmltk.backend.models.rfdetr.inference.runtime_backend;

export namespace mmltk::backend::models::rfdetr {
/// Constructs and initializes an RF-DETR analysis provider for the selected options and confidence
/// threshold.
[[nodiscard]] std::shared_ptr<mmltk::backend::ml::runtime::AnalysisProvider>
MakeRfdetrAnalysisProvider(const RfdetrRuntimeBackendOptions& options,
                           float confidence_threshold = 0.0F);
}  // namespace mmltk::backend::models::rfdetr

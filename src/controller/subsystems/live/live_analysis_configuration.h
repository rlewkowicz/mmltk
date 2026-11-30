#pragma once
#include <stdexcept>
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
namespace mmltk::controller {
// Captured at Start, private to the Live controller. The data plane receives
// only its model-neutral factory and the stream it owns.
struct LiveAnalysisConfiguration final {
 mmltk::backend::models::rfdetr::PredictRequest request;
 bool keypoints = true, uncertainty = false;
};
}  // namespace mmltk::controller

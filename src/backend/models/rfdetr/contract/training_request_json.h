#pragma once
#include <nlohmann/json.hpp>
#include "execution_plan.h"
#include "frameworks/serialization/cbor_wire.h"

namespace mmltk::backend::models::rfdetr {
/// Limit training request JSON to 64 KiB, 4,096 items and depth 32.
inline constexpr frameworks::serialization::wire::Limits kTrainRequestJsonLimits{
  .max_bytes = kMaximumTrainRequestJsonBytes, .max_items = 4096, .max_depth = 32};
/// Supply the default transfer choice for calibration objects missing that setting.
void migrate_deployment_record(nlohmann::json& deployment);
/// Complete persisted request fields and convert older options before strict decoding.
void migrate_train_request_record(nlohmann::json&);
}  // namespace mmltk::backend::models::rfdetr

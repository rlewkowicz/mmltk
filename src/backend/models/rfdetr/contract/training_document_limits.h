#pragma once
#include "training_artifacts.h"
#include "training_metrics.h"
#include "frameworks/serialization/cbor_wire.h"

namespace mmltk::backend::models::rfdetr {
/// Manifest decoding budget with 65,536 items and 32 nesting levels.
inline constexpr frameworks::serialization::wire::Limits kTrainingManifestLimits{
  .max_bytes = kTrainingManifestBytes, .max_items = 65536, .max_depth = 32};
/// Bound a training record to 8,192 items and depth 32.
inline constexpr frameworks::serialization::wire::Limits kTrainingRecordLimits{
  .max_bytes = kTrainingRecordBytes, .max_items = 8192, .max_depth = 32};
/// Allow 131,072 items at depth 32 for retained training progress.
inline constexpr frameworks::serialization::wire::Limits kTrainingProgressDocumentLimits{
  .max_bytes = kTrainingProgressDocumentBytes, .max_items = 131072, .max_depth = 32};
/// Restrict preparation metadata to 1,024 bytes, sixteen items and depth four.
inline constexpr frameworks::serialization::wire::Limits kTrainingPreparationLimits{
  .max_bytes = 1024, .max_items = 16, .max_depth = 4};
/// Limit published and admitted selections to 4,096 items at depth 32.
inline constexpr frameworks::serialization::wire::Limits kTrainingSelectionLimits{
  .max_bytes = kTrainingSelectionBytes, .max_items = 4096, .max_depth = 32};
/// Permit observers to read up to 65,536 selection items under the same byte limit.
inline constexpr frameworks::serialization::wire::Limits kTrainingSelectionObserverLimits{
  .max_bytes = kTrainingSelectionBytes, .max_items = 65536, .max_depth = 32};
}  // namespace mmltk::backend::models::rfdetr

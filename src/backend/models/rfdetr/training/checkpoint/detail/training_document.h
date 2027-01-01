#pragma once
#include <cstddef>
#include <filesystem>
#include <string>
#include "backend/models/rfdetr/contract/training_artifacts.h"

namespace mmltk::backend::models::rfdetr {
/// Reads the entire descriptor only within the supplied byte bound and reports the path on read
/// failure.
[[nodiscard]] std::string read_training_document(const std::filesystem::path&, std::size_t bound);
/// Atomically publishes bounded reflected JSON with reusable request fields under the session
/// owner's locking policy.
void write_training_manifest(const std::filesystem::path&, const TrainingSessionManifest&);
/// Decodes a session descriptor within the manifest byte limit, propagating invalid document
/// errors.
[[nodiscard]] TrainingSessionManifest read_training_manifest(const std::filesystem::path&);
}  // namespace mmltk::backend::models::rfdetr

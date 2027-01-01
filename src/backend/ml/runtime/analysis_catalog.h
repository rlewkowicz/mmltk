#pragma once
#include "backend/data/catalog/class_catalog.h"
#include "common/io/file_digest.h"
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>

namespace mmltk::backend::ml::runtime {
/// Binds a model location to shared file digest evidence and optional sidecar identities.
struct AnalysisArtifact final {
  /// Names the model artifact from which the analysis catalog was obtained.
  std::filesystem::path path;
  /// Shares immutable digests of the model file.
  std::shared_ptr<const common::io::FileDigests> file;
  /// Records a companion file digest when a companion participates in model identity.
  std::optional<common::io::Sha256Digest> companion;
  /// Records the optional model descriptor's content digest.
  std::optional<common::io::Sha256Digest> descriptor;
};

/// Defines how analysis outputs map to classes and which artifact owns that mapping.
struct AnalysisCatalog final {
  /// Shares immutable class definitions used to interpret output references.
  std::shared_ptr<const data::catalog::ClassCatalog> catalog;
  /// Selects the interpretation of each class reference, defaulting to raw model output slots.
  data::catalog::ClassReferenceDomain domain = data::catalog::ClassReferenceDomain::RawOutputSlot;
  /// Counts model output slots before applying the catalog mapping.
  std::uint32_t output_slots{};
  /// Keeps evidence for the associated model artifact when supplied.
  std::shared_ptr<const AnalysisArtifact> artifact{};
  /// Compare domain and slot count together with shared catalog and artifact pointer identities.
  bool operator==(const AnalysisCatalog&) const = default;
};
}  // namespace mmltk::backend::ml::runtime

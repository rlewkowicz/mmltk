#pragma once
#include "src/backend/data/catalog/class_catalog.h"
#include "src/common/io/file_digest.h"
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
namespace mmltk::backend::ml::runtime {
struct AnalysisArtifact final {
 std::filesystem::path path;
 std::shared_ptr<const common::io::FileDigests> file;
 std::optional<common::io::Sha256Digest> companion, descriptor;
};
struct AnalysisCatalog final {
 std::shared_ptr<const data::catalog::ClassCatalog> catalog;
 data::catalog::ClassReferenceDomain domain = data::catalog::ClassReferenceDomain::RawOutputSlot;
 std::uint32_t output_slots{};
 std::shared_ptr<const AnalysisArtifact> artifact{};
 bool operator==(const AnalysisCatalog&) const = default;
};
}  // namespace mmltk::backend::ml::runtime

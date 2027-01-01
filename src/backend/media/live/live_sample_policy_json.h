#pragma once
#include "live_sample_provenance.h"
#include "backend/ml/runtime/analysis_catalog.h"
#include "common/io/file_digest.h"
#include "frameworks/serialization/reflected_json.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>

/// Serialize Live sample policy, model identity and routing into training provenance JSON.
namespace mmltk::backend::media::live::sample_json {
/// Share 512 KiB of bounded reflection workspace among record types on each writer thread.
inline thread_local std::vector<std::byte> scratch(512U << 10);

/// Encode a reflected value to JSON within the per-thread workspace and serialization limits.
template <class T>
[[nodiscard]] nlohmann::json record(const T& value) {
  return frameworks::serialization::reflected_json(value, scratch, {scratch.size(), 65536});
}

/// Write available SHA-256 digests using the caller's file key and fixed descriptor and companion
/// keys.
inline void write_digests(nlohmann::json& target, const ml::runtime::AnalysisArtifact& artifact,
                          const char* file_key) {
  if (artifact.file)
    target[file_key] = common::io::sha256_hex(artifact.file->sha256);
  if (artifact.descriptor)
    target["descriptor_sha256"] = common::io::sha256_hex(*artifact.descriptor);
  if (artifact.companion)
    target["companion_sha256"] = common::io::sha256_hex(*artifact.companion);
}

/// Return the artifact path and available digests or JSON null for an absent model.
[[nodiscard]] inline nlohmann::json artifact(
    const std::shared_ptr<const ml::runtime::AnalysisArtifact>& source) {
  if (!source)
    return nullptr;
  nlohmann::json result{{"path", source->path.string()}};
  write_digests(result, *source, "sha256");
  return result;
}

/// Append routes in crop order and record each referenced model slot once, rejecting out-of-range
/// slots.
inline void write_routes(nlohmann::json& segment, const LiveSampleProvenance& provenance) {
  for (const auto& route : provenance.routes) {
    segment["crop_routes"].push_back(record(route));
    auto& models = segment["models"];
    const auto key = std::to_string(route.slot);
    if (!models.contains(key))
      models[key] = artifact(provenance.models.at(route.slot));
  }
}

/// Package the applied revision and inherited confidence with the reflected policy snapshot.
[[nodiscard]] inline nlohmann::json policy(std::uint64_t revision, float inherited_confidence,
                                           const auto& value) {
  return {{"revision", revision},
          {"inherited_confidence", inherited_confidence},
          {"policy", record(value)}};
}
}  // namespace mmltk::backend::media::live::sample_json

#pragma once
#include "deployment_input.h"
#include "backend/models/rfdetr/contract/class_layout.h"
#include "backend/models/rfdetr/contract/deployment.h"
#include "backend/models/rfdetr/contract/output_roles.h"
#include "backend/models/rfdetr/core/model_info.h"
#include "common/io/file_digest.h"
#include "common/io/file_memory.h"
#include <onnx/onnx_pb.h>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <vector>

namespace mmltk::backend::models::rfdetr::precision {
/// Reads a serialized ONNX artifact into a model object.
mmltk_onnx::ModelProto read_model(const std::filesystem::path& path);
/// Checks the ONNX model and infers shapes in place, reporting validation or inference failures
/// before publication.
void simplify_graph(mmltk_onnx::ModelProto&);
/// Records the native class layout and executable output contract.
void set_native_metadata(mmltk_onnx::ModelProto&, const ModelClassLayout&,
                         const RfdetrOutputContract&);
/// Converts an ONNX value declaration, recording unknown extents as minus one and rejecting
/// duplicate or unspecified roles.
TensorInfo tensor_info(const mmltk_onnx::ValueInfoProto& value);
/// Inspects model geometry and reconciles named outputs, class contracts and deployment evidence.
ModelInfo inspect(const mmltk_onnx::ModelProto& model, const std::filesystem::path& path,
                  std::span<const RfdetrNamedOutputRole> roles = {},
                  std::optional<RfdetrOutputContract> contract = {},
                  std::optional<DeploymentArtifactFact> external = {});

/// Retains one checked source graph with its admitted input and source identity snapshots.
class AdmittedGraph final {
public:
  /// Snapshot by source path, including referenced tensor files.
  using SourceFiles = std::map<std::filesystem::path, common::io::FileSnapshot>;
  /// Transfers the graph and its admission evidence as one object.
  AdmittedGraph(AdmittedGraph&&) = default;
  /// Replaces graph storage and its associated verification state together.
  AdmittedGraph& operator=(AdmittedGraph&&) = default;

  /// Borrows the original graph from which working models are copied.
  [[nodiscard]] const mmltk_onnx::ModelProto& source() const noexcept { return source_; }

  /// Returns the resolved model task, geometry and calibration selection.
  [[nodiscard]] const AdmittedDeploymentInput& input() const noexcept { return input_; }

  /// Borrows the file identities checked during source admission.
  [[nodiscard]] const SourceFiles& source_files() const noexcept { return source_files_; }

  /// Returns inspected model metadata used to verify prepared variants.
  [[nodiscard]] const ModelInfo& model_info() const noexcept { return model_info_; }

  /// Throws when any recorded input no longer matches its snapshot.
  void require_sources_unchanged() const;

private:
  friend AdmittedGraph open_graph(const std::filesystem::path&, const DeploymentBuild&,
                                  std::span<const RfdetrNamedOutputRole>,
                                  std::optional<RfdetrOutputContract>, const std::filesystem::path&,
                                  bool, std::optional<DeploymentArtifactFact>);
  friend AdmittedGraph open_source_graph(const std::filesystem::path&,
                                         std::span<const RfdetrNamedOutputRole>,
                                         std::optional<RfdetrOutputContract>,
                                         std::optional<DeploymentArtifactFact>,
                                         const DeploymentBuild*, bool, const std::filesystem::path&,
                                         bool);
  friend ModelInfo verify_prepared_graph(const AdmittedGraph&, const mmltk_onnx::ModelProto&);
  /// Restricts construction to graph admission and verification helpers.
  AdmittedGraph() = default;
  /// Output role overrides supplied by the artifact descriptor.
  std::vector<RfdetrNamedOutputRole> descriptor_roles_;
  /// Optional descriptor contract retained for checking transformed outputs.
  std::optional<RfdetrOutputContract> descriptor_contract_;
  /// Original ONNX payload retained after source admission.
  mmltk_onnx::ModelProto source_;
  /// Validated input geometry and deployment selection.
  AdmittedDeploymentInput input_{};
  /// Effective metadata incorporating graph and descriptor information.
  ModelInfo model_info_;
  /// Evidence covering the graph and its external payloads.
  SourceFiles source_files_;
};

/// Revalidates embedded roles, class layout, output contract and effective model bindings before
/// returning prepared metadata.
ModelInfo verify_prepared_graph(const AdmittedGraph& source, const mmltk_onnx::ModelProto& model);

/// Owns a serialized preparation, its verification snapshot and executable metadata.
struct StagedGraph {
  /// Open descriptor keeping the prepared graph accessible.
  common::io::FileHandle file;
  /// Identity recorded for later verification of the staged payload.
  common::io::FileSnapshot snapshot;
  /// Inspected model information corresponding to the staged bytes.
  ModelInfo model;
};

/// Forms a parser-accessible path to a descriptor that must remain open.
std::filesystem::path onnx_parser_path(const common::io::FileHandle&);
/// Writes a verified payload to an exclusive fresh path or storage owned only by the returned
/// descriptor.
StagedGraph stage_prepared_graph(const AdmittedGraph& source, const mmltk_onnx::ModelProto& model,
                                 const std::optional<std::filesystem::path>& fresh_path = {});
/// Admits source and descriptor evidence, optionally materializing external data and resolving a
/// build request.
AdmittedGraph open_source_graph(const std::filesystem::path&,
                                std::span<const RfdetrNamedOutputRole>,
                                std::optional<RfdetrOutputContract>,
                                std::optional<DeploymentArtifactFact>,
                                const DeploymentBuild* = nullptr, bool as_supplied = false,
                                const std::filesystem::path& split = {}, bool materialize = true);
/// Opens a deployment graph with the specified recipe, role overrides, split and as-supplied
/// policy.
AdmittedGraph open_graph(const std::filesystem::path& path, const DeploymentBuild& request,
                         std::span<const RfdetrNamedOutputRole> roles = {},
                         std::optional<RfdetrOutputContract> contract = {},
                         const std::filesystem::path& selected_training_split = {},
                         bool as_supplied = false,
                         std::optional<DeploymentArtifactFact> external = {});
}  // namespace mmltk::backend::models::rfdetr::precision

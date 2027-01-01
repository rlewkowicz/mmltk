#pragma once
#include "progress_observer.h"
#include "backend/data/compiler/compile_output_options.h"
#include "backend/data/compile_trace_selection.h"
#include "backend/data/benchmark/benchmark_dataset_options.h"
#include <array>
#include <cstdint>
#include <filesystem>
#include <expected>
#include <functional>
#include <stop_token>
#include <stdexcept>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include "common/concurrency/event_cancellation.h"
#include "common/types/cancellation_observation.h"
#include "controller/contracts/artifact.h"
#include "backend/data/catalog/class_catalog.h"
#include "backend/models/rfdetr/contract/model_topology.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "common/io/file_digest.h"
#include "backend/imaging/resample/image_resize.h"
#include "controller/contracts/settings/gui_settings_states.h"
#include "controller/contracts/model/model.h"

namespace mmltk::backend::data {
class CompiledPublicationDirectory;
struct BenchmarkCompileProgress;
struct CompileProgress;
}  // namespace mmltk::backend::data

/// Controller services for artifact preparation, persistence and process-backed workflows.
namespace mmltk::controller::services {
/// Project directory compilation phases, item counts and rates into application progress.
[[nodiscard]] mmltk::controller::contracts::ArtifactProgress project_artifact_progress(
    const mmltk::backend::data::CompileProgress& value);
/// Include active benchmark source, projected bytes, quarantine counts and estimated rates.
[[nodiscard]] mmltk::controller::contracts::ArtifactProgress project_artifact_progress(
    const mmltk::backend::data::BenchmarkCompileProgress& value);
/// Distinguishes artifact cancellation handles from other service operations.
struct ArtifactCancellationTag;
/// Mints the signal and token used to interrupt artifact work.
using ArtifactCancellationSource =
    mmltk::common::concurrency::EventCancellationSource<ArtifactCancellationTag, true>;
/// Observe cancellation during execution or include its descriptor in blocking waits.
using ArtifactCancellationToken =
    mmltk::common::concurrency::EventCancellationToken<ArtifactCancellationTag>;
/// Selects the source of training data to compile.
enum class ArtifactCompileKind : std::uint8_t {
  /// Compile files under the selected dataset root.
  Directory,
  /// Prepare the requested benchmark sources.
  Benchmark,
};

/// Inputs and storage policy checked before compiling and publishing a dataset.
struct ArtifactCompileRequest final {
  /// Selects directory loading or benchmark preparation.
  ArtifactCompileKind kind = ArtifactCompileKind::Directory;
  /// Input dataset root required for directory compilation.
  std::filesystem::path source;
  /// Final destination receiving the inspected publication.
  std::filesystem::path output;
  /// RF-DETR preset used for compatibility checks.
  std::string preset;
  /// Requested positive side length in pixels for square RGB images.
  std::uint32_t resolution = 0U;
  /// Permit publication over an existing destination.
  bool overwrite = false;
  /// Benchmark datasets selected when the benchmark route is active.
  mmltk::backend::data::BenchmarkDatasetSelection benchmark_selection{};
  /// Enable perceptual filtering when reducing image size.
  bool perceptual_downscale = mmltk::backend::imaging::resample::kDefaultPerceptualDownscale;
  /// Geometry policy used to fit the target canvas.
  mmltk::backend::imaging::resample::ImageResizeMode resize_mode =
      mmltk::backend::imaging::resample::kDefaultResizeMode;
  /// RGB resampling algorithm used during compilation.
  mmltk::backend::imaging::resample::RgbResizeMethod resize_method =
      mmltk::backend::imaging::resample::kDefaultResizeMethod;
  /// Compiled format, storage backend and destination configuration.
  mmltk::backend::data::CompileOutputOptions layout{};
  /// Check input bounds, geometry, resize choices, layout and applicable benchmark selection.
  [[nodiscard]] bool valid() const noexcept;
};

/// Reason a settings snapshot could not become an executable compile request.
struct ArtifactCompileMaterializationError final {
  /// Bounded diagnosis for the invalid settings or tensor destination.
  std::string detail;
};

/// Resolve GUI training settings and host or raw destinations into a request or bounded refusal.
[[nodiscard]] std::expected<ArtifactCompileRequest, ArtifactCompileMaterializationError>
materialize_artifact_compile(
    const mmltk::controller::contracts::GuiSettingsState& settings) noexcept;
/// Borrow progress callbacks only for the synchronous duration of compilation.
using ArtifactProgressObserver = ProgressObserver<contracts::ArtifactProgress, false>;

/// Optional benchmark trace receiver with selection applied before delivery.
struct ArtifactBenchmarkTraceObserver final {
  /// Caller-owned state valid throughout the compilation.
  const void* context = nullptr;
  /// Nonthrowing callback borrowing the event and fields during delivery.
  void (*report)(const void*, std::string_view, std::string_view) noexcept = nullptr;
  /// Determines which named compile events reach the receiver.
  mmltk::backend::data::CompileTraceSelection selection{};

  /// Forward selected or unnamed events when a receiver exists.
  void operator()(const std::string_view event, const std::string_view fields) const noexcept {
    if (report != nullptr && (event.empty() || selection.accepts(event)))
      report(context, event, fields);
  }
};

/// Optional diagnostic channels attached to a single compilation.
struct ArtifactDiagnosticObserver final {
  /// Borrowed receiver for benchmark traces and compilation diagnostics.
  ArtifactBenchmarkTraceObserver benchmark{};
};

/// Provide borrowed physical compilation operations while the store controls dispatch, conversion,
/// inspection and publication.
class ArtifactCompilerOperations {
public:
  /// Allow backend destruction through the operations interface.
  virtual ~ArtifactCompilerOperations() = default;

private:
  friend class ArtifactStore;
  /// Write directory inputs into staging and optionally return the produced file identity.
  virtual std::optional<common::io::FileSnapshot> compile_directory(
      const ArtifactCompileRequest&, backend::data::CompiledPublicationDirectory&,
      mmltk::common::concurrency::CancellationObservation, ArtifactProgressObserver) const = 0;
  /// Prepare selected benchmarks in staging with borrowed progress and trace receivers.
  virtual std::optional<common::io::FileSnapshot> compile_benchmark(
      const ArtifactCompileRequest&, backend::data::CompiledPublicationDirectory&,
      mmltk::common::concurrency::CancellationObservation, ArtifactProgressObserver,
      ArtifactBenchmarkTraceObserver) const = 0;
};

/// Terminal compilation state distinguishing publication, cancellation and rejection.
struct ArtifactCompileResult final {
  /// Published dataset directory, empty if publication did not succeed.
  std::filesystem::path output;
  /// Cancellation prevented completion before successful publication.
  bool cancelled = false;
  /// Compatibility evidence with final split paths or a bounded rejection reason.
  mmltk::controller::contracts::ArtifactInspection inspection{};
};
/// Catalog checksum algorithm required before accepting downloaded weights.
enum class ArtifactWeightDigest : std::uint8_t {
  /// Verify detector assets against the catalog’s 32-digit digest.
  Md5,
  /// Verify encoder assets against a 64-digit digest and exact size.
  Sha256
};

/// Catalog facts required to locate, validate and cache a single model asset.
struct ArtifactWeightAsset final {
  /// Single filename beneath the resolved cache directory.
  std::string filename;
  /// Bounded HTTPS download location without whitespace.
  std::string url;
  /// Algorithm selecting the expected checksum representation.
  ArtifactWeightDigest digest_kind = ArtifactWeightDigest::Md5;
  /// Expected hexadecimal checksum compared with the staged file.
  std::string digest;
  /// Expected encoder byte count, zero for detector assets.
  std::uint64_t file_bytes = 0U;
  /// Immutable source directory below the encoder cache root.
  std::string cache_identity{};
  /// Backbone identity for base weights, absent for detector presets.
  std::optional<mmltk::backend::models::rfdetr::BackboneKind> encoder{};
};

/// Borrow a progress receiver for cache inspection, verification and transfer.
using ArtifactWeightProgressObserver = ProgressObserver<contracts::ModelProgress>;

/// Supply catalogs and transfers through a borrowed backend while the store controls cache
/// placement and integrity.
class ArtifactWeightOperations {
public:
  /// Permit polymorphic cleanup of acquisition backends.
  virtual ~ArtifactWeightOperations() = default;
  /// Return detector metadata for a known preset or empty.
  [[nodiscard]] virtual std::optional<ArtifactWeightAsset> find(std::string_view preset) const = 0;
  /// Return immutable base weights for a known encoder or empty.
  [[nodiscard]] virtual std::optional<ArtifactWeightAsset> find(
      mmltk::backend::models::rfdetr::BackboneKind encoder) const = 0;
  /// Transfer to the supplied path with cancellation and borrowed progress reporting.
  virtual void download(std::string_view url, const std::filesystem::path& output,
                        const ArtifactCancellationToken& cancellation,
                        ArtifactWeightProgressObserver) const = 0;
};

/// Distinguishes interrupted weight or engine preparation from ordinary I/O errors.
class ArtifactPreparationCancelled final : public std::runtime_error {
public:
  /// Preserve the cancellation reason for exception consumers.
  using std::runtime_error::runtime_error;
};

/// Verified engine file and any associated class descriptor.
struct PreparedEngine final {
  /// Cache location of the published inference artifact.
  std::filesystem::path path;
  /// Model file snapshot and computed digests.
  common::io::FileDigests file;
  /// Bounded descriptor contents with their own verified identity when present.
  std::optional<common::io::DigestedFileContents> companion{};
};

/// Owns filesystem inspection, dataset publication and verified model acquisition policy.
class ArtifactStore final {
public:
  /// Use the repository’s standard weights cache and production operations.
  ArtifactStore();
  /// Use a custom weights root with built-in acquisition and compilation.
  explicit ArtifactStore(std::filesystem::path cache_root);
  /// Borrow acquisition operations for the store lifetime and use the production compiler.
  ArtifactStore(std::filesystem::path cache_root, const ArtifactWeightOperations& operations);
  /// Borrow both operation providers for the lifetime of the store.
  ArtifactStore(std::filesystem::path cache_root, const ArtifactWeightOperations&,
                const ArtifactCompilerOperations&);
  /// Reject a temporary compiler whose lifetime would end after construction.
  ArtifactStore(std::filesystem::path, const ArtifactWeightOperations&,
                ArtifactCompilerOperations&&) = delete;
  /// Check square RGB splits against the preset and matching class catalogs, accepting any side
  /// length for zero resolution and reporting cancellation as incompatibility.
  [[nodiscard]] mmltk::controller::contracts::ArtifactInspection inspect(
      const std::array<std::filesystem::path, mmltk::controller::contracts::kArtifactSplitCapacity>&
          paths,
      std::string_view preset, std::uint32_t resolution,
      const ArtifactCancellationToken& cancellation) const;
  /// Compile and inspect privately with observers borrowed until return, treating completed atomic
  /// publication as success even if cancellation follows.
  [[nodiscard]] ArtifactCompileResult compile(const ArtifactCompileRequest& request,
                                              const ArtifactCancellationToken& cancellation,
                                              ArtifactProgressObserver progress = {},
                                              ArtifactDiagnosticObserver diagnostics = {}) const;
  /// Reuse a verified ONNX or TensorRT bundle or publish a privately built model and descriptor
  /// together, throwing on cancellation.
  [[nodiscard]] PreparedEngine prepared_engine(
      std::string_view configuration, backend::models::rfdetr::InferenceArtifactKind,
      std::stop_token, std::function_ref<void(const std::filesystem::path&)> build,
      std::function_ref<void()> verify_source = [] {}) const;
  /// Resolve verified detector weights for a preset using an internal cancellation pair.
  [[nodiscard]] std::filesystem::path canonical_weight_path(std::string_view preset) const;
  /// Resolve or download detector weights with progress reporting, throwing on invalid metadata,
  /// transfer failure, checksum mismatch or cancellation.
  [[nodiscard]] std::filesystem::path canonical_weight_path(
      std::string_view preset, const ArtifactCancellationToken& cancellation,
      ArtifactWeightProgressObserver progress = {}) const;
  /// Resolve the exact encoder and verify its size and digest before returning its cached path.
  [[nodiscard]] std::filesystem::path canonical_encoder_weight_path(
      mmltk::backend::models::rfdetr::BackboneKind encoder,
      const ArtifactCancellationToken& cancellation,
      ArtifactWeightProgressObserver progress = {}) const;

private:
  /// Serialize same-path acquisition, repair damaged entries and atomically publish verified
  /// downloads.
  [[nodiscard]] std::filesystem::path acquire_weight(const ArtifactWeightAsset&,
                                                     const ArtifactCancellationToken&,
                                                     ArtifactWeightProgressObserver) const;
  /// Directory containing detector weights and source-specific encoder subdirectories.
  std::filesystem::path cache_root_;
  /// Borrowed provider of catalog facts and physical downloads.
  const ArtifactWeightOperations* weight_operations_ = nullptr;
  /// Borrowed implementation servicing the selected compilation route.
  const ArtifactCompilerOperations* compiler_operations_;
};
}  // namespace mmltk::controller::services

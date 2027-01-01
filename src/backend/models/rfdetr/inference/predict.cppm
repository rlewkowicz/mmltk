module;
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <functional>
#include <stop_token>
#include <span>
#include "backend/ml/runtime/analysis_storage.h"
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "backend/ml/runtime/backend_factory.h"
#include "backend/ml/runtime/tensorrt_runtime.h"
#include "backend/models/rfdetr/contract/artifacts.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "backend/models/rfdetr/core/evaluation.h"
#include "prediction_delivery.h"
#include "backend/data/compiled/compiled_dataset.h"
/// Exports prediction sessions, streaming JSON output and standalone prediction entry points.
export module mmltk.backend.models.rfdetr.inference.prediction;
export import mmltk.backend.models.rfdetr.inference.runtime_backend;

export namespace mmltk::backend::models::rfdetr {
/// Streams records to a temporary JSON document and installs the completed output.
class PredictionJsonWriter final {
public:
  /// Copies the prediction settings and rejects a missing JSON output path.
  explicit PredictionJsonWriter(const PredictRequest&);
  /// Cleans up an unfinished document on scope exit.
  ~PredictionJsonWriter();
  /// Prevents sharing one output stream between independent writers.
  PredictionJsonWriter(const PredictionJsonWriter&) = delete;
  /// Forbids replacing a pending publication by copying another writer.
  PredictionJsonWriter& operator=(const PredictionJsonWriter&) = delete;
  /// Writes the resolved run header to a sibling temporary file and rejects repeated starts.
  void Begin(const PredictionRunResult&);
  /// Appends a catalog-aware image record only after the document starts and before publication.
  void Append(const PredictionRecord&);
  /// Closes an open document and renames it into place, propagating close or rename failures.
  void Complete();

private:
  struct State;
  /// Exclusive owner of staging, stream and publication state.
  std::unique_ptr<State> state_;
};

/// Reuses compatible prediction lanes and preserves unsafe resource status through cleanup.
class PredictionSession final {
public:
  /// Initializes shared state for source and execution ownership.
  PredictionSession();
  /// Attempts to close active prediction resources before releasing session ownership.
  ~PredictionSession();
  /// Prevents copying a live lane pool and source authority.
  PredictionSession(const PredictionSession&) = delete;
  /// Forbids replacing an active session through copy assignment.
  PredictionSession& operator=(const PredictionSession&) = delete;
  /// Resolves the artifact and runs on a valid borrowed command stream, returning cancellation
  /// status with any completed work.
  PredictionRunResult Run(const PredictRequest& request,
                          mmltk::backend::ml::runtime::BorrowedCommandStream command_stream,
                          const PredictionDelivery& delivery = {});
  /// Requires a JSON destination, forwards callbacks and publishes only if cancellation has not
  /// been observed at the final stop check.
  [[nodiscard]] PredictionRunResult RunAndWrite(
      const PredictRequest& request,
      mmltk::backend::ml::runtime::BorrowedCommandStream command_stream,
      const PredictionDelivery& delivery = {});
  /// Runs an admitted artifact on a valid borrowed stream, requiring a matching path for any shared
  /// compiled dataset and a positive loader prefetch depth.
  PredictionRunResult RunResolved(
      const PredictRequest& request, const ResolvedInferenceArtifact& artifact,
      mmltk::backend::ml::runtime::BorrowedCommandStream command_stream,
      const PredictionDelivery& delivery = {},
      std::shared_ptr<const mmltk::backend::data::CompiledDataset> source = {},
      std::size_t prefetch_factor = kDefaultInferencePrefetchFactor);
  /// Reports unsafe resource custody even after close, excluding recoverable preview failures, so
  /// the caller can check before discarding the session. Read this status before replacing or
  /// destroying the session.
  [[nodiscard]] bool HasUnsafeCustody() const noexcept;
  /// Drains the session without throwing and reports any sticky custody or cleanup failure.
  [[nodiscard]] mmltk::backend::ml::runtime::RuntimeStatus Close() noexcept;

private:
  struct State;
  /// Shared session lifetime retained when an unsafe release requires terminal custody.
  std::shared_ptr<State> state_;
};

/// Normalizes prediction options and rejects incompatible source or execution selections.
[[nodiscard]] PredictRequest finalize_predict_request(PredictRequest request);
/// Runs prediction on the current Torch CUDA stream and publishes the required JSON output unless
/// cancelled.
PredictionRunResult run_prediction(const PredictRequest& request);
/// Prints the backend name, number of processed images and throughput in images per second.
void print_prediction_summary(const PredictRequest& request, const PredictionRunResult& result);
}  // namespace mmltk::backend::models::rfdetr

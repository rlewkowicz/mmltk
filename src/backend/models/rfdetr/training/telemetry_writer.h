#pragma once
#include <filesystem>
#include <memory>
#include <string>
#include "backend/models/rfdetr/contract/training_metrics.h"

namespace mmltk::backend::models::rfdetr {
/// Publishes preparation stages before run and optimizer admission without metrics, limiting
/// distributed publication to rank zero.
class TrainingPreparationWriter final {
public:
  /// Creates the preparation output directory and initial document on the reporting rank, disabling
  /// publication on failure.
  explicit TrainingPreparationWriter(const TrainRequest&);
  /// Replaces preparation progress with the requested stage when publication remains enabled.
  void Stage(TrainingPreparationStage);

private:
  /// Atomically writes the bounded stage document and disables later writes after reporting a
  /// failure.
  void Publish() noexcept;
  /// Selects the preparation document and becomes empty on nonreporting ranks or after a
  /// publication failure.
  std::filesystem::path path_;
  /// Holds the current pre-admission stage for bounded serialization.
  TrainingPreparationProgress progress_;
};

/// Queues bounded CPU progress for worker-owned serialization, file I/O and persistence failure
/// reporting.
class TrainingTelemetryWriter final {
public:
  /// Starts a writer for the admitted placement, using the configured resume path when no override
  /// is supplied.
  explicit TrainingTelemetryWriter(TrainingRun, std::filesystem::path resume_path = {});
  /// Offers a terminal error during unwinding if needed and joins the persistence worker.
  ~TrainingTelemetryWriter() noexcept;
  /// Keeps asynchronous queue and worker ownership exclusive to one writer.
  TrainingTelemetryWriter(const TrainingTelemetryWriter&) = delete;
  /// Prevents replacement of a running writer through copy assignment.
  TrainingTelemetryWriter& operator=(const TrainingTelemetryWriter&) = delete;
  /// Borrows the newly assigned attempt identifier for the writer lifetime.
  [[nodiscard]] const std::string& attempt_id() const noexcept;
  /// Borrows the source catalog derived from the reusable training configuration.
  [[nodiscard]] const TrainingSourceCatalog& scheduled_sources() const noexcept;
  /// Offers a live, boundary or epoch record without waiting for queue space or disk. Use a single
  /// producer for the shared fallback error record.
  void Submit(TrainingMetricProgress, TrainingRecordRole,
              EvaluatedWeights = EvaluatedWeights::Ordinary) noexcept;
  /// Offers a terminal progress record and final facts, leaving persistence and result publication
  /// to the worker.
  void Finish(TrainingMetricProgress, TrainingFinalFacts) noexcept;
  /// Offers terminal progress without success facts or a results projection.
  void Fail(TrainingMetricProgress) noexcept;
  /// Closes admission, wakes the worker and waits for queue drainage and termination.
  void Close() noexcept;
  /// Reports whether the joined writer durably published the exact requested selection.
  [[nodiscard]] bool HasCommittedSelection(const TrainingSelection&) const;
  /// Revises only deployment after a committed selection and matching precision, rolling back on
  /// results failure and reporting mirror failures separately.
  void PublishDeployment(const TrainingDeployment&);
  /// Snapshots degraded status, cumulative loss count and any retained persistence diagnostic.
  [[nodiscard]] TrainingPersistence persistence() const;

private:
  struct Impl;
  /// Owns the publication state and background persistence thread until closure.
  std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::models::rfdetr

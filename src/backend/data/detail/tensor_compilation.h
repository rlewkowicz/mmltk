#pragma once
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include "compiled/compiled_block_target.h"
#include "compiled/compiled_migration.h"
#include "storage/compiled_slot_storage.h"
#include "storage/staged_artifact.h"
#include "storage/storage_reservation.h"
#include "common/types/cancellation_observation.h"

namespace mmltk::backend::data {
namespace tensor {
struct Selection;
}

namespace detail {
class PublicationLock;
class CompileExecution;
class FileWorkQueue;
struct CompilePixelObservation;

/// Borrow a closed producer and its live pixel sources, taking the seal from the staged artifact
/// itself.
struct SealedTensorSplit final {
  /// Identify the partition supplied by this compiler journal.
  std::string split;
  /// Keep the sealed annotation output available for stable reads.
  const StagedArtifact& artifact;
  /// Borrow one retained pixel source per journal slot.
  const TensorPixelSources& pixels;
};

/// Supply scheduling, file operations and optional observations for tensor conversion.
struct TensorWorkers final {
  /// Borrow the execution that admits pixel work and its workspace.
  CompileExecution& execution;
  /// Borrow the queue responsible for physical storage work.
  FileWorkQueue& files;
  /// Report a row's pixel work together with its selected destination.
  std::function<void(std::uint32_t, const tensor::Selection&, const CompilePixelObservation&)>
      observe{};
  /// Report the start or completion of a numbered pixel task.
  std::function<void(std::uint32_t, bool)> task{};
  /// Notify the caller when a row has completed processing.
  std::function<void()> completed{};
  /// Deliver separate copy and verification progress for the publication.
  MigrationProgress progress{};
};

/// Keep the output transaction and worker services available while sealing a generation.
struct TensorCompilation final {
  /// Borrow the lock protecting the final directory and coordinator.
  PublicationLock& output;
  /// Use the storage members already admitted for this compilation.
  tensor::Destinations& destinations;
  /// Charge the generation against the caller's storage reservation pool.
  StorageReservationPool& storage;
  /// Reuse the caller's scheduler and file work queue.
  TensorWorkers& workers;
  /// Run the final owner check before publishing the coordinator.
  std::function_ref<void()> before_commit;
  /// Admit companion metadata from the planned publication before materializing storage.
  std::function_ref<void(const TensorPublication&)> admit_companion;
};

/// Convert the sealed splits into a verified tensor generation using supplied publication services
/// and cancellation.
[[nodiscard]] TensorPublication compile_tensor(std::span<const SealedTensorSplit>,
                                               const TensorCompilation&,
                                               common::concurrency::CancellationObservation);
}  // namespace detail
}  // namespace mmltk::backend::data

#pragma once
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include "src/backend/data/compiled/compiled_block_target.h"
#include "src/backend/data/compiled/compiled_migration.h"
#include "src/backend/data/detail/compiled_slot_storage.h"
#include "src/backend/data/detail/staged_artifact.h"
#include "src/backend/data/detail/storage_reservation.h"
#include "src/common/types/cancellation_observation.h"
namespace mmltk::backend::data {
namespace tensor {
struct Selection;
}
namespace detail {
class PublicationLock;
class CompileExecution;
class FileWorkQueue;
struct CompilePixelObservation;
// Borrow the closed producer and its still-live pixel sources as one input.
// The writer obtains the seal from that artifact, never from a reopened name.
struct SealedTensorSplit final {
 std::string split;
 const StagedArtifact& artifact;
 const TensorPixelSources& pixels;
};
struct TensorWorkers final {
 CompileExecution& execution;
 FileWorkQueue& files;
 std::function<void(std::uint32_t, const tensor::Selection&, const CompilePixelObservation&)> observe{};
 std::function<void(std::uint32_t, bool)> task{};
 std::function<void()> completed{};
 MigrationProgress progress{};
};
struct TensorCompilation final {
 PublicationLock& output;
 tensor::Destinations& destinations;
 StorageReservationPool& storage;
 TensorWorkers& workers;
 std::function_ref<void()> before_commit;
 std::function_ref<void(const TensorPublication&)> admit_companion;
};
[[nodiscard]] TensorPublication compile_tensor(std::span<const SealedTensorSplit>, const TensorCompilation&, common::concurrency::CancellationObservation);
}  // namespace detail
}  // namespace mmltk::backend::data

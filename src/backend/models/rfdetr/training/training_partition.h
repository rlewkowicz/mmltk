#pragma once
#include <filesystem>
#include <vector>
#include <string>
#include <optional>
#include "backend/models/rfdetr/contract/execution_plan.h"
#include "backend/models/rfdetr/contract/training_artifacts.h"
#include "common/io/scoped_fd.h"
#include "common/system/numa_topology.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"

namespace mmltk::backend::models::rfdetr {
/// Channel count used to constrain the distributed rank's NCCL publication profile.
inline constexpr unsigned kTrainingPublicationChannels = 2;
/// Reads a retained worker failure from the private result socket without blocking, returning empty
/// when unavailable and rejecting malformed packets.
[[nodiscard]] std::optional<TrainingFailure> receive_training_failure(int descriptor);
/// Best-effort relay of a worker's original failure over the private result descriptor.
void relay_training_failure(int descriptor, const TrainingFailure&) noexcept;
/// Builds an isolated rank environment with transport-specific NCCL settings while leaving the
/// parent process unchanged.
[[nodiscard]] std::vector<std::string> training_rank_environment(TrainingTransport);
/// Rejects a rank environment that disagrees with required transport settings or leaks distributed
/// mode into ordinary training.
void require_training_rank_environment(TrainingTransport);
/// Allocates one scoped endpoint per rank for local card exchange, leaving descriptors empty when
/// exchange is disabled.
[[nodiscard]] std::vector<common::io::ScopedFd> training_worker_channels(const TrainRequest&);
/// Rejects unknown CPU topology and physical cores shared by paired ranks, including sibling
/// hardware threads.
void validate_training_cores(const std::vector<TrainingWorker>&,
                             const common::system::NumaTopology&);
/// Resolves launch transport, GPU identities and physical CPU affinity or verifies the entire saved
/// worker plan before execution.
void bind_training_workers(TrainRequest&);
/// Validates a bound multiworker launch and returns the selected worker's request with the required
/// rendezvous path.
[[nodiscard]] TrainRequest training_rank_request(const TrainRequest& launch, int rank,
                                                 const std::filesystem::path& store);
/// Installs one worker's device, NUMA placement, affinity and budget, updating rank fields for
/// distributed workers.
void apply_training_partition(TrainRequest&, const TrainingWorker&);
/// Derives deterministic device and rank assignments or returns the validated saved plan, leaving
/// process creation and serialization to launchers.
[[nodiscard]] std::vector<TrainingWorker> select_distributed_training_partitions(
    const TrainRequest& request);
}  // namespace mmltk::backend::models::rfdetr

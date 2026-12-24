#pragma once
#include <filesystem>
#include <vector>
#include <string>
#include <optional>
#include "src/backend/models/rfdetr/contract/execution_plan.h"
#include "src/backend/models/rfdetr/contract/training_artifacts.h"
#include "src/common/io/scoped_fd.h"
#include "src/common/system/numa_topology.h"
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
namespace mmltk::backend::models::rfdetr {
inline constexpr unsigned kTrainingPublicationChannels = 2;
// A private authenticated result socket carries the retained native failure
// from the worker even if another rank is reaped first.
[[nodiscard]] std::optional<TrainingFailure> receive_training_failure(int descriptor);
void relay_training_failure(int descriptor, const TrainingFailure&) noexcept;
// Only the rank exec receives this bounded NCCL profile. The parent keeps its
// existing environment, including any unrelated CUDA consumers.
[[nodiscard]] std::vector<std::string> training_rank_environment(TrainingTransport);
[[nodiscard]] std::vector<common::io::ScopedFd> training_worker_channels(const TrainRequest&);
// Bind the resolved launch once before exec, or verify the complete saved plan.
void validate_training_cores(const std::vector<TrainingWorker>&, const common::system::NumaTopology&);
void bind_training_workers(TrainRequest&);
[[nodiscard]] TrainRequest training_rank_request(const TrainRequest& launch, int rank, const std::filesystem::path& store);
void apply_training_partition(TrainRequest&, const TrainingWorker&);
// Training owns deterministic device/rank selection; CLI and service owners
// retain command-line projection, process creation, and request serialization.
[[nodiscard]] std::vector<TrainingWorker> select_distributed_training_partitions(const TrainRequest& request);
}  // namespace mmltk::backend::models::rfdetr

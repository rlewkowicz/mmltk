#pragma once
#include "src/frameworks/reflection/reflected_declarations.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>
#include <string>
#include <string_view>
#include <span>
#include "src/backend/models/rfdetr/contract/train_recipe.h"
namespace mmltk::backend::models::rfdetr {
inline constexpr std::size_t kMaximumTrainingModels = 16;
inline constexpr std::size_t kMaximumTrainingDevices = 16U;
inline constexpr std::size_t kMaximumTrainRequestJsonBytes = 64U * 1024U;
enum class TrainLaneMode : std::uint8_t { SharedGradients, Independent, PeriodicAveraging };
enum class TrainBalancing : std::uint8_t { Off, Stratified, RareRepeatsStratified };
enum class TrainMergeCadence : std::uint8_t { Epoch, Rounds };
enum class TrainFinalPolicy : std::uint8_t { Off, Uniform, Explicit, ValidationGreedy };
struct TrainModelSettings final {
 MMLTK_MINIMUM(std::uint64_t, 1) std::uint64_t model_id = 1;
 std::uint64_t seed = 42;
 TrainRecipeSettings recipe;
 MMLTK_MINIMUM(double, 0.0) MMLTK_FINITE double coefficient = 1;
 bool operator==(const TrainModelSettings&) const = default;
};
struct TrainLaneConfiguration final {
 TrainLaneMode mode = TrainLaneMode::SharedGradients;
 MMLTK_MAX_ITEMS(kMaximumTrainingModels) std::vector<TrainModelSettings> models;
 MMLTK_MINIMUM(std::uint64_t, 1) std::uint64_t next_model_id = 1;
 TrainMergeCadence merge_cadence = TrainMergeCadence::Epoch;
 MMLTK_MINIMUM(std::uint64_t, 1) std::uint64_t merge_rounds = 1;
 std::optional<TrainFinalPolicy> final_policy;
 bool operator==(const TrainLaneConfiguration&) const = default;
};
struct TrainDataPolicy final {
 TrainBalancing balancing = TrainBalancing::Off;
 MMLTK_MINIMUM(double, 0.0) MMLTK_MAXIMUM(double, 1.0) MMLTK_FINITE double rare_threshold = .001;
 MMLTK_MINIMUM(double, 1.0) MMLTK_MAXIMUM(double, 64.0) MMLTK_FINITE double maximum_repeat_factor = 10;
 MMLTK_MINIMUM(double, 1.0) MMLTK_MAXIMUM(double, 16.0) MMLTK_FINITE double maximum_draw_multiplier = 4;
 bool operator==(const TrainDataPolicy&) const = default;
};
enum class ExecutionLimitation : std::uint8_t { None, ExperimentalIndependentModels, ExperimentalPeriodicAveraging, SourceCapacity, BackendCapacity };
struct ExecutionFacts final {
 std::uint64_t settings_revision = 0;
 std::uint64_t operation_generation = 0;
 std::uint64_t logical_models = 1;
 std::uint64_t microbatches_per_attempt = 1;
 std::uint64_t effective_batch_per_model = 1;
 std::uint64_t aggregate_round_images = 1;
 std::uint64_t configured_capacity = 1;
 std::uint64_t admitted_capacity = 0;
 ExecutionLimitation limitation = ExecutionLimitation::None;
 bool operator==(const ExecutionFacts&) const = default;
};
enum class TrainingNormalization : std::uint8_t { Global, AlternateCardGlobal };
MMLTK_REFLECT_ENUM(TrainingNormalization)
[[nodiscard]] constexpr std::string_view cli_enum_spelling(TrainingNormalization mode) noexcept {
 switch (mode) {
  case TrainingNormalization::Global: return "global";
  case TrainingNormalization::AlternateCardGlobal: return "alternate-card-global";
 }
 return {};
}
enum class TrainingTransport : std::uint8_t { CudaStore, VulkanTransfer, NativeMultiRank, Ordinary };
MMLTK_REFLECT_ENUM(TrainingTransport)
inline constexpr int kPublicationCards = 2;
inline constexpr int kWorkersPerCard = 2;
[[nodiscard]] constexpr TrainingTransport training_transport(TrainingTransport selected, std::size_t cards, bool paired) noexcept {
 if (cards != kPublicationCards) return TrainingTransport::Ordinary;
 if (paired && selected == TrainingTransport::Ordinary) return TrainingTransport::CudaStore;
 if (!paired && selected == TrainingTransport::NativeMultiRank) return TrainingTransport::Ordinary;
 return selected;
}
// A complete launch is persisted with the session. A rank-local request
// selects its own entry without losing the other workers' physical identity.
struct TrainingWorker final {
 int rank{};
 int world_size{1};
 int device_id{};
 int worker_budget{};
 int numa_node{-1};
 int local_rank{};
 MMLTK_MAX_BYTES(64U) std::string gpu_uuid;
 MMLTK_MAX_NAME_BYTES std::string cpu_affinity;
 bool operator==(const TrainingWorker&) const = default;
};
MMLTK_REFLECT_FIELDS(TrainingWorker)
struct TrainingBatchGrant {
 MMLTK_MAX_ITEMS(kMaximumTrainingDevices) std::vector<std::uint64_t> card_peak_bytes;
 MMLTK_MAX_ITEMS(kMaximumTrainingDevices) std::vector<std::uint64_t> card_baseline_bytes;
 // Runtime worker limits bound training, validation and test lanes and
 // matching slots. A final test adds an owner beside warmed validation.
 MMLTK_MAX_ITEMS(kMaximumTrainingDevices) std::vector<int> rank_workers;
 MMLTK_MAX_BYTES(64) std::string test_identity;
 bool operator==(const TrainingBatchGrant&) const = default;
};
MMLTK_REFLECT_FIELDS(TrainingBatchGrant)
[[nodiscard]] constexpr bool training_local_exchange(TrainingTransport transport, bool paired) noexcept { return paired && transport != TrainingTransport::NativeMultiRank; }
struct TrainRequest;
[[nodiscard]] std::span<const int> training_devices(const TrainRequest&) noexcept;
// Card indices follow the selected order, independently of CUDA ordinals.
// These coordinates are derived at admission and are never serialized.
class TrainingWorkerRole final {
public:
 struct Communicator final {
  int rank, size;
  bool operator==(const Communicator&) const = default;
 };
 TrainingWorkerRole(const TrainRequest&, int rank);
 [[nodiscard]] int world_size() const noexcept { return world_; }
 [[nodiscard]] int card_count() const noexcept { return world_ / per_card_; }
 [[nodiscard]] int card() const noexcept { return rank_ / per_card_; }
 [[nodiscard]] int local_rank() const noexcept { return rank_ % per_card_; }
 [[nodiscard]] int first_rank() const noexcept { return rank_ - local_rank(); }
 [[nodiscard]] bool same_card(int peer) const noexcept { return peer >= first_rank() && peer < first_rank() + per_card_; }
 [[nodiscard]] bool paired() const noexcept { return per_card_ > 1; }
 [[nodiscard]] int worker_budget(int total) const noexcept { return total / world_ + (rank_ < total % world_); }
 [[nodiscard]] TrainingTransport transport() const noexcept { return transport_; }
 [[nodiscard]] bool local_exchange() const noexcept { return training_local_exchange(transport_, paired()); }
 [[nodiscard]] std::optional<Communicator> communicator() const noexcept;

private:
 int rank_, world_, per_card_;
 TrainingTransport transport_;
};
struct ValidateRequest;
struct PredictRequest;
struct TrainingBatchDistribution final {
 std::uint64_t ranks = 1;
 std::uint64_t minimum_rank_batch = 1;
 std::uint64_t maximum_rank_batch = 1;
 bool operator==(const TrainingBatchDistribution&) const = default;
};
MMLTK_REFLECT_FIELDS(TrainingBatchDistribution)
// Physical scheduling never changes the logical lane or accumulation count.
[[nodiscard]] bool requires_training_grant(const TrainRequest&);
[[nodiscard]] int training_execution_lanes(const TrainRequest&);
struct TrainingRankSlice final {
 std::uint64_t begin = 0;
 std::uint64_t count = 0;
};
// One physical assignment of the global microbatch. No request or schedule
// storage is borrowed, even when calibration reuses a candidate request.
class TrainingBatchPartition final {
public:
 explicit TrainingBatchPartition(const TrainRequest&);
 [[nodiscard]] TrainingWorkerRole role() const noexcept { return role_; }
 [[nodiscard]] std::span<const int> counts() const& noexcept { return std::span(counts_).first(role_.world_size()); }
 [[nodiscard]] std::span<const int> card_totals() const& noexcept { return std::span(card_totals_).first(role_.card_count()); }
 std::span<const int> counts() const&& = delete;
 std::span<const int> card_totals() const&& = delete;
 [[nodiscard]] TrainingRankSlice slice(int rank) const;
 [[nodiscard]] TrainingBatchDistribution distribution() const noexcept { return distribution_; }

private:
 TrainingWorkerRole role_;
 std::array<int, kMaximumTrainingDevices> counts_{}, offsets_{}, card_totals_{};
 TrainingBatchDistribution distribution_;
};
[[nodiscard]] std::uint64_t checked_training_product(std::uint64_t, std::uint64_t);
[[nodiscard]] std::uint64_t training_stochastic_key(std::uint64_t seed, std::uint64_t model, std::uint64_t epoch, std::uint64_t occurrence, std::uint64_t purpose = 0) noexcept;
void resize_training_models(TrainLaneConfiguration&, std::size_t count, const TrainRecipeSettings&, std::uint64_t session_seed);
void validate_training_configuration(const TrainRequest&);
[[nodiscard]] inline constexpr TrainFinalPolicy effective_final_policy(const TrainLaneConfiguration& configuration) noexcept {
 return configuration.final_policy.value_or(configuration.mode == TrainLaneMode::Independent ? TrainFinalPolicy::ValidationGreedy : TrainFinalPolicy::Off);
}
[[nodiscard]] ExecutionFacts derive_execution_facts(const TrainRequest&, std::uint64_t revision);
[[nodiscard]] ExecutionFacts derive_training_validation_facts(const TrainRequest&, std::uint64_t revision);
[[nodiscard]] ExecutionFacts derive_execution_facts(const ValidateRequest&, std::uint64_t revision);
[[nodiscard]] ExecutionFacts derive_execution_facts(const PredictRequest&, std::uint64_t revision);
MMLTK_REFLECT_ENUM(TrainLaneMode)
MMLTK_REFLECT_ENUM(TrainBalancing)
MMLTK_REFLECT_ENUM(TrainMergeCadence)
MMLTK_REFLECT_ENUM(TrainFinalPolicy)
MMLTK_REFLECT_ENUM(ExecutionLimitation)
MMLTK_REFLECT_FIELDS(TrainModelSettings)
MMLTK_REFLECT_FIELDS(TrainLaneConfiguration)
MMLTK_REFLECT_FIELDS(TrainDataPolicy)
MMLTK_REFLECT_FIELDS(ExecutionFacts)
}  // namespace mmltk::backend::models::rfdetr

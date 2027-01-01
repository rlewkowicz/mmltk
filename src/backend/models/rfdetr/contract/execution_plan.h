#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>
#include <string>
#include <string_view>
#include <span>
#include "train_recipe.h"

namespace mmltk::backend::models::rfdetr {
/// At most sixteen logical models can participate in a training configuration.
inline constexpr std::size_t kMaximumTrainingModels = 16;
/// Bound physical worker and device assignments to sixteen entries.
inline constexpr std::size_t kMaximumTrainingDevices = 16U;
/// Limit the serialized training request to 64 KiB.
inline constexpr std::size_t kMaximumTrainRequestJsonBytes = 64U * 1024U;
/// Controls how logical training lanes share model state.
enum class TrainLaneMode : std::uint8_t {
  /// Accumulate lane gradients into a single model update.
  SharedGradients,
  /// Train distinct models with their own optimizer recipes.
  Independent,
  /// Train separate models with scheduled parameter averaging.
  PeriodicAveraging
};
/// Chooses how training draws are distributed across strata.
enum class TrainBalancing : std::uint8_t {
  /// Leave sample frequencies unbalanced.
  Off,
  /// Distribute draws by training strata.
  Stratified,
  /// Repeat rare samples before stratifying the draws.
  RareRepeatsStratified
};
/// Specifies the boundary for merging model parameters.
enum class TrainMergeCadence : std::uint8_t {
  /// Average at the epoch boundary.
  Epoch,
  /// Average after the configured number of rounds.
  Rounds
};
/// Selects how final model weights are combined.
enum class TrainFinalPolicy : std::uint8_t {
  /// Leave final model weights unmerged.
  Off,
  /// Give every contributing model equal weight.
  Uniform,
  /// Use the nonnegative coefficients supplied for individual models.
  Explicit,
  /// Select combinations greedily using validation results.
  ValidationGreedy
};

/// Binds one logical training model to an optimizer, seed and merge weight.
struct TrainModelSettings final {
  /// Unique positive identity below the next assignable model ID.
  MMLTK_MINIMUM(std::uint64_t, 1) std::uint64_t model_id = 1;
  /// Per-model random seed retained across changes to other models.
  std::uint64_t seed = 42;
  /// Optimizer and schedule used by this model.
  TrainRecipeSettings recipe;
  /// Nonnegative merge weight, with a finite positive total required for explicit averaging.
  MMLTK_NONNEGATIVE_DOUBLE double coefficient = 1;
  /// Compare model identity, seed, recipe and coefficient.
  bool operator==(const TrainModelSettings&) const = default;
};

/// Configures model membership, training mode and averaging boundaries.
struct TrainLaneConfiguration final {
  /// Gradient-sharing mode used to derive the logical model count.
  TrainLaneMode mode = TrainLaneMode::SharedGradients;
  /// Ordered membership with one entry per lane outside shared-gradient training.
  MMLTK_MAX_ITEMS(kMaximumTrainingModels) std::vector<TrainModelSettings> models;
  /// Next positive identity assigned to an appended model.
  MMLTK_MINIMUM(std::uint64_t, 1) std::uint64_t next_model_id = 1;
  /// Boundary at which periodic averaging runs.
  TrainMergeCadence merge_cadence = TrainMergeCadence::Epoch;
  /// Positive round interval when merging by rounds.
  MMLTK_MINIMUM(std::uint64_t, 1) std::uint64_t merge_rounds = 1;
  /// Optional override of the mode-specific final averaging strategy.
  std::optional<TrainFinalPolicy> final_policy;
  /// Compare lane policy, membership, identity cursor and merge choices.
  bool operator==(const TrainLaneConfiguration&) const = default;
};

/// Constrains the frequency and total size of balanced training samples.
struct TrainDataPolicy final {
  /// Strategy used to schedule dataset draws.
  TrainBalancing balancing = TrainBalancing::Off;
  /// Positive frequency threshold up to one for rare examples.
  MMLTK_UNIT_DOUBLE double rare_threshold = .001;
  /// Upper bound on repetition per example, from one to 64.
  MMLTK_MINIMUM(double, 1.0)
  MMLTK_MAXIMUM(double, 64.0) MMLTK_FINITE double maximum_repeat_factor = 10;
  /// Limit on draws relative to dataset size, from one to 16.
  MMLTK_MINIMUM(double, 1.0)
  MMLTK_MAXIMUM(double, 16.0) MMLTK_FINITE double maximum_draw_multiplier = 4;
  /// Compare balancing method, rarity threshold and sampling caps.
  bool operator==(const TrainDataPolicy&) const = default;
};
/// Explains an experimental mode or reduction in usable execution capacity.
enum class ExecutionLimitation : std::uint8_t {
  /// No execution constraint was reported.
  None,
  /// Independent models use an experimental execution path.
  ExperimentalIndependentModels,
  /// Periodic parameter averaging uses an experimental execution path.
  ExperimentalPeriodicAveraging,
  /// Input availability limits the usable lane count.
  SourceCapacity,
  /// The selected execution backend limits active lanes.
  BackendCapacity
};

/// Reports logical work separately from configured and admitted concurrency.
struct ExecutionFacts final {
  /// Settings generation used to calculate this plan.
  std::uint64_t settings_revision = 0;
  /// Operation generation identifying a runtime admission.
  std::uint64_t operation_generation = 0;
  /// Number of distinct models receiving optimizer updates.
  std::uint64_t logical_models = 1;
  /// Microbatches accumulated for one model update attempt.
  std::uint64_t microbatches_per_attempt = 1;
  /// Images contributing to one logical model update or one full round of inference.
  std::uint64_t effective_batch_per_model = 1;
  /// Total images across lanes, including every accumulation step for training.
  std::uint64_t aggregate_round_images = 1;
  /// Lane count requested before runtime admission.
  std::uint64_t configured_capacity = 1;
  /// Usable lane count, zero before admission.
  std::uint64_t admitted_capacity = 0;
  /// Reason for limited capacity or experimental execution.
  ExecutionLimitation limitation = ExecutionLimitation::None;
  /// Compare revision, work counts, capacity and limitation together.
  bool operator==(const ExecutionFacts&) const = default;
};
/// Selects normalization statistics shared by training workers.
enum class TrainingNormalization : std::uint8_t {
  /// Use a single global statistics bank.
  Global,
  /// Use per-card statistics in even epochs and global statistics in odd epochs with paired local
  /// exchange.
  AlternateCardGlobal
};
MMLTK_REFLECT_ENUM(TrainingNormalization)

/// Return the CLI normalization token or an empty view for an unknown value.
[[nodiscard]] constexpr std::string_view cli_enum_spelling(TrainingNormalization mode) noexcept {
  switch (mode) {
    case TrainingNormalization::Global:
      return "global";
    case TrainingNormalization::AlternateCardGlobal:
      return "alternate-card-global";
  }
  return {};
}
/// Chooses how distributed workers exchange training data.
enum class TrainingTransport : std::uint8_t {
  /// Use CUDA stores for the two-card transfer path.
  CudaStore,
  /// Route inter-card publication through Vulkan transfers.
  VulkanTransfer,
  /// Expose paired ranks directly to the native collective.
  NativeMultiRank,
  /// Use ordinary communication without specialized publication.
  Ordinary
};
MMLTK_REFLECT_ENUM(TrainingTransport)
/// Two physical cards participate in the specialized publication topology.
inline constexpr int kPublicationCards = 2;
/// Assign two local workers to each paired card.
inline constexpr int kWorkersPerCard = 2;

/// Resolve unsupported placements to ordinary transport and default paired two-card jobs to CUDA
/// stores.
[[nodiscard]] constexpr TrainingTransport training_transport(TrainingTransport selected,
                                                             std::size_t cards,
                                                             bool paired) noexcept {
  if (cards != kPublicationCards)
    return TrainingTransport::Ordinary;
  if (paired && selected == TrainingTransport::Ordinary)
    return TrainingTransport::CudaStore;
  if (!paired && selected == TrainingTransport::NativeMultiRank)
    return TrainingTransport::Ordinary;
  return selected;
}

/// Records one worker’s placement in the persisted launch plan.
struct TrainingWorker final {
  /// Identifies this training worker by its zero-based rank across the entire launch.
  int rank{};
  /// Total number of ranks in this launch.
  int world_size{1};
  /// CUDA ordinal assigned to the worker.
  int device_id{};
  /// Share of the host worker budget assigned to this rank.
  int worker_budget{};
  /// Preferred NUMA node, with negative one leaving placement unspecified.
  int numa_node{-1};
  /// Zero-based worker position on this card.
  int local_rank{};
  /// Physical GPU identifier retained across changes to visible ordinals.
  MMLTK_MAX_BYTES(64U) std::string gpu_uuid;
  /// CPU placement specification recorded for this worker.
  MMLTK_MAX_NAME_BYTES std::string cpu_affinity;
  /// Compare rank coordinates, hardware bindings and worker budget.
  bool operator==(const TrainingWorker&) const = default;
};
MMLTK_REFLECT_FIELDS(TrainingWorker)

/// Captures the admitted resource envelope for a calibrated training batch.
struct TrainingBatchGrant {
  /// Peak memory in bytes per selected GPU during admission.
  MMLTK_MAX_ITEMS(kMaximumTrainingDevices) std::vector<std::uint64_t> card_peak_bytes;
  /// Per-card baseline memory in bytes before the measured workload.
  MMLTK_MAX_ITEMS(kMaximumTrainingDevices) std::vector<std::uint64_t> card_baseline_bytes;
  /// Per-rank worker limits for training, validation, final testing and matching slots.
  MMLTK_MAX_ITEMS(kMaximumTrainingDevices) std::vector<int> rank_workers;
  /// Digest identifying the final test data included in admission.
  MMLTK_MAX_BYTES(64) std::string test_identity;
  /// Compare card measurements, worker limits and final test identity.
  bool operator==(const TrainingBatchGrant&) const = default;
};
MMLTK_REFLECT_FIELDS(TrainingBatchGrant)

/// Use intra-card exchange for paired workers outside native multi-rank mode.
[[nodiscard]] constexpr bool training_local_exchange(TrainingTransport transport,
                                                     bool paired) noexcept {
  return paired && transport != TrainingTransport::NativeMultiRank;
}
struct TrainRequest;
/// Borrow worker ordinals, selected devices or the single fallback device from the request.
[[nodiscard]] std::span<const int> training_devices(const TrainRequest&) noexcept;

/// Derives a worker’s physical coordinates and communicator without serializing them.
class TrainingWorkerRole final {
public:
  /// Identifies this participant within its collective.
  struct Communicator final {
    /// Zero-based rank within the participating group.
    int rank;
    /// Total members in this collective.
    int size;
    /// Compare participant rank and group size.
    bool operator==(const Communicator&) const = default;
  };

  /// Validate the rank, card membership and transport, throwing on incompatible placement.
  TrainingWorkerRole(const TrainRequest&, int rank);

  /// Return the total rank count across selected cards.
  [[nodiscard]] int world_size() const noexcept { return world_; }

  /// Count physical cards represented by this worker hierarchy.
  [[nodiscard]] int card_count() const noexcept { return world_ / per_card_; }

  /// Return the card’s position in selection order, independent of CUDA ordinal.
  [[nodiscard]] int card() const noexcept { return rank_ / per_card_; }

  /// Return the zero-based worker index within this card.
  [[nodiscard]] int local_rank() const noexcept { return rank_ % per_card_; }

  /// Identify the lowest global rank assigned to this card.
  [[nodiscard]] int first_rank() const noexcept { return rank_ - local_rank(); }

  /// Check whether a peer lies in this card’s contiguous rank interval.
  [[nodiscard]] bool same_card(int peer) const noexcept {
    return peer >= first_rank() && peer < first_rank() + per_card_;
  }

  /// Report whether each card hosts two workers.
  [[nodiscard]] bool paired() const noexcept { return per_card_ > 1; }

  /// Divide a total evenly, awarding remaining units to lower ranks first.
  [[nodiscard]] int worker_budget(int total) const noexcept {
    return total / world_ + (rank_ < total % world_);
  }

  /// Return the communication mode validated for this hierarchy.
  [[nodiscard]] TrainingTransport transport() const noexcept { return transport_; }

  /// Report whether paired ranks share data before card-level communication.
  [[nodiscard]] bool local_exchange() const noexcept {
    return training_local_exchange(transport_, paired());
  }

  /// Return no group for a sole worker or local follower, otherwise rank or leader coordinates.
  [[nodiscard]] std::optional<Communicator> communicator() const noexcept;

private:
  /// Global rank from which the worker’s placement is derived.
  int rank_;
  /// Complete worker population used when dividing host resources.
  int world_;
  /// Number of contiguous ranks assigned to one physical card.
  int per_card_;
  /// Validated transport governing peer and collective participation.
  TrainingTransport transport_;
};
struct ValidateRequest;
struct PredictRequest;

/// Summarizes the range of image counts assigned across ranks.
struct TrainingBatchDistribution final {
  /// Number of workers sharing the global microbatch.
  std::uint64_t ranks = 1;
  /// Smallest image allocation among these ranks.
  std::uint64_t minimum_rank_batch = 1;
  /// Largest image allocation among these ranks.
  std::uint64_t maximum_rank_batch = 1;
  /// Compare worker count and both batch extrema.
  bool operator==(const TrainingBatchDistribution&) const = default;
};
MMLTK_REFLECT_FIELDS(TrainingBatchDistribution)
/// Require resource admission for explicit worker placement or nondefault batch policy. Physical
/// placement leaves the logical lane and accumulation count unchanged.
[[nodiscard]] bool requires_training_grant(const TrainRequest&);
/// Validate lane and reserve limits, defaulting paired jobs to one physical lane and others to all
/// logical lanes.
[[nodiscard]] int training_execution_lanes(const TrainRequest&);

/// Locates one rank’s contiguous images within the global microbatch.
struct TrainingRankSlice final {
  /// Zero-based offset of the rank’s first assigned image.
  std::uint64_t begin = 0;
  /// Number of images assigned starting at that offset.
  std::uint64_t count = 0;
};

/// Owns the physical division of one global microbatch independently of the request.
class TrainingBatchPartition final {
public:
  /// Validate explicit counts or distribute images under caps, rejecting infeasible totals.
  explicit TrainingBatchPartition(const TrainRequest&);

  /// Return a copy of the requesting worker’s placement.
  [[nodiscard]] TrainingWorkerRole role() const noexcept { return role_; }

  /// Borrow per-rank image counts while this partition remains alive.
  [[nodiscard]] std::span<const int> counts() const& noexcept {
    return std::span(counts_).first(role_.world_size());
  }

  /// Borrow image totals in selected card order for the partition lifetime.
  [[nodiscard]] std::span<const int> card_totals() const& noexcept {
    return std::span(card_totals_).first(role_.card_count());
  }

  /// Prevent a rank-count view from outliving a temporary partition.
  std::span<const int> counts() const&& = delete;
  /// Prevent a card-total view from escaping a temporary partition.
  std::span<const int> card_totals() const&& = delete;
  /// Return an assigned image interval, throwing on an out-of-range rank.
  [[nodiscard]] TrainingRankSlice slice(int rank) const;

  /// Report worker count and minimum and maximum image allocations.
  [[nodiscard]] TrainingBatchDistribution distribution() const noexcept { return distribution_; }

private:
  /// Placement used to aggregate ranks into card totals.
  TrainingWorkerRole role_;
  /// Image allocation at each occupied rank position.
  std::array<int, kMaximumTrainingDevices> counts_{};
  /// Exclusive prefix sums locating each rank’s first image.
  std::array<int, kMaximumTrainingDevices> offsets_{};
  /// Aggregate image allocations indexed by selected card position.
  std::array<int, kMaximumTrainingDevices> card_totals_{};
  /// Cached extrema and worker count for this partition.
  TrainingBatchDistribution distribution_;
};

/// Multiply logical work counts or throw invalid_argument on unsigned overflow.
[[nodiscard]] std::uint64_t checked_training_product(std::uint64_t, std::uint64_t);
/// Derive a reproducible seed from model, epoch, occurrence and purpose.
[[nodiscard]] std::uint64_t training_stochastic_key(std::uint64_t seed, std::uint64_t model,
                                                    std::uint64_t epoch, std::uint64_t occurrence,
                                                    std::uint64_t purpose = 0) noexcept;
/// Resize to one through sixteen models, preserving the prefix and rejecting exhausted identities.
void resize_training_models(TrainLaneConfiguration&, std::size_t count, const TrainRecipeSettings&,
                            std::uint64_t session_seed);
/// Reject invalid recipes, balancing, lane counts, model identities or explicit coefficient totals.
void validate_training_configuration(const TrainRequest&);

/// Default independent runs to validation-greedy averaging and other modes to no final merge.
[[nodiscard]] inline constexpr TrainFinalPolicy effective_final_policy(
    const TrainLaneConfiguration& configuration) noexcept {
  return configuration.final_policy.value_or(configuration.mode == TrainLaneMode::Independent
                                                 ? TrainFinalPolicy::ValidationGreedy
                                                 : TrainFinalPolicy::Off);
}

/// Compute checked per-model and aggregate training images for the supplied settings revision.
[[nodiscard]] ExecutionFacts derive_execution_facts(const TrainRequest&, std::uint64_t revision);
/// Plan validation lanes with the training batch size when no validation override exists.
[[nodiscard]] ExecutionFacts derive_training_validation_facts(const TrainRequest&,
                                                              std::uint64_t revision);
/// Calculate validation capacity, rejecting zero batch, nonpositive lanes or overflow.
[[nodiscard]] ExecutionFacts derive_execution_facts(const ValidateRequest&, std::uint64_t revision);
/// Calculate predicted images per round from a positive batch and lane count with overflow checks.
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

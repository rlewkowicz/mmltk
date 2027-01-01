#pragma once
#include "backend/models/rfdetr/contract/model_topology.h"
#include <array>
#include <concepts>
#include <functional>
#include <type_traits>
#include <stop_token>
#include <span>
#include <stdexcept>
#include "training_schedule.h"
#include <map>
#include <tuple>
#include <torch/ordered_dict.h>
#include "frameworks/reflection/reflection_metadata.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>
#include <unordered_map>
#include <torch/types.h>
#include <torch/serialize.h>
#include "backend/ml/cuda/tensor_readback.h"
#include "backend/models/rfdetr/contract/train_recipe.h"

namespace mmltk::backend::models::rfdetr {
struct DistributedContext;
struct TrainRequest;

namespace testsupport {
/// Allows optimizer tests to inspect private AdamW backend and batching state.
struct NativeAdamWTestAccess;
}  // namespace testsupport
/// Selects the native AdamW update implementation and placement of scalar update counters.
enum class NativeOptimizerBackend : std::uint8_t {
  /// Updates one parameter at a time with CPU step counts.
  eager,
  /// Batches tensor-list operations by device and scalar type with local step tensors.
  foreach,
  /// Uses fused AdamW updates on real floating-point CUDA parameters.
  fused,
};
MMLTK_REFLECT_ENUM(NativeOptimizerBackend)

/// Defines AdamW group settings whose field names and order determine checkpoint scalars.
struct NativeAdamWGroupConfig {
  /// Sets the group’s current finite nonnegative update rate.
  double lr = 0.0;
  /// Sets the nonnegative decoupled decay applied before the AdamW direction.
  double weight_decay = 0.0;
  /// Uses the running maximum second moment for denominator scaling.
  bool amsgrad = false;
};

/// Stores the group’s update route and scalar settings for Muon with auxiliary Adam.
struct NativeMuonGroupConfig {
  /// Sets the current finite nonnegative rate for either update route.
  double lr = 0.0;
  /// Scales the decoupled parameter shrinkage shared by both routes.
  double weight_decay = 0.0;
  /// Weights previous momentum in the unit interval for orthogonalized updates.
  double momentum = 0.95;
  /// Selects Muon orthogonalization when true and auxiliary Adam moments otherwise.
  bool use_muon = false;
  /// Uses Nesterov lookahead when computing the Muon update direction.
  bool nesterov = true;
};

/// Stores SGD update settings and scheduler identity in checkpoint field order.
struct NativeSGDGroupConfig {
  /// Sets the finite nonnegative scale of the SGD update.
  double lr = 0;
  /// Adds a nonnegative coefficient times the parameter to its gradient.
  double weight_decay = 0;
  /// Controls velocity retention in the unit interval, with zero bypassing momentum.
  double momentum = .9;
  /// Adds the momentum-weighted velocity to the current direction when momentum is active.
  bool nesterov = false;
  /// Selects bias-specific or ordinary learning rate warmup.
  TrainingGroupRole role = TrainingGroupRole::Ordinary;
};

/// Tracks the update history of an individual SGD parameter.
struct NativeSGDParamState {
  /// Counts applied updates for this parameter, skipping undefined gradients.
  int64_t step = 0;
  /// Retains the accumulated direction, allocated on the first update using nonzero momentum.
  torch::Tensor momentum_buffer;
};

/// Tracks AdamW bias correction and running moments separately for each parameter.
struct NativeAdamWParamState {
  /// Stores the float32 scalar update age on the backend-selected device.
  torch::Tensor step;
  /// Tracks the exponential average of gradients.
  torch::Tensor exp_avg;
  /// Tracks the exponential average of squared gradients.
  torch::Tensor exp_avg_sq;
  /// Holds the running second-moment maximum for AMSGrad groups only.
  torch::Tensor max_exp_avg_sq;
};

/// Stores either Muon momentum or auxiliary Adam moments according to group routing.
struct NativeMuonParamState {
  /// Counts auxiliary Adam updates for bias correction.
  int64_t step = 0;
  /// Retains the moving gradient used for Muon orthogonalization.
  torch::Tensor momentum_buffer;
  /// Retains the first moment only for the auxiliary Adam route.
  torch::Tensor exp_avg;
  /// Retains the squared-gradient average only for the auxiliary Adam route.
  torch::Tensor exp_avg_sq;
};

// Storage shared by the native optimizers: parameter groups indexing into a named parameter list, per-parameter
// optimizer state, and the flattened tensor/name views handed to schedulers and checkpointing.
// CLEANUP-IGNORE -- optimizer-specific group and state types share one storage ownership implementation.
/// Owns indexed parameter groups, per-parameter state and ordered tensor and name views shared by
/// native optimizers.
template <typename GroupConfig, typename ParamStateT>
class NativeOptimizerStorage {
public:
  /// Associates one optimizer policy with a sequence of named parameter positions.
  struct Group {
    /// Holds effective scalar settings and flags for this group.
    GroupConfig config;
    /// Indexes the complete eligible parameter inventory in checkpoint order.
    std::vector<size_t> param_indices;
  };

  /// Pairs a stable model parameter name with its tensor handle.
  struct NamedParameter {
    /// Identifies the model tensor during checkpoint and distributed inventory checks.
    std::string name;
    /// Shares the model’s parameter storage used for gradient updates.
    torch::Tensor tensor;
  };

  /// Borrows the mutable handle list for parameters active at the last refresh.
  std::vector<torch::Tensor>& parameters() { return active_params_; }

  /// Borrows the ordered trainable parameter handles until activation refreshes the list.
  [[nodiscard]] const std::vector<torch::Tensor>& parameters() const { return active_params_; }

  /// Borrows names aligned with the most recently refreshed active parameter handles.
  [[nodiscard]] const std::vector<std::string>& parameter_names() const { return active_names_; }

  /// Borrows all eligible tensor handles, including currently frozen parameters.
  [[nodiscard]] const std::vector<torch::Tensor>& eligible_parameters() const {
    return all_params_;
  }

  /// Borrows the complete ordered names used to match saved parameter state.
  [[nodiscard]] const std::vector<std::string>& eligible_parameter_names() const {
    return all_param_names_;
  }

  /// Rebuilds active handles and names from current gradient requirements in eligibility order.
  void refresh_active_parameters() {
    active_params_.clear();
    active_names_.clear();
    for (std::size_t index = 0; index < all_params_.size(); ++index) {
      if (all_params_[index].requires_grad()) {
        active_params_.push_back(all_params_[index]);
        active_names_.push_back(all_param_names_[index]);
      }
    }
  }

  /// Borrows group settings and ordered membership for the current optimizer.
  [[nodiscard]] const std::vector<Group>& groups() const { return groups_; }

  /// Reserves consecutive readback slots for defined state tensors from the supplied starting
  /// position.
  void reserve_checkpoint(mmltk::backend::ml::cuda::TensorReadbackBuffers& readback,
                          std::size_t first_slot) const;

  /// Parses a typed checkpoint into the existing layout and honors the supplied cancellation token.
  template <class Self>
  void load(this Self& self, torch::serialize::InputArchive& archive, std::stop_token stop = {}) {
    self.read_checkpoint(archive, stop, nullptr);
  }

  /// Checks parameter ages against successful updates and verifies that rates and applicable
  /// momentum match the saved schedule.
  void admit_continuation(const TrainingScheduleState&) const;
  /// Requires one element per host state tensor and agreement on optimizer metadata before
  /// broadcasting device state.
  void broadcast_state(const DistributedContext&);

  /// Binds detached candidate leaves using one activation byte per eligible parameter without
  /// changing live gradient flags.
  void bind_admission(std::span<const std::uint8_t> active) {
    if (active.size() != params_.size())
      throw std::invalid_argument("optimizer admission activation inventory differs");
    for (std::size_t i = 0; i < params_.size(); ++i)
      params_[i].tensor = params_[i].tensor.detach().set_requires_grad(active[i] != 0);
  }

  /// Installs candidate groups and optimizer state by swap while retaining live parameter bindings.
  void commit(NativeOptimizerStorage candidate) noexcept {
    groups_.swap(candidate.groups_);
    state_.swap(candidate.state_);
  }

protected:
  /// Names the concrete per-parameter storage selected by the optimizer specialization.
  using ParamState = ParamStateT;
  friend class NativeOptimizer;
  /// Starts with an empty inventory suitable for inspection of a saved CPU layout.
  NativeOptimizerStorage() = default;
  /// Takes group and named parameter ownership after checking defined tensors, group bounds and
  /// numeric settings.
  NativeOptimizerStorage(std::vector<Group> groups, std::vector<NamedParameter> params,
                         const char* undefined_parameter, const char* invalid_group_index);
  /// Reconstructs the CPU layout through the continuation parser, optionally verifies scheduling
  /// state and returns ordered parameter names.
  template <class Optimizer>
  [[nodiscard]] static std::vector<std::string> inspect_checkpoint(
      torch::serialize::InputArchive&, const std::unordered_map<std::string, torch::Tensor>&,
      std::stop_token stop = {}, const TrainingScheduleState* = nullptr);
  /// Writes group layout and named parameter records using the concrete state serializer.
  template <class WriteState>
  void write_entries(torch::serialize::OutputArchive&, WriteState&&) const;
  /// Borrows the CPU model tensor map during inspection or holds null for active layout admission.
  using Inspection = const std::unordered_map<std::string, torch::Tensor>*;

  /// Supplies optimizer-specific diagnostics to the shared archive reader.
  struct ArchiveErrors {
    /// Reports disagreement in the overall group or parameter count.
    const char* layout;
    /// Reports a saved membership count that differs from its admitted group.
    const char* group_size;
    /// Reports a saved index that differs from the expected position within a group.
    const char* group_order;
    /// Reports disagreement in the ordered model parameter names.
    const char* parameter_order;
    /// Optionally supplies the diagnostic for invalid saved group rates.
    const char* rates;
  };
  /// Checks group membership and parameter identity, honors cancellation and installs decoded
  /// groups and states after validation.
  template <class AdmitGroup, class ReadState>
  void read_entries(torch::serialize::InputArchive&, std::stop_token, Inspection, ArchiveErrors,
                    AdmitGroup&&, ReadState&&);
  /// Retains ordered group policies and indices into the named inventory.
  std::vector<Group> groups_;
  /// Owns the named tensor bindings used for stepping and archive admission.
  std::vector<NamedParameter> params_;
  /// Aligns optimizer-specific state with every eligible parameter position.
  std::vector<ParamState> state_;
  /// Caches tensor handles selected by the latest gradient requirement refresh.
  std::vector<torch::Tensor> active_params_;
  /// Caches model names in the same order as the active handles.
  std::vector<std::string> active_names_;
  /// Keeps eligible parameters available for later activation even while frozen.
  std::vector<torch::Tensor> all_params_;
  /// Preserves the complete ordered model names across activation changes.
  std::vector<std::string> all_param_names_;
};

/// Applies decoupled Adam updates with optional AMSGrad and selectable eager or batched execution.
class NativeAdamW : public NativeOptimizerStorage<NativeAdamWGroupConfig, NativeAdamWParamState> {
public:
  /// Associates this implementation with the AdamW recipe and archive dispatcher.
  static constexpr auto kind = TrainOptimizerKind::AdamW;
  /// Creates empty eager storage for constructing an inspection candidate.
  NativeAdamW() = default;
  /// Validates groups and parameters and initializes trainable moments on the requested backend.
  NativeAdamW(std::vector<Group> groups, std::vector<NamedParameter> params,
              NativeOptimizerBackend backend);
  // CLEANUP-OFF: Typed optimizer declarations share spelling, but AdamW and Muon initialize different state before the shared active-view projection.
  /// Returns the selected update and step storage policy.
  [[nodiscard]] NativeOptimizerBackend backend() const;
  /// Returns the reflected backend spelling used in checkpoints.
  [[nodiscard]] const char* backend_name() const;

  /// Initializes newly trainable AdamW state and rebuilds active parameter views.
  void activate() {
    initialize_state();
    refresh_active_parameters();
  }

  /// Clears defined trainable gradients by dropping their handles or zeroing detached storage.
  void zero_grad(bool set_to_none);
  /// Requires one base rate per group and validates every scaled setting before assignment.
  void set_lrs(const std::vector<double>& base_lrs, double scale);
  /// Updates trainable members with defined gradients using per-parameter ages and the selected
  /// backend.
  void step();
  // CLEANUP-ON
  /// Writes versioned settings, initialization flags and reserved moment and age readbacks.
  void save(torch::serialize::OutputArchive& archive,
            mmltk::backend::ml::cuda::TensorReadbackBuffers& readback,
            std::size_t first_slot) const;

private:
  friend NativeOptimizerStorage<NativeAdamWGroupConfig, NativeAdamWParamState>;
  /// Checks format, backend name, constants, group identity and moment tensors with optional
  /// CPU-only inspection.
  void read_checkpoint(torch::serialize::InputArchive&, std::stop_token, Inspection);
  /// Initializes missing steps and moments for trainable parameters, adding maxima for AMSGrad.
  void initialize_state();
  /// Applies individual moment and bias corrections with optional maximum tracking and decoupled
  /// decay.
  void step_group_eager(const Group& group);
  /// Reuses device and type buckets for defined gradients, computing bias corrections from each
  /// tensor’s own age without host readback.
  void step_group_batched(const Group& group);

  /// Groups aligned tensor lists for a single device and scalar type during a group update.
  struct Batch {
    /// Holds trainable weights with defined gradients in update order.
    std::vector<torch::Tensor> params;
    /// Holds gradients aligned to the corresponding weights.
    std::vector<torch::Tensor> grads;
    /// References first moments in batch parameter order.
    std::vector<torch::Tensor> exp_avgs;
    /// References second moments in batch parameter order.
    std::vector<torch::Tensor> exp_avg_sqs;
    /// References running second-moment maxima when AMSGrad is active.
    std::vector<torch::Tensor> max_exp_avg_sqs;
    /// References individual age scalars including delayed or resumed updates.
    std::vector<torch::Tensor> steps;
    /// Drops old tensor references while retaining each list’s capacity for reuse.
    void clear();
  };

  /// Separates batches by device type, device index and tensor scalar type.
  using BatchKey = std::tuple<c10::DeviceType, c10::DeviceIndex, c10::ScalarType>;
  /// Retains reusable tensor-list capacity across groups, attempts and activation changes.
  std::map<BatchKey, Batch> batches_;
  friend struct testsupport::NativeAdamWTestAccess;
  /// Controls update dispatch and the placement of step tensors.
  NativeOptimizerBackend backend_ = NativeOptimizerBackend::eager;
};

/// Returns the reflected backend spelling or an unknown marker for unrecognized values.
const char* native_optimizer_backend_name(NativeOptimizerBackend backend);
/// Selects rank-two or rank-four weights for Muon while excluding embedding, token, query and
/// prediction-head name patterns.
[[nodiscard]] bool muon_parameter_eligible(std::string_view name, const torch::Tensor& parameter);

/// Routes eligible matrix and convolution weights through Muon and remaining groups through
/// auxiliary Adam.
class NativeMuonWithAuxAdam
    : public NativeOptimizerStorage<NativeMuonGroupConfig, NativeMuonParamState> {
public:
  /// Associates this mixed update implementation with the Muon recipe.
  static constexpr auto kind = TrainOptimizerKind::Muon;
  /// Starts with no group or state allocation for checkpoint inspection.
  NativeMuonWithAuxAdam() = default;
  /// Validates grouped parameters and initializes the appropriate state for each trainable route.
  NativeMuonWithAuxAdam(std::vector<Group> groups, std::vector<NamedParameter> params);
  /// Reports eager execution for the combined Muon and auxiliary Adam implementation.
  [[nodiscard]] const char* backend_name() const;

  /// Allocates missing route-specific state before refreshing trainable parameter views.
  void activate() {
    initialize_state();
    refresh_active_parameters();
  }

  /// Drops or zeros defined gradients of trainable parameters on both routes.
  void zero_grad(bool set_to_none);
  /// Validates one scaled rate per group before updating either route.
  void set_lrs(const std::vector<double>& base_lrs, double scale);
  /// Changes momentum only for groups assigned to Muon.
  void set_muon_momentum(double momentum);
  /// Applies decoupled updates to real floating trainable parameters, substituting zeros for absent
  /// gradients and rejecting sparse gradients.
  void step();
  /// Writes routing and initialization flags, auxiliary ages and reserved route-specific tensors.
  void save(torch::serialize::OutputArchive& archive,
            mmltk::backend::ml::cuda::TensorReadbackBuffers& readback,
            std::size_t first_slot) const;

private:
  friend NativeOptimizerStorage<NativeMuonGroupConfig, NativeMuonParamState>;
  /// Validates saved constants, routing and state shapes, checking Nesterov against policy when
  /// materializing.
  void read_checkpoint(torch::serialize::InputArchive&, std::stop_token, Inspection);
  /// Creates missing momentum or paired moments only for trainable parameters according to their
  /// route.
  void initialize_state();
};

/// Updates dense gradients with coupled weight decay and optional momentum and Nesterov lookahead.
class NativeSGD final : public NativeOptimizerStorage<NativeSGDGroupConfig, NativeSGDParamState> {
public:
  /// Associates this implementation with the SGD recipe and checkpoint dispatcher.
  static constexpr auto kind = TrainOptimizerKind::SGD;
  /// Starts with empty groups and state for CPU checkpoint inspection.
  NativeSGD() = default;
  /// Validates named groups and prepares state slots while deferring momentum allocation.
  NativeSGD(std::vector<Group>, std::vector<NamedParameter>);

  /// Reports the eager backend used for individual SGD updates.
  [[nodiscard]] const char* backend_name() const {
    return native_optimizer_backend_name(NativeOptimizerBackend::eager);
  }

  /// Sizes per-parameter state and refreshes the active tensor and name lists.
  void activate() {
    state_.resize(params_.size());
    refresh_active_parameters();
  }

  /// Clears defined trainable gradients by releasing or zeroing their storage.
  void zero_grad(bool);
  /// Checks all scaled SGD rates and the group count before applying changes.
  void set_lrs(const std::vector<double>&, double);
  /// Sets the velocity retention coefficient for every SGD group.
  void set_momentum(double);
  /// Updates only defined trainable gradients, rejecting sparse or nonreal inputs and exhausted
  /// parameter ages.
  void step();
  /// Writes group identity, update ages and optional momentum tensors from reserved readback slots.
  void save(torch::serialize::OutputArchive&, mmltk::backend::ml::cuda::TensorReadbackBuffers&,
            std::size_t) const;

private:
  friend NativeOptimizerStorage<NativeSGDGroupConfig, NativeSGDParamState>;
  /// Validates saved group roles, rates and ages and rejects momentum on an uninitialized
  /// parameter.
  void read_checkpoint(torch::serialize::InputArchive&, std::stop_token, Inspection);
};

/// Enumerates the concrete implementations required to cover all training optimizer kinds.
using NativeOptimizerVariant = std::variant<NativeAdamW, NativeMuonWithAuxAdam, NativeSGD>;
static_assert(
    []<class... Implementations>(std::type_identity<std::variant<Implementations...>>) consteval {
      return covers_optimizer_kinds(std::array{Implementations::kind...}, std::identity{});
    }(std::type_identity<NativeOptimizerVariant>{}));

/// Owns one native optimizer and its reusable gradient clipping buffers.
class NativeOptimizer {
public:
  /// Creates an empty optimizer with the default AdamW alternative.
  NativeOptimizer() = default;

  /// Takes ownership of a supported typed optimizer implementation.
  template <class Optimizer>
    requires requires { Optimizer::kind; } &&
             std::constructible_from<NativeOptimizerVariant, Optimizer>
  explicit NativeOptimizer(Optimizer optimizer) : storage_(std::move(optimizer)) {}

  /// Validates a saved optimizer against CPU model tensors and optional scheduler state without
  /// model construction or CUDA allocation.
  [[nodiscard]] static std::vector<std::string> InspectCheckpoint(
      TrainOptimizerKind, torch::serialize::InputArchive&,
      const std::unordered_map<std::string, torch::Tensor>&, std::stop_token stop = {},
      const TrainingScheduleState* = nullptr);
  /// Refreshes trainable parameter views and initializes state required by newly activated weights.
  void activate();
  /// Rejects optimizer progress or held group settings incompatible with the saved scheduler.
  void admit_continuation(const TrainingScheduleState&) const;
  /// Verifies rank agreement on optimizer metadata before synchronizing device state.
  void broadcast_state(const DistributedContext&);
  /// Borrows the complete eligible tensor inventory including frozen weights.
  [[nodiscard]] const std::vector<torch::Tensor>& eligible_parameters() const;
  /// Borrows matching eligible parameter names in checkpoint order.
  [[nodiscard]] const std::vector<std::string>& eligible_parameter_names() const;
  /// Identifies the active algorithm independently of its update backend.
  [[nodiscard]] TrainOptimizerKind kind() const;
  /// Returns the command-line spelling of the active optimization algorithm.
  [[nodiscard]] std::string_view kind_name() const;
  /// Reports the execution backend selected by the concrete optimizer.
  [[nodiscard]] const char* backend_name() const;
  /// Borrows mutable active tensor handles in current activation order.
  std::vector<torch::Tensor>& parameters();
  /// Borrows the tensor list selected by the last activation.
  [[nodiscard]] const std::vector<torch::Tensor>& parameters() const;
  /// Borrows model names aligned with the current active tensor list.
  [[nodiscard]] const std::vector<std::string>& parameter_names() const;
  /// Drops defined gradients when requested or detaches and zeroes them in place.
  void zero_grad(bool set_to_none);
  /// Applies a common scale to one base learning rate per group after validation.
  void set_lrs(const std::vector<double>& base_lrs, double scale);
  /// Changes SGD and Muon group momentum while preserving auxiliary Adam and AdamW coefficients.
  void set_momentum(double momentum);
  /// Applies the selected algorithm’s update and missing-gradient policy to trainable parameters.
  void step();
  /// Scales defined active gradients together by their global L2 norm with a coefficient capped at
  /// one.
  void clip_grad_norm_(double max_norm);
  /// Reserves readback storage beginning at the supplied slot for all defined optimizer tensors.
  void reserve_checkpoint(mmltk::backend::ml::cuda::TensorReadbackBuffers& readback,
                          std::size_t first_slot) const;
  /// Writes the typed checkpoint using readback slots reserved in matching state order.
  void save(torch::serialize::OutputArchive& archive,
            mmltk::backend::ml::cuda::TensorReadbackBuffers& readback,
            std::size_t first_slot) const;
  /// Validates and loads a checkpoint for the current concrete optimizer and parameter layout.
  void load(torch::serialize::InputArchive& archive);
  /// Returns a loaded candidate with optional detached activation flags while preserving live
  /// optimizer state.
  [[nodiscard]] NativeOptimizer stage_load(torch::serialize::InputArchive& archive,
                                           std::span<const std::uint8_t> active = {}) const;
  /// Swaps in staged groups and state while retaining live parameter bindings. A different
  /// optimizer kind causes termination.
  void commit(NativeOptimizer candidate) noexcept;

private:
  /// Owns the selected optimizer implementation and its checkpoint state.
  NativeOptimizerVariant storage_;
  /// Identifies compatible gradients by device type, device index and scalar type.
  using GradientBucketKey = std::tuple<c10::DeviceType, c10::DeviceIndex, c10::ScalarType>;
  /// Reuses per-device and per-type gradient lists during norm clipping.
  std::map<GradientBucketKey, std::vector<torch::Tensor>> gradient_buckets_;
  /// Collects individual L2 norms on a common device for the global clipping coefficient.
  std::vector<torch::Tensor> gradient_norms_;
};

/// Returns the initialized algorithm and matching scheduler inputs in optimizer group order.
struct OptimizerBuildResult {
  /// Owns the grouped optimizer with trainable parameters activated.
  NativeOptimizer optimizer;
  /// Provides the initial learning rate of each distinct group.
  std::vector<double> base_lrs;
  /// Identifies group warmup roles in the same order as base learning rates.
  std::vector<TrainingGroupRole> roles;
};

/// Tests for the backbone encoder path marker used by layer and decay policies.
bool is_encoder_param(std::string_view name);
/// Groups floating parameters by optimizer policy and rate, retaining frozen weights for activation
/// and rejecting an empty inventory.
OptimizerBuildResult build_optimizer(
    const torch::OrderedDict<std::string, torch::Tensor>& parameters, const TrainRequest& options,
    const BackboneConfig& backbone = {});
}  // namespace mmltk::backend::models::rfdetr

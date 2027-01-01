#include "backend/models/rfdetr/core/artifact_publication.h"
#include "pch_std.h"
#include <ATen/core/ivalue.h>
#include <ATen/cuda/CUDAContext.h>
#include <ATen/ops/_fused_adamw.h>
#include <ATen/ops/_foreach_norm.h>
#include <ATen/ops/_foreach_pow.h>
#include "backend/ml/torch/archive.h"
#include "backend/ml/cuda/tensor_readback.h"
#include "backend/models/rfdetr/contract/model_topology.h"
#include "backend/models/rfdetr/contract/train_recipe.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "frameworks/reflection/reflection_metadata.h"
#include <torch/types.h>
#include <torch/serialize.h>
#include <torch/utils.h>
#include "native_optimizer_private.h"
#include "distributed/detail/training_distributed.h"
#include "training_schedule.h"

namespace mmltk::backend::models::rfdetr {
bool muon_parameter_eligible(const std::string_view name, const torch::Tensor& parameter) {
  if ((parameter.dim() != 2 && parameter.dim() != 4) ||
      name.find(".weight") == std::string_view::npos) {
    return false;
  }
  if (name.find("embeddings") != std::string_view::npos ||
      name.find("position_embeddings") != std::string_view::npos ||
      name.find("cls_token") != std::string_view::npos ||
      name.find("mask_token") != std::string_view::npos ||
      name.find("query_feat") != std::string_view::npos ||
      name.find("refpoint_embed") != std::string_view::npos ||
      name.find("class_embed") != std::string_view::npos ||
      name.find("bbox_embed") != std::string_view::npos ||
      name.find("segmentation_head") != std::string_view::npos ||
      name.find("keypoint_embed") != std::string_view::npos) {
    return false;
  }
  return true;
}

namespace {
/// Invokes a typed visitor for the requested optimizer kind and rejects kinds outside the compiled
/// variant.
template <class Visitor>
decltype(auto) dispatch_optimizer(TrainOptimizerKind kind, Visitor&& visitor) {
  template for (constexpr auto type : std::define_static_array(std::meta::template_arguments_of(
                    std::meta::dealias(^^NativeOptimizerVariant)))) {
    /// Names the reflected optimizer alternative checked against the requested kind.
    using Optimizer = typename[:type:];
    if (kind == Optimizer::kind)
      return visitor.template operator()<Optimizer>();
  }
  throw std::invalid_argument("unknown RF-DETR optimizer kind");
}
/// Enumerates optimizer state members in declaration order at compile time.
template <class State>
inline constexpr auto state_fields = std::define_static_array(
    std::meta::nonstatic_data_members_of(^^State, std::meta::access_context::current()));

/// Visits each declared state field with its stable archive name and value reference.
template <class State, class Visitor>
void visit_state_fields(State& state, Visitor&& visitor) {
  template for (constexpr auto member : state_fields<std::remove_const_t<State>>) {
    visitor.template operator()<member>(std::define_static_string(std::meta::identifier_of(member)),
                                        state.[:member:]);
  }
}

/// Visits only defined tensor fields in checkpoint readback order.
template <class State, class Visitor>
void visit_state_tensors(const State& state, Visitor&& visitor) {
  visit_state_fields(state, [&]<auto>(const char* name, const auto& value) {
    if constexpr (std::same_as<std::remove_cvref_t<decltype(value)>, torch::Tensor>) {
      if (value.defined())
        visitor(name, value);
    }
  });
}

/// Identifies native AdamW archives during save and continuation.
constexpr const char* kNativeAdamWFormat = "mmltk.rfdetr.native_adamw";
/// Requires version two for the native AdamW state layout.
constexpr int64_t kNativeAdamWFormatVersion = 2;
/// Identifies archives carrying both Muon and auxiliary Adam state.
constexpr const char* kNativeMuonFormat = "mmltk.rfdetr.native_muon_aux_adam";
/// Requires version two for the combined Muon and auxiliary Adam layout.
constexpr int64_t kNativeMuonFormatVersion = 2;
/// Identifies native stochastic gradient descent archives.
constexpr const char* kNativeSGDFormat = "mmltk.rfdetr.native_sgd";
/// Requires version one for the native SGD group and momentum layout.
constexpr int64_t kNativeSGDFormatVersion = 1;
/// Reports invalid saved SGD roles or disagreement with the admitted group identity.
constexpr const char* kInvalidSGDIdentity = "invalid saved SGD group identity";

/// Defines the moment coefficients and stabilizer that AdamW checkpoints must match.
struct AdamWConstants {
  /// Weights the previous first moment in each AdamW update.
  double beta1 = 0.9;
  /// Weights the previous squared-gradient average in each AdamW update.
  double beta2 = 0.999;
  /// Stabilizes the bias-corrected AdamW denominator after the square root.
  double eps = 1.0e-8;
};

/// Defines Newton–Schulz and auxiliary Adam coefficients checked on Muon continuation.
struct MuonConstants {
  /// Sets the default number of Newton–Schulz iterations to five.
  int64_t ns_steps = 5;
  /// Scales the linear matrix term in the orthogonalization polynomial.
  double muon_coeff_a = 3.4445;
  /// Scales the first Gram matrix term in each polynomial iteration.
  double muon_coeff_b = -4.7750;
  /// Scales the squared Gram matrix term in each polynomial iteration.
  double muon_coeff_c = 2.0315;
  /// Stabilizes Frobenius normalization before the first Newton–Schulz iteration.
  double muon_eps = 1.0e-7;
  /// Weights the previous first moment for parameters routed to auxiliary Adam.
  double aux_adam_beta1 = 0.9;
  /// Weights the previous second moment for auxiliary Adam updates.
  double aux_adam_beta2 = 0.95;
  /// Stabilizes the corrected auxiliary Adam denominator after the square root.
  double aux_adam_eps = 1.0e-10;
};

/// Shares the fixed AdamW update coefficients with archive validation.
constexpr AdamWConstants adam{};
/// Shares the fixed orthogonalization and auxiliary moment constants with archive validation.
constexpr MuonConstants muon{};

/// Checks a finite saved scalar against an absolute tolerance of one trillionth by default.
bool finite_equal(const double value, const double expected, const double tolerance = 1.0e-12) {
  return std::isfinite(value) && std::abs(value - expected) <= tolerance;
}

/// Writes reflected optimizer constants or checks saved integers exactly and finite floating values
/// within tolerance.
template <class Archive, class Constants>
void optimizer_constants(Archive& archive, const Constants& constants,
                         const char* mismatch = nullptr) {
  /// Selects typed archive readers and writers for optimizer constants.
  namespace io = mmltk::backend::ml::serialization;
  visit_state_fields(constants, [&]<auto, class T>(const char* name, const T& value) {
    static_assert(std::same_as<T, double> || std::same_as<T, int64_t>);
    if constexpr (std::same_as<Archive, torch::serialize::OutputArchive>) {
      if constexpr (std::same_as<T, double>)
        io::write_double(archive, name, value);
      else
        io::write_int(archive, name, value);
    } else {
      if constexpr (std::same_as<T, double>) {
        if (!finite_equal(io::require_double(archive, name), value))
          throw std::runtime_error(mismatch);
      } else if (io::require_int(archive, name) != value)
        throw std::runtime_error(mismatch);
    }
  });
}

/// Allocates parameter-shaped storage initialized from a converted source or zeros when undefined.
torch::Tensor align_tensor_like_param(const torch::Tensor& source, const torch::Tensor& param) {
  auto aligned = torch::zeros_like(param);
  if (source.defined()) {
    aligned.copy_(source.to(param.device(), param.scalar_type(), false, false));
  }
  return aligned;
}

/// Replaces missing or incompatible state to match parameter size, device, type, layout and
/// strides.
void ensure_aligned(torch::Tensor& t, const torch::Tensor& param) {
  if (!t.defined() || t.sizes() != param.sizes() || t.device() != param.device() ||
      t.scalar_type() != param.scalar_type() || t.layout() != param.layout() ||
      t.strides() != param.strides()) {
    t = align_tensor_like_param(t, param);
  }
}

/// Keeps eager update counts on the CPU and batched counts beside their parameters.
torch::Device step_device_for_backend(const torch::Tensor& param, NativeOptimizerBackend backend) {
  if (backend == NativeOptimizerBackend::fused || backend == NativeOptimizerBackend::foreach) {
    return param.device();
  }
  return {torch::kCPU};
}

/// Allocates a scalar float32 update counter initialized to zero on the backend’s step device.
torch::Tensor make_step_tensor(const torch::Tensor& param, NativeOptimizerBackend backend) {
  return torch::zeros({}, torch::TensorOptions()
                              .dtype(torch::kFloat32)
                              .device(step_device_for_backend(param, backend)));
}

/// Requires finite nonnegative learning rate and decay plus finite momentum in the unit interval
/// where present.
template <class Config>
bool valid_group_rates(const Config& config) {
  if (!std::isfinite(config.lr) || config.lr < 0 || !std::isfinite(config.weight_decay) ||
      config.weight_decay < 0)
    return false;
  if constexpr (requires { config.momentum; })
    return std::isfinite(config.momentum) && config.momentum >= 0 && config.momentum <= 1;
  return true;
}

/// Returns the scheduler role for a group or ordinary treatment when the configuration has no role.
template <class Config>
constexpr TrainingGroupRole group_role(const Config& config) {
  if constexpr (requires { config.role; })
    return config.role;
  else
    return TrainingGroupRole::Ordinary;
}

/// Checks group count and all scaled settings before publishing any learning rate.
template <typename GroupCollection>
void set_scaled_group_lrs(GroupCollection& groups, const std::vector<double>& base_lrs,
                          const double scale, const char* size_mismatch_message) {
  if (base_lrs.size() != groups.size()) {
    throw std::runtime_error(size_mismatch_message);
  }
  for (size_t index = 0; index < groups.size(); ++index) {
    auto candidate = groups[index].config;
    candidate.lr = base_lrs[index] * scale;
    if (!valid_group_rates(candidate))
      throw std::invalid_argument("invalid optimizer group rate");
  }
  for (size_t index = 0; index < groups.size(); ++index)
    groups[index].config.lr = base_lrs[index] * scale;
}

/// Drops or detaches and zeros existing gradients of parameters still requiring them.
void zero_grad_parameters(std::vector<torch::Tensor>& params, const bool set_to_none) {
  torch::NoGradGuard no_grad;
  for (auto& param : params) {
    if (!param.requires_grad() || !param.grad().defined()) {
      continue;
    }
    if (set_to_none) {
      param.mutable_grad() = torch::Tensor();
      continue;
    }
    auto& grad = param.mutable_grad();
    grad = grad.detach();
    grad.zero_();
  }
}

/// Rejects a group index outside the named parameter inventory.
template <typename Group>
void validate_group_indices(const Group& group, const size_t param_count,
                            const char* out_of_range_message) {
  for (const size_t index : group.param_indices) {
    if (index >= param_count) {
      throw std::runtime_error(out_of_range_message);
    }
  }
}

/// Appends parameter handles and matching names in order, rejecting undefined tensors.
template <typename NamedParameterCollection>
void populate_named_parameter_views(const NamedParameterCollection& params,
                                    std::vector<torch::Tensor>& all_params,
                                    std::vector<std::string>& all_param_names,
                                    const char* undefined_param_message) {
  all_params.reserve(params.size());
  all_param_names.reserve(params.size());
  for (const auto& param : params) {
    if (!param.tensor.defined()) {
      throw std::runtime_error(undefined_param_message);
    }
    all_params.push_back(param.tensor);
    all_param_names.push_back(param.name);
  }
}

/// Checks the parameter bounds of every group before activation.
template <typename GroupCollection>
void validate_group_collection_indices(const GroupCollection& groups, const size_t param_count,
                                       const char* out_of_range_message) {
  for (const auto& group : groups) {
    validate_group_indices(group, param_count, out_of_range_message);
  }
}

/// Persists the group and parameter counts used to validate optimizer layout.
void write_archive_layout_counts(torch::serialize::OutputArchive& archive, const size_t group_count,
                                 const size_t param_count) {
  mmltk::backend::ml::serialization::write_int(archive, "group_count",
                                               static_cast<int64_t>(group_count));
  mmltk::backend::ml::serialization::write_int(archive, "param_count",
                                               static_cast<int64_t>(param_count));
}

/// Writes a nested archive per zero-based entry using the caller’s serializer.
template <typename WriteEntryFn>
void write_indexed_optimizer_archive(torch::serialize::OutputArchive& archive,
                                     const char* entry_name, const size_t entry_count,
                                     WriteEntryFn&& write_entry) {
  for (size_t index = 0; index < entry_count; ++index) {
    torch::serialize::OutputArchive entry_archive;
    write_entry(index, entry_archive);
    archive.write(mmltk::backend::ml::serialization::archive_entry_name(entry_name, index),
                  entry_archive);
  }
}

/// Reads indexed subarchives in order and honors cancellation between entries.
template <typename ReadEntryFn>
void read_indexed_optimizer_archive(torch::serialize::InputArchive& archive, const char* entry_name,
                                    const size_t entry_count, std::stop_token stop,
                                    ReadEntryFn&& read_entry) {
  for (size_t index = 0; index < entry_count; ++index) {
    if (stop.stop_requested())
      throw ArtifactPublicationCancelled{};
    torch::serialize::InputArchive entry_archive;
    archive.read(mmltk::backend::ml::serialization::archive_entry_name(entry_name, index),
                 entry_archive);
    read_entry(index, entry_archive);
  }
}

/// Stores the model parameter name used for ordered checkpoint matching.
void write_named_parameter_archive(torch::serialize::OutputArchive& archive,
                                   const std::string& name) {
  mmltk::backend::ml::serialization::write_string(archive, "name", name);
}

/// Requires a finite matching CPU floating tensor and optionally copies it into parameter-aligned
/// storage.
torch::Tensor require_parameter_state_tensor(torch::serialize::InputArchive& archive,
                                             const char* entry_name, const torch::Tensor& param,
                                             const char* shape_mismatch_message, bool materialize) {
  auto state_tensor = mmltk::backend::ml::serialization::require_tensor(archive, entry_name);
  if (state_tensor.sizes() != param.sizes() || !state_tensor.device().is_cpu() ||
      !state_tensor.is_floating_point() || state_tensor.scalar_type() != param.scalar_type() ||
      state_tensor.layout() != param.layout() ||
      !torch::isfinite(state_tensor).all().item<bool>()) {
    throw std::runtime_error(shape_mismatch_message);
  }
  return materialize ? align_tensor_like_param(state_tensor, param) : state_tensor;
}

/// Loads validated first and second moment tensors for an Adam parameter.
std::pair<torch::Tensor, torch::Tensor> read_adam_moments(torch::serialize::InputArchive& archive,
                                                          const torch::Tensor& parameter,
                                                          const char* mismatch, bool materialize) {
  return {require_parameter_state_tensor(archive, "exp_avg", parameter, mismatch, materialize),
          require_parameter_state_tensor(archive, "exp_avg_sq", parameter, mismatch, materialize)};
}

/// Requires a finite nonnegative CPU float32 scalar and optionally moves it to the selected step
/// device.
torch::Tensor require_adam_step_tensor(torch::serialize::InputArchive& archive,
                                       const torch::Tensor& param,
                                       const NativeOptimizerBackend backend, bool materialize) {
  auto step = mmltk::backend::ml::serialization::require_tensor(archive, "step");
  if (!step.defined() || !step.device().is_cpu() || step.dim() != 0 ||
      step.scalar_type() != torch::kFloat32 || !torch::isfinite(step).item<bool>() ||
      step.item<float>() < 0.0F) {
    throw std::runtime_error("native AdamW archive step does not match the current optimizer");
  }
  return materialize
             ? step.to(step_device_for_backend(param, backend), torch::kFloat32, false, true)
                   .contiguous()
             : step;
}

/// Persists group membership as a count followed by ordered parameter indices.
template <typename ParamIndexCollection>
void write_group_param_indices(torch::serialize::OutputArchive& archive,
                               const ParamIndexCollection& param_indices) {
  mmltk::backend::ml::serialization::write_int(archive, "param_index_count",
                                               static_cast<int64_t>(param_indices.size()));
  for (size_t param_index = 0; param_index < param_indices.size(); ++param_index) {
    mmltk::backend::ml::serialization::write_int(
        archive,
        mmltk::backend::ml::serialization::archive_entry_name("param_index", param_index).c_str(),
        static_cast<int64_t>(param_indices[param_index]));
  }
}

/// Rejects missing or mismatched format tags and unsupported versions with an optimizer-specific
/// diagnostic.
void validate_optimizer_archive_format(torch::serialize::InputArchive& archive,
                                       const char* expected_format, const int64_t expected_version,
                                       const std::string_view label) {
  c10::IValue format_value;
  if (!archive.try_read("format", format_value) || !format_value.isString() ||
      format_value.toStringRef() != expected_format) {
    throw std::runtime_error(
        std::format("native RF-DETR resume checkpoint uses a legacy {} archive; rebuild the "
                    "checkpoint with the current mmltk",
                    label));
  }
  const auto version = mmltk::backend::ml::serialization::require_int(archive, "format_version");
  if (version != expected_version) {
    throw std::runtime_error(
        std::format("unsupported native {} archive version: {}", label, version));
  }
}

/// Decodes an archive integer strictly as zero or one.
bool require_optimizer_bool(torch::serialize::InputArchive& archive, const char* field) {
  const auto value = mmltk::backend::ml::serialization::require_int(archive, field);
  if (value != 0 && value != 1)
    throw std::runtime_error("invalid optimizer boolean encoding");
  return value != 0;
}

/// Reads the initialization flag and rejects missing state for a trainable parameter during
/// materialization.
bool has_initialized_state(torch::serialize::InputArchive& archive, const torch::Tensor& parameter,
                           bool materialize) {
  const bool initialized = require_optimizer_bool(archive, "initialized");
  if (!initialized && materialize && parameter.requires_grad())
    throw std::runtime_error("active parameter is missing optimizer state");
  return initialized;
}

/// Serializes group settings by declaration name and order, encoding flags and roles as integers.
template <class Config>
void write_group_config(torch::serialize::OutputArchive& archive, const Config& config) {
  /// Selects scalar archive writers for the reflected group configuration.
  namespace io = mmltk::backend::ml::serialization;
  visit_state_fields(config, [&]<auto, class T>(const char* name, const T& value) {
    if constexpr (std::same_as<T, double>) {
      io::write_double(archive, name, value);
    } else {
      static_assert(std::same_as<T, bool> || std::same_as<T, TrainingGroupRole>,
                    "unsupported optimizer group scalar");
      io::write_int(archive, name, static_cast<int64_t>(value));
    }
  });
}

/// Decodes group settings in declaration order and rejects materialized decay mismatches before
/// reading subsequent fields.
template <class Config>
Config read_group_config(torch::serialize::InputArchive& archive, const Config& admitted,
                         bool materialize) {
  /// Selects required scalar readers for stored rates and group roles.
  namespace io = mmltk::backend::ml::serialization;
  Config saved;
  visit_state_fields(saved, [&]<std::meta::info member, class T>(const char* name, T& value) {
    if constexpr (std::same_as<T, double>) {
      value = io::require_double(archive, name);
      // Report the policy mismatch before decoding any later fields.
      if constexpr (member == ^^Config::weight_decay) {
        if (materialize && value != admitted.weight_decay)
          throw std::runtime_error("optimizer weight decay differs from admitted policy");
      }
    } else if constexpr (std::same_as<T, bool>) {
      value = require_optimizer_bool(archive, name);
    } else {
      static_assert(std::same_as<T, TrainingGroupRole>, "unsupported optimizer group scalar");
      const auto raw = io::require_int(archive, name);
      if (!std::in_range<std::underlying_type_t<T>>(raw) ||
          !mmltk::frameworks::reflection::enum_contains(static_cast<T>(raw)))
        throw std::runtime_error(kInvalidSGDIdentity);
      value = static_cast<T>(raw);
    }
  });
  return saved;
}

/// Checks every group’s numeric settings and honors cancellation between groups.
template <class Groups>
void validate_group_rates(const Groups& groups, std::stop_token stop, const char* mismatch) {
  for (const auto& group : groups) {
    if (stop.stop_requested())
      throw ArtifactPublicationCancelled{};
    if (!valid_group_rates(group.config))
      throw std::runtime_error(mismatch);
  }
}

/// Projects one flag per group onto validated parameter indices, defaulting unassigned positions to
/// false.
template <typename GroupCollection, typename FlagAccessor>
std::vector<bool> collect_group_param_flags(const GroupCollection& groups, size_t param_count,
                                            FlagAccessor&& flag_accessor) {
  std::vector<bool> flags(param_count, false);
  for (const auto& group : groups) {
    const bool enabled = flag_accessor(group);
    for (const auto index : group.param_indices) {
      flags[index] = enabled;
    }
  }
  return flags;
}

/// Derives the per-parameter Muon versus auxiliary Adam route shared by state setup and checkpoint
/// I/O.
template <typename GroupCollection>
std::vector<bool> collect_muon_param_flags(const GroupCollection& groups,
                                           const size_t param_count) {
  return collect_group_param_flags(groups, param_count,
                                   [](const auto& group) { return group.config.use_muon; });
}

/// Sizes state to the parameter inventory and invokes the initializer once per slot with its
/// resolved group flag.
template <typename States, typename NamedParameters, typename GroupCollection,
          typename FlagAccessor, typename StateInitializer>
void initialize_param_states(States& states, const NamedParameters& params,
                             const GroupCollection& groups, FlagAccessor&& flag_accessor,
                             StateInitializer&& state_initializer) {
  states.resize(params.size());
  const std::vector<bool> flags =
      collect_group_param_flags(groups, params.size(), std::forward<FlagAccessor>(flag_accessor));
  for (size_t index = 0; index < params.size(); ++index) {
    state_initializer(states[index], params[index].tensor, flags[index]);
  }
}

/// Approximates the matrix polar factor in bfloat16 over the last two axes and rejects rank below
/// two.
torch::Tensor muon_zeropower_via_newtonschulz5(const torch::Tensor& grad,
                                               const int64_t steps = muon.ns_steps) {
  if (grad.dim() < 2) {
    throw std::runtime_error("native Muon zeropower requires tensors with rank >= 2");
  }
  auto update = grad.to(torch::kBFloat16);
  const bool transpose = update.size(-2) > update.size(-1);
  if (transpose) {
    update = update.transpose(-2, -1);
  }
  const auto denom = update.flatten(-2).norm(2, -1, true).unsqueeze(-1).add(muon.muon_eps);
  update = update.div(denom);
  for (int64_t step = 0; step < steps; ++step) {
    auto gram = torch::matmul(update, update.transpose(-2, -1));
    auto poly = gram.mul(muon.muon_coeff_b).add(torch::matmul(gram, gram), muon.muon_coeff_c);
    update = update.mul(muon.muon_coeff_a).add_(torch::matmul(poly, update));
  }
  if (transpose) {
    update = update.transpose(-2, -1);
  }
  return update;
}

/// Rejects sparse gradients and complex parameters, requiring real floating CUDA weights for fused
/// updates.
void validate_adamw_param_for_backend(const torch::Tensor& param, const torch::Tensor& grad,
                                      const NativeOptimizerBackend backend) {
  if (grad.is_sparse()) {
    throw std::runtime_error("native AdamW does not support sparse gradients");
  }
  if (backend == NativeOptimizerBackend::fused) {
    if (!param.device().is_cuda()) {
      throw std::runtime_error("fused native AdamW requires CUDA parameters");
    }
    if (!param.is_floating_point() || torch::is_complex(param)) {
      throw std::runtime_error("fused native AdamW requires real floating-point parameters");
    }
    return;
  }
  if (torch::is_complex(param)) {
    throw std::runtime_error("native AdamW does not support complex parameters");
  }
}

/// Aligns scalar age, moments and gradients for batched AdamW, including optional AMSGrad maxima.
void align_adamw_state_tensors(torch::Tensor& step, torch::Tensor& exp_avg,
                               torch::Tensor& exp_avg_sq, torch::Tensor& max_exp_avg_sq,
                               torch::Tensor& grad, const torch::Tensor& param,
                               const NativeOptimizerBackend backend, const bool amsgrad) {
  const auto step_device = step_device_for_backend(param, backend);
  if (!step.defined() || step.device() != step_device) {
    step = step.to(step_device, torch::kFloat32).contiguous();
  }
  if (step.scalar_type() != torch::kFloat32) {
    step = step.to(step_device, torch::kFloat32).contiguous();
  }
  ensure_aligned(exp_avg, param);
  ensure_aligned(exp_avg_sq, param);
  ensure_aligned(grad, param);
  if (amsgrad) {
    ensure_aligned(max_exp_avg_sq, param);
  }
}

/// Invokes the update callback for trainable group members with defined gradients after backend
/// validation.
template <typename Params, typename States, typename Group, typename Fn>
void for_each_adamw_grad_state(Params& params, States& states, const Group& group,
                               const NativeOptimizerBackend backend, Fn&& fn) {
  for (const auto index : group.param_indices) {
    auto& param = params[index].tensor;
    if (!param.requires_grad() || !param.grad().defined()) {
      continue;
    }
    auto grad = param.grad();
    validate_adamw_param_for_backend(param, grad, backend);
    fn(index, param, grad, states[index]);
  }
}

/// Updates momentum, optionally applies Nesterov lookahead and orthogonalizes a matrix or flattened
/// convolution with aspect-ratio scaling.
torch::Tensor muon_update(const torch::Tensor& grad, torch::Tensor& momentum, const double beta,
                          const bool nesterov) {
  momentum.lerp_(grad, 1.0 - beta);
  auto update = nesterov ? grad.lerp(momentum, beta) : momentum;
  if (update.dim() == 4) {
    update = update.view({update.size(0), -1});
  }
  update = muon_zeropower_via_newtonschulz5(update);
  update.mul_(std::sqrt(
      std::max(1.0, static_cast<double>(update.size(-2)) / static_cast<double>(update.size(-1)))));
  return update;
}

/// Updates auxiliary Adam moments in place and returns the bias-corrected direction for a positive
/// step.
torch::Tensor adam_update(const torch::Tensor& grad, torch::Tensor& exp_avg,
                          torch::Tensor& exp_avg_sq, const int64_t step) {
  exp_avg.lerp_(grad, 1.0 - muon.aux_adam_beta1);
  exp_avg_sq.lerp_(grad.square(), 1.0 - muon.aux_adam_beta2);
  const double bias_correction1 = 1.0 - std::pow(muon.aux_adam_beta1, static_cast<double>(step));
  const double bias_correction2 = 1.0 - std::pow(muon.aux_adam_beta2, static_cast<double>(step));
  auto exp_avg_corrected = exp_avg.div(bias_correction1);
  auto exp_avg_sq_corrected = exp_avg_sq.div(bias_correction2);
  return exp_avg_corrected.div(exp_avg_sq_corrected.sqrt().add(muon.aux_adam_eps));
}

// Reconstruct only the saved CPU layout, then reuse the optimizer's complete
// continuation parser. No model construction, zero-state allocation, or CUDA.
}  // namespace

std::vector<std::string> NativeOptimizer::InspectCheckpoint(
    TrainOptimizerKind kind, torch::serialize::InputArchive& archive,
    const std::unordered_map<std::string, torch::Tensor>& tensors, std::stop_token stop,
    const TrainingScheduleState* schedule) {
  return dispatch_optimizer(kind, [&]<class Optimizer> {
    if (stop.stop_requested())
      throw ArtifactPublicationCancelled{};
    return Optimizer::template inspect_checkpoint<Optimizer>(archive, tensors, stop, schedule);
  });
}

template <typename GroupConfig, typename ParamStateT>
template <class Optimizer>
std::vector<std::string> NativeOptimizerStorage<GroupConfig, ParamStateT>::inspect_checkpoint(
    torch::serialize::InputArchive& archive,
    const std::unordered_map<std::string, torch::Tensor>& tensors, std::stop_token stop,
    const TrainingScheduleState* schedule) {
  Optimizer candidate;
  candidate.read_checkpoint(archive, stop, &tensors);
  if (schedule)
    candidate.admit_continuation(*schedule);
  return std::move(candidate.all_param_names_);
}

const char* native_optimizer_backend_name(const NativeOptimizerBackend backend) {
  const auto name = mmltk::frameworks::reflection::enum_name(backend);
  return name.empty() ? "unknown" : name.data();
}

namespace {
/// Chooses fused AdamW only when requested on compatible CUDA devices of compute capability eight
/// or higher, otherwise selecting foreach or eager.
NativeOptimizerBackend adamw_backend(std::span<const NativeAdamW::NamedParameter> parameters,
                                     bool fused) {
  if (parameters.empty())
    return NativeOptimizerBackend::eager;
  for (const auto& [name, tensor] : parameters)
    if (!tensor.defined() || !tensor.is_floating_point() || torch::is_complex(tensor))
      return NativeOptimizerBackend::eager;
  if (!fused)
    return NativeOptimizerBackend::foreach;
  for (const auto& [name, tensor] : parameters) {
    const auto device = tensor.device();
    if (!device.is_cuda() || device.index() < 0)
      return NativeOptimizerBackend::foreach;
    const auto* properties = at::cuda::getDeviceProperties(device.index());
    if (!properties || properties->major < 8)
      return NativeOptimizerBackend::foreach;
  }
  return NativeOptimizerBackend::fused;
}
}  // namespace

template <typename GroupConfig, typename ParamStateT>
NativeOptimizerStorage<GroupConfig, ParamStateT>::NativeOptimizerStorage(
    std::vector<Group> groups, std::vector<NamedParameter> params, const char* undefined_parameter,
    const char* invalid_group_index)
    : groups_(std::move(groups)), params_(std::move(params)) {
  populate_named_parameter_views(params_, all_params_, all_param_names_, undefined_parameter);
  validate_group_collection_indices(groups_, params_.size(), invalid_group_index);
  validate_group_rates(groups_, {}, "invalid optimizer group rate");
}

NativeAdamW::NativeAdamW(std::vector<Group> groups, std::vector<NamedParameter> params,
                         const NativeOptimizerBackend backend)
    : NativeOptimizerStorage(std::move(groups), std::move(params),
                             "native AdamW received an undefined parameter tensor",
                             "native AdamW parameter group index is out of range"),
      backend_(backend) {
  activate();
}

NativeOptimizerBackend NativeAdamW::backend() const {
  return backend_;
}

const char* NativeAdamW::backend_name() const {
  return native_optimizer_backend_name(backend_);
}

void NativeAdamW::initialize_state() {
  initialize_param_states(
      state_, params_, groups_, [](const auto& group) { return group.config.amsgrad; },
      [this](ParamState& state, const torch::Tensor& param, const bool needs_amsgrad) {
        if (!param.requires_grad() || state.step.defined())
          return;
        state.step = make_step_tensor(param, backend_);
        state.exp_avg = torch::zeros_like(param);
        state.exp_avg_sq = torch::zeros_like(param);
        if (needs_amsgrad) {
          state.max_exp_avg_sq = torch::zeros_like(param);
        }
      });
}

void NativeAdamW::zero_grad(const bool set_to_none) {
  zero_grad_parameters(all_params_, set_to_none);
}

void NativeAdamW::set_lrs(const std::vector<double>& base_lrs, const double scale) {
  set_scaled_group_lrs(groups_, base_lrs, scale,
                       "native AdamW base LR count does not match param group count");
}

void NativeAdamW::step() {
  torch::NoGradGuard no_grad;
  for (const auto& group : groups_) {
    if (backend_ != NativeOptimizerBackend::eager) {
      step_group_batched(group);
    } else {
      step_group_eager(group);
    }
  }
}

void NativeAdamW::step_group_eager(const Group& group) {
  for_each_adamw_grad_state(
      params_, state_, group, NativeOptimizerBackend::eager,
      [&](const auto, auto& param, const auto& grad, auto& state) {
        state.step.add_(1.0);
        const auto step_value = state.step.template item<double>();
        if (group.config.weight_decay != 0.0) {
          param.mul_(1.0 - group.config.lr * group.config.weight_decay);
        }
        state.exp_avg.mul_(adam.beta1).add_(grad, 1.0 - adam.beta1);
        state.exp_avg_sq.mul_(adam.beta2).addcmul_(grad, grad, 1.0 - adam.beta2);
        const double bias_correction1 = 1.0 - std::pow(adam.beta1, step_value);
        const double bias_correction2 = 1.0 - std::pow(adam.beta2, step_value);
        torch::Tensor denom;
        if (group.config.amsgrad) {
          if (!state.max_exp_avg_sq.defined()) {
            state.max_exp_avg_sq = torch::zeros_like(param);
          }
          state.max_exp_avg_sq = torch::maximum(state.max_exp_avg_sq, state.exp_avg_sq);
          denom = state.max_exp_avg_sq.sqrt();
        } else {
          denom = state.exp_avg_sq.sqrt();
        }
        denom.div_(std::sqrt(bias_correction2)).add_(adam.eps);
        param.addcdiv_(state.exp_avg, denom, -group.config.lr / bias_correction1);
      });
}

void NativeAdamW::Batch::clear() {
  []<class T>(T& batch) {
    template for (constexpr auto member :
                  std::define_static_array(std::meta::nonstatic_data_members_of(
                      ^^T, std::meta::access_context::current()))) {
      batch.[:member:].clear();
    }
  }(*this);
}

void NativeAdamW::step_group_batched(const Group& group) {
  // Keep device/dtype grouping and all tensor-vector capacities across groups,
  // attempts and activation. Only the current defined gradients enter a batch.
  for (auto& [key, batch] : batches_)
    batch.clear();
  for_each_adamw_grad_state(
      params_, state_, group, backend_, [&](const auto, auto& param, auto grad, auto& state) {
        align_adamw_state_tensors(state.step, state.exp_avg, state.exp_avg_sq, state.max_exp_avg_sq,
                                  grad, param, backend_, group.config.amsgrad);
        auto& batch =
            batches_[{param.device().type(), param.device().index(), param.scalar_type()}];
        batch.params.push_back(param);
        batch.grads.push_back(grad);
        batch.exp_avgs.push_back(state.exp_avg);
        batch.exp_avg_sqs.push_back(state.exp_avg_sq);
        if (group.config.amsgrad)
          batch.max_exp_avg_sqs.push_back(state.max_exp_avg_sq);
        batch.steps.push_back(state.step);
      });
  for (auto& [key, batch] : batches_) {
    if (batch.params.empty())
      continue;
    const auto& config = group.config;
    torch::_foreach_add_(batch.steps, 1.0);
    if (backend_ == NativeOptimizerBackend::fused) {
      at::_fused_adamw_(batch.params, batch.grads, batch.exp_avgs, batch.exp_avg_sqs,
                        batch.max_exp_avg_sqs, batch.steps, config.lr, adam.beta1, adam.beta2,
                        config.weight_decay, adam.eps, config.amsgrad, false, std::nullopt,
                        std::nullopt);
    } else {
      if (config.weight_decay != 0.0) {
        torch::_foreach_mul_(batch.params, 1.0 - config.lr * config.weight_decay);
      }
      torch::_foreach_mul_(batch.exp_avgs, adam.beta1);
      torch::_foreach_add_(batch.exp_avgs, batch.grads, 1.0 - adam.beta1);
      torch::_foreach_mul_(batch.exp_avg_sqs, adam.beta2);
      torch::_foreach_addcmul_(batch.exp_avg_sqs, batch.grads, batch.grads, 1.0 - adam.beta2);
      // Each tensor owns its successful-update age, including delayed gradients and Resume.
      auto correction1 = at::_foreach_pow(adam.beta1, batch.steps);
      auto correction2 = at::_foreach_pow(adam.beta2, batch.steps);
      torch::_foreach_neg_(correction1);
      torch::_foreach_add_(correction1, 1.0);
      torch::_foreach_neg_(correction2);
      torch::_foreach_add_(correction2, 1.0);
      torch::_foreach_sqrt_(correction2);
      if (config.amsgrad) {
        torch::_foreach_maximum_(batch.max_exp_avg_sqs, batch.exp_avg_sqs);
      }
      auto denoms =
          torch::_foreach_sqrt(config.amsgrad ? batch.max_exp_avg_sqs : batch.exp_avg_sqs);
      torch::_foreach_div_(denoms, correction2);
      torch::_foreach_add_(denoms, adam.eps);
      // Fold the first bias correction into the denominator, retaining scalar-list
      // tensor operations and avoiding any device-to-host age read.
      torch::_foreach_mul_(denoms, correction1);
      torch::_foreach_addcdiv_(batch.params, batch.exp_avgs, denoms, -config.lr);
    }
    // Preserve capacity without keeping old gradients or checkpoint state alive.
    batch.clear();
  }
}

template <typename GroupConfig, typename ParamStateT>
void NativeOptimizerStorage<GroupConfig, ParamStateT>::reserve_checkpoint(
    mmltk::backend::ml::cuda::TensorReadbackBuffers& readback, std::size_t first_slot) const {
  std::vector<torch::Tensor> tensors;
  tensors.reserve(state_.size() * state_fields<ParamStateT>.size());
  for (const auto& state : state_)
    visit_state_tensors(
        state, [&](const char*, const torch::Tensor& tensor) { tensors.push_back(tensor); });
  readback.Reserve(tensors, first_slot);
}

template <typename GroupConfig, typename ParamStateT>
void NativeOptimizerStorage<GroupConfig, ParamStateT>::admit_continuation(
    const TrainingScheduleState& schedule) const {
  for (const auto& state : state_) {
    const auto step = [&]() -> std::uint64_t {
      if constexpr (std::same_as<decltype(state.step), torch::Tensor>) {
        const auto value = state.step.defined() ? state.step.template item<double>() : 0.0;
        if (!std::isfinite(value) || value < 0.0 || value >= 0x1p64)
          throw std::invalid_argument("saved optimizer age is out of range");
        return static_cast<std::uint64_t>(value);
      } else
        return static_cast<std::uint64_t>(state.step);
    }();
    if (step > schedule.successful_updates)
      throw std::invalid_argument("saved optimizer age exceeds successful updates");
  }
  if (groups_.size() != schedule.absolute_lrs.size())
    throw std::invalid_argument("saved optimizer scheduler group inventory differs");
  for (std::size_t index = 0; index < groups_.size(); ++index) {
    const auto& config = groups_[index].config;
    if (config.lr != schedule.absolute_lrs[index])
      throw std::invalid_argument("saved optimizer LR differs from held scheduler value");
    if constexpr (std::same_as<GroupConfig, NativeSGDGroupConfig>) {
      if (config.momentum != schedule.held_momentum)
        throw std::invalid_argument("saved SGD momentum differs from held scheduler value");
    } else if constexpr (std::same_as<GroupConfig, NativeMuonGroupConfig>) {
      if (config.use_muon && config.momentum != schedule.held_momentum)
        throw std::invalid_argument("saved Muon momentum differs from held scheduler value");
    }
  }
}

template <typename GroupConfig, typename ParamStateT>
void NativeOptimizerStorage<GroupConfig, ParamStateT>::broadcast_state(
    const DistributedContext& group) {
  std::ostringstream inventory;
  inventory << std::hexfloat;
  for (const auto& entry : groups_) {
    visit_state_fields(entry.config, [&]<auto>(const char*, const auto& value) {
      /// Distinguishes enum settings from direct scalar values in the distributed optimizer
      /// agreement record.
      using T = std::remove_cvref_t<decltype(value)>;
      if constexpr (std::is_enum_v<T>)
        inventory << static_cast<std::underlying_type_t<T>>(value) << ':';
      else
        inventory << value << ':';
    });
  }
  std::vector<torch::Tensor> tensors;
  for (std::size_t index = 0; index < state_.size(); ++index) {
    inventory << params_[index].name << ':';
    visit_state_fields(state_[index], [&]<auto>(const char*, const auto& value) {
      if constexpr (std::same_as<std::remove_cvref_t<decltype(value)>, torch::Tensor>) {
        inventory << value.defined() << ':';
        if (value.defined()) {
          inventory << value.sizes() << ':' << value.scalar_type() << ':';
          if (value.is_cuda())
            tensors.push_back(value);
          else {
            if (value.numel() != 1)
              throw std::invalid_argument("optimizer host state is not a scalar decision");
            inventory << value.template item<double>() << ':';
          }
        }
      } else
        inventory << value << ':';
    });
  }
  agree_training_text(group, "optimizer-state-inventory", inventory.str());
  broadcast_training_tensors(group, tensors);
}
template class NativeOptimizerStorage<NativeAdamWGroupConfig, NativeAdamWParamState>;
template class NativeOptimizerStorage<NativeMuonGroupConfig, NativeMuonParamState>;
template class NativeOptimizerStorage<NativeSGDGroupConfig, NativeSGDParamState>;

namespace {
/// Writes defined optimizer tensors by field name and advances the reserved readback cursor in
/// declaration order.
template <class State>
void write_optimizer_state(torch::serialize::OutputArchive& archive, const State& state,
                           mmltk::backend::ml::cuda::TensorReadbackBuffers& readback,
                           std::size_t& slot) {
  visit_state_tensors(state, [&](const char* name, const torch::Tensor&) {
    archive.write(name, readback.Stage(slot++));
  });
}
}  // namespace

template <class GroupConfig, class ParamStateT>
template <class WriteState>
void NativeOptimizerStorage<GroupConfig, ParamStateT>::write_entries(
    torch::serialize::OutputArchive& archive, WriteState&& write_state) const {
  write_archive_layout_counts(archive, groups_.size(), params_.size());
  write_indexed_optimizer_archive(archive, "group", groups_.size(),
                                  [&](std::size_t index, auto& saved) {
                                    const auto& group = groups_[index];
                                    write_group_config(saved, group.config);
                                    write_group_param_indices(saved, group.param_indices);
                                  });
  write_indexed_optimizer_archive(archive, "param", params_.size(),
                                  [&](std::size_t index, auto& saved) {
                                    write_named_parameter_archive(saved, params_[index].name);
                                    write_state(saved, state_[index], index);
                                  });
}

template <class GroupConfig, class ParamStateT>
template <class AdmitGroup, class ReadState>
void NativeOptimizerStorage<GroupConfig, ParamStateT>::read_entries(
    torch::serialize::InputArchive& archive, std::stop_token stop, Inspection inspection,
    ArchiveErrors errors, AdmitGroup&& admit_group, ReadState&& read_state) {
  /// Selects required inventory readers and indexed entry names during optimizer checkpoint
  /// admission.
  namespace io = mmltk::backend::ml::serialization;
  const auto group_count = io::require_int(archive, "group_count");
  const auto count = io::require_int(archive, "param_count");
  if (inspection) {
    if (count <= 0 || std::cmp_greater(count, inspection->size()) || group_count <= 0 ||
        group_count > count)
      throw std::runtime_error("invalid optimizer inspection inventory");
  } else if (!std::cmp_equal(group_count, groups_.size()) ||
             !std::cmp_equal(count, params_.size())) {
    throw std::runtime_error(errors.layout);
  }
  auto groups = groups_;
  std::vector<bool> assigned;
  if (inspection) {
    groups.resize(group_count);
    assigned.resize(count);
    params_.reserve(count);
  }
  read_indexed_optimizer_archive(
      archive, "group", groups.size(), stop, [&](std::size_t index, auto& saved) {
        auto& group = groups[index];
        auto config = read_group_config(saved, group.config, !inspection);
        admit_group(config, group.config);
        group.config = config;
        const auto size = io::require_int(saved, "param_index_count");
        auto& indices = group.param_indices;
        if (inspection) {
          if (size <= 0 || size > count)
            throw std::runtime_error("invalid optimizer group inventory");
          indices.reserve(size);
        } else if (!std::cmp_equal(size, indices.size()))
          throw std::runtime_error(errors.group_size);
        for (int64_t ordinal = 0; ordinal < size; ++ordinal) {
          if (stop.stop_requested())
            throw ArtifactPublicationCancelled{};
          const auto value =
              io::require_int(saved, io::archive_entry_name("param_index", ordinal).c_str());
          if (inspection) {
            if (value < 0 || value >= count || assigned[value])
              throw std::runtime_error("optimizer groups do not partition the parameter inventory");
            assigned[value] = true;
            indices.push_back(value);
          } else if (!std::cmp_equal(value, indices[ordinal]))
            throw std::runtime_error(errors.group_order);
        }
      });
  if (std::ranges::find(assigned, false) != assigned.end())
    throw std::runtime_error("optimizer group inventory is incomplete");
  if (errors.rates)
    validate_group_rates(groups, stop, errors.rates);
  std::vector<bool> flags;
  if constexpr (std::same_as<GroupConfig, NativeAdamWGroupConfig>) {
    flags = collect_group_param_flags(groups, count,
                                      [](const auto& group) { return group.config.amsgrad; });
  } else if constexpr (std::same_as<GroupConfig, NativeMuonGroupConfig>)
    flags = collect_muon_param_flags(groups, count);
  std::unordered_set<std::string> names;
  std::vector<ParamStateT> states(count);
  read_indexed_optimizer_archive(
      archive, "param", count, stop, [&](std::size_t index, auto& saved) {
        const auto name = io::require_string(saved, "name");
        if (inspection) {
          const auto found = inspection->find(name);
          if (found == inspection->end() || !names.insert(name).second || !found->second.is_cpu())
            throw std::runtime_error("optimizer parameter has no unique CPU model tensor");
          params_.push_back({name, found->second});
        } else if (params_[index].name != name)
          throw std::runtime_error(errors.parameter_order);
        read_state(saved, states[index], params_[index].tensor, !flags.empty() && flags[index]);
      });
  if (stop.stop_requested())
    throw ArtifactPublicationCancelled{};
  if (inspection)
    populate_named_parameter_views(params_, all_params_, all_param_names_,
                                   "invalid CPU checkpoint tensor");
  groups_.swap(groups);
  state_.swap(states);
}

void NativeAdamW::save(torch::serialize::OutputArchive& archive,
                       mmltk::backend::ml::cuda::TensorReadbackBuffers& readback,
                       std::size_t first_slot) const {
  mmltk::backend::ml::serialization::write_string(archive, "format", kNativeAdamWFormat);
  mmltk::backend::ml::serialization::write_int(archive, "format_version",
                                               kNativeAdamWFormatVersion);
  mmltk::backend::ml::serialization::write_string(archive, "backend", backend_name());
  optimizer_constants(archive, adam);
  write_entries(archive, [&](auto& saved, const auto& state, std::size_t) {
    mmltk::backend::ml::serialization::write_int(saved, "initialized", state.step.defined());
    write_optimizer_state(saved, state, readback, first_slot);
    mmltk::backend::ml::serialization::write_int(saved, "has_max_exp_avg_sq",
                                                 state.max_exp_avg_sq.defined() ? 1 : 0);
  });
}

void NativeAdamW::read_checkpoint(torch::serialize::InputArchive& archive, std::stop_token stop,
                                  Inspection inspection) {
  const bool materialize = !inspection;
  validate_optimizer_archive_format(archive, kNativeAdamWFormat, kNativeAdamWFormatVersion,
                                    "AdamW");
  const auto stored_backend = mmltk::backend::ml::serialization::require_string(archive, "backend");
  if (!mmltk::frameworks::reflection::try_enum_from_name<NativeOptimizerBackend>(stored_backend))
    throw std::runtime_error("unknown native AdamW backend in archive: " + stored_backend);
  optimizer_constants(archive, adam,
                      "native AdamW archive hyperparameters do not match the compiled optimizer");
  read_entries(
      archive, stop, inspection,
      {"native AdamW archive layout does not match the current optimizer",
       "native AdamW archive parameter group size does not match the current optimizer",
       "native AdamW archive parameter group order does not match the current optimizer",
       "native AdamW archive parameter order does not match the current model",
       "native AdamW archive parameter group does not match the current optimizer"},
      [materialize](const auto& saved, const auto& admitted) {
        if (materialize && saved.amsgrad != admitted.amsgrad)
          throw std::runtime_error("AdamW AMSGrad differs from admitted policy");
      },
      [&](auto& param_archive, auto& state, const auto& param, bool uses_amsgrad) {
        if (!has_initialized_state(param_archive, param, materialize))
          return;
        auto loaded_step = require_adam_step_tensor(param_archive, param, backend_, materialize);
        auto [loaded_exp_avg, loaded_exp_avg_sq] = read_adam_moments(
            param_archive, param,
            "native AdamW archive tensor shape does not match the current model", materialize);
        const bool has_max_exp_avg_sq = require_optimizer_bool(param_archive, "has_max_exp_avg_sq");
        if (has_max_exp_avg_sq != uses_amsgrad) {
          throw std::runtime_error(
              "native AdamW archive AMSGrad state does not match the current optimizer");
        }
        state.step = std::move(loaded_step);
        state.exp_avg = std::move(loaded_exp_avg);
        state.exp_avg_sq = std::move(loaded_exp_avg_sq);
        if (has_max_exp_avg_sq) {
          state.max_exp_avg_sq = require_parameter_state_tensor(
              param_archive, "max_exp_avg_sq", param,
              "native AdamW archive AMSGrad tensor shape does not match the "
              "current model",
              materialize);
        }
      });
}

NativeMuonWithAuxAdam::NativeMuonWithAuxAdam(std::vector<Group> groups,
                                             std::vector<NamedParameter> params)
    : NativeOptimizerStorage(std::move(groups), std::move(params),
                             "native Muon received an undefined parameter tensor",
                             "native Muon parameter group index is out of range") {
  activate();
}

const char* NativeMuonWithAuxAdam::backend_name() const {
  return native_optimizer_backend_name(NativeOptimizerBackend::eager);
}

void NativeMuonWithAuxAdam::initialize_state() {
  initialize_param_states(
      state_, params_, groups_, [](const auto& group) { return group.config.use_muon; },
      [](ParamState& state, const torch::Tensor& param, const bool use_muon) {
        if (!param.requires_grad() || state.momentum_buffer.defined() || state.exp_avg.defined())
          return;
        if (use_muon) {
          state.momentum_buffer = torch::zeros_like(param);
        } else {
          state.exp_avg = torch::zeros_like(param);
          state.exp_avg_sq = torch::zeros_like(param);
        }
      });
}

void NativeMuonWithAuxAdam::zero_grad(const bool set_to_none) {
  zero_grad_parameters(all_params_, set_to_none);
}

void NativeMuonWithAuxAdam::set_lrs(const std::vector<double>& base_lrs, const double scale) {
  set_scaled_group_lrs(groups_, base_lrs, scale,
                       "native Muon base LR count does not match param group count");
}

void NativeMuonWithAuxAdam::set_muon_momentum(const double momentum) {
  for (auto& group : groups_) {
    if (!group.config.use_muon) {
      continue;
    }
    group.config.momentum = momentum;
  }
}

void NativeMuonWithAuxAdam::step() {
  torch::NoGradGuard no_grad;
  for (const auto& group : groups_) {
    for (const auto index : group.param_indices) {
      auto& param = params_[index].tensor;
      if (!param.requires_grad())
        continue;
      if (!param.is_floating_point() || torch::is_complex(param)) {
        throw std::runtime_error("native Muon requires real floating-point parameters");
      }
      auto grad = param.grad().defined() ? param.grad() : torch::zeros_like(param);
      if (grad.is_sparse()) {
        throw std::runtime_error("native Muon does not support sparse gradients");
      }
      if (grad.device() != param.device() || grad.scalar_type() != param.scalar_type()) {
        grad = align_tensor_like_param(grad, param);
      }
      auto& state = state_[index];
      if (group.config.use_muon) {
        ensure_aligned(state.momentum_buffer, param);
        auto update =
            muon_update(grad, state.momentum_buffer, group.config.momentum, group.config.nesterov);
        if (group.config.weight_decay != 0.0) {
          param.mul_(1.0 - group.config.lr * group.config.weight_decay);
        }
        param.add_(update.reshape_as(param), -group.config.lr);
        continue;
      }
      ensure_aligned(state.exp_avg, param);
      ensure_aligned(state.exp_avg_sq, param);
      ++state.step;
      auto update = adam_update(grad, state.exp_avg, state.exp_avg_sq, state.step);
      if (group.config.weight_decay != 0.0) {
        param.mul_(1.0 - group.config.lr * group.config.weight_decay);
      }
      param.add_(update, -group.config.lr);
    }
  }
}

void NativeMuonWithAuxAdam::save(torch::serialize::OutputArchive& archive,
                                 mmltk::backend::ml::cuda::TensorReadbackBuffers& readback,
                                 std::size_t first_slot) const {
  mmltk::backend::ml::serialization::write_string(archive, "format", kNativeMuonFormat);
  mmltk::backend::ml::serialization::write_int(archive, "format_version", kNativeMuonFormatVersion);
  optimizer_constants(archive, muon);
  const std::vector<bool> use_muon = collect_muon_param_flags(groups_, params_.size());
  write_entries(archive, [&](auto& saved, const auto& state, std::size_t index) {
    mmltk::backend::ml::serialization::write_int(
        saved, "initialized", state.momentum_buffer.defined() || state.exp_avg.defined());
    mmltk::backend::ml::serialization::write_int(saved, "use_muon", use_muon[index] ? 1 : 0);
    if (!use_muon[index])
      mmltk::backend::ml::serialization::write_int(saved, "step", state.step);
    write_optimizer_state(saved, state, readback, first_slot);
  });
}

void NativeMuonWithAuxAdam::read_checkpoint(torch::serialize::InputArchive& archive,
                                            std::stop_token stop, Inspection inspection) {
  const bool materialize = !inspection;
  validate_optimizer_archive_format(archive, kNativeMuonFormat, kNativeMuonFormatVersion, "Muon");
  optimizer_constants(archive, muon,
                      "native Muon archive hyperparameters do not match the compiled optimizer");
  read_entries(
      archive, stop, inspection,
      {"native Muon archive layout does not match the current optimizer",
       "native Muon archive parameter group size does not match the current optimizer",
       "native Muon archive parameter group order does not match the current optimizer",
       "native Muon archive parameter order does not match the current model",
       "native Muon archive parameter group does not match the current optimizer"},
      [materialize](const auto& saved, const auto& admitted) {
        if (materialize &&
            (saved.use_muon != admitted.use_muon || saved.nesterov != admitted.nesterov))
          throw std::runtime_error("Muon routing or Nesterov differs from admitted policy");
      },
      [&](auto& param_archive, auto& state, const auto& param, bool use_muon) {
        if (!has_initialized_state(param_archive, param, materialize))
          return;
        const bool stored_use_muon = require_optimizer_bool(param_archive, "use_muon");
        if (stored_use_muon != use_muon) {
          throw std::runtime_error(
              "native Muon archive parameter routing does "
              "not match the current optimizer");
        }
        if (stored_use_muon) {
          state.momentum_buffer = require_parameter_state_tensor(
              param_archive, "momentum_buffer", param,
              "native Muon archive momentum tensor shape does not match the "
              "current model",
              materialize);
          return;
        }
        const auto step = mmltk::backend::ml::serialization::require_int(param_archive, "step");
        if (step < 0) {
          throw std::runtime_error("native Muon archive step does not match the current optimizer");
        }
        auto [exp_avg, exp_avg_sq] = read_adam_moments(
            param_archive, param,
            "native Muon archive AuxAdam tensor shape does not match the current model",
            materialize);
        state.step = step;
        state.exp_avg = std::move(exp_avg);
        state.exp_avg_sq = std::move(exp_avg_sq);
      });
}

NativeSGD::NativeSGD(std::vector<Group> groups, std::vector<NamedParameter> params)
    : NativeOptimizerStorage(std::move(groups), std::move(params),
                             "native SGD received an undefined tensor",
                             "native SGD group index is out of range") {
  activate();
}

void NativeSGD::zero_grad(bool none) {
  zero_grad_parameters(all_params_, none);
}

void NativeSGD::set_lrs(const std::vector<double>& lrs, double scale) {
  set_scaled_group_lrs(groups_, lrs, scale, "native SGD LR group count differs");
}

void NativeSGD::set_momentum(double momentum) {
  for (auto& group : groups_)
    group.config.momentum = momentum;
}

void NativeSGD::step() {
  torch::NoGradGuard guard;
  for (const auto& group : groups_)
    for (const auto index : group.param_indices) {
      auto& param = params_[index].tensor;
      if (!param.requires_grad() || !param.grad().defined())
        continue;
      if (param.grad().is_sparse() || !param.is_floating_point() || torch::is_complex(param))
        throw std::runtime_error("native SGD requires dense real gradients");
      auto update = group.config.weight_decay == 0
                        ? param.grad()
                        : param.grad().add(param, group.config.weight_decay);
      auto& state = state_[index];
      if (state.step == std::numeric_limits<int64_t>::max())
        throw std::overflow_error("SGD parameter age exhausted");
      if (group.config.momentum != 0) {
        if (!state.momentum_buffer.defined())
          state.momentum_buffer = update.detach().clone();
        else
          state.momentum_buffer.mul_(group.config.momentum).add_(update);
        update = group.config.nesterov ? update.add(state.momentum_buffer, group.config.momentum)
                                       : state.momentum_buffer;
      }
      param.add_(update, -group.config.lr);
      ++state.step;
    }
}

void NativeSGD::save(torch::serialize::OutputArchive& archive,
                     mmltk::backend::ml::cuda::TensorReadbackBuffers& readback,
                     std::size_t slot) const {
  /// Selects archive writers for the SGD format, parameter ages and momentum presence.
  namespace io = mmltk::backend::ml::serialization;
  io::write_string(archive, "format", kNativeSGDFormat);
  io::write_int(archive, "format_version", kNativeSGDFormatVersion);
  write_entries(archive, [&](auto& param, const auto& state, std::size_t) {
    io::write_int(param, "step", state.step);
    io::write_int(param, "has_momentum", state.momentum_buffer.defined());
    write_optimizer_state(param, state, readback, slot);
  });
}

void NativeSGD::read_checkpoint(torch::serialize::InputArchive& archive, std::stop_token stop,
                                Inspection inspection) {
  const bool materialize = !inspection;
  /// Selects the required integer reader for saved SGD parameter ages.
  namespace io = mmltk::backend::ml::serialization;
  validate_optimizer_archive_format(archive, kNativeSGDFormat, kNativeSGDFormatVersion, "SGD");
  read_entries(
      archive, stop, inspection,
      {"native SGD inventory differs", "SGD group size differs", "SGD group order differs",
       "SGD parameter identity differs", nullptr},
      [materialize](const auto& saved, const auto& admitted) {
        if (materialize &&
            (group_role(saved) != group_role(admitted) || saved.nesterov != admitted.nesterov))
          throw std::runtime_error(kInvalidSGDIdentity);
        if (!valid_group_rates(saved))
          throw std::runtime_error("invalid saved SGD group");
      },
      [&](auto& saved, auto& state, const auto& parameter, bool) {
        state.step = io::require_int(saved, "step");
        if (state.step < 0)
          throw std::runtime_error("invalid SGD age");
        const auto has_momentum = require_optimizer_bool(saved, "has_momentum");
        if (has_momentum) {
          if (!state.step)
            throw std::runtime_error("uninitialized SGD parameter has momentum");
          state.momentum_buffer = require_parameter_state_tensor(
              saved, "momentum_buffer", parameter, "invalid SGD momentum tensor", materialize);
        }
      });
}

void NativeOptimizer::clip_grad_norm_(const double max_norm) {
  torch::NoGradGuard guard;
  for (auto& [key, bucket] : gradient_buckets_)
    bucket.clear();
  gradient_norms_.clear();
  for (const auto& parameter : parameters()) {
    const auto& gradient = parameter.grad();
    if (gradient.defined())
      gradient_buckets_[{gradient.device().type(), gradient.device().index(),
                         gradient.scalar_type()}]
          .push_back(gradient);
  }
  std::optional<torch::Device> device;
  for (const auto& [key, gradients] : gradient_buckets_) {
    if (gradients.empty())
      continue;
    if (!device)
      device = gradients.front().device();
    auto local = at::_foreach_norm(gradients, 2.0);
    for (auto& norm : local)
      gradient_norms_.push_back(norm.to(*device));
  }
  if (gradient_norms_.empty())
    return;
  const auto norm = torch::stack(gradient_norms_).norm(2.0);
  const auto coefficient = (max_norm / (norm + 1e-6)).clamp_max(1.0);
  for (auto& [key, gradients] : gradient_buckets_) {
    if (!gradients.empty())
      torch::_foreach_mul_(gradients, coefficient.to(gradients.front().device()));
    gradients.clear();
  }
  gradient_norms_.clear();
}

void NativeOptimizer::activate() {
  std::visit([](auto& optimizer) { optimizer.activate(); }, storage_);
}

void NativeOptimizer::admit_continuation(const TrainingScheduleState& schedule) const {
  std::visit([&](const auto& optimizer) { optimizer.admit_continuation(schedule); }, storage_);
}

void NativeOptimizer::broadcast_state(const DistributedContext& group) {
  // CLEANUP-IGNORE: CPD spans independent variant operations and getters; broadcasting, eligible tensors and active tensors are different APIs.
  std::visit([&](auto& optimizer) { optimizer.broadcast_state(group); }, storage_);
}

const std::vector<torch::Tensor>& NativeOptimizer::eligible_parameters() const {
  return std::visit(
      [](const auto& optimizer) -> const std::vector<torch::Tensor>& {
        return optimizer.eligible_parameters();
      },
      storage_);
}

const std::vector<std::string>& NativeOptimizer::eligible_parameter_names() const {
  return std::visit(
      [](const auto& optimizer) -> const std::vector<std::string>& {
        return optimizer.eligible_parameter_names();
      },
      storage_);
}

TrainOptimizerKind NativeOptimizer::kind() const {
  return std::visit([]<class Optimizer>(const Optimizer&) { return Optimizer::kind; }, storage_);
}

std::string_view NativeOptimizer::kind_name() const {
  return cli_enum_spelling(kind());
}

NativeOptimizer NativeOptimizer::stage_load(torch::serialize::InputArchive& archive,
                                            std::span<const std::uint8_t> active) const {
  NativeOptimizer candidate = *this;
  if (!active.empty())
    std::visit([&](auto& optimizer) { optimizer.bind_admission(active); }, candidate.storage_);
  candidate.load(archive);
  return candidate;
}

void NativeOptimizer::commit(NativeOptimizer candidate) noexcept {
  std::visit(
      [&](auto& optimizer) {
        /// Identifies the matching concrete candidate required when installing a staged optimizer.
        using Type = std::remove_cvref_t<decltype(optimizer)>;
        optimizer.commit(std::get<Type>(std::move(candidate.storage_)));
      },
      storage_);
}

const char* NativeOptimizer::backend_name() const {
  return std::visit([](const auto& optimizer) { return optimizer.backend_name(); }, storage_);
}

std::vector<torch::Tensor>& NativeOptimizer::parameters() {
  return std::visit(
      [](auto& optimizer) -> std::vector<torch::Tensor>& { return optimizer.parameters(); },
      storage_);
}

const std::vector<torch::Tensor>& NativeOptimizer::parameters() const {
  return std::visit(
      [](const auto& optimizer) -> const std::vector<torch::Tensor>& {
        return optimizer.parameters();
      },
      storage_);
}

const std::vector<std::string>& NativeOptimizer::parameter_names() const {
  return std::visit(
      [](const auto& optimizer) -> const std::vector<std::string>& {
        return optimizer.parameter_names();
      },
      storage_);
}

void NativeOptimizer::zero_grad(const bool set_to_none) {
  std::visit([&](auto& optimizer) { optimizer.zero_grad(set_to_none); }, storage_);
}

void NativeOptimizer::set_lrs(const std::vector<double>& base_lrs, const double scale) {
  std::visit([&](auto& optimizer) { optimizer.set_lrs(base_lrs, scale); }, storage_);
}

void NativeOptimizer::set_momentum(const double momentum) {
  std::visit(
      [&](auto& optimizer) {
        /// Chooses the concrete optimizer’s momentum policy at compile time.
        using Optimizer = std::decay_t<decltype(optimizer)>;
        if constexpr (std::is_same_v<Optimizer, NativeMuonWithAuxAdam>) {
          optimizer.set_muon_momentum(momentum);
        } else if constexpr (std::is_same_v<Optimizer, NativeSGD>) {
          optimizer.set_momentum(momentum);
        } else {
          static_assert(std::same_as<Optimizer, NativeAdamW>);
        }
      },
      storage_);
}

void NativeOptimizer::step() {
  std::visit([](auto& optimizer) { optimizer.step(); }, storage_);
}

void NativeOptimizer::reserve_checkpoint(mmltk::backend::ml::cuda::TensorReadbackBuffers& readback,
                                         std::size_t first_slot) const {
  std::visit([&](const auto& optimizer) { optimizer.reserve_checkpoint(readback, first_slot); },
             storage_);
}

void NativeOptimizer::save(torch::serialize::OutputArchive& archive,
                           mmltk::backend::ml::cuda::TensorReadbackBuffers& readback,
                           std::size_t first_slot) const {
  std::visit([&](const auto& optimizer) { optimizer.save(archive, readback, first_slot); },
             storage_);
}

void NativeOptimizer::load(torch::serialize::InputArchive& archive) {
  std::visit([&](auto& optimizer) { optimizer.load(archive); }, storage_);
}

bool is_encoder_param(std::string_view name) {
  return name.find("backbone.0.encoder") != std::string_view::npos;
}

/// Recognizes backbone-specific encoder names exempt from weight decay.
bool encoder_zero_weight_decay(std::string_view name, BackboneKind family) {
  if (family == BackboneKind::PeCoreTiny)
    return name.find("pos_embed") != std::string_view::npos ||
           name.find("rel_pos") != std::string_view::npos ||
           name.find("bias") != std::string_view::npos ||
           name.find("norm") != std::string_view::npos ||
           name.find("cls_token") != std::string_view::npos ||
           name.find("reg_token") != std::string_view::npos ||
           name.find("patch_embed") != std::string_view::npos;
  return name.find("gamma") != std::string_view::npos ||
         name.find("bias") != std::string_view::npos ||
         name.find("norm") != std::string_view::npos ||
         name.find("embeddings") != std::string_view::npos ||
         name.find("position_embeddings") != std::string_view::npos ||
         name.find("rel_pos") != std::string_view::npos;
}

/// Maps embeddings to zero, numbered nonresidual blocks to one-based depth and remaining parameters
/// to the final level.
int encoder_layer_id(std::string_view name, BackboneKind kind, int depth) {
  if (kind == BackboneKind::PeCoreTiny && (name.find(".pos_embed") != std::string_view::npos ||
                                           name.find(".patch_embed") != std::string_view::npos ||
                                           name.find(".cls_token") != std::string_view::npos ||
                                           name.find(".reg_token") != std::string_view::npos))
    return 0;
  if (name.find("embeddings") != std::string_view::npos) {
    return 0;
  }
  const auto layer_marker =
      kind == BackboneKind::PeCoreTiny ? std::string_view(".blocks.") : std::string_view(".layer.");
  const auto layer_pos = name.find(layer_marker);
  if (layer_pos != std::string_view::npos && name.find(".residual.") == std::string_view::npos) {
    const auto digits_pos = layer_pos + layer_marker.size();
    size_t digits_len = 0;
    while (digits_pos + digits_len < name.size() &&
           std::isdigit(static_cast<unsigned char>(name[digits_pos + digits_len]))) {
      ++digits_len;
    }
    if (digits_len > 0) {
      return std::stoi(std::string(name.substr(digits_pos, digits_len))) + 1;
    }
  }
  return depth + 1;
}

/// Applies layer decay and two component factors to encoder rates, one component factor to decoder
/// rates and the base rate elsewhere.
double parameter_lr(std::string_view name, const TrainRequest& options,
                    const BackboneConfig& backbone) {
  if (is_encoder_param(name)) {
    const int depth =
        backbone.features.back() + (backbone.kind == BackboneKind::PeCoreTiny ? 2 : 1);
    const int layer_id = encoder_layer_id(name, backbone.kind, depth);
    return options.recipe.lr_encoder *
           std::pow(options.recipe.encoder_layer_decay, static_cast<double>(depth + 1 - layer_id)) *
           options.recipe.lr_component_decay * options.recipe.lr_component_decay;
  }
  if (name.find("transformer.decoder") != std::string_view::npos) {
    return options.recipe.lr * options.recipe.lr_component_decay;
  }
  return options.recipe.lr;
}

/// Returns zero for exempt encoder parameters and the configured decay otherwise.
double parameter_weight_decay(std::string_view name, const TrainRequest& options,
                              const BackboneConfig& backbone) {
  if (is_encoder_param(name)) {
    return encoder_zero_weight_decay(name, backbone.kind) ? 0.0 : options.recipe.weight_decay;
  }
  return options.recipe.weight_decay;
}

OptimizerBuildResult build_optimizer(
    const torch::OrderedDict<std::string, torch::Tensor>& parameters, const TrainRequest& options,
    const BackboneConfig& backbone) {
  /// Groups parameters by rate, decay, update route and scheduler role while distinguishing signed
  /// zeros and ignoring NaN payloads.
  struct GroupKey {
    /// Encodes the group learning rate as a normalized floating-point bit pattern.
    std::uint64_t lr;
    /// Encodes the group decay coefficient with signed zero preserved.
    std::uint64_t weight_decay;
    /// Separates orthogonalized updates from auxiliary Adam updates.
    bool use_muon;
    /// Separates bias warmup from ordinary scheduling where required.
    TrainingGroupRole role;
    /// Requires all four grouping attributes to agree exactly.
    bool operator==(const GroupKey&) const = default;
  };

  const auto scalar_key = [](double value) noexcept {
    // The original formatted keys preserved signed zero and ignored NaN payloads.
    if (std::isnan(value))
      value = std::copysign(std::numeric_limits<double>::quiet_NaN(), value);
    return std::bit_cast<std::uint64_t>(value);
  };

  /// Provides hashing for the parameter-to-group lookup assembled during optimizer construction.
  struct GroupHash {
    /// Combines rotated rate and decay bits with the role and update route for group lookup.
    std::size_t operator()(const GroupKey& key) const noexcept {
      return std::rotl(key.lr, 17) ^ std::rotl(key.weight_decay, 37) ^
             (std::uint64_t{std::to_underlying(key.role)} << 1U) ^ key.use_muon;
    }
  };

  return dispatch_optimizer(
      options.recipe.optimizer, [&]<class Optimizer>() -> OptimizerBuildResult {
        std::unordered_map<GroupKey, std::size_t, GroupHash> group_index;
        std::vector<typename Optimizer::Group> groups;
        std::vector<typename Optimizer::NamedParameter> named_params;
        std::vector<double> base_lrs;
        std::vector<TrainingGroupRole> roles;
        named_params.reserve(parameters.size());
        for (const auto& item : parameters) {
          const auto& param = item.value();
          if (!param.is_floating_point())
            continue;
          const double lr = parameter_lr(item.key(), options, backbone);
          const double weight_decay = parameter_weight_decay(item.key(), options, backbone);
          const bool use_muon = Optimizer::kind == TrainOptimizerKind::Muon &&
                                muon_parameter_eligible(item.key(), param);
          const auto role = Optimizer::kind == TrainOptimizerKind::SGD &&
                                    item.key().find("bias") != std::string::npos
                                ? TrainingGroupRole::Bias
                                : TrainingGroupRole::Ordinary;
          const auto [found, inserted] = group_index.try_emplace(
              GroupKey{scalar_key(lr), scalar_key(weight_decay), use_muon, role}, groups.size());
          if (inserted) {
            const auto config = [&] {
              if constexpr (Optimizer::kind == TrainOptimizerKind::SGD)
                return NativeSGDGroupConfig{lr, weight_decay, options.recipe.momentum,
                                            options.recipe.nesterov, role};
              else if constexpr (Optimizer::kind == TrainOptimizerKind::Muon)
                return NativeMuonGroupConfig{lr, weight_decay, options.recipe.momentum, use_muon,
                                             true};
              else {
                static_assert(Optimizer::kind == TrainOptimizerKind::AdamW);
                return NativeAdamWGroupConfig{lr, weight_decay, false};
              }
            }();
            groups.push_back({config, {}});
            base_lrs.push_back(config.lr);
            roles.push_back(group_role(config));
          }
          named_params.push_back({item.key(), param});
          groups[found->second].param_indices.push_back(named_params.size() - 1);
        }
        if (groups.empty())
          throw std::runtime_error("RF-DETR runtime found no trainable parameters");
        const auto construct = [&](auto... backend) -> OptimizerBuildResult {
          return {
            NativeOptimizer(Optimizer(std::move(groups), std::move(named_params), backend...)),
            std::move(base_lrs), std::move(roles)};
        };
        if constexpr (Optimizer::kind == TrainOptimizerKind::AdamW)
          return construct(adamw_backend(named_params, options.fused_optimizer));
        else
          return construct();
      });
}
}  // namespace mmltk::backend::models::rfdetr

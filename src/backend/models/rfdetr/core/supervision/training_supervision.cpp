#include "training_supervision.h"
#include "criterion_terms.h"
#include <meta>
#include "layers/detail/linear.h"
#include "training_mask_loss.h"
#include "detection/detail/detection_sampling.h"
#include <ATen/Context.h>
#include <ATen/autocast_mode.h>
#include <ATen/CPUGeneratorImpl.h>
#include "detection/detail/semantic_sampling.h"
#include <ATen/TensorIndexing.h>
#include <ATen/cuda/CUDAGeneratorImpl.h>
#include <c10/cuda/CUDAGuard.h>
#include <c10/cuda/CUDAFunctions.h>
#include <c10/cuda/CUDAStream.h>
#include <cuda_runtime.h>
#include <torch/nn/functional/activation.h>
#include <torch/nn/functional/loss.h>
#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>
#include "detection/detail/detection_geometry.h"
#include "backend/ml/cuda/torch_autocast_scope.h"
#include "common/math/checked_arithmetic.h"
import mmltk.common.logging.profile_utils;

namespace mmltk::backend::models::rfdetr {
namespace {
/// Provides slice operations for selecting grouped predictions and retained supervision features.
using namespace torch::indexing;
/// Supplies numerically stable activation primitives for the training objectives.
namespace F = torch::nn::functional;

/// Returns negative and positive sigmoid focal penalties with squared modulation for each class
/// logit.
std::pair<torch::Tensor, torch::Tensor> focal_classification_terms(const torch::Tensor& logits,
                                                                   const double alpha) {
  const auto probability = logits.sigmoid();
  const auto negative = (1.0 - alpha) * probability.square() * F::softplus(logits);
  const auto positive = alpha * (1.0 - probability).square() * F::softplus(-logits);
  return {negative, positive};
}

/// Replaces invalid padded entries in all supplied terms with zeros using a shared validity mask.
template <class... Terms>
void zero_invalid_terms(const torch::Tensor& valid, Terms&... terms) {
  ((terms = torch::where(valid, terms, torch::zeros_like(terms))), ...);
}

/// Accumulates only the canonical detection components, leaving mask contributions to their own
/// reduction.
void add_detection_losses(TrainingLoss& result, const TrainingLoss& terms) {
  CriterionSchema::visit_components<TrainingLossComponents>(
      [&]<auto, std::meta::info Field, CriterionDomain Domain> {
        if constexpr (Domain == CriterionDomain::Detection)
          result.[:Field:] = result.[:Field:] + terms.[:Field:];
      });
}

/// Initializes classification and box components from a shared gradient-connected zero tensor.
TrainingLossComponents detection_zeros(const torch::Tensor& zero) {
  TrainingLossComponents result;
  CriterionSchema::visit_components<TrainingLossComponents>(
      [&]<auto, std::meta::info Field, CriterionDomain Domain> {
        if constexpr (Domain == CriterionDomain::Detection)
          result.[:Field:] = zero;
      });
  return result;
}

/// Labels the time spent encoding and projecting ground-truth probes.
constexpr const char* kGtProjectionMetric = "rfdetr.supervision.match_free.gt_projection_gpu_ns";
/// Labels the target-to-query affinity computation in supervision profiles.
constexpr const char* kAffinityMetric = "rfdetr.supervision.match_free.affinity_gpu_ns";
/// Identifies the measured cost of selecting and normalizing sparse correspondences.
constexpr const char* kSparseMetric = "rfdetr.supervision.match_free.sparse_gpu_ns";
/// Identifies profile measurements of Cartesian detection cost construction.
constexpr const char* kBroadcastCostMetric = "rfdetr.supervision.match_free.broadcast_cost_gpu_ns";
/// Names the measured reduction of correspondence-weighted training terms.
constexpr const char* kObjectiveMetric = "rfdetr.supervision.match_free.objective_gpu_ns";
/// Attributes timing samples to target perturbation and denoising query construction.
constexpr const char* kDenoisingPrepareMetric = "rfdetr.supervision.dn.prepare_gpu_ns";
/// Attributes timing samples to decoder execution with denoising queries.
constexpr const char* kDenoisingDecoderMetric = "rfdetr.supervision.dn.decoder_gpu_ns";
/// Labels the cost of direct denoising reconstruction supervision.
constexpr const char* kDenoisingObjectiveMetric = "rfdetr.supervision.dn.objective_gpu_ns";
/// Identifies whole supervised-step intervals in the profiling output.
constexpr const char* kSupervisedStepMetric = "rfdetr.train.supervised_step_gpu_ns";
/// Identifies the measured criterion interval within a supervised training step.
constexpr const char* kCriterionMetric = "rfdetr.supervision.criterion_gpu_ns";

/// Mixes an operation tag into a seed to keep independent supervision draws reproducible.
std::uint64_t tagged_seed(std::uint64_t seed, const std::uint64_t tag) {
  seed ^= tag + 0x9e3779b97f4a7c15ULL + (seed << 6U) + (seed >> 2U);
  seed ^= seed >> 30U;
  seed *= 0xbf58476d1ce4e5b9ULL;
  seed ^= seed >> 27U;
  seed *= 0x94d049bb133111ebULL;
  return seed ^ (seed >> 31U);
}

/// Derives fallback noise randomness from the request seed, epoch and batch sequence independently
/// of rank.
std::uint64_t denoising_step_seed(const TrainingStepIdentity& identity) {
  auto seed = tagged_seed(identity.seed, 0x444e5f53544550ULL);
  seed = tagged_seed(seed, identity.epoch);
  return tagged_seed(seed, identity.batch_sequence);
}

/// Initializes linear weights and optional bias uniformly within inverse-square-root input width
/// using a private CPU generator.
void initialize_linear(torch::nn::Linear& linear, const std::uint64_t seed) {
  auto generator = at::detail::createCPUGenerator(seed);
  const double bound = 1.0 / std::sqrt(static_cast<double>(linear->weight.size(1)));
  linear->weight.uniform_(-bound, bound, generator);
  if (linear->bias.defined()) {
    linear->bias.uniform_(-bound, bound, generator);
  }
}

/// Draws embedding weights from a standard normal distribution with a dedicated seeded CPU
/// generator.
void initialize_embedding(torch::nn::Embedding& embedding, const std::uint64_t seed) {
  auto generator = at::detail::createCPUGenerator(seed);
  embedding->weight.normal_(0.0, 1.0, generator);
}

/// Creates a zero-scaled autograd dependency using a scalar view or an empty reduction.
torch::Tensor scalar_edge(const torch::Tensor& tensor) {
  if (tensor.numel() == 0)
    return tensor.sum() * 0.0F;
  auto scalar = tensor;
  // Select views rather than flattening potentially strided query slices.
  for (int64_t dimension = tensor.dim(); dimension > 0; --dimension)
    scalar = scalar.select(0, 0);
  return scalar * 0.0F;
}

/// Checks injected noise for the expected shape, device and type, requiring alternative classes
/// only for multiclass targets.
void require_denoising_variates(const DenoisingVariates& variates,
                                const std::vector<int64_t>& slot_shape, const torch::Device& device,
                                const int64_t object_classes) {
  const std::vector<int64_t> coordinate_shape{slot_shape[0], slot_shape[1], slot_shape[2], 2};
  const auto require = [&](const torch::Tensor& tensor, const std::vector<int64_t>& expected,
                           const c10::ScalarType dtype, const char* name) {
    if (!tensor.defined() || tensor.sizes().vec() != expected || tensor.device() != device ||
        tensor.scalar_type() != dtype) {
      throw std::runtime_error(std::string("invalid injected DN ") + name + " variates");
    }
  };
  require(variates.center, coordinate_shape, torch::kFloat32, "center");
  require(variates.size, coordinate_shape, torch::kFloat32, "size");
  require(variates.label_flip, slot_shape, torch::kFloat32, "label-flip");
  if (object_classes > 1) {
    require(variates.other_label, slot_shape, torch::kInt64, "other-label");
  }
}

/// Visits the main Match-Free layer and, with auxiliary loss enabled, intermediate layers and any
/// two-stage encoder output.
void for_each_match_free_layer(const ModelOutputs& outputs, const NativeRfDetrConfig& config,
                               auto&& visit) {
  outputs.for_each_layer([&](CriterionLayer identity, const OutputLayer& layer) {
    /// Names the layer kinds used when restricting Match-Free supervision to enabled branches.
    using enum CriterionLayer::Kind;
    if (identity.kind() != Main && !config.aux_loss)
      return;
    if (identity.kind() == Encoder && !config.two_stage)
      return;
    visit(identity, layer);
  });
}
}  // namespace

void TrainingSupervisionImpl::configure_compilation(bool training, bool selective) noexcept {
  selective_[training ? 1 : 0] = selective;
}

const torch::Tensor& TrainingSupervisionImpl::dummy_box(const torch::Device& device) {
  // Immutable runtime scratch, deliberately absent from registered buffers and
  // checkpoints. The synchronous initial literal transfer completes publication.
  if (!dummy_box_.defined() || dummy_box_.device() != device)
    dummy_box_ = torch::tensor({0.5F, 0.5F, 0.25F, 0.25F},
                               torch::TensorOptions().dtype(torch::kFloat32).device(device));
  if (device.is_cuda())
    dummy_box_.record_stream(c10::cuda::getCurrentCUDAStream(device.index()));
  return dummy_box_;
}

/// Owns the per-call rectangular target layout independently of reusable construction scratch.
struct TrainingSupervisionImpl::PaddedTargets {
  /// Stores per-image int64 class indices, substituting zero in inactive rows.
  torch::Tensor labels;
  /// Stores normalized float boxes with a finite dummy box in each padded slot.
  torch::Tensor boxes;
  /// Identifies actual image targets within the common padded width.
  torch::Tensor valid;
  /// Maps gathered target slots back to the physical inventory, meaningful for valid rows.
  torch::Tensor indices;
  /// Gives the largest number of targets in any image, zero for empty batches.
  int64_t maximum_count = 0;
};

/// Reuses source arrays used to construct denoising layouts without retaining returned graph
/// tensors.
struct TrainingSupervisionImpl::DenoisingScratch {
  /// Checks padding extent, resets scratch on device changes and grows positions and optional CPU
  /// metadata as needed.
  void ensure(const torch::Device& requested_device, const int64_t batch,
              const int64_t maximum_count) {
    static_cast<void>(mmltk::common::math::checked_multiply(
        static_cast<std::uint64_t>(batch), static_cast<std::uint64_t>(maximum_count),
        "RF-DETR DN padding extent overflow"));
    if (!device || *device != requested_device) {
      device = requested_device;
      batch_capacity = 0;
      target_capacity = 0;
      positions = torch::Tensor{};
      host_counts = torch::Tensor{};
      host_offsets = torch::Tensor{};
    }
    const auto integer_options =
        torch::TensorOptions().dtype(torch::kInt64).device(requested_device);
    if (maximum_count > target_capacity) {
      positions = torch::arange(maximum_count, integer_options);
      target_capacity = maximum_count;
    }
    if (requested_device.is_cpu() && batch > batch_capacity) {
      host_counts = torch::empty({batch}, integer_options);
      host_offsets = torch::empty({batch}, integer_options);
      batch_capacity = batch;
    }
  }

  /// Returns the leading position indices up to the current padded target width.
  [[nodiscard]] torch::Tensor slot_positions(const int64_t maximum_count) const {
    return positions.narrow(0, 0, maximum_count);
  }

  /// Identifies the device for which the reusable source arrays were created.
  std::optional<torch::Device> device;
  /// Tracks the number of CPU image metadata rows available without growth.
  int64_t batch_capacity = 0;
  /// Tracks the number of target positions available before reallocating the index sequence.
  int64_t target_capacity = 0;
  /// Stores consecutive target slot indices on the selected device.
  torch::Tensor positions;
  /// Stages per-image CPU target counts when device tensors are unavailable.
  torch::Tensor host_counts;
  /// Stages per-image CPU offsets for physical target lookup.
  torch::Tensor host_offsets;
};

/// Owns bounded CUDA event pairs and tracks asynchronous measurement progress for a supervision
/// lane.
struct TrainingSupervisionImpl::TimingState {
  /// Identifies the profiled operation associated with an event pair.
  enum class Stage : std::uint8_t {
    /// Measures encoding and projection of targets into query comparison space.
    GroundTruthProjection,
    /// Measures scaled similarities and normalization over query candidates.
    Affinity,
    /// Measures conversion of dense probabilities to sparse correspondence weights.
    Sparse,
    /// Measures construction of pairwise class and box penalties.
    BroadcastCost,
    /// Measures reduction of pairwise terms under the learned correspondence weights.
    Objective,
    /// Measures generation of noisy decoder inputs and their clean supervision layout.
    DenoisingPrepare,
    /// Measures the decoder interval for batches containing noisy queries.
    DenoisingDecoder,
    /// Measures direct class, box and optional mask reconstruction.
    DenoisingObjective,
    /// Measures the enclosing supervised training step.
    SupervisedStep,
    /// Measures the criterion interval separately from the complete supervised step.
    Criterion,
  };
  /// Tracks whether a CUDA timing pair can be acquired, closed or harvested.
  enum class LeaseState : std::uint8_t {
    /// Allows immediate reuse of both events for another measurement.
    Free,
    /// Marks an interval with a recorded start and no submitted stop.
    Recording,
    /// Indicates that stop was recorded and completion may be queried without blocking.
    Pending,
    /// Quarantines a timing pair after an event operation failed.
    Failed,
  };

  /// Couples two reusable CUDA events with their measured operation and lifecycle.
  struct Slot {
    /// Marks the beginning of the measured work on the current CUDA stream.
    cudaEvent_t start = nullptr;
    /// Marks the end event queried for asynchronous measurement availability.
    cudaEvent_t stop = nullptr;
    /// Routes elapsed time to the profile counter for the operation that acquired the pair.
    Stage stage = Stage::GroundTruthProjection;
    /// Controls reuse so pending event timestamps remain intact until harvesting.
    LeaseState state = LeaseState::Free;
  };

  /// Allocates the fixed event inventory on the requested device and cleans up partially created
  /// pairs on failure.
  TimingState(const c10::DeviceIndex device, const std::size_t loss_capacity,
              const std::size_t lease_capacity)
      : device_id(device), maximum_accumulated_losses(loss_capacity), slots(lease_capacity) {
    c10::cuda::CUDAGuard guard(static_cast<c10::DeviceIndex>(device_id));
    try {
      for (auto& slot : slots) {
        if (cudaEventCreate(&slot.start) != cudaSuccess ||
            cudaEventCreate(&slot.stop) != cudaSuccess) {
          throw std::runtime_error("failed to create RF-DETR supervision timing events");
        }
      }
    } catch (...) {
      release_events();
      throw;
    }
  }

  /// Selects the owning CUDA device before disposing of its profiling events.
  ~TimingState() {
    c10::cuda::CUDAGuard guard(static_cast<c10::DeviceIndex>(device_id));
    release_events();
  }

private:
  /// Destroys every successfully created event without throwing during teardown.
  void release_events() noexcept {
    for (auto& slot : slots) {
      if (slot.start != nullptr) {
        static_cast<void>(cudaEventDestroy(slot.start));
      }
      if (slot.stop != nullptr) {
        static_cast<void>(cudaEventDestroy(slot.stop));
      }
    }
  }

public:
  /// Checks whether an existing timing pool covers the same device and accumulation capacity.
  [[nodiscard]] bool matches(const c10::DeviceIndex device,
                             const std::size_t loss_capacity) const noexcept {
    return device_id == device && maximum_accumulated_losses == loss_capacity;
  }

  /// Counts all slots unavailable for immediate reuse including recording and pending pairs.
  [[nodiscard]] std::size_t outstanding() const noexcept { return slots.size() - free_count; }

  /// Records a start event in the next available slot and throws on exhaustion or CUDA failure.
  Slot& begin(const Stage stage) {
    c10::cuda::CUDAGuard guard(static_cast<c10::DeviceIndex>(device_id));
    for (std::size_t offset = 0; offset < slots.size(); ++offset) {
      const std::size_t index = (next_slot + offset) % slots.size();
      auto& slot = slots[index];
      if (slot.state == LeaseState::Free) {
        if (cudaEventRecord(slot.start, c10::cuda::getCurrentCUDAStream(device_id).stream()) !=
            cudaSuccess) {
          slot.state = LeaseState::Failed;
          --free_count;
          throw std::runtime_error("failed to record RF-DETR supervision timing start");
        }
        slot.stage = stage;
        slot.state = LeaseState::Recording;
        --free_count;
        next_slot = (index + 1) % slots.size();
        return slot;
      }
    }
    throw std::runtime_error("RF-DETR supervision timing lease capacity exhausted");
  }

  /// Requires an active recording and submits its stop event for deferred readback.
  void end(Slot& slot) {
    c10::cuda::CUDAGuard guard(static_cast<c10::DeviceIndex>(device_id));
    if (slot.state != LeaseState::Recording) {
      throw std::runtime_error("RF-DETR supervision timing lease is not recording");
    }
    if (cudaEventRecord(slot.stop, c10::cuda::getCurrentCUDAStream(device_id).stream()) !=
        cudaSuccess) {
      slot.state = LeaseState::Failed;
      throw std::runtime_error("failed to record RF-DETR supervision timing stop");
    }
    slot.state = LeaseState::Pending;
  }

  /// Brackets a callable with event recording and closes any still-recording interval on
  /// exceptions.
  template <class Operation>
  decltype(auto) measure(const Stage stage, Operation&& operation) {
    auto& slot = begin(stage);
    try {
      if constexpr (std::is_void_v<std::invoke_result_t<Operation&&>>) {
        std::forward<Operation>(operation)();
        end(slot);
        return;
      } else {
        decltype(auto) result = std::forward<Operation>(operation)();
        end(slot);
        return result;
      }
    } catch (...) {
      if (slot.state == LeaseState::Recording) {
        end(slot);
      }
      throw;
    }
  }

  /// Queries pending intervals without waiting, reports elapsed nanoseconds and rejects failed
  /// event leases.
  [[nodiscard]] SupervisionTimingHandoff harvest() {
    c10::cuda::CUDAGuard guard(static_cast<c10::DeviceIndex>(device_id));
    SupervisionTimingHandoff handoff;
    for (auto& slot : slots) {
      if (slot.state == LeaseState::Failed) {
        throw std::runtime_error("RF-DETR supervision timing contains a failed lease");
      }
      if (slot.state != LeaseState::Pending) {
        continue;
      }
      const auto query = cudaEventQuery(slot.stop);
      if (query == cudaErrorNotReady) {
        continue;
      }
      if (query != cudaSuccess) {
        slot.state = LeaseState::Failed;
        throw std::runtime_error("failed to query RF-DETR supervision timing event");
      }
      float milliseconds = 0.0F;
      if (cudaEventElapsedTime(&milliseconds, slot.start, slot.stop) != cudaSuccess) {
        slot.state = LeaseState::Failed;
        throw std::runtime_error("failed to read RF-DETR supervision timing event");
      }
      mmltk::common::logging::profile_add_value(
          metric_name(slot.stage),
          static_cast<std::uint64_t>(std::llround(static_cast<double>(milliseconds) * 1.0e6)));
      slot.state = LeaseState::Free;
      ++free_count;
      ++handoff.completed_leases;
    }
    handoff.outstanding_leases = outstanding();
    return handoff;
  }

  // CLEANUP-IGNORE: Timing stages and ONNX tensor types are unrelated exhaustive domain mappings.
  /// Maps each timing stage to its profiling counter and rejects unknown stages.
  static const char* metric_name(const Stage stage) {
    switch (stage) {
      // CLEANUP-IGNORE: These timing cases map metrics, not ONNX serialization constants.
      case Stage::GroundTruthProjection:
        return kGtProjectionMetric;
      case Stage::Affinity:
        return kAffinityMetric;
      case Stage::Sparse:
        return kSparseMetric;
      case Stage::BroadcastCost:
        return kBroadcastCostMetric;
      case Stage::Objective:
        return kObjectiveMetric;
      case Stage::DenoisingPrepare:
        return kDenoisingPrepareMetric;
      case Stage::DenoisingDecoder:
        return kDenoisingDecoderMetric;
      case Stage::DenoisingObjective:
        return kDenoisingObjectiveMetric;
      case Stage::SupervisedStep:
        return kSupervisedStepMetric;
      case Stage::Criterion:
        return kCriterionMetric;
    }
    throw std::runtime_error("unknown RF-DETR supervision timing stage");
  }

  /// Fixes the GPU on which the event inventory is created and consumed.
  c10::DeviceIndex device_id = -1;
  /// Records the loss accumulation capacity used to size the timing pool.
  std::size_t maximum_accumulated_losses = 0;
  /// Retains all event pairs at fixed addresses for active interval references.
  std::vector<Slot> slots;
  /// Counts timing pairs that can immediately accept another start event.
  std::size_t free_count = slots.size();
  /// Indicates the first position to examine on the next circular slot search.
  std::size_t next_slot = 0;
  /// Borrows the open decoder timing pair until denoising execution finishes.
  Slot* active_denoising_decoder = nullptr;
  /// Borrows the step-level pair across the supervised training scope.
  Slot* active_supervised_step = nullptr;
  /// Borrows the open criterion pair until its matching end call.
  Slot* active_criterion = nullptr;
};

/// Projects targets or query features through independent two-layer ReLU probe networks.
class TrainingSupervisionImpl::ProbeMlpImpl final : public torch::nn::Module {
public:
  /// Registers input-to-hidden and hidden-to-hidden projections under their checkpoint names.
  ProbeMlpImpl(const int64_t input_width, const int64_t hidden_width)
      : linear1(register_module(std::string(detail::kProbeInputLayer),
                                torch::nn::Linear(input_width, hidden_width))),
        linear2(register_module("linear2", torch::nn::Linear(hidden_width, hidden_width))) {}

  /// Maps arbitrary input features through a rectified hidden layer and final projection.
  torch::Tensor forward(const torch::Tensor& input) {
    return detail::linear_forward(*linear2, torch::relu(detail::linear_forward(*linear1, input)));
  }

  /// Combines the selected class-weight column with projected box coordinates without materializing
  /// one-hot labels.
  torch::Tensor forward_ground_truth(const torch::Tensor& labels, const torch::Tensor& boxes,
                                     const int64_t object_classes) {
    const auto class_weights = linear1->weight.slice(1, 0, object_classes).transpose(0, 1);
    auto first = class_weights.index({labels});
    first =
        first +
        torch::matmul(boxes,
                      linear1->weight.slice(1, object_classes, object_classes + 4).transpose(0, 1));
    if (linear1->bias.defined()) {
      first = first + linear1->bias;
    }
    return detail::linear_forward(*linear2, torch::relu(first));
  }

  /// Provides the initial affine map including class and box columns for ground-truth probes.
  torch::nn::Linear linear1{nullptr};
  /// Projects the rectified hidden representation into the shared comparison width.
  torch::nn::Linear linear2{nullptr};
};

TrainingSupervisionImpl::TrainingSupervisionImpl(const NativeRfDetrConfig& config,
                                                 const std::int64_t foreground_count)
    : config_(config), foreground_count_(foreground_count) {
  if (!training_supervision_enabled(config.training_supervision)) {
    throw std::runtime_error("inactive RF-DETR training supervision must not be constructed");
  }
  if (!training_supervision_model_config_valid(config)) {
    throw std::runtime_error("invalid RF-DETR training supervision model configuration");
  }
  if (config.training_supervision.denoising.enabled &&
      !training_supervision_query_layout_valid(config.training_supervision,
                                               static_cast<std::size_t>(config.num_queries),
                                               static_cast<std::size_t>(config.group_detr),
                                               static_cast<std::size_t>(config.num_queries))) {
    throw std::runtime_error("RF-DETR worst-case DN query layout exceeds allocation capacity");
  }
  if (config.training_supervision.assignment == TrainAssignmentKind::MatchFree) {
    const int64_t object_classes = foreground_count_;
    if (object_classes < 1) {
      throw std::runtime_error(
          "Match-Free requires at least one real object class and one reserved channel");
    }
    // The source paper specifies independent hidden-width MLPs but leaves
    // their depth and activation open; RF-DETR completes them as two-layer ReLU MLPs.
    ground_truth_mlp_ =
        register_module(std::string(detail::kMatchFreeClassAxis.module_name()),
                        std::make_shared<ProbeMlpImpl>(object_classes + 4, config.hidden_dim));
    query_mlp_ = register_module(
        "query_mlp", std::make_shared<ProbeMlpImpl>(config.hidden_dim, config.hidden_dim));
    query_projection_ = register_module(
        "query_projection",
        torch::nn::Linear(
            torch::nn::LinearOptions(config.hidden_dim, config.hidden_dim).bias(false)));
    key_projection_ = register_module(
        "key_projection",
        torch::nn::Linear(
            torch::nn::LinearOptions(config.hidden_dim, config.hidden_dim).bias(false)));
    if (config.has_masks())
      mask_projection_ = register_module(
          "mask_projection",
          torch::nn::Linear(
              torch::nn::LinearOptions(config.hidden_dim, config.hidden_dim).bias(false)));
  }
  if (config.training_supervision.denoising.enabled) {
    const int64_t object_classes = foreground_count_;
    if (object_classes < 1) {
      throw std::runtime_error(
          "DN requires at least one real object class and one reserved channel");
    }
    denoising_scratch_ = std::make_unique<DenoisingScratch>();
    denoising_label_embedding_ =
        register_module(std::string(detail::kDenoisingClassAxis.module_name()),
                        torch::nn::Embedding(object_classes, config.hidden_dim));
    denoising_task_embedding_ =
        register_module("denoising_task_embedding", torch::nn::Embedding(1, config.hidden_dim));
  }
}

void TrainingSupervisionImpl::append_class_axes(std::vector<detail::ClassTensorAxis>& axes) const {
  if (denoising_label_embedding_)
    detail::kDenoisingClassAxis.AppendParameters(axes, *denoising_label_embedding_);
  if (ground_truth_mlp_)
    detail::kMatchFreeClassAxis.AppendParameters(axes, *ground_truth_mlp_);
}

TrainingSupervisionImpl::~TrainingSupervisionImpl() = default;

TrainingSupervisionImpl::PaddedTargets TrainingSupervisionImpl::pad_targets(
    const PreparedTargets& targets, const torch::Device& device, const int64_t batch,
    const bool reuse_construction_scratch) {
  if (static_cast<int64_t>(targets.counts.size()) != batch ||
      static_cast<int64_t>(targets.offsets.size()) != batch) {
    throw std::runtime_error(
        "RF-DETR supervision target metadata must align with the output batch");
  }
  const int64_t maximum_count =
      targets.counts.empty() ? 0 : *std::max_element(targets.counts.begin(), targets.counts.end());
  if (maximum_count == 0) {
    return {{}, {}, {}, {}, 0};
  }
  if (targets.all_labels.device() != device || targets.all_boxes.device() != device) {
    throw std::runtime_error(
        "RF-DETR supervision targets must already reside on the prediction device");
  }
  if (targets.all_labels.size(0) == 0) {
    throw std::runtime_error("RF-DETR nonempty target metadata requires target tensors");
  }
  if (device.is_cuda() &&
      (!targets.target_counts.defined() || targets.target_counts.device() != device ||
       !targets.target_offsets.defined() || targets.target_offsets.device() != device)) {
    throw std::runtime_error(
        "RF-DETR supervision CUDA metadata must already reside on the prediction device");
  }
  const auto integer_options = torch::TensorOptions().dtype(torch::kInt64).device(device);
  torch::Tensor positions;
  torch::Tensor counts;
  torch::Tensor offsets;
  if (reuse_construction_scratch) {
    if (!denoising_scratch_) {
      throw std::runtime_error("RF-DETR DN construction scratch is unavailable");
    }
    denoising_scratch_->ensure(device, batch, maximum_count);
    positions = denoising_scratch_->slot_positions(maximum_count).view({1, maximum_count});
    if (targets.target_counts.defined() && targets.target_counts.device() == device &&
        targets.target_offsets.defined() && targets.target_offsets.device() == device) {
      counts = targets.target_counts.to(torch::kInt64);
      offsets = targets.target_offsets.to(torch::kInt64);
    } else {
      auto counts_view = denoising_scratch_->host_counts.narrow(0, 0, batch);
      auto offsets_view = denoising_scratch_->host_offsets.narrow(0, 0, batch);
      auto* counts_data = counts_view.data_ptr<int64_t>();
      auto* offsets_data = offsets_view.data_ptr<int64_t>();
      std::copy(targets.counts.begin(), targets.counts.end(), counts_data);
      std::copy(targets.offsets.begin(), targets.offsets.end(), offsets_data);
      counts = std::move(counts_view);
      offsets = std::move(offsets_view);
    }
  } else {
    positions = torch::arange(maximum_count, integer_options).view({1, maximum_count});
    counts = targets.target_counts.defined() && targets.target_counts.device() == device
                 ? targets.target_counts.to(torch::kInt64)
                 : torch::tensor(targets.counts, integer_options);
    offsets = targets.target_offsets.defined() && targets.target_offsets.device() == device
                  ? targets.target_offsets.to(torch::kInt64)
                  : torch::tensor(targets.offsets, integer_options);
  }
  // Every value below is fresh per invocation. Returned topology can remain
  // graph-reachable while the owner grows or reuses only the source buffers.
  const auto valid = positions < counts.view({batch, 1});
  const auto indices =
      (offsets.view({batch, 1}) + positions).clamp_max(targets.all_labels.size(0) - 1);
  auto labels = targets.all_labels.to(torch::kInt64).index({indices});
  auto boxes = targets.all_boxes.to(torch::kFloat32).index({indices});
  labels = torch::where(valid, labels, torch::zeros_like(labels));
  const auto& dummy = dummy_box(device);
  boxes = torch::where(valid.unsqueeze(-1), boxes, dummy.view({1, 1, 4}));
  return {std::move(labels), std::move(boxes), valid, indices, maximum_count};
}

torch::Tensor sparse_match_free_correspondence(const torch::Tensor& dense,
                                               const torch::Tensor& valid_rows, const float rho) {
  const auto topology_source = dense.detach();
  const auto valid = valid_rows.unsqueeze(1).unsqueeze(-1);
  const auto winners = std::get<1>(topology_source.max(-1, true));
  auto row_filtered = torch::zeros_like(topology_source);
  const auto winner_values = topology_source.gather(-1, winners);
  row_filtered.scatter_(-1, winners,
                        torch::where(valid, winner_values, torch::zeros_like(winner_values)));
  const auto column_max = std::get<0>(row_filtered.max(-2, true));
  const auto selected = valid & (column_max > 0.0F) & (topology_source >= rho * column_max);
  const auto sparse = torch::where(selected, dense, torch::zeros_like(dense));
  return sparse / (sparse.sum(-1, true) + kSparseCorrespondenceEpsilon);
}

DenoisingTransform transform_denoising_targets(const torch::Tensor& original_labels,
                                               const torch::Tensor& original_boxes,
                                               const torch::Tensor& valid_slots,
                                               const int64_t object_classes,
                                               const DenoisingSupervisionConfig& config,
                                               const DenoisingVariates& variates) {
  if (original_labels.dim() != 3 ||
      original_boxes.sizes().vec() != std::vector<int64_t>{original_labels.size(0),
                                                           original_labels.size(1),
                                                           original_labels.size(2), 4} ||
      valid_slots.sizes() != original_labels.sizes() || object_classes < 1) {
    throw std::runtime_error("DN transform inputs do not share a valid target layout");
  }
  require_denoising_variates(variates, original_labels.sizes().vec(), original_labels.device(),
                             object_classes);
  const auto centers = original_boxes.slice(-1, 0, 2);
  const auto extents = original_boxes.slice(-1, 2, 4);
  const auto center_bound = extents * (0.5F * config.center_noise_scale);
  const auto inward_bound = torch::nextafter(center_bound, torch::zeros_like(center_bound));
  auto center_offset = (variates.center * 2.0F - 1.0F) * center_bound;
  center_offset = torch::maximum(-inward_bound, torch::minimum(inward_bound, center_offset));
  center_offset =
      torch::where(center_bound > 0.0F, center_offset, torch::zeros_like(center_offset));
  const auto extent_scale =
      1.0F - config.size_noise_scale + 2.0F * config.size_noise_scale * variates.size;
  auto noised_boxes =
      torch::cat({centers + center_offset, extents * extent_scale}, -1).clamp(0.0F, 1.0F);
  auto noised_labels = original_labels;
  if (object_classes > 1) {
    const auto other =
        variates.other_label + (variates.other_label >= original_labels).to(torch::kInt64);
    const auto flip = valid_slots & (variates.label_flip < config.label_noise_ratio);
    noised_labels = torch::where(flip, other, original_labels);
  }
  return {noised_labels, noised_boxes, center_offset, extent_scale};
}

void TrainingSupervisionImpl::initialize(const std::uint64_t request_seed) {
  if (initialized_) {
    throw std::runtime_error("RF-DETR training supervision may only be initialized once");
  }
  torch::NoGradGuard no_grad;
  if (match_free_enabled()) {
    initialize_linear(ground_truth_mlp_->linear1, tagged_seed(request_seed, 0x47545f4d4c5031ULL));
    initialize_linear(ground_truth_mlp_->linear2, tagged_seed(request_seed, 0x47545f4d4c5032ULL));
    initialize_linear(query_mlp_->linear1, tagged_seed(request_seed, 0x515f4d4c5031ULL));
    initialize_linear(query_mlp_->linear2, tagged_seed(request_seed, 0x515f4d4c5032ULL));
    initialize_linear(query_projection_, tagged_seed(request_seed, 0x575f51ULL));
    initialize_linear(key_projection_, tagged_seed(request_seed, 0x575f4bULL));
    if (mask_projection_)
      initialize_linear(mask_projection_, tagged_seed(request_seed, 0x4d41534bULL));
  }
  if (denoising_enabled()) {
    initialize_embedding(denoising_label_embedding_,
                         tagged_seed(request_seed, 0x444e5f4c4142454cULL));
    initialize_embedding(denoising_task_embedding_, tagged_seed(request_seed, 0x444e5f5441534bULL));
  }
  initialized_ = true;
}

void TrainingSupervisionImpl::install_replicated_initialized_runtime(
    const TrainingSupervisionConfig& source_config) {
  if (initialized_) {
    throw std::runtime_error("RF-DETR training supervision runtime may only be installed once");
  }
  if (config_.training_supervision != source_config) {
    throw std::runtime_error("RF-DETR training supervision replicas have incompatible topology");
  }
  initialized_ = true;
}

bool TrainingSupervisionImpl::initialized() const noexcept {
  return initialized_;
}

bool TrainingSupervisionImpl::match_free_enabled() const noexcept {
  return config_.training_supervision.assignment == TrainAssignmentKind::MatchFree;
}

bool TrainingSupervisionImpl::denoising_enabled() const noexcept {
  return config_.training_supervision.denoising.enabled;
}

std::optional<DenoisingQueryBatch> TrainingSupervisionImpl::prepare_denoising(
    const PreparedTargets& targets, const TrainingStepIdentity& identity,
    const torch::Device& device, const c10::ScalarType decoder_dtype,
    const DenoisingVariates* injected_variates) {
  if (!denoising_enabled() || !initialized_) {
    if (denoising_enabled()) {
      throw std::runtime_error("DN preparation was used before one-shot initialization");
    }
    return std::nullopt;
  }
  if (decoder_dtype != torch::kFloat16 && decoder_dtype != torch::kBFloat16 &&
      decoder_dtype != torch::kFloat32 && decoder_dtype != torch::kFloat64) {
    throw std::runtime_error("DN decoder content requires a floating-point dtype");
  }
  const int64_t batch = static_cast<int64_t>(targets.counts.size());
  if (batch <= 0) {
    throw std::runtime_error("DN preparation requires nonempty batch metadata");
  }
  if (static_cast<int64_t>(targets.offsets.size()) != batch) {
    throw std::runtime_error(
        "RF-DETR supervision target metadata must align with the output batch");
  }
  const int64_t maximum_count = *std::max_element(targets.counts.begin(), targets.counts.end());
  if (maximum_count == 0) {
    return std::nullopt;
  }
  if (maximum_count < 0) {
    throw std::runtime_error("DN target counts must be nonnegative");
  }
  const int64_t groups = config_.training_supervision.denoising.groups;
  const auto dn_queries = mmltk::common::math::checked_multiply(
      static_cast<std::uint64_t>(groups), static_cast<std::uint64_t>(maximum_count),
      "RF-DETR DN query count overflow");
  const auto dn_slots = mmltk::common::math::checked_multiply(
      static_cast<std::uint64_t>(batch), dn_queries, "RF-DETR DN batch query count overflow");
  static_cast<void>(mmltk::common::math::checked_multiply(
      dn_slots, static_cast<std::uint64_t>(config_.hidden_dim),
      "RF-DETR DN content extent overflow"));
  static_cast<void>(
      mmltk::common::math::checked_multiply(dn_slots, 4U, "RF-DETR DN box extent overflow"));
  const auto ordinary_queries = mmltk::common::math::checked_multiply(
      static_cast<std::uint64_t>(config_.num_queries),
      static_cast<std::uint64_t>(std::max(1, config_.group_detr)),
      "RF-DETR ordinary query count overflow");
  static_cast<void>(mmltk::common::math::checked_add(ordinary_queries, dn_queries,
                                                     "RF-DETR total decoder query count overflow"));
  if (dn_queries > static_cast<std::uint64_t>(std::numeric_limits<int64_t>::max())) {
    throw std::runtime_error("RF-DETR DN query count exceeds tensor indexing capacity");
  }
  auto operation = [&]() -> DenoisingQueryBatch {
    mmltk::backend::ml::cuda::TorchAutocastScope fp32_scope(false, torch::kFloat32);
    const auto padded = pad_targets(targets, device, batch, true);
    const std::vector<int64_t> slot_shape{batch, groups, padded.maximum_count};
    const std::vector<int64_t> coordinate_shape{batch, groups, padded.maximum_count, 2};
    const auto integer_options = torch::TensorOptions().dtype(torch::kInt64).device(device);
    DenoisingVariates generated;
    const DenoisingVariates* variates = injected_variates;
    if (variates == nullptr) {
      const auto inventory_keys = targets.sampling_keys.defined()
                                      ? targets.sampling_keys
                                      : torch::arange(targets.all_labels.size(0), integer_options);
      const auto keys = inventory_keys.index_select(0, padded.indices.clamp_min(0).reshape({-1}))
                            .reshape({batch, padded.maximum_count});
      const auto group_keys = torch::bitwise_xor(
          keys.unsqueeze(1),
          torch::arange(groups, integer_options).view({1, groups, 1}) * 0x45d9f3b);
      const auto seed = targets.sampling_keys.defined() ? 0U : denoising_step_seed(identity);
      generated.center = semantic_uniform(group_keys, 2, seed ^ 0x444e43454eULL);
      generated.size = semantic_uniform(group_keys, 2, seed ^ 0x444e53495aULL);
      generated.label_flip = semantic_uniform(group_keys, 1, seed ^ 0x444e464c49ULL).squeeze(-1);
      if (foreground_count_ > 1)
        generated.other_label =
            (semantic_uniform(group_keys, 1, seed ^ 0x444e4c4142ULL).squeeze(-1) *
             (config_.num_classes - 2))
                .to(torch::kInt64);
      variates = &generated;
    } else {
      require_denoising_variates(*variates, slot_shape, device, foreground_count_);
    }
    const auto valid = padded.valid.unsqueeze(1).expand(slot_shape);
    const auto labels = padded.labels.unsqueeze(1).expand(slot_shape);
    const auto boxes = padded.boxes.unsqueeze(1).expand({batch, groups, padded.maximum_count, 4});
    const int64_t object_classes = foreground_count_;
    auto transformed = transform_denoising_targets(
        labels, boxes, valid, object_classes, config_.training_supervision.denoising, *variates);
    // RF-DETR keeps pretrained ordinary query width and semantics intact.
    // The additive task embedding is the dimension-preserving adaptation
    // of DN-DETR's appended indicator; it exists only on valid DN slots.
    const auto content_fp32 =
        denoising_label_embedding_->forward(transformed.labels) +
        denoising_task_embedding_->weight.index({0}).view({1, 1, 1, config_.hidden_dim});
    const auto content =
        torch::where(valid.unsqueeze(-1), content_fp32, torch::zeros_like(content_fp32))
            .reshape({batch, static_cast<int64_t>(dn_queries), config_.hidden_dim})
            .to(decoder_dtype);
    const auto inert_box = dummy_box(device).view({1, 1, 1, 4});
    transformed.boxes = torch::where(valid.unsqueeze(-1), transformed.boxes, inert_box);
    auto key_padding = ~valid;
    const auto empty_group = ~valid.any(-1);
    auto first_slot = torch::zeros_like(key_padding);
    first_slot.index_put_({Slice(), Slice(), 0}, empty_group);
    key_padding = key_padding & ~first_slot;
    const auto target_indices = torch::where(valid, padded.indices.unsqueeze(1).expand(slot_shape),
                                             torch::full(slot_shape, -1, integer_options));
    DecoderQueryLayout layout;
    layout.ordinary = {std::max<int64_t>(1, config_.group_detr), config_.num_queries};
    layout.denoising_groups = groups;
    layout.denoising_queries_per_group = padded.maximum_count;
    layout.denoising_key_padding = key_padding;
    layout.denoising_valid_slots = valid;
    return {
      content,
      transformed.boxes.reshape({batch, static_cast<int64_t>(dn_queries), 4}),
      labels,
      boxes,
      valid,
      target_indices,
      std::move(layout),
      tagged_seed(
          targets.sampling_keys.defined() ? targets.microbatch_key : denoising_step_seed(identity),
          0x444e5f4d41534bULL),
    };
  };
  if (!timing_) {
    return operation();
  }
  if (!device.is_cuda() || timing_->device_id != device.index()) {
    throw std::runtime_error("DN timing leases must match the decoder CUDA device");
  }
  return timing_->measure(TimingState::Stage::DenoisingPrepare, operation);
}

void TrainingSupervisionImpl::configure_timing(const SupervisionTimingSetup& setup) {
  if (!setup.profiling_enabled) {
    if (timing_ && timing_->outstanding() != 0) {
      throw std::runtime_error(
          "RF-DETR supervision timing cannot be disabled with outstanding leases");
    }
    timing_.reset();
    return;
  }
  if (!setup.device.is_cuda()) {
    throw std::runtime_error("RF-DETR supervision GPU timing requires a CUDA device");
  }
  if (setup.maximum_accumulated_losses == 0) {
    throw std::runtime_error(
        "RF-DETR supervision timing requires a positive accumulation-wave capacity");
  }
  const std::uint64_t supervised_layers =
      config_.aux_loss
          ? mmltk::common::math::checked_add(static_cast<std::uint64_t>(config_.dec_layers),
                                             config_.two_stage ? 1U : 0U,
                                             "RF-DETR supervision timing layer capacity overflow")
          : 1U;
  std::uint64_t scopes_per_loss = 2U;
  if (match_free_enabled()) {
    const bool masks = config_.has_masks() &&
                       (config_.mask_ce_loss_coef != 0.0 || config_.mask_dice_loss_coef != 0.0);
    auto projection_scopes = mmltk::common::math::checked_multiply(
        masks ? std::uint64_t{5} : std::uint64_t{4}, supervised_layers,
        "RF-DETR supervision timing scope capacity overflow");
    projection_scopes = mmltk::common::math::checked_add(
        projection_scopes, 1U, "RF-DETR supervision timing scope capacity overflow");
    scopes_per_loss = mmltk::common::math::checked_add(
        scopes_per_loss, projection_scopes, "RF-DETR supervision timing scope capacity overflow");
  }
  if (denoising_enabled()) {
    scopes_per_loss = mmltk::common::math::checked_add(
        scopes_per_loss, 3U, "RF-DETR supervision timing scope capacity overflow");
  }
  const std::uint64_t lease_capacity = mmltk::common::math::checked_multiply(
      static_cast<std::uint64_t>(setup.maximum_accumulated_losses), scopes_per_loss,
      "RF-DETR supervision timing accumulation capacity overflow");
  if (lease_capacity > std::numeric_limits<std::size_t>::max()) {
    throw std::runtime_error("RF-DETR supervision timing capacity exceeds the host size limit");
  }
  const c10::DeviceIndex device_id =
      setup.device.has_index() ? setup.device.index() : c10::cuda::current_device();
  if (timing_ && timing_->matches(device_id, setup.maximum_accumulated_losses)) {
    return;
  }
  if (timing_ && timing_->outstanding() != 0) {
    throw std::runtime_error(
        "RF-DETR supervision timing cannot be reconfigured with outstanding leases");
  }
  timing_ = std::make_unique<TimingState>(device_id, setup.maximum_accumulated_losses,
                                          static_cast<std::size_t>(lease_capacity));
}

torch::Tensor TrainingSupervisionImpl::encode_ground_truth(const torch::Tensor& labels,
                                                           const torch::Tensor& boxes) {
  return ground_truth_mlp_->forward_ground_truth(labels, boxes, foreground_count_);
}

torch::Tensor TrainingSupervisionImpl::project_ground_truth(const torch::Tensor& encoding,
                                                            const PairwiseMaskSamples* masks) {
  auto probes = encoding;
  if (masks) {
    if (!mask_projection_ || masks->spatial.size(1) != config_.hidden_dim)
      throw std::invalid_argument("Match-Free mask features must have the configured hidden width");
    // RF-DETR extension to the box-only paper: content-conditioned GT probes.
    const auto pooled = torch::bmm(masks->targets, masks->spatial.transpose(1, 2)) /
                        masks->targets.sum(-1, true).clamp_min(1.0F);
    probes = probes + detail::linear_forward(*mask_projection_, pooled);
  }
  return detail::linear_forward(*query_projection_, probes);
}

torch::Tensor TrainingSupervisionImpl::dense_correspondence(const torch::Tensor& probes,
                                                            const torch::Tensor& query_features) {
  const auto keys = detail::linear_forward(*key_projection_,
                                           query_mlp_->forward(query_features.to(torch::kFloat32)));
  return torch::softmax(torch::einsum("bmd,bgnd->bgmn", {probes, keys}) /
                            std::sqrt(static_cast<double>(config_.hidden_dim)),
                        -1);
}

MatchFreeCorrespondence TrainingSupervisionImpl::correspondence(const torch::Tensor& padded_labels,
                                                                const torch::Tensor& padded_boxes,
                                                                const torch::Tensor& valid_rows,
                                                                const torch::Tensor& query_features,
                                                                const PairwiseMaskSamples* masks) {
  if (!initialized_) {
    throw std::runtime_error("Match-Free supervision was used before one-shot initialization");
  }
  mmltk::backend::ml::cuda::TorchAutocastScope fp32_scope(false, torch::kFloat32);
  const auto probes = project_ground_truth(encode_ground_truth(padded_labels, padded_boxes), masks);
  const auto dense = dense_correspondence(probes, query_features);
  return {dense, sparse_match_free_correspondence(dense, valid_rows,
                                                  config_.training_supervision.match_free.rho)};
}

MatchFreeCost TrainingSupervisionImpl::broadcast_cost(const torch::Tensor& padded_labels,
                                                      const torch::Tensor& padded_boxes,
                                                      const torch::Tensor& valid_rows,
                                                      const OutputLayer& layer) const {
  if (!layer.query_layout) {
    throw std::runtime_error("Match-Free output layer is missing its typed query layout");
  }
  mmltk::backend::ml::cuda::TorchAutocastScope fp32_scope(false, torch::kFloat32);
  const auto layout = *layer.query_layout;
  const int64_t batch = layer.pred_logits.size(0);
  if (layer.pred_logits.dim() != 3 || layer.pred_boxes.dim() != 3 ||
      layer.pred_logits.size(2) != config_.num_classes || layer.pred_boxes.size(2) != 4 ||
      layer.pred_logits.size(1) != layout.total_queries() ||
      layer.pred_boxes.size(1) != layout.total_queries()) {
    throw std::runtime_error(
        "Match-Free output layer does not match its configured query/class layout");
  }
  const auto logits =
      layer.pred_logits.to(torch::kFloat32)
          .view({batch, layout.groups, layout.queries_per_group, config_.num_classes});
  const auto boxes = layer.pred_boxes.to(torch::kFloat32)
                         .view({batch, layout.groups, layout.queries_per_group, 4});
  const auto [negative, positive] = focal_classification_terms(logits, config_.focal_alpha);
  const auto negative_sum = negative.sum(-1).unsqueeze(-2);
  const auto label_index = padded_labels.unsqueeze(1).unsqueeze(2).expand(
      {batch, layout.groups, layout.queries_per_group, padded_labels.size(1)});
  const auto correction = (positive - negative).gather(-1, label_index).permute({0, 1, 3, 2});
  auto classification = negative_sum + correction;
  auto box = (boxes.unsqueeze(-3) - padded_boxes.unsqueeze(1).unsqueeze(-2)).abs().sum(-1);
  auto giou = 1.0F - batched_pairwise_generalized_box_iou(
                         box_cxcywh_to_xyxy(padded_boxes.unsqueeze(1).expand(
                             {batch, layout.groups, padded_boxes.size(1), 4})),
                         box_cxcywh_to_xyxy(boxes));
  const auto valid = valid_rows.unsqueeze(1).unsqueeze(-1);
  zero_invalid_terms(valid, classification, box, giou);
  classification = classification * config_.set_cost_class;
  box = box * config_.set_cost_bbox;
  giou = giou * config_.set_cost_giou;
  return {classification, box, giou, classification + box + giou};
}

TrainingLoss TrainingSupervisionImpl::empty_loss(const ModelOutputs& outputs) const {
  torch::Tensor zero;
  for_each_match_free_layer(outputs, config_, [&](CriterionLayer, const OutputLayer& layer) {
    torch::Tensor layer_zero;
    if (layer.query_layout) {
      const auto layout = *layer.query_layout;
      layer_zero = layer.pred_logits
                       .view({layer.pred_logits.size(0), layout.groups, layout.queries_per_group,
                              layer.pred_logits.size(-1)})
                       .index({0, Slice(), 0, 0})
                       .sum() *
                   0.0F;
      layer_zero = layer_zero + layer.pred_boxes
                                        .view({layer.pred_boxes.size(0), layout.groups,
                                               layout.queries_per_group, 4})
                                        .index({0, Slice(), 0, 0})
                                        .sum() *
                                    0.0F;
    } else {
      layer_zero = scalar_edge(layer.pred_logits) + scalar_edge(layer.pred_boxes);
    }
    if (layer.query_features) {
      layer_zero = layer_zero + layer.query_features->index({0, Slice(), 0, 0}).sum() * 0.0F;
    }
    if (layer.pred_masks) {
      layer_zero = layer_zero + scalar_edge(*layer.pred_masks);
    }
    if (layer.sparse_pred_masks) {
      layer_zero = layer_zero + scalar_edge(layer.sparse_pred_masks->spatial_features) +
                   scalar_edge(layer.sparse_pred_masks->query_features) +
                   scalar_edge(layer.sparse_pred_masks->bias);
    }
    zero = zero.defined() ? zero + layer_zero : layer_zero;
  });
  for (const auto& parameter : parameters()) {
    zero = zero + scalar_edge(parameter);
  }
  return {detection_zeros(zero), zero, zero, zero, config_.aux_loss ? zero : torch::Tensor{},
          detection_zeros(zero)};
}

TrainingLoss TrainingSupervisionImpl::denoising_loss(const DenoisingOutputs& outputs,
                                                     const PreparedTargets& target_inventory,
                                                     const DeviceLossNormalizer& normalizer,
                                                     std::span<const LayerMaskSamples> mask_samples,
                                                     const bool compiled) const {
  if (!denoising_enabled() || !initialized_) {
    throw std::runtime_error("DN loss requires active initialized supervision");
  }
  if (!normalizer.target_count.defined() || normalizer.target_count.dim() != 0 ||
      normalizer.target_count.scalar_type() != torch::kFloat32 ||
      normalizer.target_count.device() != outputs.main.pred_logits.device()) {
    throw std::runtime_error("DN loss requires one prediction-device target-count scalar");
  }
  const SupervisedQueryLayout layout{outputs.groups, outputs.queries_per_group};
  const std::vector<int64_t> target_shape{outputs.main.pred_logits.size(0), layout.groups,
                                          layout.queries_per_group};
  if (outputs.groups != config_.training_supervision.denoising.groups ||
      outputs.queries_per_group <= 0 || outputs.original_labels.sizes().vec() != target_shape ||
      outputs.original_boxes.sizes().vec() !=
          std::vector<int64_t>{target_shape[0], target_shape[1], target_shape[2], 4} ||
      outputs.valid_slots.sizes().vec() != target_shape) {
    throw std::runtime_error("DN outputs do not match their direct-target layout");
  }
  const bool mask_autocast = at::autocast::is_autocast_enabled(at::kCUDA);
  const auto mask_dtype = at::autocast::get_autocast_dtype(at::kCUDA);
  mmltk::backend::ml::cuda::TorchAutocastScope fp32_scope(false, torch::kFloat32);
  // CLEANUP-OFF: DN loss layers exclude encoder outputs and have a distinct prediction type.
  auto divisor =
      (normalizer.target_count.to(torch::kFloat32).reshape({}) * outputs.groups).clamp_min(1.0F);
  auto zero = scalar_edge(outputs.main.pred_logits);
  TrainingLoss result{detection_zeros(zero), zero, zero, zero, {}, {}};
  std::vector<const DenoisingOutputLayer*> layers{&outputs.main};
  if (config_.aux_loss) {
    for (const auto& layer : outputs.aux_outputs) {
      layers.push_back(&layer);
    }
  }
  // CLEANUP-ON
  if (!mask_samples.empty() && mask_samples.size() != layers.size())
    throw std::invalid_argument("DN mask samples must cover every selected decoder layer");
  const bool reconstruct_masks = config_.has_masks() && (config_.mask_ce_loss_coef != 0.0 ||
                                                         config_.mask_dice_loss_coef != 0.0);
  if (config_.has_masks()) {
    result.mask_ce = zero;
    result.mask_dice = zero;
  }
  const auto valid = outputs.valid_slots;
  const auto labels = outputs.original_labels;
  const auto targets = outputs.original_boxes.to(torch::kFloat32);
  auto objective = [&]() {
    // Mask DINO appendix B.2 and its criterion's DN routing motivate mask
    // reconstruction from noisy labels/boxes. Here RF-DETR's own mask head and
    // stock uncertain-point BCE/Dice remain authoritative. We retain positive-only
    // DN groups, additive task embeddings and complete ordinary/group isolation;
    // no contrastive negative queries or Mask DINO architecture are introduced.
    std::vector<torch::Tensor> query_indices;
    torch::Tensor mask_indices;
    torch::Tensor mask_valid;
    if (reconstruct_masks) {
      const auto& masks = require_target_masks(target_inventory, "DN mask reconstruction");
      validate_packed_mask_extent(masks, "DN mask reconstruction");
      if (target_inventory.counts.size() != static_cast<size_t>(target_shape[0]) ||
          outputs.target_indices.sizes().vec() != target_shape ||
          outputs.target_indices.scalar_type() != torch::kInt64 ||
          outputs.target_indices.device() != outputs.main.pred_logits.device() ||
          outputs.valid_slots.scalar_type() != torch::kBool ||
          outputs.valid_slots.device() != outputs.main.pred_logits.device() ||
          masks.bits.size(0) < target_inventory.all_labels.size(0))
        throw std::invalid_argument("DN masks do not match their owned target inventory");
      const auto integer_options = outputs.target_indices.options();
      const auto group_offsets =
          torch::arange(outputs.groups, integer_options).unsqueeze(1) * outputs.queries_per_group;
      std::vector<torch::Tensor> indices;
      std::vector<torch::Tensor> validity;
      query_indices.reserve(target_inventory.counts.size());
      for (int64_t batch = 0; batch < target_shape[0]; ++batch) {
        const auto count = target_inventory.counts[static_cast<size_t>(batch)];
        if (count < 0 || count > outputs.queries_per_group)
          throw std::invalid_argument("DN mask target count exceeds the owned query layout");
        // Host admission counts enumerate real slots without a device nonzero or
        // readback. The output's retained validity and original identities control
        // reconstruction; construction scratch is never consulted here.
        auto queries = (group_offsets + torch::arange(count, integer_options)).reshape({-1});
        query_indices.push_back(queries);
        indices.push_back(outputs.target_indices[batch].reshape({-1}).index_select(0, queries));
        validity.push_back(outputs.valid_slots[batch].reshape({-1}).index_select(0, queries));
      }
      mask_indices = torch::cat(indices);
      mask_valid = torch::cat(validity);
      zero_invalid_terms(mask_valid, mask_indices);
    }
    for (size_t layer_index = 0; layer_index < layers.size(); ++layer_index) {
      const auto* layer = layers[layer_index];
      if (layer->pred_logits.sizes().vec() != std::vector<int64_t>{target_shape[0], target_shape[1],
                                                                   target_shape[2],
                                                                   config_.num_classes} ||
          layer->pred_boxes.sizes().vec() !=
              std::vector<int64_t>{target_shape[0], target_shape[1], target_shape[2], 4}) {
        throw std::runtime_error("DN prediction layer does not match its target layout");
      }
      const auto logits = layer->pred_logits.to(torch::kFloat32);
      const auto [negative, positive] = focal_classification_terms(logits, config_.focal_alpha);
      auto classification =
          negative.sum(-1) + (positive - negative).gather(-1, labels.unsqueeze(-1)).squeeze(-1);
      auto box = (layer->pred_boxes.to(torch::kFloat32) - targets).abs().sum(-1);
      auto giou = 1.0F - aligned_generalized_box_iou(
                             box_cxcywh_to_xyxy(layer->pred_boxes.to(torch::kFloat32)),
                             box_cxcywh_to_xyxy(targets));
      zero_invalid_terms(valid, classification, box, giou);
      result.classification =
          result.classification + config_.cls_loss_coef * classification.sum() / divisor;
      result.box = result.box + config_.bbox_loss_coef * box.sum() / divisor;
      result.giou = result.giou + config_.giou_loss_coef * giou.sum() / divisor;
      if (config_.has_masks()) {
        // Keep the stock mask projection/grid dispatch under the forward AMP
        // policy while DN class/box reconstruction remains explicitly FP32.
        mmltk::backend::ml::cuda::TorchAutocastScope mask_scope(mask_autocast, mask_dtype);
        if (!layer->sparse_pred_masks)
          throw std::invalid_argument("DN segmentation requires sparse mask outputs");
        const auto& sparse = *layer->sparse_pred_masks;
        if (sparse.spatial_features.dim() != 4 ||
            sparse.spatial_features.size(0) != target_shape[0] ||
            sparse.query_features.sizes().vec() !=
                std::vector<int64_t>{target_shape[0], layout.total_queries(),
                                     sparse.spatial_features.size(1)})
          throw std::invalid_argument("DN mask projections do not match their query layout");
        if (!reconstruct_masks || mask_indices.numel() == 0) {
          // Disabled reconstruction needs only autograd edges, not target admission
          // or a full field reduction. Enabled empty reconstruction retains the
          // stock sparse sum/nonfinite semantics.
          const auto mask_zero =
              !reconstruct_masks ? scalar_edge(sparse.spatial_features) +
                                       scalar_edge(sparse.query_features) + scalar_edge(sparse.bias)
                                 : (sparse.spatial_features.sum() + sparse.query_features.sum() +
                                    sparse.bias.sum()) *
                                       0.0;
          result.mask_ce = result.mask_ce + mask_zero;
          result.mask_dice = result.mask_dice + mask_zero;
        } else {
          std::vector<torch::Tensor> selected;
          selected.reserve(query_indices.size());
          for (size_t batch = 0; batch < query_indices.size(); ++batch) {
            if (query_indices[batch].numel() != 0)
              selected.push_back(matched_sparse_pred_masks_for_batch(
                  sparse, static_cast<int64_t>(batch), query_indices[batch]));
          }
          auto masks = selected.size() == 1 ? selected.front() : torch::cat(selected);
          if (masks.numel() == 0) {
            const auto mask_zero = masks.sum();
            result.mask_ce = result.mask_ce + mask_zero;
            result.mask_dice = result.mask_dice + mask_zero;
            continue;
          }
          LayerMaskSamples samples;
          if (!mask_samples.empty())
            samples = mask_samples[layer_index];
          const auto layer_seed =
              tagged_seed(tagged_seed(outputs.mask_sampling_seed, 0x4c41594552ULL), layer_index);
          const auto groups =
              torch::floor_divide(torch::cat(query_indices), outputs.queries_per_group);
          const auto semantic_rows =
              target_inventory.sampling_keys.defined()
                  ? torch::bitwise_xor(target_inventory.sampling_keys.index_select(0, mask_indices),
                                       groups * 0x45d9f3b)
                  : torch::Tensor{};
          const DirectMaskRandomSeeds seeds{tagged_seed(layer_seed, 0x43414e4449444154ULL),
                                            tagged_seed(layer_seed, 0x52414e444f4dULL),
                                            semantic_rows};
          const auto sampled = sample_direct_masks(masks, target_inventory, mask_indices,
                                                   config_.mask_point_sample_ratio, samples, seeds);
          const auto mask_zero =
              config_.mask_ce_loss_coef == 0.0 || config_.mask_dice_loss_coef == 0.0
                  ? sampled.logits.sum() * 0.0
                  : torch::Tensor{};
          result.mask_ce =
              result.mask_ce +
              (config_.mask_ce_loss_coef == 0.0
                   ? mask_zero
                   : config_.mask_ce_loss_coef * sigmoid_ce_loss(sampled.logits, sampled.targets,
                                                                 divisor, compiled, mask_valid));
          result.mask_dice =
              result.mask_dice +
              (config_.mask_dice_loss_coef == 0.0
                   ? mask_zero
                   : config_.mask_dice_loss_coef *
                         dice_loss(sampled.logits, sampled.targets, divisor, compiled, mask_valid));
        }
      }
    }
    result.total = result.classification + result.box + result.giou;
    if (config_.has_masks())
      result.total = result.total + result.mask_ce + result.mask_dice;
    result.denoising = result.total;
  };
  if (!timing_) {
    objective();
    return result;
  }
  timing_->measure(TimingState::Stage::DenoisingObjective, objective);
  return result;
}

TrainingLoss TrainingSupervisionImpl::loss(const ModelOutputs& outputs,
                                           const PreparedTargets& targets,
                                           const DeviceLossNormalizer& normalizer,
                                           const bool training_mode,
                                           std::span<const LayerMaskSamples> mask_samples) {
  if (!initialized_) {
    throw std::runtime_error("RF-DETR supervision loss requires one-shot initialization");
  }
  if (!match_free_enabled()) {
    if (outputs.denoising) {
      return denoising_loss(*outputs.denoising, targets, normalizer, mask_samples,
                            selective_[training_mode ? 1 : 0]);
    }
    return empty_loss(outputs);
  }
  if (!normalizer.target_count.defined() || normalizer.target_count.dim() != 0 ||
      normalizer.target_count.scalar_type() != torch::kFloat32) {
    throw std::runtime_error("Match-Free loss requires one device target-count scalar");
  }
  if (normalizer.target_count.device() != outputs.main.pred_logits.device()) {
    throw std::runtime_error("Match-Free target-count scalar must reside on the prediction device");
  }
  if (timing_ && (!outputs.main.pred_logits.is_cuda() ||
                  timing_->device_id != outputs.main.pred_logits.get_device())) {
    throw std::runtime_error("Match-Free timing leases must match the prediction CUDA device");
  }
  const bool forward_autocast = at::autocast::is_autocast_enabled(at::kCUDA);
  const auto forward_dtype = at::autocast::get_autocast_dtype(at::kCUDA);
  mmltk::backend::ml::cuda::TorchAutocastScope fp32_scope(false, torch::kFloat32);
  const int64_t batch = outputs.main.pred_logits.size(0);
  const auto padded = pad_targets(targets, outputs.main.pred_logits.device(), batch, false);
  const int64_t groups = training_mode ? config_.group_detr : 1;
  auto divisor = normalizer.target_count.to(torch::kFloat32).reshape({}).clamp_min(1.0F);
  if (!config_.sum_group_losses) {
    divisor = divisor * groups;
  }
  auto timed = [this](const TimingState::Stage stage, auto&& operation) {
    if (!timing_) {
      return operation();
    }
    return timing_->measure(stage, std::forward<decltype(operation)>(operation));
  };
  const bool use_masks = config_.has_masks() &&
                         (config_.mask_ce_loss_coef != 0.0 || config_.mask_dice_loss_coef != 0.0);
  torch::Tensor encoding, box_probes;
  if (padded.maximum_count != 0)
    timed(TimingState::Stage::GroundTruthProjection, [&] {
      encoding = encode_ground_truth(padded.labels, padded.boxes);
      if (!use_masks)
        box_probes = project_ground_truth(encoding);
    });
  auto zero = scalar_edge(outputs.main.pred_logits);
  TrainingLoss result = empty_loss(outputs);
  result.mask_ce = zero;
  result.mask_dice = zero;
  if (config_.has_masks()) {
    result.main.mask_ce = zero;
    result.main.mask_dice = zero;
  }
  std::size_t layer_count = 0;
  for_each_match_free_layer(
      outputs, config_, [&](CriterionLayer identity, const OutputLayer& layer) {
        const auto layer_index = layer_count++;
        if (!layer.query_features || !layer.query_layout) {
          throw std::runtime_error("Match-Free supervised layer lacks captured query features");
        }
        if (layer.query_layout->groups != groups) {
          throw std::runtime_error(
              "Match-Free supervised layer has an inconsistent query group layout");
        }
        // Foreground-free classification is an RF-DETR extension. Each empty image's
        // query/class sum uses the same target-count and group divisor as pair costs,
        // exactly once per supervised layer, without correspondence or dummy targets.
        auto background = zero;
        for (int64_t image = 0; image < batch; ++image) {
          if (targets.counts[image] != 0)
            continue;
          const auto logits = layer.pred_logits[image].to(torch::kFloat32);
          background = background + config_.set_cost_class *
                                        ((1.0 - config_.focal_alpha) * logits.sigmoid().square() *
                                         F::softplus(logits))
                                            .sum() /
                                        divisor;
        }
        result.classification = result.classification + background;
        if (identity.kind() == CriterionLayer::Kind::Main)
          result.main.classification = background;
        else
          result.auxiliary =
              result.auxiliary.defined() ? result.auxiliary + background : background;
        if (padded.maximum_count == 0)
          return;
        std::optional<PairwiseMaskSamples> masks;
        if (use_masks) {
          const auto key =
              targets.sampling_keys.defined()
                  ? std::optional<std::uint64_t>{tagged_seed(targets.microbatch_key, layer_index)}
                  : std::nullopt;
          masks = sample_pairwise_masks(layer, targets, padded.indices, padded.valid,
                                        config_.mask_point_sample_ratio, {}, key);
        }
        const auto probes = masks ? timed(TimingState::Stage::GroundTruthProjection,
                                          [&] { return project_ground_truth(encoding, &*masks); })
                                  : box_probes;
        const auto dense = timed(TimingState::Stage::Affinity, [&] {
          return dense_correspondence(probes, *layer.query_features);
        });
        const auto sparse = timed(TimingState::Stage::Sparse, [&] {
          return sparse_match_free_correspondence(dense, padded.valid,
                                                  config_.training_supervision.match_free.rho);
        });
        const auto costs = timed(TimingState::Stage::BroadcastCost, [&] {
          return broadcast_cost(padded.labels, padded.boxes, padded.valid, layer);
        });
        const auto alpha = config_.training_supervision.match_free.correspondence_weight;
        const auto beta = config_.training_supervision.match_free.query_weight;
        auto objective = [&](const torch::Tensor& term) {
          return (alpha * (dense * term).sum() + beta * (sparse * term).sum()) / divisor;
        };
        torch::Tensor ce_term, dice_term;
        const auto terms = timed(TimingState::Stage::Objective, [&] {
          auto total_cost = costs.total;
          // A single scalar edge preserves inactive mask-result autograd and NaN
          // propagation through every correspondence row, without zero pair costs.
          const auto inactive =
              (!masks || config_.mask_ce_loss_coef == 0.0 || config_.mask_dice_loss_coef == 0.0)
                  ? (alpha * (dense.sum() * 0.0F) + beta * (sparse.sum() * 0.0F)) / divisor
                  : zero;
          ce_term = inactive;
          dice_term = inactive;
          if (masks) {
            const auto admit = [&](const torch::Tensor& pair_cost, double coefficient) {
              const auto grouped = pair_cost.transpose(1, 2)
                                       .reshape({batch, padded.maximum_count, groups,
                                                 layer.query_layout->queries_per_group})
                                       .permute({0, 2, 1, 3});
              auto cost = coefficient * grouped;
              zero_invalid_terms(padded.valid.unsqueeze(1).unsqueeze(-1), cost);
              total_cost = total_cost + cost;
              return objective(cost);
            };
            if (config_.mask_ce_loss_coef != 0.0)
              ce_term = admit(batch_sigmoid_ce_loss(masks->logits, masks->targets,
                                                    selective_[training_mode ? 1 : 0]),
                              config_.mask_ce_loss_coef);
            if (config_.mask_dice_loss_coef != 0.0)
              dice_term = admit(
                  batch_dice_loss(masks->logits, masks->targets, selective_[training_mode ? 1 : 0]),
                  config_.mask_dice_loss_coef);
          }
          TrainingLoss components;
          CriterionSchema::visit_components<TrainingLossComponents>(
              [&]<auto, std::meta::info Field, CriterionDomain Domain> {
                if constexpr (Domain == CriterionDomain::Detection) {
                  constexpr auto source =
                      CriterionSchema::named_member<MatchFreeCost>(std::meta::identifier_of(Field));
                  components.[:Field:] = objective(costs.[:source:]);
                }
              });
          components.correspondence = alpha * (dense * total_cost).sum() / divisor;
          return components;
        });
        result.mask_ce = result.mask_ce + ce_term;
        result.mask_dice = result.mask_dice + dice_term;
        if (identity.kind() == CriterionLayer::Kind::Main) {
          result.main = terms;
          result.main.classification = terms.classification + background;
          if (config_.has_masks()) {
            result.main.mask_ce = ce_term;
            result.main.mask_dice = dice_term;
          }
        } else {
          auto auxiliary = terms.classification + terms.box + terms.giou + ce_term + dice_term;
          result.auxiliary = result.auxiliary.defined() ? result.auxiliary + auxiliary : auxiliary;
        }
        add_detection_losses(result, terms);
        result.correspondence = result.correspondence + terms.correspondence;
      });
  result.total =
      result.classification + result.box + result.giou + result.mask_ce + result.mask_dice;
  if (outputs.denoising) {
    mmltk::backend::ml::cuda::TorchAutocastScope forward_scope(forward_autocast, forward_dtype);
    const auto dn = denoising_loss(*outputs.denoising, targets, normalizer, mask_samples,
                                   selective_[training_mode ? 1 : 0]);
    result.total = result.total + dn.total;
    add_detection_losses(result, dn);
    if (config_.has_masks()) {
      result.mask_ce = result.mask_ce + dn.mask_ce;
      result.mask_dice = result.mask_dice + dn.mask_dice;
    }
    result.denoising = dn.denoising;
  }
  if (mmltk::common::logging::profile_enabled()) {
    mmltk::common::logging::profile_add_value("rfdetr.supervision.match_free.layers", layer_count);
    std::uint64_t valid_pairs = 0;
    for (const auto count : targets.counts) {
      for_each_match_free_layer(outputs, config_, [&](CriterionLayer, const OutputLayer& layer) {
        const auto group_pairs = mmltk::common::math::checked_multiply(
            static_cast<std::uint64_t>(layer.query_layout->groups),
            static_cast<std::uint64_t>(layer.query_layout->queries_per_group),
            "Match-Free valid-pair group product overflow");
        const auto image_pairs =
            mmltk::common::math::checked_multiply(static_cast<std::uint64_t>(count), group_pairs,
                                                  "Match-Free valid-pair image product overflow");
        valid_pairs = mmltk::common::math::checked_add(valid_pairs, image_pairs,
                                                       "Match-Free valid-pair count overflow");
      });
    }
    mmltk::common::logging::profile_add_value("rfdetr.supervision.match_free.valid_pairs",
                                              valid_pairs);
  }
  return result;
}

SupervisionTimingHandoff TrainingSupervisionImpl::harvest_timing() {
  return timing_ ? timing_->harvest() : SupervisionTimingHandoff{};
}

void TrainingSupervisionImpl::begin_denoising_decoder_timing() {
  if (!timing_) {
    return;
  }
  if (timing_->active_denoising_decoder != nullptr) {
    throw std::runtime_error("DN decoder timing scope is already active");
  }
  timing_->active_denoising_decoder = &timing_->begin(TimingState::Stage::DenoisingDecoder);
}

void TrainingSupervisionImpl::begin_supervised_step_timing() {
  if (!timing_)
    return;
  if (timing_->active_supervised_step != nullptr)
    throw std::runtime_error("RF-DETR supervised-step timing scope is already active");
  timing_->active_supervised_step = &timing_->begin(TimingState::Stage::SupervisedStep);
}

void TrainingSupervisionImpl::end_supervised_step_timing() {
  if (!timing_)
    return;
  if (timing_->active_supervised_step == nullptr)
    throw std::runtime_error("RF-DETR supervised-step timing scope is not active");
  auto* lease = std::exchange(timing_->active_supervised_step, nullptr);
  timing_->end(*lease);
}

void TrainingSupervisionImpl::begin_criterion_timing() {
  if (!timing_)
    return;
  if (timing_->active_criterion != nullptr)
    throw std::runtime_error("RF-DETR criterion timing scope is already active");
  timing_->active_criterion = &timing_->begin(TimingState::Stage::Criterion);
}

void TrainingSupervisionImpl::end_criterion_timing() {
  if (!timing_)
    return;
  if (timing_->active_criterion == nullptr)
    throw std::runtime_error("RF-DETR criterion timing scope is not active");
  auto* lease = std::exchange(timing_->active_criterion, nullptr);
  timing_->end(*lease);
}

void TrainingSupervisionImpl::end_denoising_decoder_timing() {
  if (!timing_) {
    return;
  }
  if (timing_->active_denoising_decoder == nullptr) {
    throw std::runtime_error("DN decoder timing scope is not active");
  }
  auto* lease = std::exchange(timing_->active_denoising_decoder, nullptr);
  timing_->end(*lease);
}
}  // namespace mmltk::backend::models::rfdetr

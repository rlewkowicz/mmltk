#pragma once
#include "training_collective.h"
#include "backend/models/rfdetr/core/model_fwd.h"
#include "backend/models/rfdetr/contract/precision.h"
#include "backend/models/rfdetr/contract/execution_plan.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>
#include <c10/util/intrusive_ptr.h>
#include <torch/types.h>
#include <cuda_runtime_api.h>

namespace c10d {
class Backend;
/// Provides the shared rendezvous used for worker identity and first-failure agreement.
class Store;
}  // namespace c10d

namespace mmltk::backend::models::rfdetr {
struct TrainRequest;
struct TrainingFailure;

namespace detail {
struct TrainingContinuationValues;
struct TrainingPublicationTiming;

/// Identifies a live worker and the physical source backing observed at admission.
struct WorkerAdmission final {
  /// Resolved device, rank, CPU placement and worker budget from the bound launch.
  TrainingWorker worker;
  /// Positive process identifier required to be distinct across workers.
  int pid{};
  /// Generation of the admitted GPU source backing.
  std::uint64_t epoch{};
  /// Filesystem identity of the admitted backing object.
  std::uint64_t inode{};
  /// Transport selected by the worker's launch role.
  TrainingTransport transport{};
  /// Compares the complete worker, process, backing and transport evidence.
  bool operator==(const WorkerAdmission&) const = default;
};
MMLTK_REFLECT_FIELDS(WorkerAdmission)
}  // namespace detail

namespace testsupport {
/// Grants fixtures access to inject and inspect distributed communication state.
struct TrainingDistributedTestAccess;
}  // namespace testsupport

/// Shares selected-device transport and terminal resource ownership across context copies.
struct DistributedContext final {
  /// Creates an inactive single-worker context.
  DistributedContext();
  /// Drops this reference to the shared transport.
  ~DistributedContext();
  /// Shares the original transport while copying rank and device facts.
  DistributedContext(const DistributedContext&);
  /// Replaces local rank facts and shares the assigned context's transport.
  DistributedContext& operator=(const DistributedContext&);
  /// Transfers the selected-device transport handle without duplicating the communicator.
  DistributedContext(DistributedContext&&) noexcept;
  /// Releases the previous handle and takes the source transport.
  DistributedContext& operator=(DistributedContext&&) noexcept;
  /// Enables distributed operations for a materialized worker.
  bool enabled = false;
  /// Zero-based position in the complete worker group.
  int rank = 0;
  /// Number of workers participating in full-world admission.
  int world_size = 1;
  /// Selected CUDA ordinal required by submitted tensors.
  int device_id = 0;
  /// Updates session and model attribution for worker failures and deadline diagnostics.
  void SetOrigin(std::string_view session, std::uint64_t model) const;

private:
  struct Transport;
  /// Shared rendezvous, publication channels, deadlines and terminal status.
  std::shared_ptr<Transport> transport_;
  /// Builds an enabled context around the supplied backend and worker geometry.
  static DistributedContext from_backend(int rank, int world, int device,
                                         c10::intrusive_ptr<c10d::Backend>);
  /// Returns a retained rendezvous store handle from an initialized transport.
  [[nodiscard]] c10::intrusive_ptr<c10d::Store> store() const;
  /// Returns the retained communicator backend, empty for a local nonrepresentative.
  [[nodiscard]] c10::intrusive_ptr<c10d::Backend> backend() const;
  friend struct testsupport::TrainingDistributedTestAccess;
  friend class TrainingCollectiveWork;
  friend DistributedContext make_distributed_context(const TrainRequest&,
                                                     std::optional<std::chrono::milliseconds>);
  friend void distributed_shutdown(const DistributedContext&);
  friend void distributed_abort(const DistributedContext&, std::exception_ptr) noexcept;
  friend void agree_training_topology(const DistributedContext&, int);
  friend TrainingFailure claim_training_failure(const DistributedContext&, const TrainingFailure&);
};

/// Creates a single-worker context or requires a bound distributed launch, authenticated parent DMA
/// session and compatible NCCL environment.
[[nodiscard]] DistributedContext make_distributed_context(
    const TrainRequest&, std::optional<std::chrono::milliseconds> timeout = {});
/// Drains local and backend transports once and aborts the group if orderly shutdown fails.
void distributed_shutdown(const DistributedContext&);
/// Claims the originating error when possible and interrupts shared transports without throwing.
void distributed_abort(const DistributedContext&,
                       std::exception_ptr cause = std::current_exception()) noexcept;
/// Uses the existing rendezvous to retain the first concrete cause before cancellation, falling
/// back to the local cause if unavailable.
[[nodiscard]] TrainingFailure claim_training_failure(const DistributedContext&,
                                                     const TrainingFailure&);

/// Owns fixed submission slots until physical completion or terminal retirement, including
/// submissions throwing before a backend handle is returned. Joining orders the launch stream.
/// Settle at a drained boundary to prove completion, or check the recorded completion fence before
/// reclaiming slots without waiting.
class TrainingCollectiveWork final {
public:
  /// Reserves a positive number of submission slots for the selected CUDA device.
  explicit TrainingCollectiveWork(int device, std::size_t capacity = 1);
  /// Attempts settlement and transfers unproved work to terminal custody.
  ~TrainingCollectiveWork();
  /// Transfers outstanding slots, events and their retirement authority.
  TrainingCollectiveWork(TrainingCollectiveWork&&) noexcept;
  /// Takes the incoming work owner while retiring any previously held submissions.
  TrainingCollectiveWork& operator=(TrainingCollectiveWork&&) noexcept;
  /// Disallows duplicating completion responsibility for live submissions.
  TrainingCollectiveWork(const TrainingCollectiveWork&) = delete;
  /// Prevents two operations from reclaiming the same collective slots.
  TrainingCollectiveWork& operator=(const TrainingCollectiveWork&) = delete;
  /// Submits an in-place sum and returns its slot, rejecting distributed byte and boolean
  /// reductions.
  [[nodiscard]] std::size_t all_reduce(const DistributedContext&, const torch::Tensor&,
                                       detail::TrainingPublicationTiming* timing = nullptr);
  /// Submits a same-card sum and requires local exchange transport.
  [[nodiscard]] std::size_t card_sum(const DistributedContext&, const torch::Tensor&);
  /// Submits a validated worker and card moment packet for the specified publication card.
  [[nodiscard]] std::size_t hierarchical_moments(const DistributedContext&, const torch::Tensor&,
                                                 int card);
  /// Submits an in-place root broadcast and returns the slot to join.
  [[nodiscard]] std::size_t broadcast(const DistributedContext&, const torch::Tensor&);
  /// Replaces the tensor handles retained through settlement and selects the launch stream before
  /// the first submission.
  void retain(std::span<const torch::Tensor> tensors);
  /// Orders the launch stream after one issued slot and rejects invalid or aborted submissions.
  void join(std::size_t slot);
  /// Records a physical completion fence after joined submissions and before unrelated stream work.
  void record_completion();
  /// Orders the current device stream after a previously recorded completion fence.
  void block_current_stream();
  /// Waits for backend and CUDA completion at a drained boundary before reclaiming issued slots.
  void settle();
  /// Queries an existing physical fence without waiting and reclaims slots only on completion.
  [[nodiscard]] bool release_completed();
  /// Attempts settlement without throwing and returns CUDA failure status when completion remains
  /// unproved.
  [[nodiscard]] cudaError_t retire() noexcept;
  /// Reports failed, aborted or unjoined work whose completion cannot be established.
  [[nodiscard]] bool uncertain() const noexcept;

private:
  /// Checks device, stream, capacity and transport, retaining application references before
  /// invoking the backend.
  std::size_t submit(const DistributedContext&, const torch::Tensor&, detail::TrainingCollective,
                     detail::TrainingPublicationTiming* timing = nullptr);
  /// Releases completed submissions and auxiliary tensors and resets the fence for reuse.
  void clear_completed();
  struct Owner;
  /// Owns fixed slot storage and the reserved retirement lease.
  std::unique_ptr<Owner> owner_;
  friend struct testsupport::TrainingDistributedTestAccess;
};

/// Performs and physically settles an in-place distributed tensor sum, skipping single-worker
/// contexts.
void distributed_all_reduce_tensor(const DistributedContext&, const torch::Tensor&);
/// Synchronizes enabled workers using an explicitly retained scalar reduction.
void distributed_barrier(const DistributedContext&);
/// Fails the named turn on all ranks if any local signature digest differs from the root digest.
void distributed_agree(const DistributedContext&, std::string_view turn,
                       std::span<const std::uint8_t> signature);
/// Checks exact text bytes for agreement across enabled workers.
void agree_training_text(const DistributedContext&, std::string_view turn, std::string_view value);
/// Agrees on the common training request after clearing local rank, device, affinity and
/// worker-budget overrides.
void agree_training_request(const DistributedContext&, const TrainRequest&);
/// Requires identical measured batch grants across participating ranks.
void agree_training_grant(const DistributedContext&, const TrainingBatchGrant&);
/// Requires workers to agree on the reflected continuation facts before proceeding.
void agree_training_continuation(const DistributedContext&,
                                 const detail::TrainingContinuationValues&);

/// Combines the precision and optimizer capabilities available to every selected device.
struct TrainingPrecision final {
  /// ATen autocast scalar type corresponding to the admitted precision.
  at::ScalarType autocast_dtype = at::kFloat;
  /// Indicates whether fused optimization was requested and every rank supports the selected
  /// capability threshold.
  bool fused_optimizer = false;
};

/// Rejects precision unsupported by any rank and enables requested fusion only on uniformly capable
/// devices.
[[nodiscard]] TrainingPrecision agree_training_precision(const DistributedContext&, int device,
                                                         ComputePrecision precision, bool fused);
/// Checks process identities, GPU backing and placement, establishing and exercising local and
/// cross-card publication where required.
void agree_training_topology(const DistributedContext&, int device);
/// Compares ordered tensor names, dimensions, strides, scalar types and gradient eligibility across
/// ranks.
void agree_model_inventory(const DistributedContext&, const NativeRfDetrModel&,
                           std::string_view turn);
/// Broadcasts dtype- and device-grouped tensors using two reusable flattened workspaces and a
/// positive bucket byte target.
void broadcast_training_tensors(const DistributedContext&, const std::vector<torch::Tensor>&,
                                std::size_t bucket_bytes = 4U * 1024U * 1024U);
/// Rejects nonfinite initialized values on any rank before broadcasting all model parameters and
/// buffers.
void broadcast_training_model(const DistributedContext&, NativeRfDetrModel&);
}  // namespace mmltk::backend::models::rfdetr

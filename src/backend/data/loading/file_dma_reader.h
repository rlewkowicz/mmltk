#pragma once
#include <cstdint>
#include <array>
#include <cstddef>
#include <cuda.h>
#include <memory>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include "compiled/compiled_object_manifest.h"
#include "compiled/compiled_tensor_format.h"
#include "compiled_transfer.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "frameworks/gpu/memory/dma_capability.h"

namespace mmltk::backend::data {
/// Retain one device storage grant and its position within a selected payload.
struct TensorFragment final {
  /// Index the logical draw that requested this fragment.
  std::uint32_t draw{};
  /// Locate the fragment within the payload in bytes.
  std::uint32_t relative{};
  /// Carry the source row's geometry and identity.
  tensor::Sample sample{};
  /// Identify whether the bytes contain pixels, numeric targets or semantics.
  tensor::Payload payload{};
  /// Give the complete payload's useful byte count excluding storage padding.
  std::uint32_t extent_bytes{};
  /// Hold the assigned physical slot until the issuer settles its use.
  frameworks::gpu::DeviceDmaPool::Lease lease;
};

namespace detail {
/// Reserve all reader callbacks together before exposing device addresses. The issuer retains
/// grants and settles the stream on failure.
template <std::size_t Capacity>
class SubmittedReaders final {
  /// Use the device pool that owns the fragment leases.
  using Pool = frameworks::gpu::DeviceDmaPool;
  /// Borrow the exact fragment prefix whose reader accesses were admitted.
  std::span<TensorFragment> fragments_;
  /// Store the checked device views in fragment order.
  std::array<frameworks::gpu::DmaAccess, Capacity> access_{};

public:
  /// Submit a nonempty bounded group or propagate cancellation before exposing its pointers.
  SubmittedReaders(Pool& pool, std::array<TensorFragment, Capacity>& fragments, std::size_t count,
                   std::stop_token stop) {
    static_assert(Capacity <= Pool::kDeferredCapacity);
    if (!count || count > Capacity)
      throw std::invalid_argument("invalid compiled reader count");
    fragments_ = std::span(fragments).first(count);
    std::array<Pool::Lease*, Capacity> leases{};
    for (std::size_t i = 0; i < count; ++i)
      leases[i] = &fragments[i].lease;
    if (!pool.SubmitReaders(std::span(leases).first(count), std::span(access_).first(count), stop))
      throw ReadCancelled();
  }

  /// Prevent two owners from settling the same submitted accesses.
  SubmittedReaders(const SubmittedReaders&) = delete;
  /// Keep the submitted fragment list fixed until physical settlement.
  SubmittedReaders& operator=(const SubmittedReaders&) = delete;

  /// Borrow the admitted access for a valid index within the submitted prefix.
  [[nodiscard]] const frameworks::gpu::DmaAccess& operator[](std::size_t index) const noexcept {
    return access_[index];
  }

  /// Complete every lease immediately or after the supplied stream, reporting the payload validity
  /// decision.
  void complete(CUstream stream, bool valid_payload) {
    const frameworks::gpu::DmaCompletion done{
      .original = true, .visible = true, .valid_payload = valid_payload};
    for (auto& fragment : fragments_) {
      if (stream)
        fragment.lease.CompleteAfter(stream, done);
      else
        fragment.lease.Complete(done);
    }
  }
};
}  // namespace detail

/// Issue tensor reads from one worker within its device session. The caller retries unprocessed
/// draws and reserves deferred consumer callbacks before exposing device addresses. Resume the
/// unprocessed suffix after consumer queue completion.
class FileDmaReader final {
public:
  /// Identify the compiled range reader when matching admitted consumers.
  static constexpr char application_consumer[] = "compiled-cuda-ranges-v1";
  /// Retain the tensor object and borrow the device pool while establishing the requested storage
  /// route.
  FileDmaReader(std::shared_ptr<const tensor::Object>, frameworks::gpu::DeviceDmaPool&,
                std::string consumers, DiskQueue = {});
  /// Release normal registrations while preserving resources held for uncertain completion.
  ~FileDmaReader();
  /// Keep the issuing worker's registration ownership unique.
  FileDmaReader(const FileDmaReader&) = delete;
  /// Prohibit assignment that could displace a live transfer route.
  FileDmaReader& operator=(const FileDmaReader&) = delete;
  /// Report persistent registration, host and verification resources.
  [[nodiscard]] DiskResources resources() const noexcept;
  /// Borrow the checked device capability for this reader's lifetime.
  [[nodiscard]] const frameworks::gpu::DmaCapability& capability() const noexcept;
  /// Consume cold grants through verification and physical release without exposing pointers or
  /// authorizing application reads.
  [[nodiscard]] TensorRead probe(std::span<const TensorDraw>, std::stop_token = {});
  // Qualify the CUDA range reader on each physical endpoint of this split.
  // Raw registrations require the enrolled partition and an exact generation
  // pin. Optional unlock evidence still requires independent boot authority.
  /// Verify each payload kind for one eligible sample per selected populated shard, rejecting
  /// admission without complete physical consumer evidence.
  void qualify(std::stop_token = {});
  /// Fill caller fragments with a physically settled, device-visible prefix, returning zero draws
  /// on temporary pressure and checking integrity when requested.
  [[nodiscard]] TensorRead read(std::span<const TensorDraw>, std::span<TensorFragment>,
                                std::stop_token = {});

private:
  friend class CompiledSourceReader;

  /// Distinguish an impossible simultaneous working set from temporary slot pressure.
  struct SourceCapacity final : std::invalid_argument {
    /// Report that the selected source windows cannot hold the requested group.
    SourceCapacity()
        : std::invalid_argument("compiled working set exceeds available source windows") {}
  };

  /// Reject application reads before qualification or after route revocation.
  void require_admitted() const;
  /// Admit all draws together or leave the caller to handle pressure or insufficient source
  /// capacity.
  [[nodiscard]] TensorRead read_group(std::span<const TensorDraw>, std::span<TensorFragment>,
                                      std::stop_token);
  struct State;
  /// Own the reader's device session bindings and per-controller resources.
  std::unique_ptr<State> state_;
};
}  // namespace mmltk::backend::data

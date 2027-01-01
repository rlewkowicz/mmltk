#pragma once
#include "compile_resources.h"
#include "mask_rle_utils.h"
#include "compiled/compiled_format_limits.h"
#include "common/types/workspace_buffer.h"
#include "common/system/numa_memory.h"
#include "common/system/numa_topology.h"
#include "common/math/checked_arithmetic.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>
#include <utility>

namespace mmltk::backend::data::detail {
/// Prepare reusable annotation storage while keeping released output alive independently of later
/// images.
class CompiledLabelWorkspace final {
  /// Back locally owned annotation buffers with locked pages on a permitted NUMA node.
  using Memory = common::system::NumaMemory;

  /// Round each typed buffer up to a checked 64-byte extent.
  static std::size_t aligned(std::size_t n) {
    return common::math::checked_add(n, std::size_t{63}, "label workspace overflow") / 64 * 64;
  }

  /// Retain the supplied compiler allowance while its spans are in use.
  CompileAllowance custody_;
  /// Share local storage with an outstanding output lease until the last borrower leaves.
  std::shared_ptr<Memory> owned_;
  /// Require preparation before the next output transfer.
  bool prepared_ = false;
  /// Track the admitted annotation payload size in bytes.
  std::size_t capacity_ = initial_capacity;
  /// Reuse bounded row intervals during mask projection.
  dataset::MaskResizeScratch scratch_;

public:
  /// Start with 128 KiB and request the full measured extent for larger records.
  static constexpr std::size_t initial_capacity = 128U * 1024U;

  /// Report how much storage a larger annotation payload needs.
  class GrowthRequired final : public std::length_error {
    /// Retain the complete required byte count across the failed attempt.
    std::size_t bytes_;

  public:
    /// Attach the measured size to the workspace growth exception.
    explicit GrowthRequired(std::size_t bytes)
        : std::length_error("annotation workspace requires growth"), bytes_(bytes) {}

    /// Return the byte capacity needed for the next admission.
    [[nodiscard]] std::size_t bytes() const noexcept { return bytes_; }
  };

  /// Collect packed instances in source annotation order.
  common::types::WorkspaceBuffer<PackedInstance> labels;
  /// Collect mask intervals addressed by the retained instances.
  common::types::WorkspaceBuffer<RLEPair> runs;
  /// Map each annotated instance to its consecutive keypoint range when enabled.
  common::types::WorkspaceBuffer<PackedJointSpan> joint_spans;
  /// Store packed keypoints in the optional joint buffer.
  common::types::WorkspaceBuffer<PackedKeypoint> joints;

  /// Keep immutable output spans and their backing alive through physical writes.
  struct OutputLease {
    /// Hold the supplied allowance after it leaves the workspace.
    CompileAllowance custody;
    /// Keep locally allocated pages alive when no allowance supplied them.
    std::shared_ptr<const Memory> owned;
    /// Borrow the populated prefix of the packed instance buffer.
    std::span<const PackedInstance> labels;
    /// Expose the emitted mask runs for this image.
    std::span<const RLEPair> runs;
    /// Provide joint ranges only when packed joints are present.
    std::span<const PackedJointSpan> joint_spans;
    /// Borrow the populated keypoint sequence until the lease is released.
    std::span<const PackedKeypoint> joints;
    /// Create an empty output without a backing obligation.
    OutputLease() = default;
    /// Move all views and their storage ownership together.
    OutputLease(OutputLease&&) noexcept = default;
    /// Replace the held output with another transferred payload.
    OutputLease& operator=(OutputLease&&) noexcept = default;
    /// Prevent copying borrowed spans independently of the output owner.
    OutputLease(const OutputLease&) = delete;
    /// Require explicit transfer when replacing an output lease.
    OutputLease& operator=(const OutputLease&) = delete;
  };

  /// Compute aligned annotation, optional keypoint and row scratch storage, rejecting misaligned
  /// capacity or overflow.
  [[nodiscard]] static std::size_t required_bytes(std::uint32_t source_width,
                                                  std::size_t capacity = initial_capacity,
                                                  bool keypoints = false) {
    if (capacity % sizeof(RLEPair))
      throw std::invalid_argument("invalid annotation workspace alignment");
    const auto intervals = common::math::checked_multiply<std::size_t>(
        (std::uint64_t{source_width} + 1) / 2, sizeof(std::pair<std::uint32_t, std::uint32_t>),
        "mask interval workspace overflow");
    return common::math::checked_add(
        keypoints ? common::math::checked_add(
                        aligned(capacity / sizeof(PackedInstance) * sizeof(PackedJointSpan)),
                        aligned(capacity / sizeof(PackedKeypoint) * sizeof(PackedKeypoint)),
                        "joint workspace overflow")
                  : 0,
        common::math::checked_add(
            aligned(capacity / sizeof(PackedInstance) * sizeof(PackedInstance)),
            common::math::checked_add(aligned(capacity / sizeof(RLEPair) * sizeof(RLEPair)),
                                      aligned(intervals), "label workspace overflow"),
            "label workspace overflow"),
        "joint workspace overflow");
  }

  /// Bind the requested buffers to a sufficient supplied arena or obtain unshared local storage.
  void prepare(std::uint32_t width, CompileAllowance custody = {},
               std::size_t capacity = initial_capacity, bool keypoints = false) {
    const auto bytes = required_bytes(width, capacity, keypoints);
    std::span<std::byte> storage;
    if (custody) {
      storage = custody.workspace();
      if (storage.size() < bytes)
        throw std::length_error("compiled labels exceed supplied arena");
      custody_ = std::move(custody);
    } else {
      if (!owned_ || owned_.use_count() != 1)
        owned_ = std::make_shared<Memory>(
            common::system::NumaTopology::Capture().permitted_nodes.front(), Memory::Lock::Pages);
      storage = owned_->ensure_storage(bytes);
      custody_ = {};
    }
    const auto bind = [&]<class T>(common::types::WorkspaceBuffer<T>& target, std::size_t count) {
      target.bind({reinterpret_cast<T*>(storage.data()), count});
      storage = storage.subspan(aligned(count * sizeof(T)));
    };
    bind(labels, capacity / sizeof(PackedInstance));
    bind(runs, capacity / sizeof(RLEPair));
    bind(joint_spans, keypoints ? capacity / sizeof(PackedInstance) : 0);
    bind(joints, keypoints ? capacity / sizeof(PackedKeypoint) : 0);
    bind(scratch_.intervals, (std::uint64_t{width} + 1) / 2);
    prepared_ = true;
    capacity_ = capacity;
  }

  /// Return the currently configured annotation payload limit in bytes.
  [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

  /// Tell whether the current buffers are backed by an execution grant.
  [[nodiscard]] bool supplied() const noexcept { return bool(custody_); }

  /// Raise a growth request carrying the measured size if it exceeds capacity.
  void require(std::size_t bytes) const {
    if (bytes > capacity_)
      throw GrowthRequired(bytes);
  }

  /// Borrow the reusable row projection intervals during label production.
  [[nodiscard]] dataset::MaskResizeScratch& scratch() noexcept { return scratch_; }

  /// Report retained byte capacity from the active allowance or local allocation.
  [[nodiscard]] std::size_t retained_bytes() const noexcept {
    return custody_ ? custody_.bytes() : owned_ ? owned_->capacity_bytes() : 0;
  }

  /// Drop borrowed storage and invalidate the pending output until preparation.
  void release_borrow() noexcept {
    custody_ = {};
    prepared_ = false;
  }

  /// Transfer the completed spans and backing once per preparation or throw if no output is ready.
  [[nodiscard]] OutputLease release_output() {
    if (!prepared_)
      throw std::logic_error("compiled labels have no prepared output");
    OutputLease result;
    result.custody = std::move(custody_);
    result.owned = owned_;
    result.labels = {labels.data(), labels.size()};
    result.runs = {runs.data(), runs.size()};
    if (!joints.empty())
      result.joint_spans = {joint_spans.data(), joint_spans.size()};
    result.joints = {joints.data(), joints.size()};
    prepared_ = false;
    return result;
  }
};
}  // namespace mmltk::backend::data::detail

#pragma once
#include "src/backend/data/detail/compiled_label_workspace.h"
#include "src/backend/data/compiled/compiled_file_layout.h"
#include "src/common/types/cancellation_observation.h"
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <filesystem>
#include "src/backend/data/detail/compile_pixel_workspace.h"
#include "src/common/io/file_digest.h"
#include <mutex>
#include <span>
#include <vector>
namespace mmltk::backend::data::detail {
class StagedArtifact;
// A tensor planning pass keeps only encoded-source identities. The existing
// slot journal stores labels and ordinals, leaving pixel runs unallocated.
struct TensorPixelSource final {
 std::filesystem::path path;
 common::io::Sha256Digest digest{};
 std::size_t encoded_bytes{};
 ImageHeader header;
 CompilePixelPolicy policy;
};
using TensorPixelSources = std::vector<TensorPixelSource>;
// The staged inode is borrowed. Slots are logical facts until a bounded file
// operation prepares them; only immutable mapping handles escape to CPU writers.
class CompiledSlotStorage final {
 struct Slot;
 struct PixelRun;

public:
 class PixelLease final {
 public:
  PixelLease() = default;
  PixelLease(PixelLease&&) noexcept;
  PixelLease& operator=(PixelLease&&) noexcept;
  ~PixelLease();
  PixelLease(const PixelLease&) = delete;
  PixelLease& operator=(const PixelLease&) = delete;
  [[nodiscard]] float* data() const noexcept { return data_; }

 private:
  friend class CompiledSlotStorage;
  PixelLease(CompiledSlotStorage*, Slot*, float*);
  void release() noexcept;
  CompiledSlotStorage* owner_ = nullptr;
  Slot* slot_ = nullptr;
  float* data_ = nullptr;
 };
 class LabelLease final {
 public:
  LabelLease(LabelLease&&) noexcept = default;
  LabelLease& operator=(LabelLease&&) noexcept;
  LabelLease(const LabelLease&) = delete;
  LabelLease& operator=(const LabelLease&) = delete;
  void append(ImageEntry&, CompiledLabelWorkspace::OutputLease, std::uint64_t ordinal_base = 0);
  void write(const ImageEntry&, CompiledLabelWorkspace::OutputLease, std::uint64_t ordinal_base = 0);
  void settle_ordinals(const ImageEntry&, std::uint64_t base, bool incomplete);

 private:
  friend class CompiledSlotStorage;
  LabelLease(CompiledSlotStorage&, std::uint32_t, PixelLease, std::unique_lock<std::mutex>);
  CompiledSlotStorage* owner_;
  std::uint32_t index_;
  PixelLease custody_;
  std::unique_lock<std::mutex> lock_;
 };
 CompiledSlotStorage(StagedArtifact&, const FileLayout&, TensorPixelSources* = nullptr);
 [[nodiscard]] bool planning() const noexcept { return sources_ != nullptr; }
 void record_source(std::uint32_t, std::filesystem::path, std::span<const std::uint8_t>, const CompilePixelWorkspacePlan&);
 ~CompiledSlotStorage();
 CompiledSlotStorage(const CompiledSlotStorage&) = delete;
 CompiledSlotStorage& operator=(const CompiledSlotStorage&) = delete;
 // Metadata-only: safe beneath a caller's short source/facts lock.
 [[nodiscard]] std::uint32_t reserve_slot();
 [[nodiscard]] FileLayout layout() const;
 // Assign physical addresses under the allocator lock, before submitting I/O.
 void assign_record(std::uint32_t, ImageEntry&);
 // File-service operations, never called beneath source/facts/admission locks.
 void prepare_pixels(std::uint32_t);
 [[nodiscard]] PixelLease pixels(std::uint32_t);
 [[nodiscard]] LabelLease labels(std::uint32_t);
 // Close admission, drain all physical writers and retire their run storage.
 void quiesce();
 void write_metadata(const FileHeader&, std::span<const std::byte> catalog, std::span<const ImageEntry> index, common::concurrency::CancellationObservation);

private:
 [[nodiscard]] PixelRun& run_locked(std::uint32_t);
 [[nodiscard]] Slot& slot_locked(std::uint32_t);
 [[nodiscard]] PixelLease operation(std::uint32_t);
 void assign_record_locked(std::uint32_t, ImageEntry&);
 StagedArtifact& artifact_;
 TensorPixelSources* sources_;
 mutable std::mutex mutex_;
 std::condition_variable changed_;
 FileLayout layout_;
 std::vector<std::unique_ptr<PixelRun>> runs_;
 const std::uint32_t initial_count_;
 std::mutex preparation_;
 std::size_t borrowers_ = 0;
 bool closed_ = false;
};
}  // namespace mmltk::backend::data::detail

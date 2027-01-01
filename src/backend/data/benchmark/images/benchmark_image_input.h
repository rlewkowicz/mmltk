#pragma once
#include "storage/storage_reservation.h"
#include "compile_execution.h"
#include "benchmark_image_decoder.h"
#include "compile_resources.h"
#include "common/types/cancellation_observation.h"
#include "common/io/file_memory.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

namespace mmltk::backend::data::benchmark_internal {
/// Provides optional resource admission and CPU scheduling for encoded image input.
using detail::CompileExecution;
/// Keeps resource custody attached to the image or pending read that consumes it.
using mmltk::backend::data::detail::CompileAllowance;
/// Retains unsatisfied mapped-byte demand until admission succeeds or the read retires.
using mmltk::backend::data::detail::CompileResourceWait;
/// Returns an admitted header for a source ID and borrowed encoded bytes or throws on rejection.
using CachedImageValidator =
    std::function<BenchmarkImageHeader(std::uint64_t, std::span<const std::uint8_t>)>;

/// Reports an unreadable cached image with its source slot and physical ID.
class BenchmarkImageReadError final : public std::runtime_error {
public:
  /// Captures both identifiers and includes the underlying read diagnostic.
  BenchmarkImageReadError(std::uint16_t, std::uint64_t, std::string);
  /// Returns the source slot used to route recovery.
  [[nodiscard]] std::uint16_t source_index() const noexcept;
  /// Returns the original image identifier within that source.
  [[nodiscard]] std::uint64_t source_image_id() const noexcept;

private:
  /// Retains the source slot for targeted failure handling.
  std::uint16_t source_index_;
  /// Retains the failing source image ID.
  std::uint64_t source_image_id_;
};

/// Binds an admitted header to immutable input bytes or a compact file identity checked on
/// reopening. The compact form holds no descriptor or mapping. Source publication separately
/// protects against mutation.
class BenchmarkEncodedImage final {
public:
  /// Sets the ordinary encoded input window to 32 MiB.
  static constexpr std::size_t normal_window_bytes = 32ULL << 20;
  /// Budgets two simultaneous descriptors for the cache bucket and temporary output.
  static constexpr std::size_t publication_descriptors = 2;
  /// Shares immutable header, identity and any encoded payload custody.
  using Ptr = std::shared_ptr<const BenchmarkEncodedImage>;
  /// Distinguishes retained byte storage from a file identity requiring reopening.
  enum class Storage : std::uint8_t {
    /// References charged reusable bytes retained by the input owner.
    Pooled,
    /// References the exact file generation through a read-only mapping.
    Mapped,
    /// Retains header and file identity without a descriptor or encoded bytes.
    HeaderOnly
  };
  class Opened;
  /// Requires retained storage and nonempty bytes of the published file's exact length and shares
  /// its admitted header.
  [[nodiscard]] static Ptr pooled(CompileAllowance, std::shared_ptr<const void>,
                                  std::span<const std::uint8_t>, Ptr published);
  /// Copies encoded bytes in cancellable 1 MiB steps into a reserved input slice after the caller
  /// has also admitted conversion scratch.
  [[nodiscard]] Ptr preload(CompileAllowance,
                            mmltk::common::concurrency::CancellationObservation) const;
  /// Opens a cached ID relative to a borrowed directory, returning null on a miss and reusing a
  /// header only for matching file identity.
  [[nodiscard]] static Ptr open(
      int directory, std::uint64_t, const CachedImageValidator&,
      mmltk::common::concurrency::CancellationObservation, CompileExecution* = nullptr,
      CompileAllowance = {}, Ptr admitted = {},
      std::uint64_t maximum_bytes = std::numeric_limits<std::uint64_t>::max());
  /// Takes an opened file and validates a nonempty regular payload within the byte limit, returning
  /// null for empty or nonregular input.
  [[nodiscard]] static Ptr open(mmltk::common::io::FileHandle, std::uint64_t,
                                const CachedImageValidator&,
                                mmltk::common::concurrency::CancellationObservation,
                                CompileExecution*, CompileAllowance, Ptr admitted,
                                std::uint64_t maximum_bytes);
  /// Inspects a cached file once and retains that inode for deferred admission, returning null on a
  /// cache miss.
  [[nodiscard]] static std::unique_ptr<Opened> open_deferred(
      int directory, std::uint64_t, mmltk::common::concurrency::CancellationObservation,
      CompileAllowance controls, Ptr admitted = {},
      std::uint64_t maximum_bytes = std::numeric_limits<std::uint64_t>::max());
  /// Publishes nonempty bytes through reserved staging and returns a retained file fact only when a
  /// header is supplied.
  static Ptr publish(const std::filesystem::path&, std::span<const std::uint8_t>,
                     mmltk::common::concurrency::CancellationObservation,
                     detail::StorageReservationPool&, std::optional<BenchmarkImageHeader> = {},
                     CompileAllowance = {}, bool retain_mapping = true, int directory = -1,
                     std::string_view relative = {});
  /// Creates destination storage accounting under an optional parent and publishes bytes with
  /// optional mapping retention.
  static Ptr publish(const std::filesystem::path&, std::span<const std::uint8_t>,
                     mmltk::common::concurrency::CancellationObservation,
                     detail::StorageReservationPool* = nullptr,
                     std::optional<BenchmarkImageHeader> = {}, CompileAllowance = {},
                     bool retain_mapping = true, int directory = -1,
                     std::string_view relative = {});
  /// Publishes relative to a directory and falls back to a compact header when mapping descriptor
  /// capacity cannot be acquired immediately.
  static Ptr publish(int directory, std::uint64_t, std::span<const std::uint8_t>,
                     BenchmarkImageHeader, mmltk::common::concurrency::CancellationObservation,
                     detail::StorageReservationPool&, CompileExecution*,
                     CompileAllowance input = {}, bool retain_mapping = true);
  /// Returns a compact copy retaining only header and file identity.
  [[nodiscard]] Ptr header_only() const;
  /// Drops charged input capacity while preserving independently owned uncharged mappings or a
  /// checked identity for reopening.
  [[nodiscard]] Ptr file_input() const;

  /// Compares device, inode, byte size and nanosecond modification time.
  [[nodiscard]] bool same_file(const BenchmarkEncodedImage& other) const noexcept {
    return identity_ == other.identity_;
  }

  /// Borrows the admitted header associated with this exact input.
  [[nodiscard]] const BenchmarkImageHeader& header() const noexcept { return header_; }

  /// Borrows encoded bytes while custody lasts or returns an empty span for a compact file fact.
  [[nodiscard]] std::span<const std::uint8_t> encoded() const noexcept { return encoded_; }

  /// Returns the captured file length in bytes even without a retained mapping.
  [[nodiscard]] std::size_t size() const noexcept { return identity_[2]; }

  /// Borrows the grant retaining any charged storage.
  [[nodiscard]] const CompileAllowance& allowance() const noexcept { return allowance_; }

  /// Borrows the shared handle that keeps the encoded span valid.
  [[nodiscard]] const std::shared_ptr<const void>& backing() const noexcept { return backing_; }

  /// Reports how the admitted payload is currently retained.
  [[nodiscard]] Storage storage() const noexcept { return storage_; }

  /// Reports whether retaining this image consumes charged byte capacity.
  [[nodiscard]] bool charged_bytes() const noexcept { return charged_bytes_; }

private:
  /// Stores device, inode, length and the seconds and nanoseconds of modification time.
  using Identity = std::array<std::uint64_t, 5>;
  /// Associates immutable bytes and header with resource custody, file identity and optional
  /// backing for pressure relief.
  BenchmarkEncodedImage(CompileAllowance, std::shared_ptr<const void>,
                        std::span<const std::uint8_t>, BenchmarkImageHeader, Identity, Storage,
                        bool, Ptr = {});
  /// Records an opened regular file's identity, returning null for unusable shape and rejecting
  /// excess size.
  [[nodiscard]] static std::unique_ptr<Opened> inspect(mmltk::common::io::FileHandle, std::uint64_t,
                                                       CompileAllowance, Ptr, std::uint64_t);
  /// Maps the inspected inode and validates its header unless previously admitted identity matches,
  /// propagating capacity and cancellation failures.
  [[nodiscard]] static Ptr read_opened(const Opened&, const CachedImageValidator&,
                                       mmltk::common::concurrency::CancellationObservation,
                                       CompileExecution*, CompileAllowance, bool);
  /// Retains any grant required by this image's storage.
  CompileAllowance allowance_;
  /// Owns the mapping or pooled allocation referenced by the encoded view.
  std::shared_ptr<const void> backing_;
  /// References the current immutable payload and stays empty for header-only custody.
  std::span<const std::uint8_t> encoded_;
  /// Records the codec and dimensions admitted for these bytes.
  BenchmarkImageHeader header_;
  /// Preserves file identity across pathname changes and checked reopening.
  Identity identity_;
  /// Selects pooling, mapping or compact header retention.
  Storage storage_;
  /// Indicates that the payload cannot outlive its byte grant.
  bool charged_bytes_;
  /// Retains a published file alternative when pooled input must release its workspace.
  Ptr file_backing_;
};

/// Keeps the inspected descriptor and controls while waiting for complete mapped-byte and parser
/// admission. Release parser scratch before returning its grant. Keep mapped bytes charged through
/// the last reader.
class BenchmarkEncodedImage::Opened final {
public:
  /// Returns null while capacity is deferred and consumes the descriptor on success or failure,
  /// retiring any pending demand.
  [[nodiscard]] Ptr try_read(CompileExecution*,
                             mmltk::common::concurrency::CancellationObservation);
  /// Releases the remaining descriptor and outstanding resource request.
  ~Opened();
  /// Disables copying of the pending inode and resource wait.
  Opened(const Opened&) = delete;
  /// Prevents replacement of a pending read by copy assignment.
  Opened& operator=(const Opened&) = delete;

private:
  friend class BenchmarkEncodedImage;
  /// Takes the inspected descriptor, source identity, controls and any prior header for comparison.
  Opened(mmltk::common::io::FileHandle, std::uint64_t, Identity, CompileAllowance, Ptr);
  /// Retains descriptor and control capacity during deferral.
  CompileAllowance controls_;
  /// Keeps the current unsatisfied resource demand visible until retirement.
  std::unique_ptr<CompileResourceWait> wait_;
  /// Pins the inspected inode through deferred byte admission.
  mmltk::common::io::FileHandle file_;
  /// Identifies the cached image passed to validation.
  std::uint64_t image_id_;
  /// Preserves the inspected size and generation for mapping and header reuse.
  Identity identity_;
  /// Optionally retains a prior admitted header for the same file identity.
  Ptr admitted_;
};

/// Builds the cache path using a low-byte hexadecimal bucket and sixteen-digit JPEG basename.
[[nodiscard]] std::filesystem::path cached_image_path(const std::filesystem::path&, std::uint64_t);
/// Writes a null-terminated relative cache path into at least 24 bytes and returns its 23-character
/// length.
[[nodiscard]] std::size_t format_cached_image_relative_path(std::uint64_t, std::span<char>);
}  // namespace mmltk::backend::data::benchmark_internal

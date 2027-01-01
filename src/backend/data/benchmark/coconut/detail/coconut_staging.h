#pragma once
#include "compile_resources.h"
#include "storage/storage_reservation.h"
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <span>
#include <type_traits>
#include <utility>

namespace mmltk::backend::data::detail {
class FileWorkQueue;
}

namespace mmltk::backend::data::benchmark_internal {
/// Appends immutable input ranges into fixed mapped blocks whose shared custody survives allocator
/// retirement.
class CoconutStaging final {
  struct Block;

public:
  /// Pairs an immutable byte span with the block retaining it.
  struct Bytes {
    /// Keeps the mapped range alive independently of the append owner.
    std::shared_ptr<const void> owner;
    /// Borrows the published bytes while their owner is retained.
    std::span<const std::byte> values;
  };

  /// Provides a typed immutable range with shared lifetime for its mapped elements.
  template <class T>
  struct Range {
    /// Retains the block containing the typed payload.
    std::shared_ptr<const void> owner;
    /// Borrows the copied elements in their original order.
    std::span<const T> values;
  };

  /// Reserves an aligned destination without borrowing source payload, leaving failed fills as
  /// unpublished holes.
  class Request final {
  public:
    /// Creates an immediately ready empty range.
    Request() = default;
    /// Requires a positive power-of-two byte alignment no greater than 4096.
    Request(std::size_t bytes, std::size_t alignment);

    /// Reports whether a nonempty destination has acquired backing or the request needs no storage.
    [[nodiscard]] bool ready() const noexcept { return !bytes_ || bool(owner_); }

    /// Borrows the writable destination for filling and rejects an unprepared request.
    [[nodiscard]] std::span<std::byte> target() const;

    /// Returns the prepared byte range with shared backing for publication after filling.
    [[nodiscard]] Bytes bytes() const { return {owner_, target()}; }

  private:
    friend class CoconutStaging;
    /// Counts requested payload bytes before alignment padding.
    std::size_t bytes_ = 0;
    /// Sets the required starting address alignment in bytes.
    std::size_t alignment_ = 1;
    /// Retains the claimed block through filling and subsequent publication.
    std::shared_ptr<const void> owner_;
    /// Borrows the exact writable byte extent assigned to this request.
    std::span<std::byte> target_;
  };

  /// Uses the supplied or temporary directory and requires a nonzero block size, defaulting to 4
  /// MiB.
  explicit CoconutStaging(const std::filesystem::path& = {},
                          detail::StorageReservationPool* = nullptr,
                          std::size_t block_bytes = 4U << 20);
  /// Releases the active block while preserving storage held by published ranges.
  void retire() noexcept;
  /// Attempts a short aligned claim from existing storage under lock and returns false if growth is
  /// needed.
  [[nodiscard]] bool try_claim(Request&);
  /// Rechecks existing capacity before serialized block growth using the supplied descriptor grant.
  void prepare(Request&, const detail::CompileAllowance& descriptor);
  /// Prepares directly for standalone callers or through the scheduler's file service from outside
  /// CPU lanes.
  void prepare(Request&, detail::CompileExecution* = nullptr, detail::FileWorkQueue* = nullptr,
               const detail::CompileAllowance& parent = {});

  /// Copies trivially copyable elements into aligned staging and returns an immutable range
  /// retaining its block.
  template <class T>
  [[nodiscard]] Range<T> copy(std::span<const T> values,
                              detail::CompileExecution* execution = nullptr,
                              detail::FileWorkQueue* files = nullptr,
                              const detail::CompileAllowance& parent = {}) {
    static_assert(std::is_trivially_copyable_v<T>);
    Request request(values.size_bytes(), alignof(T));
    prepare(request, execution, files, parent);
    const auto target = request.target();
    if (!target.empty())
      std::memcpy(target.data(), values.data(), target.size());
    auto range = request.bytes();
    return {std::move(range.owner),
            {reinterpret_cast<const T*>(range.values.data()), values.size()}};
  }

private:
  /// Names the directory containing preallocated staging artifacts.
  std::filesystem::path directory_;
  /// Accounts for physical allocation under the optional parent storage pool.
  detail::StorageReservationPool storage_;
  /// Sets the minimum size in bytes for each newly allocated block.
  std::size_t block_bytes_;
  /// Protects active block replacement and short aligned range claims.
  std::mutex mutex_;
  /// Serializes physical block creation independently of concurrent mapped copies.
  std::mutex preparation_mutex_;
  /// Shares the current append block with all ranges already allocated from it.
  std::shared_ptr<Block> active_;
};
}  // namespace mmltk::backend::data::benchmark_internal

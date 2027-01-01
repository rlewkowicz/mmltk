#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string_view>

namespace mmltk::backend::data::detail {
/// Reports capacity rejection with the requested, reserved and available byte counts.
class InsufficientStorage final : public std::runtime_error {
public:
  /// Accepts a diagnostic describing the failed capacity check.
  using std::runtime_error::runtime_error;
};

/// Coordinates outstanding physical allocation promises by filesystem among pools sharing a ledger.
/// Each device serializes its own samples and charges. Diagnostic callbacks run outside the ledger
/// locks.
class StorageReservationPool final {
  struct Ledger;
  struct Destination;

public:
  /// Borrowed diagnostic snapshot valid during a capacity callback.
  struct Observation {
    /// Destination that triggered the capacity transaction.
    const std::filesystem::path& path;
    /// Caller-supplied purpose of the storage request.
    std::string_view description;
    /// Bytes requiring capacity after allocation credit.
    std::uint64_t required;
    /// Records sibling charges during admission and the updated total after a successful explicit
    /// sample or a nonincreasing replacement.
    std::uint64_t outstanding;
    /// Usable bytes returned by the latest capacity sample, or zero before sampling.
    std::uint64_t available;
    /// Number of filesystem availability reads attempted.
    std::uint64_t capacity_samples = 0;
    /// Retry count, zero for single-sample transactions.
    std::uint64_t retries = 0;
    /// Elapsed transaction time in nanoseconds.
    std::uint64_t duration_ns = 0;
    /// True when the capacity transaction exits by exception.
    bool failed = false;
  };

  /// Receives diagnostics after ledger locks are released. Exceptions from the sink are ignored.
  using Observer = std::function<void(const Observation&)>;

  /// Single-owner promise whose unbacked portion stays charged until reconciliation or release.
  class Reservation final {
  public:
    /// Creates an empty reservation without charging any device.
    Reservation() = default;
    /// Forbids copying a charge that must be retired exactly once.
    Reservation(const Reservation&) = delete;
    /// Disallows sharing mutation responsibility for a promise.
    Reservation& operator=(const Reservation&) = delete;
    /// Transfers an existing charge without changing the ledger balance.
    Reservation(Reservation&&) noexcept;
    /// Drops the current charge before taking over the source reservation.
    Reservation& operator=(Reservation&&) noexcept;
    /// Returns the remaining unbacked charge to the filesystem ledger.
    ~Reservation();
    /// Checks the file and probe still belong to the registered device before crediting physical
    /// blocks.
    void reconcile(int descriptor);
    /// Replaces the allocation credit with a measured byte count while preserving promised size.
    void reconcile_allocated(std::uint64_t);
    /// Restores the entire promise to outstanding status before backing may disappear.
    void withdraw_allocation();
    /// Replaces the promised total, checking capacity if the uncovered charge grows.
    void resize(std::uint64_t promised, std::string_view description);
    /// Raises the promised total when needed, leaving a larger promise intact.
    void grow(std::uint64_t promised, std::string_view description);
    /// Commits measured backing and additional physical growth in one fresh capacity check.
    /// Rejection preserves both prior values.
    void reserve_growth(std::uint64_t allocated, std::uint64_t additional,
                        std::string_view description);
    /// Removes this reservation's outstanding balance once and drops the destination.
    void release() noexcept;

  private:
    friend class StorageReservationPool;
    /// Adopts a charge already admitted against the destination ledger.
    Reservation(std::shared_ptr<Destination>, std::uint64_t promised, std::uint64_t allocated);
    /// Returns promised bytes minus credited allocation, floored at zero.
    [[nodiscard]] std::uint64_t outstanding() const noexcept;
    /// Updates local totals only after the filesystem accepts the replacement charge.
    void replace(std::uint64_t promised, std::uint64_t allocated, std::string_view description,
                 bool sample);
    /// Keeps the registered device and shared ledger alive until release.
    std::shared_ptr<Destination> destination_;
    /// Total physical bytes covered by this promise.
    std::uint64_t promised_ = 0;
    /// Physical allocation credited against the promise.
    std::uint64_t allocated_ = 0;
  };

  /// Registers the destination's existing filesystem, optionally reusing another pool's ledger.
  StorageReservationPool(std::filesystem::path, Observer = {},
                         StorageReservationPool* shared = nullptr);
  /// Checks the current filesystem capacity without establishing a persistent charge.
  static void require_capacity(const std::filesystem::path&, std::uint64_t required,
                               std::string_view description, Observer = {});
  /// Admits a promise net of supplied allocation credit and returns its sole owner.
  [[nodiscard]] Reservation reserve(std::uint64_t promised, std::string_view description,
                                    std::uint64_t allocated = 0);
  /// Reads the shared unbacked balance for this destination's device.
  [[nodiscard]] std::uint64_t outstanding() const;
  /// Rechecks device identity and returns usable bytes after outstanding charges, floored at zero.
  [[nodiscard]] std::uint64_t remaining() const;
  /// Converts a regular file's block count to physical bytes with overflow checks.
  [[nodiscard]] static std::uint64_t allocated_bytes(int descriptor);

private:
  /// Shared destination state retained by reservations beyond the pool lifetime.
  std::shared_ptr<Destination> destination_;
};
}  // namespace mmltk::backend::data::detail

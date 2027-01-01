#include "storage_reservation.h"
#include "compile_observation.h"
#include "common/io/file_memory.h"
#include "common/math/checked_arithmetic.h"
#include "pch_linux.h"
#include <sys/statvfs.h>
#include "pch_std.h"

namespace mmltk::backend::data::detail {
namespace {
/// Delivers one optional storage transaction observation on scope exit.
class CapacityObservation final {
  /// Borrows the sink for the duration of the admission transaction.
  const StorageReservationPool::Observer& observer_;
  /// Accumulates the last capacity values and sample count.
  StorageReservationPool::Observation value_;
  /// Measures transaction latency only when a sink is installed.
  CompileObservationClock clock_;
  /// Unwinding depth at entry used to detect transaction failure.
  int exceptions_;

public:
  /// Borrows the path and description and starts any requested timing.
  CapacityObservation(const StorageReservationPool::Observer& observer,
                      const std::filesystem::path& path, std::string_view description)
      : observer_(observer),
        value_{path, description, 0, 0, 0},
        clock_(bool(observer)),
        exceptions_(observer ? std::uncaught_exceptions() : 0) {}

  /// Reports elapsed time and failure outside ledger locks, suppressing sink exceptions.
  ~CapacityObservation() {
    if (!observer_)
      return;
    value_.duration_ns = clock_.elapsed();
    value_.failed = std::uncaught_exceptions() > exceptions_;
    try {
      observer_(value_);
    } catch (...) {
    }
  }

  /// Counts a requested filesystem capacity read for enabled diagnostics.
  void sample() noexcept {
    if (observer_)
      ++value_.capacity_samples;
  }

  /// Records the current request, sibling or committed balance and available bytes.
  void capacity(std::uint64_t required, std::uint64_t outstanding,
                std::uint64_t available) noexcept {
    if (observer_) {
      value_.required = required;
      value_.outstanding = outstanding;
      value_.available = available;
    }
  }
};

/// Finds the closest existing directory at or above a normalized destination for filesystem probes.
std::filesystem::path existing_parent(const std::filesystem::path& path) {
  auto probe = std::filesystem::absolute(path).lexically_normal();
  while (!std::filesystem::is_directory(probe)) {
    const auto parent = probe.parent_path();
    if (parent == probe || parent.empty())
      throw std::runtime_error("cannot locate storage filesystem");
    probe = parent;
  }
  return probe;
}

/// Computes usable bytes from available fragments with checked multiplication.
std::uint64_t available_bytes(const std::filesystem::path& probe) {
  struct statvfs status{};
  if (::statvfs(probe.c_str(), &status) != 0)
    throw common::io::errno_error("cannot inspect storage", probe.string());
  return common::math::checked_multiply(status.f_bavail, status.f_frsize,
                                        "available storage overflow");
}

/// Throws InsufficientStorage when existing and requested promises exceed usable bytes.
void check_capacity(std::uint64_t available, std::uint64_t reserved, std::uint64_t required,
                    std::string_view description) {
  if (reserved > available || required > available - reserved)
    throw InsufficientStorage("insufficient storage for " + std::string(description) +
                              ": requires " + std::to_string(required) + " bytes with " +
                              std::to_string(reserved) + " bytes outstanding, available " +
                              std::to_string(available));
}
}  // namespace

/// Registers stable per-device balances for pools sharing storage accounting.
struct StorageReservationPool::Ledger {
  /// Serializes capacity samples and promise updates for one filesystem.
  struct Filesystem {
    /// Keeps sibling reservations charged throughout sampling and commitment.
    std::mutex mutex;
    /// Promised bytes not yet credited to physical allocation.
    std::uint64_t outstanding = 0;

    /// Substitutes one outstanding balance under lock, sampling on growth or explicit request and
    /// preserving the previous charge on rejection.
    void replace(std::uint64_t previous, std::uint64_t required, bool sample,
                 const std::filesystem::path& probe, std::string_view description,
                 CapacityObservation& observation) {
      const std::lock_guard lock(mutex);
      const auto others = outstanding - previous;
      std::uint64_t available = 0;
      observation.capacity(required, others, 0);
      // Explicit observations also cover new reservations with fully credited bytes.
      if (sample || required > previous) {
        // Keep every sibling promise charged across this single sample and commit.
        // Physical writes may continue, but their settlement takes this same lock.
        observation.sample();
        available = available_bytes(probe);
        observation.capacity(required, others, available);
        if (required)
          check_capacity(available, others, required, description);
      }
      outstanding = common::math::checked_add(others, required, "storage reservation overflow");
      if (sample || required <= previous)
        observation.capacity(required, outstanding, available);
    }
  };

  /// Protects device registration independently of each filesystem's transactions. Entries remain
  /// stable until the last destination or reservation releases the ledger.
  std::mutex mutex;
  /// Stable per-device entries retained for the shared ledger lifetime.
  std::unordered_map<std::uint64_t, Filesystem> filesystems;
};

/// Binds a requested output path to its capacity probe and shared device balance.
struct StorageReservationPool::Destination {
  /// Original destination included in diagnostics.
  std::filesystem::path path;
  /// Existing directory used for filesystem identity and free-space checks.
  std::filesystem::path probe;
  /// Optional callback for completed capacity transactions.
  Observer observer;
  /// Keeps the registry alive for every outstanding reservation.
  std::shared_ptr<Ledger> ledger;
  /// Stable balance selected during registration.
  Ledger::Filesystem* filesystem = nullptr;
  /// Device identity used to reject later filesystem changes.
  dev_t device{};
};

void StorageReservationPool::require_capacity(const std::filesystem::path& path,
                                              std::uint64_t required, std::string_view description,
                                              Observer observer) {
  CapacityObservation observation(observer, path, description);
  observation.capacity(required, 0, 0);
  observation.sample();
  const auto available = available_bytes(existing_parent(path));
  observation.capacity(required, 0, available);
  check_capacity(available, 0, required, description);
}

StorageReservationPool::StorageReservationPool(std::filesystem::path path, Observer observer,
                                               StorageReservationPool* shared)
    : destination_(std::make_shared<Destination>()) {
  destination_->probe = existing_parent(path);
  destination_->path = std::move(path);
  destination_->observer = std::move(observer);
  destination_->ledger = shared ? shared->destination_->ledger : std::make_shared<Ledger>();
  struct stat status{};
  if (::stat(destination_->probe.c_str(), &status) != 0)
    throw common::io::errno_error("cannot identify storage filesystem",
                                  destination_->probe.string());
  destination_->device = status.st_dev;
  const std::lock_guard lock(destination_->ledger->mutex);
  destination_->filesystem =
      &destination_->ledger->filesystems.try_emplace(static_cast<std::uint64_t>(status.st_dev))
           .first->second;
}

StorageReservationPool::Reservation::Reservation(std::shared_ptr<Destination> destination,
                                                 std::uint64_t promised, std::uint64_t allocated)
    : destination_(std::move(destination)), promised_(promised), allocated_(allocated) {
}

StorageReservationPool::Reservation::Reservation(Reservation&& other) noexcept
    : destination_(std::move(other.destination_)),
      promised_(other.promised_),
      allocated_(other.allocated_) {
}

StorageReservationPool::Reservation& StorageReservationPool::Reservation::operator=(
    Reservation&& other) noexcept {
  if (this != &other) {
    release();
    destination_ = std::move(other.destination_);
    promised_ = other.promised_;
    allocated_ = other.allocated_;
  }
  return *this;
}

StorageReservationPool::Reservation::~Reservation() {
  release();
}

std::uint64_t StorageReservationPool::Reservation::outstanding() const noexcept {
  return promised_ > allocated_ ? promised_ - allocated_ : 0;
}

void StorageReservationPool::Reservation::release() noexcept {
  if (!destination_)
    return;
  {
    const std::lock_guard lock(destination_->filesystem->mutex);
    destination_->filesystem->outstanding -= outstanding();
  }
  destination_.reset();
}

std::uint64_t StorageReservationPool::remaining() const {
  const auto& target = *destination_;
  auto& fs = *target.filesystem;
  const std::lock_guard lock(fs.mutex);
  struct stat named{};
  if (::stat(target.probe.c_str(), &named) || named.st_dev != target.device)
    throw std::runtime_error("storage filesystem changed during admission");
  const auto bytes = available_bytes(target.probe);
  return bytes > fs.outstanding ? bytes - fs.outstanding : 0;
}

std::uint64_t StorageReservationPool::allocated_bytes(int descriptor) {
  struct stat status{};
  if (::fstat(descriptor, &status) != 0)
    throw common::io::errno_error("cannot reconcile staging allocation");
  if (!S_ISREG(status.st_mode))
    throw std::runtime_error("staging allocation is not a regular file");
  return common::math::checked_multiply(
      common::math::checked_cast<std::uint64_t>(status.st_blocks, "allocation overflow"),
      std::uint64_t{512}, "allocation overflow");
}

void StorageReservationPool::Reservation::reconcile(int descriptor) {
  if (!destination_)
    return;
  struct stat opened{}, named{};
  if (::fstat(descriptor, &opened) || ::stat(destination_->probe.c_str(), &named) ||
      opened.st_dev != destination_->device || named.st_dev != destination_->device)
    throw std::runtime_error("storage reservation changed filesystem");
  reconcile_allocated(StorageReservationPool::allocated_bytes(descriptor));
}

void StorageReservationPool::Reservation::reconcile_allocated(std::uint64_t allocated) {
  if (!destination_)
    return;
  auto& fs = *destination_->filesystem;
  const std::lock_guard lock(fs.mutex);
  const auto remaining = promised_ > allocated ? promised_ - allocated : 0;
  fs.outstanding = common::math::checked_add(fs.outstanding - outstanding(), remaining,
                                             "storage reservation overflow");
  allocated_ = allocated;
}

void StorageReservationPool::Reservation::withdraw_allocation() {
  reconcile_allocated(0);
}

void StorageReservationPool::Reservation::grow(std::uint64_t promised,
                                               std::string_view description) {
  if (promised > promised_)
    resize(promised, description);
}

void StorageReservationPool::Reservation::resize(std::uint64_t promised,
                                                 std::string_view description) {
  replace(promised, allocated_, description, false);
}

void StorageReservationPool::Reservation::reserve_growth(std::uint64_t allocated,
                                                         std::uint64_t additional,
                                                         std::string_view description) {
  // Sampling is required even when the previous outstanding promise is larger:
  // physical writes may have consumed it since the last backing observation.
  replace(common::math::checked_add(allocated, additional, "staged growth overflow"), allocated,
          description, true);
}

void StorageReservationPool::Reservation::replace(std::uint64_t promised, std::uint64_t allocated,
                                                  std::string_view description, bool sample) {
  if (!destination_)
    throw std::logic_error("cannot resize an empty storage reservation");
  CapacityObservation observation(destination_->observer, destination_->path, description);
  const auto remaining = promised > allocated ? promised - allocated : 0;
  destination_->filesystem->replace(outstanding(), remaining, sample, destination_->probe,
                                    description, observation);
  promised_ = promised;
  allocated_ = allocated;
}

StorageReservationPool::Reservation StorageReservationPool::reserve(std::uint64_t promised,
                                                                    std::string_view description,
                                                                    std::uint64_t allocated) {
  CapacityObservation observation(destination_->observer, destination_->path, description);
  const auto required = promised > allocated ? promised - allocated : 0;
  destination_->filesystem->replace(0, required, true, destination_->probe, description,
                                    observation);
  return Reservation(destination_, promised, allocated);
}

std::uint64_t StorageReservationPool::outstanding() const {
  const std::lock_guard lock(destination_->filesystem->mutex);
  return destination_->filesystem->outstanding;
}
}  // namespace mmltk::backend::data::detail

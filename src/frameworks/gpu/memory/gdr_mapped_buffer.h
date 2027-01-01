#pragma once
#include <chrono>
#include <cuda.h>
#include <cstddef>
#include <memory>
#include <span>
#include <stop_token>
#include <stdexcept>

namespace mmltk::frameworks::gpu {
/// Signals that the selected GPU or driver cannot provide the requested GDR transport.
class GdrTransportUnavailable final : public std::runtime_error {
public:
  /// Preserves the transport-specific reason in the runtime error message.
  using std::runtime_error::runtime_error;
};

namespace detail {
class GdrBufferBackend;
}

/// Serialize control calls, join host writers before shutdown and keep the CUDA context alive
/// through all leases. Submit GPU work only after host copies return. Construct with the owning
/// context current. Leases can outlive growth and move between workers.
class GdrMappedBuffer final {
  struct Storage;
  struct Lifetime;

public:
  /// Required 64 KiB alignment for mapped device addresses and capacities.
  static constexpr std::size_t mapping_alignment = 65536;

  /// Defines an exclusive byte interval for one CPU writer.
  struct WriteRange {
    /// Absolute byte position of the interval's first writable byte.
    std::size_t offset{};
    /// Number of bytes reserved for this writer.
    std::size_t bytes{};
  };

  /// Keeps one disjoint host-write interval exclusive until release.
  class WriteLease final {
  public:
    /// Creates an unassigned destination for a writer reservation.
    WriteLease() = default;
    /// Releases the interval so the slot can admit readers when all writers finish.
    ~WriteLease() noexcept;
    /// Disallows concurrent ownership of the same exclusive byte interval.
    WriteLease(const WriteLease&) = delete;
    /// Prevents copying another writer's reservation into this lease.
    WriteLease& operator=(const WriteLease&) = delete;
    /// Transfers the interval without changing the outstanding writer count.
    WriteLease(WriteLease&&) noexcept;
    /// Returns the current interval before taking over another writer's reservation.
    WriteLease& operator=(WriteLease&&) noexcept;
    /// Copies synchronously at an absolute byte offset and rejects writes outside the interval.
    void write(std::size_t offset, std::span<const std::byte> bytes) const;

  private:
    friend class GdrMappedBuffer;
    /// Keeps the mapped generation alive throughout the host write.
    std::shared_ptr<Storage> storage_;
    /// Bounds every copy performed through this lease.
    WriteRange range_;
    /// Returns one writer count before releasing the storage reference.
    void reset() noexcept;
  };

  // Acquire the complete disjoint set or none. Outstanding asynchronous reads
  // are queried on the owning context. No allocation or GPU wait is performed.
  // Supply equal numbers of sorted ranges and empty destination leases.
  /// Claims sorted disjoint ranges into equally many empty leases without waiting, rejecting
  /// DMA-BUF mappings.
  [[nodiscard]] bool try_writers(std::span<const WriteRange>, std::span<WriteLease>);

  /// Pins a mapping across growth and tracks consumption on the allocation's CUDA context.
  class ReadLease final {
  public:
    /// Starts with no GPU storage or consumer obligation.
    ReadLease() noexcept = default;
    /// Releases CPU ownership and flags unrecorded use for context-wide settlement.
    ~ReadLease() noexcept;
    /// Transfers the mapping and its consumer recording status.
    ReadLease(ReadLease&&) noexcept;
    /// Resolves the previous reader before adopting the incoming completion state.
    ReadLease& operator=(ReadLease&&) noexcept;
    /// Restricts each tracked reader count to a single owning lease.
    ReadLease(const ReadLease&) = delete;
    /// Disallows duplicating the responsibility to record GPU consumption.
    ReadLease& operator=(const ReadLease&) = delete;
    /// Returns the aligned GPU address or zero for an empty lease.
    [[nodiscard]] CUdeviceptr device_data() const noexcept;
    /// Returns the borrowed generation's capacity in bytes or zero without storage.
    [[nodiscard]] std::size_t capacity_bytes() const noexcept;
    /// Record the final use on each consuming owner stream. Complete foreign copies before release.
    /// Exhausted tracking capacity throws.
    void record_consumed(CUstream);

    /// Releases without recording only after independently proving no physical read remains.
    void release_settled() noexcept {
      recorded_ = true;
      reset();
    }

  private:
    friend class GdrMappedBuffer;
    /// Registers a reader under the storage lock and rejects outstanding CPU writers.
    explicit ReadLease(std::shared_ptr<Storage>);
    /// Marks unrecorded consumption for settlement before dropping the reader count.
    void reset() noexcept;
    /// Retains the exact mapping acquired even if the buffer subsequently grows.
    std::shared_ptr<Storage> storage_;
    /// Indicates that consumption was recorded or independently settled.
    bool recorded_ = false;
  };

  /// Requires the current owner context and defaults to tracking one consumer stream.
  explicit GdrMappedBuffer(CUcontext owner, std::size_t consumer_stream_capacity = 1);
  /// Accepts an injected backend and rejects missing ownership or zero consumer capacity.
  GdrMappedBuffer(CUcontext owner, std::size_t consumer_stream_capacity,
                  std::shared_ptr<detail::GdrBufferBackend>);
  /// Drops owner access while outstanding leases retain their mapped generation.
  ~GdrMappedBuffer() noexcept;
  /// Keeps each writable slot under a single control owner.
  GdrMappedBuffer(const GdrMappedBuffer&) = delete;
  /// Forbids replacing a slot by copying another buffer's mappings.
  GdrMappedBuffer& operator=(const GdrMappedBuffer&) = delete;
  /// Installs larger storage without copying contents and lets prior leases keep old mappings.
  void ensure_bytes(std::size_t);
  /// Returns currently usable mapped capacity in bytes, zero before allocation.
  [[nodiscard]] std::size_t capacity_bytes() const noexcept;
  /// Reports whether the current mapping uses the DMA-BUF backend.
  [[nodiscard]] bool uses_dmabuf() const noexcept;
  /// Settle prior reads and copy synchronously. Return false only for cancellation before copying.
  /// Optionally report lock wait in nanoseconds.
  [[nodiscard]] bool write(std::size_t offset, std::span<const std::byte>, std::stop_token = {},
                           std::chrono::nanoseconds* wait = nullptr);
  /// Acquires the current mapping for GPU reads and rejects absent storage or live writers.
  [[nodiscard]] ReadLease borrow();
  // Explicit owner shutdown; fails if a CPU lease still exists. Destruction
  // retains lease-owned mappings, while this method proves complete release.
  /// Requires all CPU leases to end before settling GPU consumers and explicitly retiring storage.
  void close();

private:
  friend class DeviceDmaBuffer;
  /// Registers an existing aligned device arena once without taking ownership of its allocation.
  void pin_fixed(CUdeviceptr base, std::size_t bytes);
  /// Rejects operations after shutdown begins or any generation enters terminal custody.
  void require_usable() const;
  /// Borrows the CUDA context that must remain alive through every read lease.
  CUcontext context_;
  /// Maximum number of independently pending consumer streams per mapping.
  std::size_t consumer_capacity_;
  /// Shares the selected driver adapter with replacement allocations.
  std::shared_ptr<detail::GdrBufferBackend> backend_;
  /// Tracks superseded storage and terminal failures across growth.
  std::shared_ptr<Lifetime> lifetime_;
  /// Current mapping supplied to newly acquired readers and writers.
  std::shared_ptr<Storage> storage_;
  /// Stops new work once explicit physical retirement starts.
  bool closing_ = false;
};
}  // namespace mmltk::frameworks::gpu

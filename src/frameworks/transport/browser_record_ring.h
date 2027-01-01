#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include "frameworks/serialization/cbor_wire.h"

/// Serve the local browser and mediate bounded binary records between workers and its event loop.
namespace mmltk::frameworks::transport {
/// Maximum queued records per peer, independent of the limit on bytes per record.
inline constexpr std::size_t kBrowserRecordRingCapacity = 64U;
/// Decide whether a rejected output record can be lost while the peer continues.
enum class BrowserRecordPriority : std::uint8_t {
  /// Permit dropping this record under load.
  Transient,
  /// Require closing the peer if a full queue prevents delivery.
  Critical,
};
/// Tell the producer how admission ended before a socket write is attempted.
enum class BrowserRecordPush : std::uint8_t {
  /// The queue accepted the record or already holds state at least as new.
  Enqueued,
  /// This record will not be sent. A mismatched peer generation also yields this result.
  Dropped,
  /// A required record was rejected and the peer cannot rely on continuity.
  ClosePeer,
};

/// Transfer an encoded message to the loop, optionally identifying a complete, replaceable state.
struct BrowserOutputRecord final {
  /// Owned wire payload moved into the queue and retained through the socket send.
  mmltk::frameworks::serialization::wire::ByteBuffer bytes;
  /// Failure policy when admission runs out of capacity.
  BrowserRecordPriority priority = BrowserRecordPriority::Transient;
  /// Nonzero source system paired with the event ID only for complete state.
  std::uint64_t state_system = 0U;
  /// Event identity within the system. Zero disables replacement.
  std::uint64_t state_event = 0U;
  /// Ordering within a system and event pair. Equal or older revisions cannot displace queued
  /// state.
  std::uint64_t state_revision = 0U;

  /// Choose best-effort loss or peer closure from this record's priority.
  [[nodiscard]] constexpr BrowserRecordPush rejection() const noexcept {
    return priority == BrowserRecordPriority::Transient ? BrowserRecordPush::Dropped
                                                        : BrowserRecordPush::ClosePeer;
  }
};

/// Optional diagnostics captured while the queue is locked for one push.
struct BrowserRecordObservation final {
  /// The new revision replaced an earlier queued state and moved to the tail.
  bool coalesced = false;
  /// The queue already contained the same revision or a newer one.
  bool stale = false;
  /// Number of occupied slots after the attempted push.
  std::size_t occupancy = 0;
};

/// Fixed-capacity queue for multiple worker producers and one event-loop consumer. The mutex
/// protects moves of encoded records and never spans socket I/O.
class BrowserRecordRing final {
public:
  /// Append a record or replace older matching state at the tail. Equal or newer state already
  /// queued also counts as success. Apply rejection priority only if no slot is available after
  /// coalescing.
  [[nodiscard]] BrowserRecordPush push(BrowserOutputRecord record,
                                       BrowserRecordObservation* observation = nullptr);
  /// Move out the oldest pending record or return empty when none is queued.
  [[nodiscard]] std::optional<BrowserOutputRecord> pop();
  /// Release every pending buffer and reset both cursors for the next peer.
  void clear() noexcept;
  /// Take a locked snapshot of the number of pending records.
  [[nodiscard]] std::size_t size() const noexcept;
  /// Check whether a locked snapshot contains no pending records.
  [[nodiscard]] bool empty() const noexcept;

private:
  /// Serialize updates to slots, cursors and occupancy across workers and the loop.
  mutable std::mutex mutex_;
  /// Reusable storage with one engaged slot per queued record.
  std::array<std::optional<BrowserOutputRecord>, kBrowserRecordRingCapacity> records_{};
  /// Circular index of the oldest record when the queue is nonempty.
  std::size_t read_ = 0U;
  /// Circular index for the next insertion after any state replacement.
  std::size_t write_ = 0U;
  /// Occupied slots, distinguishing full and empty when the cursors coincide.
  std::size_t size_ = 0U;
};
}  // namespace mmltk::frameworks::transport

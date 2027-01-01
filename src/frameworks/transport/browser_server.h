#pragma once
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include "browser_record_ring.h"

namespace mmltk::frameworks::transport {
/// Transport observations delivered to the optional diagnostic callback on the owner thread.
enum class BrowserServerEvent : std::uint8_t {
  /// The listener is ready. The associated value is the selected loopback port.
  Started,
  /// The opening callback has returned for this generation. Drain and optional activation follow.
  PeerOpened,
  /// A new connection is displacing the previous peer.
  PeerReplaced,
  /// The reported generation has entered closure and will no longer accept output.
  PeerClosed,
  /// An incoming binary frame passed transport checks. The byte count is reported before
  /// application dispatch.
  BinaryReceived,
  /// An inbound frame failed transport checks or outgoing records failed size validation.
  InvalidMessage,
  /// Count of accepted submissions, including state superseded by a queued revision.
  RecordEnqueued,
  /// Count of queued states replaced by newer revisions.
  RecordCoalesced,
  /// Count of submissions already covered by a queued revision.
  StaleStateDiscarded,
  /// Largest number of occupied output slots observed during a reporting interval.
  QueueHighWater,
  /// Count of transient records rejected for invalid size or queue capacity.
  TransientDropped,
  /// Count of critical records whose admission failure requested peer closure.
  CriticalCapacityClosed,
  /// The socket accepted the reported number of bytes without pausing output.
  WriteAccepted,
  /// The socket accepted the reported byte count but further sends must wait for drain.
  WriteBackpressured,
  /// The current socket can resume sending queued records.
  WriteDrained,
};

/// Own one loopback listener and one active browser peer. Workers can publish, request shutdown and
/// query state while this object stays alive.
class BrowserServer final {
public:
  /// Bind the application's nonthrowing connection and message handlers to retained context.
  struct Callbacks final {
    /// Application state kept alive until the owner releases the callbacks.
    std::shared_ptr<void> context;
    /// Publish initial state on the owner thread before opening output to workers.
    void (*opened)(void*) noexcept = nullptr;
    /// Optional notification after the first drain attempt if the peer is still active and worker
    /// admission is open.
    void (*activated)(void*) noexcept = nullptr;
    /// Consume a borrowed frame during the callback. Return false to reject the protocol record and
    /// close the peer.
    bool (*record)(void*, std::span<const std::byte>) noexcept = nullptr;
    /// Handle closure once per admitted peer, including replacement.
    void (*closed)(void*) noexcept = nullptr;
    /// Optionally receive transport events with event-specific counts, identities or byte sizes.
    void (*diagnostic)(void*, BrowserServerEvent, std::size_t) noexcept = nullptr;

    /// Require a context and handlers for opening, receiving records and closing.
    [[nodiscard]] bool valid() const noexcept {
      return context && opened != nullptr && record != nullptr && closed != nullptr;
    }
  };

  /// Inputs for preloading the browser application and opening its loopback endpoint.
  struct Config final {
    /// Directory containing the packaged index and the assets loaded at startup.
    std::filesystem::path asset_root;
    /// Nonempty session value placed directly in the query. Supply a URL-safe value.
    std::string session_token;
    /// Optional pre-encoded query fragment appended after an ampersand.
    std::string page_query{};
    /// Positive byte limit fitting an unsigned int, applied to individual records and socket
    /// backpressure.
    std::size_t maximum_output_bytes = 8U * 1024U * 1024U;
    /// Optional lowercase hexadecimal data injected into the entry page and served only to the
    /// session.
    std::string studio_values{};
    /// Require paired lowercase hexadecimal digits with a total length from two to 65,536
    /// characters.
    [[nodiscard]] static bool valid_studio_values(std::string_view encoded) noexcept;
  };

  /// Pair the initial browser location with the origin expected during connection.
  struct LaunchPage final {
    /// Full launch address containing session-specific query parameters.
    std::string url;
    /// Loopback scheme, host and selected port without the launch query.
    std::string origin;
  };

  /// Bind physical server operations to the constructing thread.
  BrowserServer();
  /// Finalize on the owner thread. Destruction elsewhere terminates if physical cleanup remains
  /// outstanding.
  ~BrowserServer();
  /// Keep the listener and peer lifetime under one facade.
  BrowserServer(const BrowserServer&) = delete;
  /// Prevent replacing a live server and its owner-thread obligation by assignment.
  BrowserServer& operator=(const BrowserServer&) = delete;
  /// On the construction thread, preload assets and bind a loopback port. Return false on failure
  /// or a second attempt after physical initialization.
  [[nodiscard]] bool start(Config config, Callbacks callbacks) noexcept;
  /// Run the loop on the construction thread and finalize on exit, propagating loop errors. Other
  /// threads return immediately.
  void run();
  /// Request shutdown from any thread and wake publishers waiting on bootstrap.
  void stop() noexcept;
  /// Return true after owner finalization. Off-owner calls with resources outstanding request
  /// shutdown and return false.
  [[nodiscard]] bool close() noexcept;
  /// Request closure of the selected peer. Zero targets the current peer and an obsolete generation
  /// is ignored.
  void close_peer(std::uint64_t expected_generation = 0U) noexcept;
  /// Read the current peer generation, or zero if output has been withdrawn.
  [[nodiscard]] std::uint64_t output_generation() const noexcept;
  /// Offer a record from the owner or a worker. A nonzero generation guards against replacement and
  /// can wait for bootstrap. Full queues drop transient records and request closure for critical
  /// ones.
  [[nodiscard]] BrowserRecordPush publish(BrowserOutputRecord record,
                                          std::uint64_t expected_generation = 0U) noexcept;
  /// Check whether the listener is active, independently of whether a peer has connected.
  [[nodiscard]] bool running() const noexcept;
  /// Sample whether the server currently holds a browser peer.
  [[nodiscard]] bool connected() const noexcept;
  /// Snapshot the number of records pending in the application queue, excluding socket buffers.
  [[nodiscard]] std::size_t queued_records() const noexcept;
  /// Copy the published launch URL and origin or return empty while detached.
  [[nodiscard]] std::optional<LaunchPage> launch_page() const;
  /// Copy the session-specific WebSocket address while the server publishes it.
  [[nodiscard]] std::optional<std::string> websocket_url() const;

private:
  struct Impl;
  /// Share server state with active operations while deferred callbacks retain only weak
  /// references.
  const std::shared_ptr<Impl> impl_;
};
}  // namespace mmltk::frameworks::transport

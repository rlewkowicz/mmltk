#include "browser_server.h"
#include <App.h>
#include <libusockets.h>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>
#include "common/types/string_utils.h"
#include "browser_server_lifecycle.h"

namespace mmltk::frameworks::transport {
namespace {
/// Largest inbound WebSocket message in bytes and initial outbound limit before configuration.
inline constexpr std::size_t kMaximumMessageBytes = 8U * 1024U * 1024U;
/// Per-file byte limit for packaged assets, including injected page metadata.
inline constexpr std::size_t kMaximumAssetBytes = 64U * 1024U * 1024U;

/// Connection-local state attached to each WebSocket across replacement and shutdown.
struct Peer final {
  /// Generation and close notification guard for this specific socket.
  detail::BrowserPeerLifecycle lifecycle;
};

/// Server-side loopback WebSocket carrying the peer lifecycle state.
using Socket = uWS::WebSocket<false, true, Peer>;

/// One preloaded HTTP response with its cache and session policy.
struct Asset final {
  /// Slash-prefixed URL path relative to the configured asset root.
  std::string path;
  /// Content type sent with this response.
  std::string mime;
  /// Owned binary response body served without reopening the packaged file.
  std::string bytes;
  /// Permit long-lived public caching for assets other than index pages.
  bool immutable = false;
  /// Check the session and request origin before returning a page containing Studio values.
  bool requires_session = false;
};

/// Infer the response type by extension and default to an opaque binary stream.
[[nodiscard]] std::string mime_for(const std::filesystem::path& path) {
  const auto extension = path.extension().string();
  if (extension == ".html")
    return "text/html; charset=utf-8";
  if (extension == ".js" || extension == ".mjs")
    return "text/javascript; charset=utf-8";
  if (extension == ".css")
    return "text/css; charset=utf-8";
  if (extension == ".wasm")
    return "application/wasm";
  if (extension == ".svg")
    return "image/svg+xml";
  if (extension == ".png")
    return "image/png";
  if (extension == ".webp")
    return "image/webp";
  if (extension == ".woff2")
    return "font/woff2";
  return "application/octet-stream";
}

/// Preload regular files, skipping symlinks. Return empty for a missing index, an oversized asset
/// or read failure.
[[nodiscard]] std::optional<std::vector<Asset>> load_assets(const std::filesystem::path& root) {
  if (!std::filesystem::is_directory(root) ||
      !std::filesystem::is_regular_file(root / "index.html"))
    return std::nullopt;
  std::vector<Asset> assets;
  for (const std::filesystem::directory_entry& entry :
       std::filesystem::recursive_directory_iterator(root)) {
    if (entry.is_symlink() || !entry.is_regular_file())
      continue;
    const auto relative = entry.path().lexically_relative(root);
    if (relative.empty() || relative.is_absolute())
      continue;
    std::ifstream stream(entry.path(), std::ios::binary | std::ios::ate);
    const auto size = stream ? stream.tellg() : std::streampos{-1};
    if (size < 0 || static_cast<std::uintmax_t>(size) > kMaximumAssetBytes)
      return std::nullopt;
    Asset asset{
      .path = "/" + relative.generic_string(),
      .mime = mime_for(entry.path()),
      .bytes = std::string(static_cast<std::size_t>(size), '\0'),
      .immutable = relative.filename() != "index.html",
    };
    stream.seekg(0);
    if (!asset.bytes.empty() && !stream.read(asset.bytes.data(), size))
      return std::nullopt;
    assets.push_back(std::move(asset));
  }
  return assets;
}

/// Borrow the matching asset, mapping the root to the index page. Return null for an unknown path.
[[nodiscard]] Asset* find_asset(std::vector<Asset>& assets, const std::string_view path) noexcept {
  const std::string_view requested = path == "/" ? "/index.html" : path;
  for (Asset& asset : assets)
    if (asset.path == requested)
      return &asset;
  return nullptr;
}

/// Check whether a byte can appear unchanged in a URL query value.
[[nodiscard]] bool query_unreserved(const unsigned char character) noexcept {
  return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
         (character >= '0' && character <= '9') || character == '-' || character == '.' ||
         character == '_' || character == '~';
}

/// Escape each reserved byte so a complete WebSocket address fits inside the launch query.
[[nodiscard]] std::string percent_encode_query_value(const std::string_view value) {
  static constexpr std::string_view kHex{"0123456789ABCDEF"};
  std::string encoded;
  encoded.reserve(value.size() * 3U);
  for (const unsigned char character : value) {
    if (query_unreserved(character)) {
      encoded.push_back(static_cast<char>(character));
      continue;
    }
    encoded.push_back('%');
    encoded.push_back(kHex[character >> 4U]);
    encoded.push_back(kHex[character & 0x0FU]);
  }
  return encoded;
}
}  // namespace

/// Keep socket operations on the construction thread and expose bounded cross-thread publication
/// and shutdown requests.
struct BrowserServer::Impl final : std::enable_shared_from_this<Impl> {
  /// Publish both addresses together while the loop accepts worker wakeups.
  struct UrlState final {
    /// Complete page URL with the session, encoded socket address and optional extra query.
    std::string page;
    /// Session-specific endpoint used for binary records.
    std::string websocket;
  };

  /// Loopback HTTP and WebSocket application released during owner finalization.
  std::unique_ptr<uWS::App> app;
  /// Borrowed current peer, cleared before its close callback.
  Socket* socket = nullptr;
  /// Listening handle detached on the owner thread before application destruction.
  us_listen_socket_t* listener = nullptr;
  /// Pending encoded records for the current output generation.
  BrowserRecordRing output;
  /// Configured byte cap for individual outgoing records and socket backpressure.
  std::size_t maximum_output_bytes = kMaximumMessageBytes;
  /// Retained application hooks, cleared when the owner finalizes the server.
  Callbacks callbacks;
  /// Serialize worker admission, wake scheduling and publication of endpoint addresses.
  mutable std::mutex lifecycle_mutex;
  /// Wake producers waiting for bootstrap to finish or for their generation to become invalid.
  std::condition_variable output_opened;
  /// Worker-visible destination generation. Zero means there is no current output epoch.
  std::atomic_uint64_t output_generation{0U};
  /// Borrowed event loop protected by the lifecycle lock while scheduling work.
  uWS::Loop* wake_loop = nullptr;
  /// Joint address snapshot withdrawn before the listener is closed.
  std::optional<UrlState> urls;
  /// Admission phase that reserves initial output for the owner during peer setup.
  detail::BrowserOutputEpoch output_epoch;
  /// Permit new deferred work only while the loop is attached.
  bool accepting_wakes = false;
  /// A drain callback is already scheduled for this loop generation.
  bool wake_pending = false;
  /// A shutdown callback is already scheduled independently of output.
  bool stop_wake_pending = false;
  /// Invalidate callbacks queued before detachment, independently of peer changes.
  std::uint64_t wake_generation = 0U;
  /// Signal shutdown to publishers and the event-loop owner.
  std::atomic_bool stop_requested = false;
  /// Request peer teardown before sending further queued records.
  std::atomic_bool close_requested = false;
  /// The loopback listener has been published and has yet to be detached.
  std::atomic_bool running = false;
  /// A peer is present, including during initial bootstrap.
  std::atomic_bool connected = false;
  /// Physical resources still require cleanup by the construction thread.
  std::atomic_bool finalization_required = false;
  /// Worker count of replaced pending states since the previous diagnostic flush.
  std::atomic_size_t pending_coalesced{0U};
  /// Worker count of redundant revisions since the previous diagnostic flush.
  std::atomic_size_t pending_stale{0U};
  /// Largest queue occupancy observed by producers in the current diagnostic interval.
  std::atomic_size_t pending_high_water{0U};
  /// Successful queue admissions awaiting a diagnostic callback, including stale submissions.
  std::atomic_size_t pending_enqueued = 0U;
  /// Best-effort record rejections accumulated for the owner.
  std::atomic_size_t pending_transient_dropped = 0U;
  /// Critical rejections that requested peer closure since the previous report.
  std::atomic_size_t pending_critical_closed = 0U;
  /// Empty or oversized outgoing records observed by producers since the last flush.
  std::atomic_size_t pending_invalid = 0U;
  /// Pause writes after an accepted but buffered send until the active socket drains.
  bool backpressured = false;
  /// Guard against detaching the listener and peer more than once.
  bool detached = true;
  /// Prevent application destruction inside an active loop callback.
  bool owner_run_active = false;
  /// Reject additional starts after physical initialization, even after shutdown.
  bool initialized_once = false;
  /// Ephemeral loopback port selected by the listener, or zero when unavailable.
  unsigned short port = 0U;
  /// Last peer identity assigned. Exhaustion prevents accepting another connection.
  std::uint64_t next_peer_generation = 0U;
  /// Identity required of callbacks from the current socket. Zero denotes no active peer.
  std::uint64_t active_peer_generation = 0U;
  /// Construction thread responsible for socket work and teardown.
  const std::thread::id owner_thread;
  /// Session value shared by the launch URL and connection checks.
  std::string session_token;
  /// Extra query fragment appended verbatim after the required launch parameters.
  std::string page_query;
  /// Loopback HTTP origin required for WebSocket upgrades.
  std::string expected_origin;
  /// Preloaded response table retained until server finalization.
  std::vector<Asset> assets;

  /// Record the owner before any physical network resources are created.
  explicit Impl(const std::thread::id owner) noexcept : owner_thread(owner) {}

  /// Test whether the caller may run loop operations and release physical resources.
  [[nodiscard]] bool on_owner_thread() const noexcept {
    return owner_thread == std::this_thread::get_id();
  }

  /// Forward an event and its associated value when diagnostics are enabled.
  void trace(const BrowserServerEvent event, const std::size_t value = 0U) const noexcept {
    if (callbacks.diagnostic != nullptr)
      callbacks.diagnostic(callbacks.context.get(), event, value);
  }

  /// Owner callback checked against the loop generation captured at scheduling time.
  using DeferredWake = void (Impl::*)(std::uint64_t);

  /// Under the lifecycle lock, coalesce pending requests and defer through weak ownership. Return
  /// false if unavailable or scheduling fails.
  [[nodiscard]] bool request_deferred_wake_locked(bool& pending,
                                                  const DeferredWake handler) noexcept {
    if (!accepting_wakes || wake_loop == nullptr)
      return false;
    if (pending)
      return true;
    try {
      const std::weak_ptr<Impl> weak = weak_from_this();
      const std::uint64_t generation = wake_generation;
      pending = true;
      wake_loop->defer([weak, generation, handler] {
        if (const auto self = weak.lock())
          (self.get()->*handler)(generation);
      });
      return true;
    } catch (...) {
      pending = false;
      return false;
    }
  }

  /// Schedule a single output drain or peer close while holding the lifecycle lock.
  [[nodiscard]] bool request_wake_locked() noexcept {
    return request_deferred_wake_locked(wake_pending, &Impl::deferred_wake);
  }

  /// Reserve a separate stop callback so queued output cannot suppress shutdown.
  [[nodiscard]] bool request_stop_wake_locked() noexcept {
    return request_deferred_wake_locked(stop_wake_pending, &Impl::deferred_stop);
  }

  /// Disable scheduling, invalidate outstanding callbacks and withdraw both launch addresses
  /// atomically under the lifecycle lock.
  void withdraw_wakes() noexcept {
    std::scoped_lock lock(lifecycle_mutex);
    accepting_wakes = false;
    wake_loop = nullptr;
    wake_pending = false;
    stop_wake_pending = false;
    ++wake_generation;
    urls.reset();
  }

  /// Discard the previous queue and expose a fresh generation with admission reserved for
  /// bootstrap.
  void begin_output_epoch(const std::uint64_t generation) noexcept {
    std::scoped_lock lock(lifecycle_mutex);
    close_requested.store(false, std::memory_order_release);
    output_epoch.begin_open(generation);
    output_generation.store(generation, std::memory_order_release);
    output.clear();
  }

  /// Open a still-current generation to workers and wake blocked publishers.
  void finish_output_epoch(const std::uint64_t generation) noexcept {
    std::scoped_lock lock(lifecycle_mutex);
    output_epoch.finish_open(generation);
    output_opened.notify_all();
  }

  /// Revoke admission, release queued buffers and wake workers so they can abandon obsolete
  /// submissions.
  void close_output_epoch() noexcept {
    std::scoped_lock lock(lifecycle_mutex);
    output_epoch.close();
    output_generation.store(0U, std::memory_order_release);
    output_opened.notify_all();
    output.clear();
  }

  /// Require the current socket, matching generation and a still-open lifecycle before processing a
  /// callback.
  [[nodiscard]] bool active_peer(Socket* const peer) const noexcept {
    if (peer == nullptr || peer != socket)
      return false;
    const Peer* const state = peer->getUserData();
    return !state->lifecycle.closure_notified &&
           state->lifecycle.generation == active_peer_generation;
  }

  /// Deliver closure once for a peer and retire output only if the socket is current.
  void notify_peer_closed(Socket* const peer) noexcept {
    if (peer == nullptr)
      return;
    Peer* const state = peer->getUserData();
    if (!state->lifecycle.begin_close())
      return;
    if (peer == socket) {
      socket = nullptr;
      active_peer_generation = 0U;
      backpressured = false;
      connected.store(false, std::memory_order_release);
      close_output_epoch();
    }
    trace(BrowserServerEvent::PeerClosed, state->lifecycle.generation);
    callbacks.closed(callbacks.context.get());
  }

  /// Retire the current output and notify the application before closing the socket on the loop.
  void close_peer_on_owner() noexcept {
    close_requested.store(false, std::memory_order_release);
    Socket* const peer = socket;
    if (peer == nullptr) {
      close_output_epoch();
      return;
    }
    notify_peer_closed(peer);
    peer->close();
  }

  /// Exchange the producer counters for zero and deliver nonempty observations on the owner thread.
  void flush_worker_diagnostics() noexcept {
    if (callbacks.diagnostic == nullptr)
      return;
    if (const auto count = pending_coalesced.exchange(0U, std::memory_order_acq_rel); count != 0U)
      trace(BrowserServerEvent::RecordCoalesced, count);
    if (const auto count = pending_stale.exchange(0U, std::memory_order_acq_rel); count != 0U)
      trace(BrowserServerEvent::StaleStateDiscarded, count);
    if (const auto count = pending_high_water.exchange(0U, std::memory_order_acq_rel); count != 0U)
      trace(BrowserServerEvent::QueueHighWater, count);
    if (const auto count = pending_invalid.exchange(0U, std::memory_order_acq_rel); count != 0U)
      trace(BrowserServerEvent::InvalidMessage, count);
    if (const auto count = pending_transient_dropped.exchange(0U, std::memory_order_acq_rel);
        count != 0U)
      trace(BrowserServerEvent::TransientDropped, count);
    if (const auto count = pending_critical_closed.exchange(0U, std::memory_order_acq_rel);
        count != 0U)
      trace(BrowserServerEvent::CriticalCapacityClosed, count);
    if (const auto count = pending_enqueued.exchange(0U, std::memory_order_acq_rel); count != 0U)
      trace(BrowserServerEvent::RecordEnqueued, count);
  }

  /// Honor a pending close before sending. Pause on backpressure and close the peer on a dropped
  /// socket write.
  void drain() noexcept {
    if (close_requested.exchange(false, std::memory_order_acq_rel)) {
      close_peer_on_owner();
      return;
    }
    if (socket == nullptr || backpressured)
      return;
    while (socket != nullptr) {
      auto record = output.pop();
      if (!record)
        return;
      const auto bytes = std::span<const std::byte>(record->bytes);
      const std::string_view message{reinterpret_cast<const char*>(bytes.data()), bytes.size()};
      const Socket::SendStatus status = socket->send(message, uWS::OpCode::BINARY, false);
      if (status == Socket::DROPPED) {
        close_peer_on_owner();
        return;
      }
      const auto accepted_size = bytes.size();
      if (status == Socket::BACKPRESSURE) {
        backpressured = true;
        trace(BrowserServerEvent::WriteBackpressured, accepted_size);
        return;
      }
      trace(BrowserServerEvent::WriteAccepted, accepted_size);
    }
  }

  /// Detach once, withdraw wakeups, close the listener and end the active output epoch.
  void stop_on_owner() noexcept {
    if (detached)
      return;
    detached = true;
    stop_requested.store(false, std::memory_order_release);
    withdraw_wakes();
    if (listener != nullptr)
      us_listen_socket_close(0, listener);
    listener = nullptr;
    running.store(false, std::memory_order_release);
    if (socket != nullptr)
      close_peer_on_owner();
    else
      close_output_epoch();
  }

  /// Release the stopped application, callbacks and session data before clearing the owner's
  /// teardown obligation.
  void finalize_on_owner() noexcept {
    stop_on_owner();
    app.reset();
    callbacks = {};
    assets.clear();
    session_token.clear();
    page_query.clear();
    expected_origin.clear();
    port = 0U;
    finalization_required.store(false, std::memory_order_release);
  }

  /// Ignore detached callbacks. For a current wake, flush diagnostics and handle shutdown before
  /// draining output.
  void deferred_wake(const std::uint64_t generation) noexcept {
    {
      std::scoped_lock lock(lifecycle_mutex);
      if (!accepting_wakes || wake_loop == nullptr || generation != wake_generation)
        return;
      wake_pending = false;
    }
    flush_worker_diagnostics();
    if (stop_requested.load(std::memory_order_acquire)) {
      stop_on_owner();
      return;
    }
    drain();
  }

  /// Ignore obsolete stop requests and deliver pending diagnostics before detaching the current
  /// loop.
  void deferred_stop(const std::uint64_t generation) noexcept {
    {
      std::scoped_lock lock(lifecycle_mutex);
      if (!accepting_wakes || wake_loop == nullptr || generation != wake_generation)
        return;
      stop_wake_pending = false;
    }
    flush_worker_diagnostics();
    stop_on_owner();
  }

  /// Check the destination and size under the lifecycle lock. A worker targeting an opening
  /// generation waits for admission or invalidation. Reject by priority and wake the owner for
  /// queued work.
  [[nodiscard]] BrowserRecordPush publish(BrowserOutputRecord record,
                                          const std::uint64_t expected_generation) noexcept {
    const bool owner = on_owner_thread();
    std::unique_lock lock(lifecycle_mutex);
    if (expected_generation) {
      if (!owner)
        output_opened.wait(lock, [&] {
          return output_epoch.generation != expected_generation ||
                 output_epoch.phase != detail::BrowserOutputPhase::Opening ||
                 stop_requested.load(std::memory_order_acquire);
        });
      if (output_epoch.generation != expected_generation ||
          output_epoch.phase == detail::BrowserOutputPhase::Closed)
        return BrowserRecordPush::Dropped;
    }
    if (!accepting_wakes || wake_loop == nullptr || !output_epoch.admits(owner) ||
        stop_requested.load(std::memory_order_acquire) ||
        close_requested.load(std::memory_order_acquire))
      return record.rejection();
    const bool trace_output = callbacks.diagnostic != nullptr;
    const bool invalid = record.bytes.empty() || record.bytes.size() > maximum_output_bytes;
    auto result = record.rejection();
    if (invalid) {
      if (trace_output)
        pending_invalid.fetch_add(1U, std::memory_order_relaxed);
    } else {
      if (!request_wake_locked())
        return result;
      BrowserRecordObservation observation;
      result = output.push(std::move(record), trace_output ? &observation : nullptr);
      if (trace_output) {
        pending_coalesced.fetch_add(observation.coalesced, std::memory_order_relaxed);
        pending_stale.fetch_add(observation.stale, std::memory_order_relaxed);
        auto previous = pending_high_water.load(std::memory_order_relaxed);
        while (previous < observation.occupancy &&
               !pending_high_water.compare_exchange_weak(previous, observation.occupancy,
                                                         std::memory_order_relaxed)) {
        }
      }
    }
    switch (result) {
      case BrowserRecordPush::Enqueued:
        if (trace_output)
          pending_enqueued.fetch_add(1U, std::memory_order_relaxed);
        break;
      case BrowserRecordPush::Dropped:
        if (trace_output)
          pending_transient_dropped.fetch_add(1U, std::memory_order_relaxed);
        break;
      case BrowserRecordPush::ClosePeer:
        if (trace_output)
          pending_critical_closed.fetch_add(1U, std::memory_order_relaxed);
        close_requested.store(true, std::memory_order_release);
        break;
    }
    if (invalid && (result == BrowserRecordPush::ClosePeer || trace_output))
      static_cast<void>(request_wake_locked());
    return result;
  }

  /// Signal shutdown, release waiting publishers and request an independent owner wake.
  void request_stop() noexcept {
    stop_requested.store(true, std::memory_order_release);
    std::scoped_lock lock(lifecycle_mutex);
    output_opened.notify_all();
    static_cast<void>(request_stop_wake_locked());
  }

  /// Schedule peer closure, ignoring a nonzero target that no longer identifies an open or opening
  /// peer.
  void request_peer_close(std::uint64_t expected_generation) noexcept {
    std::scoped_lock lock(lifecycle_mutex);
    if (expected_generation && (output_epoch.generation != expected_generation ||
                                output_epoch.phase == detail::BrowserOutputPhase::Closed))
      return;
    close_requested.store(true, std::memory_order_release);
    static_cast<void>(request_wake_locked());
  }

  /// Copy the page address and origin while published, returning empty after withdrawal.
  [[nodiscard]] std::optional<LaunchPage> launch_page() const {
    std::scoped_lock lock(lifecycle_mutex);
    if (!urls)
      return std::nullopt;
    return LaunchPage{.url = urls->page, .origin = expected_origin};
  }

  /// Snapshot the session endpoint under the lifecycle lock or return empty while unavailable.
  [[nodiscard]] std::optional<std::string> websocket_url() const {
    std::scoped_lock lock(lifecycle_mutex);
    if (!urls)
      return std::nullopt;
    return urls->websocket;
  }
};

bool BrowserServer::Config::valid_studio_values(const std::string_view encoded) noexcept {
  return !encoded.empty() && encoded.size() <= 65'536U && encoded.size() % 2U == 0U &&
         encoded.find_first_not_of("0123456789abcdef") == encoded.npos;
}

BrowserServer::BrowserServer() : impl_(std::make_shared<Impl>(std::this_thread::get_id())) {
}

BrowserServer::~BrowserServer() {
  if (impl_->finalization_required.load(std::memory_order_acquire) && !impl_->on_owner_thread())
    std::terminate();
  if (!close())
    std::terminate();
}

bool BrowserServer::start(Config config, Callbacks callbacks) noexcept {
  const auto& state = impl_;
  try {
    if (!state->on_owner_thread() || state->initialized_once ||
        state->running.load(std::memory_order_acquire) || state->app != nullptr ||
        !callbacks.valid() || config.session_token.empty() || config.maximum_output_bytes == 0U ||
        config.maximum_output_bytes > std::numeric_limits<unsigned int>::max())
      return false;
    auto assets = load_assets(config.asset_root);
    if (!assets)
      return false;
    if (!config.studio_values.empty()) {
      if (!Config::valid_studio_values(config.studio_values))
        return false;
      auto* const index = find_asset(*assets, "/");
      if (index == nullptr || index->bytes.contains("mmltk-studio"))
        return false;
      const auto title = index->bytes.find("<title>");
      const auto meta = "<meta name=\"mmltk-studio\" content=\"" + config.studio_values + "\">";
      if (title == std::string::npos || index->bytes.size() > kMaximumAssetBytes - meta.size())
        return false;
      index->bytes.insert(title, meta);
      index->requires_session = true;
    }
    state->callbacks = std::move(callbacks);
    state->maximum_output_bytes = config.maximum_output_bytes;
    state->session_token = std::move(config.session_token);
    state->page_query = std::move(config.page_query);
    state->assets = std::move(*assets);
    state->app = std::make_unique<uWS::App>();
    state->initialized_once = true;
    state->finalization_required.store(true, std::memory_order_release);
    state->detached = false;
    const std::weak_ptr<Impl> weak = state;
    uWS::App::WebSocketBehavior<Peer> behavior{
      .compression = uWS::DISABLED,
      .maxPayloadLength = static_cast<unsigned int>(kMaximumMessageBytes),
      .idleTimeout = 64,
      .maxBackpressure = static_cast<unsigned int>(state->maximum_output_bytes),
      .closeOnBackpressureLimit = false,
      .upgrade =
          [weak](uWS::HttpResponse<false>* response, uWS::HttpRequest* request,
                 us_socket_context_t* context) noexcept {
            const auto owner = weak.lock();
            if (!owner) {
              response->writeStatus("503 Service Unavailable")->end("unavailable");
              return;
            }
            const bool valid_session = mmltk::common::types::constant_time_equal(
                request->getQuery("session"), owner->session_token);
            const bool valid_origin = request->getHeader("origin") == owner->expected_origin;
            if (!valid_session || !valid_origin) {
              response->writeStatus("403 Forbidden")->end("forbidden");
              return;
            }
            response->upgrade<Peer>({}, request->getHeader("sec-websocket-key"),
                                    request->getHeader("sec-websocket-protocol"),
                                    request->getHeader("sec-websocket-extensions"), context);
          },
      .open =
          [weak](Socket* peer) noexcept {
            const auto owner = weak.lock();
            if (!owner) {
              peer->close();
              return;
            }
            if (owner->socket != nullptr) {
              owner->trace(BrowserServerEvent::PeerReplaced);
              owner->close_peer_on_owner();
            }
            if (owner->next_peer_generation == std::numeric_limits<std::uint64_t>::max()) {
              peer->close();
              return;
            }
            const std::uint64_t generation = ++owner->next_peer_generation;
            owner->begin_output_epoch(generation);
            peer->getUserData()->lifecycle.opened(generation);
            owner->socket = peer;
            owner->active_peer_generation = generation;
            owner->backpressured = false;
            owner->connected.store(true, std::memory_order_release);
            owner->callbacks.opened(owner->callbacks.context.get());
            owner->finish_output_epoch(generation);
            owner->trace(BrowserServerEvent::PeerOpened, generation);
            owner->drain();
            if (owner->active_peer(peer) && owner->callbacks.activated) {
              owner->callbacks.activated(owner->callbacks.context.get());
              owner->drain();
            }
          },
      .message =
          [weak](Socket* peer, const std::string_view message, const uWS::OpCode opcode) noexcept {
            const auto owner = weak.lock();
            if (!owner) {
              peer->close();
              return;
            }
            if (!owner->active_peer(peer) || opcode != uWS::OpCode::BINARY || message.empty() ||
                message.size() > kMaximumMessageBytes) {
              owner->trace(BrowserServerEvent::InvalidMessage, message.size());
              if (owner->active_peer(peer))
                owner->close_peer_on_owner();
              else
                peer->close();
              return;
            }
            const auto bytes = std::span<const std::byte>{
              reinterpret_cast<const std::byte*>(message.data()), message.size()};
            owner->trace(BrowserServerEvent::BinaryReceived, message.size());
            if (!owner->callbacks.record(owner->callbacks.context.get(), bytes)) {
              owner->notify_peer_closed(peer);
              peer->end(1002, "invalid application protocol record");
            }
          },
      .drain =
          [weak](Socket* peer) noexcept {
            const auto owner = weak.lock();
            if (owner && owner->active_peer(peer)) {
              owner->backpressured = false;
              owner->trace(BrowserServerEvent::WriteDrained);
              owner->drain();
            }
          },
      .close =
          [weak](Socket* peer, int, std::string_view) noexcept {
            if (const auto owner = weak.lock())
              owner->notify_peer_closed(peer);
          },
    };
    state->app->ws<Peer>("/mmltk", std::move(behavior));
    state->app->get("/health", [](auto* response, auto*) {
      response->writeHeader("Content-Type", "text/plain")->end("ok");
    });
    state->app->get("/*", [weak](uWS::HttpResponse<false>* response, uWS::HttpRequest* request) {
      const auto owner = weak.lock();
      if (!owner) {
        response->writeStatus("503 Service Unavailable")->end("unavailable");
        return;
      }
      const Asset* asset = find_asset(owner->assets, request->getUrl());
      if (asset == nullptr) {
        response->writeStatus("404 Not Found")->end("not found");
        return;
      }
      if (asset->requires_session) {
        const auto host =
            std::string_view{owner->expected_origin}.substr(std::string_view{"http://"}.size());
        const auto origin = request->getHeader("origin");
        if (request->getHeader("host") != host ||
            (!origin.empty() && origin != owner->expected_origin) ||
            !mmltk::common::types::constant_time_equal(request->getQuery("session"),
                                                       owner->session_token)) {
          response->writeStatus("403 Forbidden")
              ->writeHeader("Cache-Control", "no-store")
              ->end("forbidden");
          return;
        }
      }
      response->writeHeader("Content-Type", asset->mime)
          ->writeHeader("Cache-Control",
                        asset->immutable ? "public, max-age=31536000, immutable" : "no-store")
          ->end(asset->bytes);
    });
    state->app->listen("127.0.0.1", 0, [weak](us_listen_socket_t* listener) noexcept {
      const auto owner = weak.lock();
      if (!owner)
        return;
      owner->listener = listener;
      const int port = listener == nullptr
                           ? 0
                           : us_socket_local_port(0, reinterpret_cast<us_socket_t*>(listener));
      owner->port = port > 0 && port <= std::numeric_limits<unsigned short>::max()
                        ? static_cast<unsigned short>(port)
                        : 0U;
    });
    if (state->listener == nullptr || state->port == 0U) {
      state->finalize_on_owner();
      return false;
    }
    state->expected_origin = "http://127.0.0.1:" + std::to_string(state->port);
    const std::string websocket =
        "ws://127.0.0.1:" + std::to_string(state->port) + "/mmltk?session=" + state->session_token;
    std::string page = state->expected_origin + "/?session=" + state->session_token +
                       "&mmltk_ws_url=" + percent_encode_query_value(websocket);
    if (!state->page_query.empty())
      page += "&" + state->page_query;
    state->stop_requested.store(false, std::memory_order_release);
    state->close_requested.store(false, std::memory_order_release);
    {
      std::scoped_lock lock(state->lifecycle_mutex);
      ++state->wake_generation;
      state->wake_loop = state->app->getLoop();
      state->output_epoch.close();
      state->output_generation.store(0U, std::memory_order_release);
      state->output_opened.notify_all();
      state->output.clear();
      state->urls = Impl::UrlState{.page = std::move(page), .websocket = websocket};
      state->accepting_wakes = true;
    }
    state->running.store(true, std::memory_order_release);
    state->trace(BrowserServerEvent::Started, state->port);
    return true;
  } catch (...) {
    if (state->on_owner_thread())
      state->finalize_on_owner();
    return false;
  }
}

void BrowserServer::run() {
  const auto& state = impl_;
  if (!state->on_owner_thread() || !state->app)
    return;
  if (state->stop_requested.load(std::memory_order_acquire))
    state->stop_on_owner();
  state->owner_run_active = true;
  try {
    state->app->run();
  } catch (...) {
    state->owner_run_active = false;
    state->finalize_on_owner();
    throw;
  }
  state->owner_run_active = false;
  state->finalize_on_owner();
}

void BrowserServer::stop() noexcept {
  impl_->request_stop();
}

bool BrowserServer::close() noexcept {
  const auto& state = impl_;
  if (!state->on_owner_thread()) {
    if (!state->finalization_required.load(std::memory_order_acquire))
      return true;
    state->request_stop();
    return false;
  }
  if (state->owner_run_active) {
    state->stop_on_owner();
    return false;
  }
  state->finalize_on_owner();
  return true;
}

void BrowserServer::close_peer(std::uint64_t expected_generation) noexcept {
  impl_->request_peer_close(expected_generation);
}

std::uint64_t BrowserServer::output_generation() const noexcept {
  return impl_->output_generation.load(std::memory_order_acquire);
}

BrowserRecordPush BrowserServer::publish(BrowserOutputRecord record,
                                         const std::uint64_t expected_generation) noexcept {
  return impl_->publish(std::move(record), expected_generation);
}

bool BrowserServer::running() const noexcept {
  return impl_->running.load(std::memory_order_acquire);
}

bool BrowserServer::connected() const noexcept {
  return impl_->connected.load(std::memory_order_acquire);
}

std::size_t BrowserServer::queued_records() const noexcept {
  return impl_->output.size();
}

std::optional<BrowserServer::LaunchPage> BrowserServer::launch_page() const {
  return impl_->launch_page();
}

std::optional<std::string> BrowserServer::websocket_url() const {
  return impl_->websocket_url();
}
}  // namespace mmltk::frameworks::transport

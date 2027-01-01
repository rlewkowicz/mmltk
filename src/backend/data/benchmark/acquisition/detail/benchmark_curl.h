#pragma once  // backend.data private implementation boundary
#include <curl/curl.h>
#include "frameworks/reflection/reflection_metadata.h"
#include "compile_execution.h"
#include <cstddef>
#include <cstdint>
#include <exception>
#include <chrono>
#include <limits>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include "common/types/cancellation_observation.h"

namespace mmltk::backend::data::benchmark_internal {
/// Keeps transfer resource credits alive across callbacks.
using mmltk::backend::data::detail::CompileAllowance;
/// Describes memory and descriptor demand for network work.
using mmltk::backend::data::detail::CompileResources;

/// Splits source-wide costs from costs repeated for each simultaneous transfer.
struct BenchmarkTransferEnvelope {
  /// Charges shared workspace and descriptors once per group.
  CompileResources fixed;
  /// Adds payload, transport workspace and descriptor demand per concurrent request.
  CompileResources per_transfer;
  /// Returns the combined producer demand, rejecting byte or descriptor overflow.
  [[nodiscard]] CompileResources demand(std::size_t) const;
};

/// Requires positive width and per-transfer descriptor demand, then waits until it can reserve the
/// widest feasible group up to the request.
[[nodiscard]] std::pair<std::size_t, CompileAllowance> reserve_benchmark_transfers(
    detail::CompileExecution&, std::size_t, BenchmarkTransferEnvelope,
    const CompileAllowance& = {});
/// Budgets the wake pair and leases once, then 256 KiB plus payload and three descriptors per
/// transfer. Source owners retain locks, partial files and publication descriptors.
[[nodiscard]] BenchmarkTransferEnvelope benchmark_curl_envelope(
    std::size_t lease_descriptors = 0, std::uint64_t fixed_bytes = 0,
    std::uint64_t payload_bytes_per_transfer = 0);
/// Charges request workspace and one reusable resolver or metadata descriptor, excluding sockets
/// and publication files.
[[nodiscard]] CompileResources benchmark_curl_input_resources(std::uint64_t payload_bytes = 0);
/// Raises nonretryable local libcurl errors and maps memory exhaustion to allocation failure.
void reject_local_curl_failure(CURLcode);
/// Returns diagnostics for a nonnull callback exception, rethrowing capacity failures and any
/// nonstandard exception lacking a fallback.
[[nodiscard]] std::string curl_callback_error(const std::exception_ptr&,
                                              const char* nonstandard = nullptr);
/// Supplies scheduler admission and resource-change notifications to shared transport.
using mmltk::backend::data::detail::CompileExecution;
/// Allows 30 seconds to establish a connection.
inline constexpr long kBenchmarkConnectTimeoutSeconds = 30L;
/// Sets the stall threshold to 1,024 bytes per second.
inline constexpr long kBenchmarkLowSpeedLimitBytes = 1024L;
/// Aborts transfers remaining below the speed threshold for 30 seconds.
inline constexpr long kBenchmarkLowSpeedSeconds = 30L;
/// Identifies benchmark dataset requests to HTTP servers.
inline constexpr const char* kBenchmarkTransferUserAgent = "mmltk/1 benchmark-dataset";
/// Caps native polling at 250 milliseconds between checks for pending work.
inline constexpr int kBenchmarkTransferPollMilliseconds = 250;

/// Releases an easy handle through libcurl.
struct CurlEasyDestroy {
  /// Cleans up the detached request handle without throwing.
  void operator()(CURL* handle) const noexcept;
};

/// Releases a shared connection-cache handle.
struct CurlMultiDestroy {
  /// Closes the native multi handle without throwing.
  void operator()(CURLM* handle) const noexcept;
};

/// Releases linked request-header storage.
struct CurlHeadersDestroy {
  /// Frees the complete libcurl header list.
  void operator()(curl_slist* headers) const noexcept;
};

/// Owns one configured easy handle through callback detachment.
using CurlEasy = std::unique_ptr<CURL, CurlEasyDestroy>;
/// Owns the native transfer loop and connection cache.
using CurlMulti = std::unique_ptr<CURLM, CurlMultiDestroy>;
/// Keeps request headers allocated while libcurl borrows their list.
using CurlHeaders = std::unique_ptr<curl_slist, CurlHeadersDestroy>;

/// Shares the first process-wide initialization result and prefixes failure diagnostics for each
/// caller.
inline void ensure_curl_global_initialized(const char* failure_prefix) {
  static std::once_flag initialized;
  static CURLcode status = CURLE_OK;
  std::call_once(initialized, [] { status = curl_global_init(CURL_GLOBAL_DEFAULT); });
  if (status != CURLE_OK) {
    throw std::runtime_error(std::string(failure_prefix) + curl_easy_strerror(status));
  }
}

/// Sets a typed option and throws with the supplied operation and option descriptions on failure.
template <typename Value>
void set_curl_option_with_prefix(CURL* handle, const CURLoption option, Value value,
                                 const char* failure_prefix, const char* description) {
  const CURLcode status = curl_easy_setopt(handle, option, value);
  if (status != CURLE_OK) {
    throw std::runtime_error(std::string(failure_prefix) + description + ": " +
                             curl_easy_strerror(status));
  }
}

/// Computes callback bytes, returning false if the product would overflow.
[[nodiscard]] inline bool curl_callback_byte_count(const std::size_t size, const std::size_t count,
                                                   std::size_t& bytes) noexcept {
  if (count != 0U && size > std::numeric_limits<std::size_t>::max() / count) {
    return false;
  }
  bytes = size * count;
  return true;
}

/// Calls the body with its borrowed owner and checked byte count, returning zero on overflow or
/// after saving an exception in the owner's callback_error. The owner must provide exception
/// storage so no exception unwinds through C.
template <typename Owner, typename Body>
std::size_t curl_run_data_callback(const std::size_t size, const std::size_t count, void* opaque,
                                   Body&& body) {
  Owner& owner = *static_cast<Owner*>(opaque);
  try {
    std::size_t bytes = 0U;
    if (!curl_callback_byte_count(size, count, bytes)) {
      return 0U;
    }
    return body(owner, bytes);
  } catch (...) {
    owner.callback_error = std::current_exception();
    return 0U;
  }
}

/// Returns one to abort the transfer when the borrowed owner's cancel_requested observation reports
/// cancellation.
template <typename Owner>
int curl_cancel_progress_callback(void* opaque, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
  const Owner& owner = *static_cast<const Owner*>(opaque);
  return owner.cancel_requested.requested() ? 1 : 0;
}

/// Classifies a borrowed line with the owner's HTTP parser before calling on_header and saves any
/// exception for delivery after the callback. The owner supplies an HTTP state machine accepting a
/// string view and a handler for the resulting kind and raw line.
template <typename Owner>
std::size_t curl_run_header_callback(char* data, const std::size_t size, const std::size_t count,
                                     void* opaque) {
  return curl_run_data_callback<Owner>(size, count, opaque,
                                       [data](Owner& owner, const std::size_t bytes) {
                                         const std::string_view header(data, bytes);
                                         owner.on_header(owner.http.apply(header), header);
                                         return bytes;
                                       });
}

/// Collects borrowed callback state and common HTTP request options.
struct CurlTransferSetup {
  /// Supplies the initial HTTP or HTTPS target.
  const char* url = nullptr;
  /// Allows up to ten followed redirects by default.
  long maximum_redirects = 10L;
  /// Borrows libcurl diagnostic storage through request completion.
  char* error_buffer = nullptr;
  /// Provides stable callback and private data until detachment.
  void* owner = nullptr;
  /// Consumes received body bytes and reports the accepted count.
  curl_write_callback write_callback = nullptr;
  /// Optionally processes response header lines.
  curl_write_callback header_callback = nullptr;
  /// Receives transfer progress and can abort on cancellation.
  curl_xferinfo_callback progress_callback = nullptr;
};

/// Configures a redirect-following GET restricted to HTTP and HTTPS with HTTP/2 over TLS, timeouts,
/// diagnostics, signal suppression and callbacks. Callers add transfer-specific ranges, headers and
/// protocol options.
inline void configure_curl_transfer(CURL* handle, const CurlTransferSetup& setup,
                                    const char* failure_prefix) {
  set_curl_option_with_prefix(handle, CURLOPT_ERRORBUFFER, setup.error_buffer, failure_prefix,
                              "error buffer");
  set_curl_option_with_prefix(handle, CURLOPT_URL, setup.url, failure_prefix, "URL");
  // The inspected native socket envelope is the TCP HTTP/HTTPS path. Keep its
  // protocol choice explicit for both the initial URL and every native redirect.
  set_curl_option_with_prefix(handle, CURLOPT_PROTOCOLS_STR, "http,https", failure_prefix,
                              "HTTP protocols");
  set_curl_option_with_prefix(handle, CURLOPT_REDIR_PROTOCOLS_STR, "http,https", failure_prefix,
                              "redirect protocols");
  set_curl_option_with_prefix(handle, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2TLS, failure_prefix,
                              "HTTP/2");
  set_curl_option_with_prefix(handle, CURLOPT_FOLLOWLOCATION, 1L, failure_prefix,
                              "redirect following");
  set_curl_option_with_prefix(handle, CURLOPT_MAXREDIRS, setup.maximum_redirects, failure_prefix,
                              "redirect limit");
  set_curl_option_with_prefix(handle, CURLOPT_NOSIGNAL, 1L, failure_prefix, "signal suppression");
  set_curl_option_with_prefix(handle, CURLOPT_CONNECTTIMEOUT, kBenchmarkConnectTimeoutSeconds,
                              failure_prefix, "connect timeout");
  set_curl_option_with_prefix(handle, CURLOPT_LOW_SPEED_LIMIT, kBenchmarkLowSpeedLimitBytes,
                              failure_prefix, "low-speed limit");
  set_curl_option_with_prefix(handle, CURLOPT_LOW_SPEED_TIME, kBenchmarkLowSpeedSeconds,
                              failure_prefix, "low-speed timeout");
  set_curl_option_with_prefix(handle, CURLOPT_USERAGENT, kBenchmarkTransferUserAgent,
                              failure_prefix, "user agent");
  set_curl_option_with_prefix(handle, CURLOPT_WRITEFUNCTION, setup.write_callback, failure_prefix,
                              "write callback");
  set_curl_option_with_prefix(handle, CURLOPT_WRITEDATA, setup.owner, failure_prefix,
                              "write callback data");
  if (setup.header_callback != nullptr) {
    set_curl_option_with_prefix(handle, CURLOPT_HEADERFUNCTION, setup.header_callback,
                                failure_prefix, "header callback");
    set_curl_option_with_prefix(handle, CURLOPT_HEADERDATA, setup.owner, failure_prefix,
                                "header callback data");
  }
  set_curl_option_with_prefix(handle, CURLOPT_NOPROGRESS, 0L, failure_prefix,
                              "progress enablement");
  set_curl_option_with_prefix(handle, CURLOPT_XFERINFOFUNCTION, setup.progress_callback,
                              failure_prefix, "progress callback");
  set_curl_option_with_prefix(handle, CURLOPT_XFERINFODATA, setup.owner, failure_prefix,
                              "progress callback data");
  set_curl_option_with_prefix(handle, CURLOPT_PRIVATE, setup.owner, failure_prefix,
                              "private transfer data");
}

/// Shares one worker and connection cache across compilation while source controllers own retries
/// and publication. Each channel settles its borrowed handles before returning them, including on
/// cancellation and failure. Live source demand limits idle socket retention so source
/// continuations can proceed.
class BenchmarkCurl final {
  struct Impl;

public:
  /// Distinguishes transfer populations with separate concurrency ceilings.
  enum class Class {
    /// Schedules artifact requests with secondary ranges behind first requests.
    Artifact,
    /// Schedules individual image downloads under the image concurrency limit.
    OpenImages
  };

  /// Identifies a completed request after native callbacks have detached.
  struct Completed {
    /// Returns the borrowed easy handle to its source owner.
    CURL* handle;
    /// Reports native completion status for source-specific handling.
    CURLcode result;
  };

  /// Coordinates one source's submissions, waits and synchronous callback removal.
  class Channel final {
    friend class BenchmarkCurl;
    struct State;

  public:
    /// Detaches outstanding callbacks before withdrawing the source declaration.
    ~Channel();
    /// Prevents duplicating a channel's removal obligations.
    Channel(const Channel&) = delete;
    /// Preserves a unique submission and settlement endpoint.
    Channel& operator=(const Channel&) = delete;
    /// Queues a borrowed handle and optional input credits, requiring stable callback state through
    /// completion or removal.
    void add(CURL*, bool extra_range = false, CompileAllowance input = {});
    /// Returns the next detached completion, empty when unavailable, and propagates transport
    /// failures.
    [[nodiscard]] std::optional<Completed> next();
    /// Waits until a steady-clock deadline, notification or admission change and propagates
    /// failures.
    void wait_until(std::chrono::steady_clock::time_point);
    /// Interrupts reader waits without submitting a transfer.
    void wake() noexcept;
    /// Waits for matching callbacks to detach, selecting the whole channel with null.
    void remove(CURL*);
    /// Settles every borrowed handle before returning to the source owner.
    void remove_all();

  private:
    /// Withdraws the source declaration and, when last, waits for settlement, a new channel or
    /// transport failure.
    void unregister(std::unique_lock<std::mutex>& lock);
    /// Checks descriptor feasibility and waits cancellably for fixed transport admission.
    Channel(std::shared_ptr<Impl>, Class, mmltk::common::concurrency::CancellationObservation,
            CompileResources);
    /// Shares the connection worker until this channel withdraws.
    std::shared_ptr<Impl> owner_;
    /// Retains this source's pending counts, wake history and results.
    std::shared_ptr<State> state_;
  };

  /// Starts shared transport with the CPU count clamped to at least one and borrows any supplied
  /// scheduler through worker teardown.
  explicit BenchmarkCurl(std::size_t cpu_budget, CompileExecution* = nullptr);
  /// Releases its worker share while registered channels retain theirs.
  ~BenchmarkCurl();
  /// Registers source descriptor requirements before dependent leases while active requests acquire
  /// workspace and native socket capacity separately.
  [[nodiscard]] std::unique_ptr<Channel> channel(
      Class, mmltk::common::concurrency::CancellationObservation = {},
      CompileResources source = {});
  /// Returns a weak wake callback for recycled input buffers outside the resource ledger.
  [[nodiscard]] std::function<void()> admission_wakeup() const;
  /// Caps artifacts at one per budgeted CPU up to eight and individual images at ten per CPU up to
  /// 256.
  [[nodiscard]] std::size_t limit(Class) const noexcept;

private:
  /// Shares native transport and worker state across source channels.
  std::shared_ptr<Impl> impl_;
};
MMLTK_REFLECT_ENUM(BenchmarkCurl::Class)
/// Enumerates scheduling classes in reflected ordinal order.
inline constexpr auto kBenchmarkCurlClasses =
    mmltk::frameworks::reflection::enum_entries<BenchmarkCurl::Class>();

/// Retains typed transfer owners until their borrowed easy handles have detached.
template <typename Transfer>
class CurlMultiTransfers {
public:
  /// Returns exclusive transfer ownership with its native result.
  struct Completion {
    /// Keeps callback state and the completed handle alive for inspection.
    std::unique_ptr<Transfer> transfer;
    /// Aliases the easy handle owned by the returned transfer.
    CURL* handle = nullptr;
    /// Carries the libcurl result for source-specific retry decisions.
    CURLcode result = CURLE_OK;
  };

  /// Opens a source channel with optional cancellation and descriptor declarations.
  CurlMultiTransfers(BenchmarkCurl& owner, BenchmarkCurl::Class kind,
                     mmltk::common::concurrency::CancellationObservation cancellation = {},
                     CompileResources source = {})
      : channel_(owner.channel(kind, cancellation, source)) {}

  /// Abandons remaining requests only after all native callbacks detach.
  ~CurlMultiTransfers() {
    abandon_all([](Transfer&) noexcept {});
  }

  /// Reports whether any transfer owner remains registered.
  [[nodiscard]] bool empty() const noexcept { return active_.empty(); }

  /// Counts submitted transfers including uncollected completions.
  [[nodiscard]] std::size_t size() const noexcept { return active_.size(); }

  /// Takes exclusive ownership and rejects duplicate handles, rolling back registration on
  /// submission failure.
  void add(std::unique_ptr<Transfer> transfer, bool extra_range = false,
           CompileAllowance input = {}) {
    auto* handle = transfer->easy.get();
    const auto [position, inserted] = active_.emplace(handle, std::move(transfer));
    if (!inserted)
      throw std::logic_error("benchmark easy handle already registered");
    try {
      channel_->add(handle, extra_range, std::move(input));
    } catch (...) {
      active_.erase(position);
      throw;
    }
  }

  /// Moves out one completed transfer or returns empty, rejecting results without an owner.
  [[nodiscard]] std::optional<Completion> next_completed() {
    const auto result = channel_->next();
    if (!result)
      return {};
    const auto position = active_.find(result->handle);
    if (position == active_.end())
      throw std::logic_error("benchmark completion lost its owner");
    Completion completed{std::move(position->second), result->handle, result->result};
    active_.erase(position);
    return completed;
  }

  /// Waits up to the supplied milliseconds for source or admission activity.
  void poll(int milliseconds) {
    channel_->wait_until(std::chrono::steady_clock::now() +
                         std::chrono::milliseconds(milliseconds));
  }

  /// Blocks for activity no later than the given steady-clock deadline.
  void wait_until(std::chrono::steady_clock::time_point deadline) {
    channel_->wait_until(deadline);
  }

  /// Signals the channel reader to recheck source work.
  void wake() noexcept { channel_->wake(); }

  /// Detaches every callback before invoking salvage on each transfer and clearing ownership.
  template <typename Release>
  void abandon_all(Release&& release) {
    // First detach every callback; salvage cannot race a still-running write.
    channel_->remove_all();
    for (auto& [handle, transfer] : active_) {
      (void)handle;
      release(*transfer);
    }
    active_.clear();
  }

private:
  /// Owns the registration serving this transfer group.
  std::unique_ptr<BenchmarkCurl::Channel> channel_;
  /// Keeps typed owners addressable by the handle returned from native completion.
  std::unordered_map<CURL*, std::unique_ptr<Transfer>> active_;
};
}  // namespace mmltk::backend::data::benchmark_internal

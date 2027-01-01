#include "detail/benchmark_cache.h"
#include "pipeline/detail/benchmark_trace.h"
#include "storage/storage_reservation.h"
#include "compile_execution.h"
#include "detail/open_images_acquisition.h"
#include "images/benchmark_image_input.h"
#include "images/benchmark_images.h"
#include "pch_linux.h"
#include "annotations/benchmark_annotations.h"
#include "pipeline/detail/benchmark_progress.h"
#include "pipeline/detail/benchmark_pipeline.h"
#include "detail/benchmark_catalog.h"
#include "detail/benchmark_download.h"
#include "detail/benchmark_curl.h"
#include "detail/benchmark_storage.h"
#include "storage/worker_queue.h"
#include "common/io/file_memory.h"
#include "common/math/checked_arithmetic.h"
#include <curl/curl.h>
#include <queue>
#include "pch_std.h"
#include "common/concurrency/worker_pool.h"
#include "common/system/cpu_affinity.h"
#include "common/system/numa_topology.h"

namespace mmltk::backend::data::benchmark_internal {
/// Retains admitted image capacity through cache and consumer handoff.
using mmltk::backend::data::detail::CompileAllowance;
/// Configures resource limits for a standalone acquisition pipeline.
using mmltk::backend::data::detail::CompileExecutionLimits;
/// Expresses group, image and publication resource needs.
using mmltk::backend::data::detail::CompileResources;
/// Identifies header validation work for shared CPU scheduling.
using mmltk::backend::data::detail::CompileTaskKind;
/// Supplies owned descriptors and cache directory errors.
namespace common_io = mmltk::common::io;
/// Checks workspace, allocation and aggregate byte arithmetic.
namespace common_math = mmltk::common::math;

namespace {
/// Provides monotonic deadlines for lock and HTTP retries.
using Clock = std::chrono::steady_clock;
/// Groups up to 4,096 ordered image IDs under one completion record.
constexpr std::size_t kOpenImagesGroupImages = 4096U;
/// Rejects encoded responses larger than 8 MiB.
constexpr std::size_t kMaximumOpenImagesJpegBytes = std::size_t{8U} * 1024U * 1024U;
/// Discards encoded capacity above 2 MiB when recycling a slot.
constexpr std::size_t kMaximumRetainedOpenImagesBufferBytes = std::size_t{2U} * 1024U * 1024U;

/// Sets a numeric transport option with an Open Images diagnostic on failure.
void set_open_images_curl_long_option(CURL* handle, const CURLoption option, const long value,
                                      const char* description) {
  set_curl_option_with_prefix(handle, option, value, "cannot configure Open Images ", description);
}

/// Carries one input grant across transfer and publication while native sockets remain
/// independently charged. Pressure releases idle backing immediately.
struct OpenImagesBuffer {
  /// Covers transfer backing, header work and dependent encoded bytes.
  CompileAllowance allowance;
  /// Retains a reusable request handle while the slot is idle.
  CurlEasy easy;
  /// Caches the image header parser for subsequent responses.
  std::unique_ptr<BenchmarkImageValidator> validator;
  /// Owns the bounded encoded response until downstream readers release it.
  std::vector<std::uint8_t> encoded;

  /// Adopts an optional input reservation without creating transfer backing yet.
  explicit OpenImagesBuffer(CompileAllowance resources = {}) : allowance(std::move(resources)) {}

  /// Destroys parsing, byte and transport backing before returning workspace.
  ~OpenImagesBuffer() {
    validator.reset();
    std::vector<std::uint8_t>().swap(encoded);
    easy.reset();
    allowance.retire_workspace();
    allowance = {};
  }
};

/// Moves one image's admission and storage between acquisition stages.
struct OpenImagesInput {
  /// Identifies the source image used for cache paths and HTTP requests.
  std::uint64_t image_id = 0U;
  /// Indexes the selected ID list and normalized annotations.
  std::size_t position = 0;
  /// Counts requests from one through the retry limit.
  std::uint32_t attempt = 1U;
  /// Owns the reusable input slot during processing.
  std::unique_ptr<OpenImagesBuffer> buffer;
  /// Distinguishes a local cache probe from a downloaded body.
  bool warm = false;
  /// Keeps a deferred file open while awaiting mapped-input admission.
  std::unique_ptr<BenchmarkEncodedImage::Opened> opened{};
  /// Records the pre-attempt resource generation to detect racing capacity returns.
  std::uint64_t admission_observed = 0;
  /// Holds dependent directory capacity through the physical cache write.
  CompileAllowance publication{};
};

/// Binds one HTTP attempt to the input slot owning its bytes.
struct OpenImagesTransfer {
  /// Retains the selected image and its pending publication grant.
  OpenImagesInput input;
  /// Lets transport callbacks observe source cancellation.
  mmltk::common::concurrency::CancellationObservation cancel_requested = {};
  /// Aliases the slot's request handle until callback detachment.
  CurlEasy& easy;
  /// Appends body bytes directly into the owned input buffer.
  std::vector<std::uint8_t>& encoded;
  /// Preserves body callback errors for controller handling.
  std::exception_ptr callback_error;
  /// Supplies stable libcurl diagnostic storage during transfer.
  std::array<char, CURL_ERROR_SIZE> error_buffer{};

  /// Resets or creates a cancellable request with TCP keepalive and at most five redirects.
  OpenImagesTransfer(OpenImagesInput work,
                     mmltk::common::concurrency::CancellationObservation cancel,
                     const std::string& url)
      : input(std::move(work)),
        cancel_requested(cancel),
        easy(input.buffer->easy),
        encoded(input.buffer->encoded) {
    if (!easy)
      easy.reset(curl_easy_init());
    if (!easy) {
      throw std::runtime_error("cannot allocate Open Images transfer");
    }
    encoded.clear();
    curl_easy_reset(easy.get());
    configure_curl_transfer(
        easy.get(),
        CurlTransferSetup{
          .url = url.c_str(),
          .maximum_redirects = 5L,
          .error_buffer = error_buffer.data(),
          .owner = this,
          .write_callback = &OpenImagesTransfer::write_callback,
          .header_callback = nullptr,
          .progress_callback = &curl_cancel_progress_callback<OpenImagesTransfer>,
        },
        "cannot configure Open Images ");
    set_open_images_curl_long_option(easy.get(), CURLOPT_TCP_KEEPALIVE, 1L, "TCP keepalive");
  }

  /// Appends response chunks up to 8 MiB total and records overflow or allocation failure.
  static std::size_t write_callback(char* data, const std::size_t size, const std::size_t count,
                                    void* opaque) {
    return curl_run_data_callback<OpenImagesTransfer>(
        size, count, opaque, [data](OpenImagesTransfer& transfer, const std::size_t bytes) {
          if (bytes > kMaximumOpenImagesJpegBytes ||
              transfer.encoded.size() > kMaximumOpenImagesJpegBytes - bytes) {
            throw std::runtime_error("Open Images JPEG exceeds the bounded transfer size");
          }
          const auto* source = reinterpret_cast<const std::uint8_t*>(data);
          transfer.encoded.insert(transfer.encoded.end(), source, source + bytes);
          return bytes;
        });
  }
};

/// Runs bounded cache I/O while CPU-intensive image checks use shared execution.
class OpenImageCacheWorkers {
public:
  /// Returns a processed or deferred image with its validation evidence.
  struct Result {
    /// Carries the original slot and any deferred open back to the controller.
    OpenImagesInput input;
    /// Decoded header width in pixels when available.
    std::uint32_t width = 0U;
    /// Decoded header height in pixels when available.
    std::uint32_t height = 0U;
    /// Describes recoverable image rejection warranting another fetch.
    std::string retry_reason{};
    /// Carries an unexpected worker exception requiring acquisition shutdown.
    std::exception_ptr fatal_error{};
    /// Shares the encoded file with cache or downstream consumers.
    std::shared_ptr<const BenchmarkEncodedImage> file_payload{};
  };

  /// Places independent I/O waiters on available CPUs and stops started workers if scheduling
  /// fails.
  OpenImageCacheWorkers(const std::size_t worker_count, std::filesystem::path image_root,
                        const mmltk::common::concurrency::CancellationObservation cancellation,
                        std::function<void()> wake, BenchmarkCompilePipeline* execution,
                        int directory, std::function<void(std::uint64_t)> warm_read)
      : storage_(image_root, {}, execution ? &execution->storage() : nullptr),
        execution_(execution),
        directory_(directory),
        warm_read_(std::move(warm_read)),
        wake_(std::move(wake)),
        image_root_(std::move(image_root)),
        cancellation_(cancellation) {
    const auto cpus = execution ? std::vector<int>(execution->execution().cpus().begin(),
                                                   execution->execution().cpus().end())
                                : mmltk::common::system::allowed_cpu_set();
    const auto topology = mmltk::common::system::NumaTopology::Capture();
    const auto node =
        std::ranges::find(topology.cpus, cpus.front(), &mmltk::common::system::CpuTopology::cpu)
            ->node;
    const auto placement = mmltk::common::system::resolve_placement(topology, node, -1, cpus);
    // Explicit placement keeps these bounded I/O waiters independent even on a
    // one-CPU assignment. Every header/decode still enters the shared CPU owner.
    workers_ = std::make_unique<mmltk::common::concurrency::WorkerPool>(
        worker_count, placement.cpus, "open_cache", worker_count, &placement);
    try {
      for (std::size_t lane = 0; lane < workers_->size(); ++lane)
        workers_->enqueue_borrowed(this, lane, [](void* owner, std::size_t worker) {
          static_cast<OpenImageCacheWorkers*>(owner)->run(worker);
        });
    } catch (...) {
      stop();
      throw;
    }
  }

  /// Keeps mailbox and worker ownership unique.
  OpenImageCacheWorkers(const OpenImageCacheWorkers&) = delete;
  /// Prevents relocating live worker callback targets by assignment.
  OpenImageCacheWorkers& operator=(const OpenImageCacheWorkers&) = delete;

  /// Stops queue processing and joins workers before releasing state.
  ~OpenImageCacheWorkers() { stop(); }

  /// Queues an admitted cache probe or publication after checking cancellation and failure.
  void submit(OpenImagesInput input) {
    throw_if_benchmark_cancelled(cancellation_);
    {
      const std::lock_guard lock(mutex_);
      rethrow_failure_locked();
      if (input.warm) {
        warm_tasks_.push_back(std::move(input));
        ++warm_outstanding_;
      } else
        tasks_.push_back(std::move(input));
      ++outstanding_;
    }
    pending_.notify_all();
  }

  /// Returns one final result when ready, retaining deferred opens within the outstanding
  /// warm-input bound.
  [[nodiscard]] bool try_pop(Result* output) {
    const std::lock_guard lock(mutex_);
    throw_if_benchmark_cancelled(cancellation_);
    rethrow_failure_locked();
    // Deferred opens remain outstanding and keep their place in the eight-input
    // bound. Only final results reach the controller's group/proof mutation.
    while (!results_.empty() && results_.front().input.opened) {
      deferred_.push_back(std::move(results_.front().input));
      results_.pop_front();
    }
    if (results_.empty()) {
      return false;
    }
    *output = std::move(results_.front());
    results_.pop_front();
    --outstanding_;
    if (output->input.warm)
      --warm_outstanding_;
    return true;
  }

  /// Counts pending downloaded-body work excluding warm reads.
  [[nodiscard]] std::size_t outstanding() const {
    const std::lock_guard lock(mutex_);
    return outstanding_ - warm_outstanding_;
  }

  /// Counts warm probes including deferred opens until final result collection.
  [[nodiscard]] std::size_t warm_outstanding() const {
    const std::lock_guard lock(mutex_);
    return warm_outstanding_;
  }

  /// Requeues deferred opens only after a scheduler admission change.
  void resume_deferred() {
    if (!execution_)
      return;
    const auto generation = execution_->execution().admission_generation();
    bool resumed = false;
    {
      const std::lock_guard lock(mutex_);
      rethrow_failure_locked();
      const auto count = deferred_.size();
      for (std::size_t i = 0; i < count; ++i) {
        auto input = std::move(deferred_.front());
        deferred_.pop_front();
        if (input.admission_observed == generation)
          deferred_.push_back(std::move(input));
        else {
          warm_tasks_.push_back(std::move(input));
          resumed = true;
        }
      }
    }
    if (resumed)
      pending_.notify_all();
  }

  /// Discards queued work and joins the cache workers.
  void retire() noexcept { stop(); }

private:
  /// Accounts for physical image publication on the cache filesystem.
  detail::StorageReservationPool storage_;
  /// Borrows shared CPU and mapped-input admission services.
  BenchmarkCompilePipeline* execution_ = nullptr;
  /// Borrows the root directory descriptor throughout cache work.
  int directory_;
  /// Observes an initial warm read immediately before opening its file.
  std::function<void(std::uint64_t)> warm_read_;
  /// Interrupts controller waits when results or worker failures arrive.
  std::function<void()> wake_;

  /// Tries a deferred warm read or publishes a validated download, returning retryable image errors
  /// separately from fatal failures after releasing the write grant.
  [[nodiscard]] Result process(OpenImagesInput input) {
    // The bucket grant ends with the physical write, before retained image
    // backing can pass to a consumer or return to the reusable slot pool.
    auto publication = std::move(input.publication);
    Result result{std::move(input)};
    try {
      throw_if_benchmark_cancelled(cancellation_);
      if (result.input.warm) {
        if (!result.input.opened) {
          if (warm_read_)
            warm_read_(result.input.image_id);
          result.input.opened = BenchmarkEncodedImage::open_deferred(
              directory_, result.input.image_id, cancellation_, result.input.buffer->allowance,
              execution_ ? execution_->image_input(image_root_, result.input.image_id) : nullptr);
          if (!result.input.opened)
            return result;
        }
        // Observe before the nonblocking attempt, so a release racing its failure
        // cannot be lost at the controller's next admission-event retry.
        result.input.admission_observed =
            execution_ ? execution_->execution().admission_generation() : 0;
        result.file_payload = result.input.opened->try_read(
            (execution_ ? &execution_->execution() : nullptr), cancellation_);
        if (result.file_payload) {
          result.input.opened.reset();
          result.width = result.file_payload->header().width;
          result.height = result.file_payload->header().height;
        }
        return result;
      }
      const auto read_header = [&](std::size_t) {
        auto& validator = result.input.buffer->validator;
        if (!validator)
          validator = std::make_unique<BenchmarkImageValidator>();
        const auto dimensions = validator->read_header(result.input.buffer->encoded);
        result.width = dimensions.first;
        result.height = dimensions.second;
      };
      if (execution_)
        execution_->execution().run(CompileTaskKind::Header, {}, read_header,
                                    result.input.buffer->allowance);
      else
        read_header(0);
      result.file_payload = BenchmarkEncodedImage::publish(
          directory_, result.input.image_id, result.input.buffer->encoded,
          result.input.buffer->validator->admitted_header(), cancellation_, storage_,
          (execution_ ? &execution_->execution() : nullptr), result.input.buffer->allowance);
      throw_if_benchmark_cancelled(cancellation_);
    } catch (const InvalidImageError& error) {
      result.input.opened.reset();
      result.retry_reason = error.what();
    } catch (...) {
      result.fatal_error = std::current_exception();
    }
    return result;
  }

  /// Propagates the stored worker exception while holding the queue lock.
  void rethrow_failure_locked() const {
    if (failure_)
      std::rethrow_exception(failure_);
  }

  /// Preserves the first failure, drops queued inputs and results and wakes all workers.
  void stop_pending(std::exception_ptr failure = {}) noexcept {
    {
      const std::lock_guard lock(mutex_);
      if (failure && !failure_)
        failure_ = std::move(failure);
      stopping_ = true;
      tasks_.clear();
      warm_tasks_.clear();
      deferred_.clear();
      results_.clear();
    }
    pending_.notify_all();
  }

  /// Stops pending work before destroying the worker pool.
  void stop() noexcept {
    stop_pending();
    workers_.reset();
  }

  /// Reserves lane zero for writes while other lanes alternate publication and warm probes.
  void run(std::size_t lane) noexcept {
    try {
      bool prefer_warm = true;
      while (true) {
        std::optional<OpenImagesInput> task;
        {
          std::unique_lock lock(mutex_);
          // Lane zero is available to completed HTTP bodies even while all warm
          // readers are blocked in filesystem I/O. The remaining bounded I/O lanes
          // alternate ready writes and warm reads; CPU headers use the shared owner.
          pending_.wait(lock, [&] {
            return stopping_ || cancellation_.requested() || !tasks_.empty() ||
                   (lane && !warm_tasks_.empty());
          });
          if (stopping_ || cancellation_.requested())
            return;
          auto& queue = lane && !warm_tasks_.empty() && (prefer_warm || tasks_.empty())
                            ? warm_tasks_
                            : tasks_;
          task.emplace(std::move(queue.front()));
          queue.pop_front();
          prefer_warm = !prefer_warm;
        }
        Result result = process(std::move(*task));
        if (result.fatal_error)
          std::rethrow_exception(result.fatal_error);
        {
          const std::lock_guard lock(mutex_);
          if (stopping_)
            return;
          results_.push_back(std::move(result));
        }
        if (wake_)
          wake_();
      }
    } catch (...) {
      stop_pending(std::current_exception());
      if (wake_)
        wake_();
    }
  }

  /// Roots local image lookups and publication paths.
  std::filesystem::path image_root_;
  /// Interrupts queued and running cache operations.
  mmltk::common::concurrency::CancellationObservation cancellation_;
  /// Protects task queues, counters, results and failure state.
  mutable std::mutex mutex_;
  /// Wakes eligible I/O lanes on submission or shutdown.
  std::condition_variable pending_;
  /// Queues completed response bodies awaiting validation and publication.
  std::deque<OpenImagesInput> tasks_;
  /// Queues cache probes for lanes permitted to block on reads.
  std::deque<OpenImagesInput> warm_tasks_;
  /// Retains opened inputs awaiting capacity to map and parse them.
  std::deque<OpenImagesInput> deferred_;
  /// Holds processed inputs until the controller collects them.
  std::deque<Result> results_;
  /// Owns explicitly placed I/O lanes until retirement.
  std::unique_ptr<mmltk::common::concurrency::WorkerPool> workers_;
  /// Latches the first fatal cache worker error.
  std::exception_ptr failure_;
  /// Counts submitted inputs awaiting final collection across both queues.
  std::size_t outstanding_ = 0U;
  /// Tracks the warm subset of outstanding work.
  std::size_t warm_outstanding_ = 0U;
  /// Prevents further delivery during worker retirement.
  bool stopping_ = false;
};

/// Formats a group index with at least six decimal digits and rejects truncated names.
[[nodiscard]] std::string open_images_group_name(const std::size_t group_index) {
  std::array<char, 32> shard_buffer{};
  const int length =
      std::snprintf(shard_buffer.data(), shard_buffer.size(), "group-%06zu", group_index);
  if (length <= 0 || static_cast<std::size_t>(length) >= shard_buffer.size()) {
    throw std::runtime_error("cannot format Open Images image group");
  }
  return std::string(shard_buffer.data(), static_cast<std::size_t>(length));
}

/// Coordinates cache proofs, bounded HTTP retries and publication of usable Open Images examples.
class OpenImagesAcquisition final {
  /// Observes cancellation from the owning compilation.
  using Cancellation = mmltk::common::concurrency::CancellationObservation;
  /// Limits each local scan turn to 64 positions.
  static constexpr std::size_t kScanGrain = 64;

  /// Shares input admission and reuse across scans, downloads, publication and repair checks.
  class Inputs final {
    /// Outlives the pool when encoded image readers still own slots.
    struct State {
      /// Serializes slot returns, idle reuse and shutdown.
      std::mutex mutex;
      /// Separates reusable HTTP backing from warm file probes.
      std::array<std::vector<std::unique_ptr<OpenImagesBuffer>>, 2> idle;
      /// Signals transport admission after a slot returns.
      std::function<void()> wake;
      /// Prevents returned backing from repopulating a retired pool.
      bool closed = false;

      /// Drops oversized encoded storage and caches the slot when possible, waking waiters even on
      /// retirement.
      void recycle(std::unique_ptr<OpenImagesBuffer> input, bool warm = false) noexcept {
        if (!input)
          return;
        if (input->encoded.capacity() > kMaximumRetainedOpenImagesBufferBytes)
          std::vector<std::uint8_t>().swap(input->encoded);
        else
          input->encoded.clear();
        {
          const std::lock_guard lock(mutex);
          if (!closed) {
            try {
              idle[warm].push_back(std::move(input));
            } catch (...) {
            }
          }
        }
        if (wake)
          wake();
      }
    };

    /// Borrows the optional pipeline for nonblocking slot admission.
    BenchmarkCompilePipeline* execution_;
    /// Charges HTTP and warm inputs separately, deferring warm mapping costs until file inspection.
    std::array<CompileResources, 2> demand_;
    /// Shares recycling state with final-release callbacks on retained images.
    std::shared_ptr<State> state_ = std::make_shared<State>();

  public:
    /// Budgets encoded growth and repair workspace for downloads, reserving only the initial
    /// descriptor for warm probes.
    Inputs(BenchmarkCompilePipeline* execution, std::uint64_t repair_bytes,
           std::function<void()> wake)
        : execution_(execution),
          demand_{benchmark_curl_input_resources(common_math::checked_add(
                      std::uint64_t{kMaximumOpenImagesJpegBytes * 2}, repair_bytes,
                      "Open Images input workspace overflow")),
                  CompileResources::handles(1, true)} {
      // Warm slots contain only request/control records and a possible descriptor.
      // Their parser and mapped extent are admitted together after fstat.
      demand_[0].producer = true;
      state_->wake = std::move(wake);
    }

    /// Closes recycling and releases idle storage.
    ~Inputs() { close(); }

    /// Retires idle slots and makes subsequent returns release their backing.
    void close() noexcept {
      const std::lock_guard lock(state_->mutex);
      state_->closed = true;
      for (auto& idle : state_->idle)
        idle.clear();
    }

    /// Reuses an idle slot or tries a new grant, returning empty on pressure.
    std::unique_ptr<OpenImagesBuffer> acquire(const CompileAllowance& parent, bool warm = false) {
      {
        const std::lock_guard lock(state_->mutex);
        auto& idle = state_->idle[warm];
        if (!idle.empty()) {
          auto input = std::move(idle.back());
          idle.pop_back();
          return input;
        }
      }
      CompileAllowance allowance;
      if (execution_) {
        auto value = execution_->execution().try_reserve(demand_[warm], parent);
        if (!value)
          return {};
        allowance = std::move(*value);
      }
      return std::make_unique<OpenImagesBuffer>(std::move(allowance));
    }

    /// Returns a finished slot to its matching idle population.
    void recycle(std::unique_ptr<OpenImagesBuffer> input, bool warm = false) {
      state_->recycle(std::move(input), warm);
    }

    /// Lends encoded bytes through a shared owner that recycles the slot after the last reader.
    std::shared_ptr<const BenchmarkEncodedImage> retain(
        OpenImagesInput input, std::shared_ptr<const BenchmarkEncodedImage> file) {
      auto owned = std::shared_ptr<OpenImagesInput>(new OpenImagesInput(std::move(input)),
                                                    [state = state_](OpenImagesInput* value) {
                                                      auto buffer = std::move(value->buffer);
                                                      delete value;
                                                      state->recycle(std::move(buffer));
                                                    });
      return BenchmarkEncodedImage::pooled(owned->buffer->allowance, owned,
                                           std::span<const std::uint8_t>(owned->buffer->encoded),
                                           std::move(file));
    }

    /// Releases cached backing under pressure without closing future admission.
    void retire_idle() noexcept {
      const std::lock_guard lock(state_->mutex);
      for (auto& idle : state_->idle)
        idle.clear();
    }

    /// Shares an idle slot's grant for synchronous group proof work when available.
    CompileAllowance proof_allowance() const {
      const std::lock_guard lock(state_->mutex);
      for (const auto& idle : state_->idle)
        if (!idle.empty())
          return idle.back()->allowance;
      return {};
    }
  };

  /// Borrows directory and lock locations throughout acquisition.
  const BenchmarkCacheLayout& cache;
  /// Borrows ordered annotations for image selection and repair.
  const NormalizedAnnotationReadView& index;
  /// Appends rejected source identities and reasons during group settlement.
  std::vector<QuarantinedImage>* quarantined;
  /// Interrupts source scanning, network requests and cache operations.
  Cancellation cancellation;
  /// Borrows the reporter for image counts and source activity.
  ProgressReporter* progress;
  /// Borrows diagnostics selection through worker retirement.
  const BenchmarkTraceSink& trace;
  /// Optionally selects one image requiring fresh acquisition and full decoding.
  std::optional<ImageDecodeProbe> decode_probe;
  /// Borrows the pipeline providing scheduling, transport and consumer handoff.
  BenchmarkCompilePipeline* execution;
  /// Optionally overrides remote URL construction by image ID.
  const std::function<std::string(std::uint64_t)>& image_url;
  /// Observes retained repaired input before the acceptance decode.
  const std::function<void(std::uint64_t)>& repair_input;
  /// Stores selected image identifiers in annotation order.
  std::vector<std::uint64_t> ids;
  /// Roots training images and per-group completion records.
  std::filesystem::path image_root;
  /// Sets the positive CPU budget for transport sizing.
  std::size_t cpus;
  /// Owns transport when no shared pipeline supplies it.
  std::unique_ptr<BenchmarkCurl> local_transport;
  /// Shares image request scheduling with other acquisition sources.
  BenchmarkCurl& transport;
  /// Caps concurrent downloads at the transport's Open Images limit.
  std::size_t concurrency;
  /// Reserves a group lock with one dependent descriptor.
  CompileResources group_resources = CompileResources::handles(1, true, 1);
  /// Tracks whether each selected example contributes to final output.
  enum class ImageState : std::uint8_t {
    /// Awaits a validated cache entry or replacement.
    Pending,
    /// Marks an accepted image eligible for compilation.
    Available,
    /// Excludes an unavailable or persistently undecodable example.
    Quarantined
  };

  /// Groups neighboring image IDs under a common lease and completion proof.
  struct Group {
    /// Indexes the group's first position in the selected ID list.
    std::size_t begin = 0;
    /// Counts selected images in this group, at most 4,096.
    std::size_t count = 0;
    /// Counts available and quarantined images together.
    std::size_t completed = 0;
    /// Tracks the next local position requiring a cache probe.
    std::size_t scan_cursor = 0;
    /// Identifies the group in lock paths, completion files and progress.
    std::string name;
    /// Binds completion evidence to the group and catalog revision.
    std::string identity;
    /// Names the group's completion JSON under the training root.
    std::filesystem::path completion;
    /// Keeps group mutations exclusive through proof publication.
    std::shared_ptr<ArtifactLease> lease;
    /// Delivers accepted images to the pipeline under group ownership.
    BenchmarkSourcePublication publication;
    /// Retains one disposition per selected group member.
    std::vector<ImageState> images;
    /// Accumulates rejected image IDs and reasons for the manifest.
    std::vector<CachedImageRejection> quarantined;
    /// Totals accepted encoded image bytes for this group.
    std::uint64_t bytes = 0;
    /// Indicates that an existing proof supplied the group's results.
    bool cache_hit = false;
    /// Prevents repeating the completion lookup during incremental scanning.
    bool proof_checked = false;
    /// Charges live per-group bookkeeping against controller capacity.
    std::uint64_t control_bytes = 0;
  };

  /// Schedules an image attempt or delayed group lock retry.
  struct Pending {
    /// Indexes the selected image or first group member.
    std::size_t position;
    /// Starts at one and advances after a retryable image failure.
    std::uint32_t attempt = 1;
    /// Earliest steady-clock instant for another admission attempt.
    Clock::time_point deadline{};

    /// Orders pending retries by deadline with position breaking ties.
    bool operator>(const Pending& other) const {
      return deadline > other.deadline || (deadline == other.deadline && position > other.position);
    }
  };

  /// Queues missing or invalid images for first download.
  std::deque<Pending> fresh;
  /// Orders failed image requests by their next eligible time.
  std::priority_queue<Pending, std::vector<Pending>, std::greater<>> retries;
  /// Owns admitted groups keyed by their starting position.
  std::unordered_map<std::size_t, std::unique_ptr<Group>> groups;
  /// Lists group starts still awaiting initial admission.
  std::deque<std::size_t> waiting_groups;
  /// Orders admitted groups awaiting proof lookup or local scanning.
  std::deque<std::size_t> scanning_groups;
  /// Delays contended group locks independently of HTTP retries.
  std::priority_queue<Pending, std::vector<Pending>, std::greater<>> locked_groups;
  /// Charges the maximum live completion vector until its storage retires.
  CompileAllowance finished_allowance;
  /// Queues completed group starts for proof publication.
  std::vector<std::size_t> finished;
  /// Accumulates accepted image identifiers before final sorting.
  std::vector<std::uint64_t> available;
  /// Totals usable encoded bytes across settled groups.
  std::uint64_t cached_bytes = 0;
  /// Counts successful HTTP responses toward concurrency recovery.
  std::uint64_t successes = 0;
  /// Tracks bytes charged by all live group records.
  std::uint64_t control_bytes = 0;
  /// Remains true only when every group supplied a reusable proof.
  bool all_cache_hits = true;
  /// Alternates eligible retries with previously unrequested images.
  bool retry_turn = true;
  /// Reduces active request capacity on server throttling.
  std::size_t active_limit;
  /// Floors throttled concurrency at one eighth of the initial limit or one request.
  std::size_t minimum_limit;
  /// Reserves repair workspace in bytes per cold input.
  std::uint64_t repair_bytes;
  /// Caps live group metadata while permitting at least the largest selected group.
  std::uint64_t control_limit;
  /// Recycles granted image backing across transfer and cache work.
  Inputs inputs;
  /// Owns pending HTTP attempts until completion or explicit detachment.
  CurlMultiTransfers<OpenImagesTransfer> active;
  /// Charges the training directory descriptor until it closes.
  CompileAllowance directory_allowance;
  /// Pins the training directory during cache worker publication.
  common_io::FileHandle directory;
  /// Runs three to eight workers for warm reads and validated downloads, with one lane reserved for
  /// writes.
  OpenImageCacheWorkers cache_writer;

  /// Estimates 64 KiB per group plus 2,048 bytes per selected member.
  static std::uint64_t group_control(std::size_t count) {
    return std::uint64_t{64U << 10} + count * std::uint64_t{2048};
  }

  /// Opens the cache directory without following its final symlink.
  static common_io::FileHandle open_directory(const std::filesystem::path& root) {
    const int descriptor = ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0)
      throw common_io::errno_error("cannot open Open Images cache directory");
    return common_io::FileHandle(descriptor);
  }

  /// Prepares training image buckets and the hidden group-proof directory.
  static std::filesystem::path prepare_root(const BenchmarkCacheLayout& cache) {
    auto root = cache.source_images("open-images") / "train";
    prepare_cached_image_directory(root);
    std::filesystem::create_directories(root / ".groups");
    return root;
  }

  /// Uses the pipeline worker count or requires a positive standalone budget.
  static std::size_t cpu_count(int workers, BenchmarkCompilePipeline* execution) {
    const auto count = execution ? execution->execution().workers()
                                 : common_math::checked_cast<std::size_t>(
                                       workers, "Open Images worker count overflow");
    if (!count)
      throw std::runtime_error("Open Images transfer budget must be positive");
    return count;
  }

  /// Reserves 96 bytes per expected repair pixel with checked arithmetic, or zero without a probe.
  static std::uint64_t repair_workspace(const std::optional<ImageDecodeProbe>& probe) {
    return probe ? common_math::checked_multiply(
                       common_math::checked_multiply(std::uint64_t{probe->expected_width},
                                                     std::uint64_t{probe->expected_height},
                                                     "Open Images repair workspace overflow"),
                       std::uint64_t{96}, "Open Images repair workspace overflow")
                 : 0;
  }

  /// Preallocates completion indices for the largest feasible live group set and charges actual
  /// capacity.
  void prepare_completions() {
    // All groups except the final short one have identical control demand.
    const auto full = ids.size() / kOpenImagesGroupImages,
               tail = ids.size() % kOpenImagesGroupImages;
    const auto full_limit =
        std::min<std::uint64_t>(full, control_limit / group_control(kOpenImagesGroupImages));
    const auto with_tail =
        tail ? std::min<std::uint64_t>(full, (control_limit - group_control(tail)) /
                                                 group_control(kOpenImagesGroupImages)) +
                   1
             : 0;
    auto bound = common_math::checked_cast<std::size_t>(std::max(full_limit, with_tail),
                                                        "Open Images group envelope overflow");
    if (execution) {
      const auto fixed = benchmark_curl_envelope().demand(1).descriptors;
      const auto ceiling = execution->execution().descriptor_ceiling(group_resources);
      bound = std::min(bound, (ceiling - fixed) / (group_resources.descriptors +
                                                   group_resources.continuation_descriptors));
    }
    auto demand = CompileResources::handles(0);
    demand.bytes = common_math::checked_multiply(static_cast<std::uint64_t>(bound),
                                                 std::uint64_t{sizeof(std::size_t)},
                                                 "Open Images completion capacity overflow");
    if (execution)
      finished_allowance = execution->execution().reserve(demand);
    finished.reserve(bound);
    // Account the implementation's actual retained capacity before publishing it.
    if (execution && finished.capacity() != bound) {
      demand.bytes = common_math::checked_multiply(static_cast<std::uint64_t>(finished.capacity()),
                                                   std::uint64_t{sizeof(std::size_t)},
                                                   "Open Images completion capacity overflow");
      finished_allowance = execution->execution().reserve(demand);
    }
  }

  /// Queues a completed group without growing storage and wakes acquisition.
  void queue_finished(const Group& group) {
    if (finished.size() == finished.capacity())
      throw std::logic_error("Open Images completion exceeded its admitted group envelope");
    finished.push_back(group.begin);
    active.wake();
  }

  /// Reports group completion against the full selected image population.
  void report(Group& group) {
    progress->transfers().images(BenchmarkDatasetSource::kOpenImagesV7, group.name, group.completed,
                                 ids.size(), *progress);
  }

  /// Advances completion, reporting every 64 images and scheduling fully resolved groups.
  void finish_image(Group& group) {
    ++group.completed;
    if (group.completed == group.count || group.completed % 64 == 0)
      report(group);
    if (group.completed == group.count)
      queue_finished(group);
  }

  /// Applies longer backoff under throttling and quarantines images after five failed attempts.
  void retry(const Pending& task, std::string reason, bool throttle = false) {
    const auto id = ids[task.position];
    MMLTK_BENCHMARK_TRACE(trace, "benchmark.open_images.image_attempt_failed", {"image_id", id},
                          {"attempt", task.attempt}, {"reason", reason});
    if (task.attempt < kMaximumAttempts) {
      const auto delay =
          benchmark_retry_delay(task.attempt, throttle ? 500 : 100, throttle ? 8000 : 2000);
      retries.push({task.position, task.attempt + 1, Clock::now() + delay});
    } else {
      auto& group = *groups.at(task.position / kOpenImagesGroupImages * kOpenImagesGroupImages);
      group.images[task.position - group.begin] = ImageState::Quarantined;
      group.quarantined.push_back(
          {id, "failed after " + std::to_string(task.attempt) + " attempts: " + reason});
      finish_image(group);
      progress->source_activity(
          BenchmarkDatasetSource::kOpenImagesV7,
          "Quarantined unavailable Open Images training image " + std::to_string(id));
    }
  }

  /// Forwards a ready image when a group consumer is registered.
  void publish(Group& group, const CachedImageReady& value) {
    if (group.publication)
      group.publication(value);
  }

  /// Accepts warm hits, replaces invalid entries and checks repaired files with one full decode
  /// before acceptance or quarantine.
  void consume_cache_results() {
    OpenImageCacheWorkers::Result result;
    while (cache_writer.try_pop(&result)) {
      if (result.fatal_error)
        std::rethrow_exception(result.fatal_error);
      if (result.input.warm) {
        auto& group =
            *groups.at(result.input.position / kOpenImagesGroupImages * kOpenImagesGroupImages);
        const auto id = result.input.image_id;
        if (!result.retry_reason.empty()) {
          remove_cache_path(cached_image_path(image_root, id));
          MMLTK_BENCHMARK_TRACE(trace, "benchmark.images.cache_invalid", {"source", "open-images"},
                                {"shard", group.name}, {"image_id", id},
                                {"error", result.retry_reason});
        }
        if (result.file_payload) {
          group.bytes = common_math::checked_add(group.bytes, result.file_payload->size(),
                                                 "Open Images cached byte total overflow");
          group.images[result.input.position - group.begin] = ImageState::Available;
          finish_image(group);
          publish(group, {id, std::pair{result.width, result.height}, true,
                          std::move(result.file_payload)});
        } else
          fresh.push_back({result.input.position});
        inputs.recycle(std::move(result.input.buffer), true);
        result = {};
        continue;
      }
      if (!result.retry_reason.empty())
        retry({result.input.position, result.input.attempt}, std::move(result.retry_reason));
      else {
        auto& group =
            *groups.at(result.input.position / kOpenImagesGroupImages * kOpenImagesGroupImages);
        const auto& image = index.image(result.input.position);
        group.bytes = common_math::checked_add(group.bytes, result.input.buffer->encoded.size(),
                                               "Open Images cached byte total overflow");
        group.images[result.input.position - group.begin] = ImageState::Available;
        const auto local = result.input.position - group.begin;
        auto payload = inputs.retain(std::move(result.input), std::move(result.file_payload));
        CachedImageReady ready{image.source_image_id, std::pair{result.width, result.height},
                               execution != nullptr, std::move(payload)};
        if (decode_probe && image.source_image_id == decode_probe->image_id) {
          const auto path = cached_image_path(image_root, image.source_image_id);
          try {
            progress->source_activity(BenchmarkDatasetSource::kOpenImagesV7,
                                      "Full-decode checking repaired Open Images JPEG " +
                                          std::to_string(image.source_image_id));
            if (repair_input)
              repair_input(image.source_image_id);
            try {
              if (!group.publication.consume(std::move(ready))) {
                // Standalone acquisition has no canonical pixel consumer. Its saved
                // cache artifact still supplies the one acceptance decode.
                BenchmarkImageValidator validator;
                validator.validate_decodable_file(path, decode_probe->expected_width,
                                                  decode_probe->expected_height);
              }
            } catch (const BenchmarkImageReadError& error) {
              throw InvalidImageError(error.what());
            }
          } catch (const InvalidImageError& error) {
            const auto bytes = std::filesystem::file_size(path);
            remove_cache_path(path);
            if (bytes > group.bytes)
              throw std::runtime_error("Open Images repair byte count underflow");
            group.bytes -= bytes;
            group.images[local] = ImageState::Quarantined;
            group.quarantined.push_back(
                {image.source_image_id,
                 "permanently undecodable after bounded repair: " + std::string(error.what())});
            progress->source_activity(
                BenchmarkDatasetSource::kOpenImagesV7,
                "Quarantined permanently undecodable Open Images training image " +
                    std::to_string(image.source_image_id));
            MMLTK_BENCHMARK_TRACE(trace, "benchmark.images.decode_quarantine",
                                  {"source", "open-images"}, {"image_id", image.source_image_id},
                                  {"reason", error.what()});
          }
        }
        finish_image(group);
        if (group.images[local] == ImageState::Available)
          publish(group, ready);
      }
      result = {};
    }
  }

  /// Retries incomplete bodies, reduces concurrency on HTTP 429 or 503 and queues complete images
  /// for validation.
  void consume_transfer_results() {
    while (auto completion = active.next_completed()) {
      auto& transfer = *completion->transfer;
      long status = 0;
      (void)curl_easy_getinfo(transfer.easy.get(), CURLINFO_RESPONSE_CODE, &status);
      Pending task{transfer.input.position, transfer.input.attempt};
      if (transfer.callback_error) {
        retry(task, curl_callback_error(transfer.callback_error));
        inputs.recycle(std::move(transfer.input.buffer));
        continue;
      }
      throw_if_benchmark_cancelled(cancellation);
      reject_local_curl_failure(completion->result);
      if (completion->result != CURLE_OK || status != 200 || transfer.encoded.empty()) {
        const bool throttle = status == 429 || status == 503;
        retry(task,
              transfer.error_buffer[0] ? transfer.error_buffer.data()
                                       : "HTTP " + std::to_string(status) + ": " +
                                             curl_easy_strerror(completion->result),
              throttle);
        if (throttle) {
          active_limit = std::max(minimum_limit, active_limit * 3 / 4);
          successes = 0;
          progress->source_activity(BenchmarkDatasetSource::kOpenImagesV7,
                                    "Open Images server throttled; continuing with " +
                                        std::to_string(active_limit) + " concurrent requests");
        }
        inputs.recycle(std::move(transfer.input.buffer));
        continue;
      }
      if (++successes >= 1024 && active_limit < concurrency) {
        active_limit = std::min(concurrency, active_limit + 8);
        successes = 0;
        progress->source_activity(
            BenchmarkDatasetSource::kOpenImagesV7,
            "Open Images concurrency recovered to " + std::to_string(active_limit));
      }
      if (!has_complete_image_markers(transfer.encoded)) {
        retry(task, "Open Images response is not a complete JPEG or PNG");
        inputs.recycle(std::move(transfer.input.buffer));
        continue;
      }
      cache_writer.submit(std::move(transfer.input));
    }
  }

  /// Publishes verified counts and quarantines, deferring proof writes when no descriptor is
  /// immediately available.
  void settle_groups() {
    std::size_t deferred = 0;
    for (const auto begin : finished) {
      auto& group = *groups.at(begin);
      CompileAllowance proof;
      if (execution && !group.cache_hit) {
        // A free slot can lend its descriptor for this synchronous proof. If every
        // slot is in use, draw the group's own commitment;
        // never block this controller while another slot must finish to release it.
        if (auto idle = inputs.proof_allowance())
          proof = std::move(idle);
        else {
          auto admitted = execution->execution().try_reserve(CompileResources::handles(1, true),
                                                             group.lease->allowance());
          if (!admitted) {
            finished[deferred++] = begin;
            continue;
          }
          proof = std::move(*admitted);
        }
      }
      const auto first = available.size();
      for (std::size_t position = 0; position < group.count; ++position)
        if (group.images[position] == ImageState::Available)
          available.push_back(ids[group.begin + position]);
      const auto group_available = std::span(available).subspan(first);
      if (group_available.size() + group.quarantined.size() != group.count)
        throw std::runtime_error("Open Images group completion count is inconsistent");
      if (!group.cache_hit)
        complete_cached_image_group(image_root, group.completion, group.identity,
                                    std::span(ids).subspan(group.begin, group.count), group.bytes,
                                    cancellation, trace, group.quarantined, &execution->storage(),
                                    OpenImagesGroupGeometry{group_available, *execution});
      cached_bytes = common_math::checked_add(cached_bytes, group.bytes,
                                              "Open Images cached byte total overflow");
      for (auto& image : group.quarantined)
        quarantined->push_back(
            {BenchmarkDatasetSource::kOpenImagesV7, image.image_id, std::move(image.reason)});
      report(group);
      control_bytes -= group.control_bytes;
      groups.erase(begin);
    }
    finished.resize(deferred);
  }
  /// Distinguishes group readiness from lock contention and capacity pressure.
  enum class GroupAdmission {
    /// The group owns its lock and can begin scanning.
    Ready,
    /// Another owner holds the group lock and a timed retry is pending.
    Locked,
    /// Group admission must await memory, descriptors or pressure relief.
    Capacity
  };

  /// Tries bounded control storage and a group lease, invalidating the exact repair input and proof
  /// on admission.
  GroupAdmission admit_group(std::size_t begin, bool pressure) {
    const auto count = std::min(kOpenImagesGroupImages, ids.size() - begin);
    const auto group_ids = std::span(ids).subspan(begin, count);
    const auto name = open_images_group_name(begin / kOpenImagesGroupImages);
    const auto controls = group_control(count);
    if (controls > control_limit - control_bytes || pressure)
      return GroupAdmission::Capacity;
    auto lease_resources = group_resources;
    lease_resources.bytes = controls;
    CompileAllowance control;
    if (execution) {
      auto value = execution->execution().try_reserve(lease_resources);
      if (!value)
        return GroupAdmission::Capacity;
      control = std::move(*value);
    }
    auto lease = ArtifactLease::try_acquire_charged(
        cache.locks / ("open-images-" + name + ".images.lock"), cancellation, std::move(control));
    if (!lease) {
      locked_groups.push({begin, 1, Clock::now() + std::chrono::milliseconds{100}});
      return GroupAdmission::Locked;
    }
    auto group = std::make_unique<Group>();
    group->begin = begin;
    group->count = count;
    group->name = name;
    group->lease = std::move(lease);
    group->control_bytes = controls;
    group->completion = image_root / ".groups" / (name + ".complete.json");
    group->identity = "open-images-v7:" + name + ":" + std::string(kBenchmarkCatalogRevision);
    group->images.resize(count, ImageState::Pending);
    if (execution)
      group->publication = execution->source_publication(
          image_root, group->lease,
          decode_probe ? std::optional(decode_probe->image_id) : std::nullopt, true);
    if (decode_probe && std::ranges::binary_search(group_ids, decode_probe->image_id)) {
      remove_cache_path(group->completion);
      remove_cache_path(cached_image_path(image_root, decode_probe->image_id));
    }
    control_bytes += controls;
    groups.emplace(begin, std::move(group));
    scanning_groups.push_back(begin);
    return GroupAdmission::Ready;
  }

  /// Retries eligible locks and checks the smaller final group when full groups cannot fit.
  void admit_groups(bool pressure) {
    while (!waiting_groups.empty() ||
           (!locked_groups.empty() && locked_groups.top().deadline <= Clock::now())) {
      std::size_t begin;
      if (!locked_groups.empty() && locked_groups.top().deadline <= Clock::now()) {
        begin = locked_groups.top().position;
        locked_groups.pop();
      } else {
        begin = waiting_groups.front();
        waiting_groups.pop_front();
      }
      const auto result = admit_group(begin, pressure);
      if (result != GroupAdmission::Capacity)
        continue;
      // Full groups have equal demand. The final short group is the sole possible
      // smaller candidate; try it directly without scanning all pending groups.
      if (!waiting_groups.empty() && ids.size() - waiting_groups.back() < kOpenImagesGroupImages) {
        const auto tail = waiting_groups.back();
        waiting_groups.pop_back();
        const auto tail_result = admit_group(tail, pressure);
        if (tail_result == GroupAdmission::Capacity)
          waiting_groups.push_back(tail);
      }
      waiting_groups.push_front(begin);
      break;
    }
  }

  /// Alternates fresh requests and due retries after reserving both input and publication capacity.
  void admit_http(bool pressure) {
    while (!pressure && active.size() < active_limit &&
           cache_writer.outstanding() + active.size() < concurrency) {
      const bool due = !retries.empty() && retries.top().deadline <= Clock::now();
      if (fresh.empty() && !due)
        break;
      const auto position =
          due && (retry_turn || fresh.empty()) ? retries.top().position : fresh.front().position;
      auto& pending_group = *groups.at(position / kOpenImagesGroupImages * kOpenImagesGroupImages);
      auto buffer = inputs.acquire(pending_group.lease->allowance());
      if (!buffer)
        break;
      // The cold slot lends its resolver descriptor to the payload after Curl.
      // Admit the remaining parent custody before removing work from the queue.
      CompileAllowance publication{};
      if (execution) {
        auto grant = execution->execution().try_reserve(
            CompileResources::handles(BenchmarkEncodedImage::publication_descriptors - 1),
            buffer->allowance);
        if (!grant)
          break;
        publication = std::move(*grant);
      }
      Pending task;
      if (due && (retry_turn || fresh.empty())) {
        task = retries.top();
        retries.pop();
        retry_turn = false;
      } else {
        task = fresh.front();
        fresh.pop_front();
        retry_turn = true;
      }
      OpenImagesInput work{ids[task.position], task.position, task.attempt, std::move(buffer)};
      work.publication = std::move(publication);
      auto transfer = std::make_unique<OpenImagesTransfer>(
          std::move(work), cancellation,
          image_url ? image_url(ids[task.position])
                    : open_images_train_image_url(ids[task.position]));
      auto input = transfer->input.buffer->allowance;
      active.add(std::move(transfer), false, std::move(input));
    }
  }

  /// Attempts a group proof or queues up to 64 positions with eight outstanding warm reads,
  /// bypassing cache for repair.
  bool scan_chunk(bool pressure) {
    if (pressure || scanning_groups.empty())
      return false;
    const auto begin = scanning_groups.front();
    auto& group = *groups.at(begin);
    if (!group.proof_checked) {
      auto input = inputs.acquire(group.lease->allowance());
      if (!input)
        return false;
      group.proof_checked = true;
      auto cached = read_cached_image_group(image_root, group.completion, group.identity,
                                            std::span(ids).subspan(begin, group.count),
                                            ImageGroupPolicy::OpenImages, cancellation, trace);
      group.cache_hit = cached.has_value();
      if (cached) {
        const auto selected = cached->available();
        std::fill(group.images.begin(), group.images.end(), ImageState::Quarantined);
        std::size_t position = 0;
        for (std::size_t i = 0; i < selected.size(); ++i) {
          while (ids[begin + position] != selected[i])
            ++position;
          const auto& image = index.image(begin + position);
          group.images[position++] = ImageState::Available;
          publish(group, {image.source_image_id,
                          std::pair{cached->dimensions[i][0], cached->dimensions[i][1]}});
        }
        group.bytes = cached->image_bytes;
        group.quarantined = std::move(cached->quarantined);
        group.completed = group.count;
        queue_finished(group);
        inputs.recycle(std::move(input));
        scanning_groups.pop_front();
        report(group);
        return true;
      }
      all_cache_hits = false;
      inputs.recycle(std::move(input));
    }
    // Queue a bounded grain of independently admitted I/O requests. Complete
    // mapped-result backing is charged by the I/O worker before result enqueue.
    const auto begin_cursor = group.scan_cursor;
    while (group.scan_cursor < group.count && group.scan_cursor - begin_cursor < kScanGrain &&
           cache_writer.warm_outstanding() < 8) {
      const auto position = begin + group.scan_cursor;
      if (decode_probe && ids[position] == decode_probe->image_id) {
        // Admission already invalidated this exact repair input. Queue its required
        // download directly instead of racing another asynchronous missing-file scan.
        fresh.push_front({position});
        ++group.scan_cursor;
        continue;
      }
      auto input = inputs.acquire(group.lease->allowance(), true);
      if (!input)
        break;
      cache_writer.submit({ids[position], position, 1, std::move(input), true});
      ++group.scan_cursor;
    }
    if (group.scan_cursor == group.count)
      scanning_groups.pop_front();
    report(group);
    return group.scan_cursor != begin_cursor;
  }

public:
  /// Binds source owners, initializes group limits and starts three to eight cache I/O workers.
  OpenImagesAcquisition(const BenchmarkCacheLayout& cache_value,
                        const NormalizedAnnotationReadView& index_value,
                        std::vector<QuarantinedImage>* quarantined_value, Cancellation cancel,
                        ProgressReporter* reporter, int workers, std::size_t cache_workers,
                        const BenchmarkTraceSink& trace_value,
                        std::optional<ImageDecodeProbe> probe, BenchmarkCompilePipeline* pipeline,
                        const std::function<std::string(std::uint64_t)>& urls,
                        const std::function<void(std::uint64_t)>& warm_read,
                        const std::function<void(std::uint64_t)>& repair_input_value)
      : cache(cache_value),
        index(index_value),
        quarantined(quarantined_value),
        cancellation(cancel),
        progress(reporter),
        trace(trace_value),
        decode_probe(probe),
        execution(pipeline),
        image_url(urls),
        repair_input(repair_input_value),
        ids(image_ids(index)),
        image_root(prepare_root(cache)),
        cpus(cpu_count(workers, execution)),
        local_transport(execution ? nullptr : std::make_unique<BenchmarkCurl>(cpus)),
        transport(execution ? execution->curl() : *local_transport),
        concurrency(transport.limit(BenchmarkCurl::Class::OpenImages)),
        active_limit(concurrency),
        minimum_limit(std::max<std::size_t>(1, concurrency / 8)),
        repair_bytes(repair_workspace(probe)),
        control_limit(std::max(group_control(std::min(kOpenImagesGroupImages, ids.size())),
                               execution ? execution->execution().transient_target()
                                         : group_control(kOpenImagesGroupImages) * concurrency)),
        inputs(execution, repair_bytes, transport.admission_wakeup()),
        active(transport, BenchmarkCurl::Class::OpenImages, cancellation, group_resources),
        directory_allowance(execution
                                ? execution->execution().reserve(CompileResources::handles(1, true))
                                : CompileAllowance{}),
        directory(open_directory(image_root)),
        cache_writer(
            std::clamp<std::size_t>(cache_workers, 3, 8), image_root, cancellation,
            [this] { active.wake(); }, execution, directory.get(), warm_read) {
    for (std::size_t begin = 0; begin < ids.size(); begin += kOpenImagesGroupImages)
      waiting_groups.push_back(begin);
    available.reserve(ids.size());
    prepare_completions();
  }

  /// Closes recycling, detaches transport callbacks and retires cache work before borrowed state
  /// expires.
  ~OpenImagesAcquisition() {
    inputs.close();
    active.abandon_all([](OpenImagesTransfer&) noexcept {});
    cache_writer.retire();
  }

  /// Preserves one owner for active transfers and group leases.
  OpenImagesAcquisition(const OpenImagesAcquisition&) = delete;
  /// Prevents replacement of state borrowed by running workers.
  OpenImagesAcquisition& operator=(const OpenImagesAcquisition&) = delete;

  /// Interleaves network admission around bounded cache scans, retiring idle backing on pressure or
  /// waits and returning sorted usable IDs.
  AcquiredOpenImages run() {
    while (!waiting_groups.empty() || !locked_groups.empty() || !groups.empty()) {
      throw_if_benchmark_cancelled(cancellation);
      consume_cache_results();
      consume_transfer_results();
      settle_groups();
      const bool pressure = execution && execution->execution().resource_pressure();
      if (pressure)
        inputs.retire_idle();
      admit_groups(pressure);
      // Ready HTTP gets a turn both before and after one bounded local scan.
      admit_http(pressure);
      const bool scanned = scan_chunk(pressure);
      admit_http(pressure);
      cache_writer.resume_deferred();
      if (waiting_groups.empty() && locked_groups.empty() && groups.empty())
        break;
      if (scanned)
        continue;
      // Only an actual park or resource pressure retires useful idle backing.
      inputs.retire_idle();
      cache_writer.resume_deferred();
      auto deadline = Clock::now() + std::chrono::milliseconds{kBenchmarkTransferPollMilliseconds};
      if (!retries.empty() && retries.top().deadline > Clock::now())
        deadline = std::min(deadline, retries.top().deadline);
      if (!locked_groups.empty())
        deadline = std::min(deadline, locked_groups.top().deadline);
      active.wait_until(deadline);
    }
    std::ranges::sort(available);
    return {{"open-images",
             "train",
             image_root,
             "open-images-v7:train:" + std::string(kBenchmarkCatalogRevision),
             cached_image_selection_digest(available),
             available.size(),
             cached_bytes,
             all_cache_hits,
             {}},
            std::move(available)};
  }
};
}  // namespace

AcquiredOpenImages acquire_open_images(
    const BenchmarkCacheLayout& cache, const NormalizedAnnotationReadView& index,
    std::vector<QuarantinedImage>* quarantined,
    mmltk::common::concurrency::CancellationObservation cancellation, ProgressReporter* progress,
    int num_workers, std::size_t cache_workers, const BenchmarkTraceSink& trace,
    std::optional<ImageDecodeProbe> decode_probe, BenchmarkCompilePipeline* execution,
    const std::function<std::string(std::uint64_t)>& image_url,
    const std::function<void(std::uint64_t)>& warm_read,
    const std::function<void(std::uint64_t)>& repair_input) {
  std::unique_ptr<BenchmarkCompilePipeline> standalone;
  if (!execution) {
    standalone = std::make_unique<BenchmarkCompilePipeline>(
        std::max(1, num_workers), std::span<const int>{}, CompileExecutionLimits{}, cancellation);
    execution = standalone.get();
  }
  OpenImagesAcquisition acquisition(cache, index, quarantined, cancellation, progress, num_workers,
                                    cache_workers, trace, decode_probe, execution, image_url,
                                    warm_read, repair_input);
  return acquisition.run();
}
}  // namespace mmltk::backend::data::benchmark_internal

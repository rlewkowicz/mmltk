#include "pipewire_support.h"
#include "pipewire_stream.h"
#include "detail/arrival_rate_limit.h"
#include "common/io/scoped_fd.h"
#include "common/types/container_utils.h"
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <spa/param/buffers.h>
#include <spa/utils/result.h>
#include <spa/pod/builder.h>
#include <drm_fourcc.h>
#include <glib-unix.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cinttypes>
#include <cstdlib>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <format>
#include <mutex>
#include <utility>
#include <vector>
#include <spdlog/spdlog.h>
import mmltk.common.logging.mmltk_logging;

namespace mmltk::backend::media::capture::detail {
namespace {
/// Owns a duplicated plane descriptor independently of the PipeWire buffer handle.
using common::io::ScopedFd;

/// Maps a packed SPA video format to its import layout.
struct PackedFormat {
  /// Negotiated SPA video format identifier.
  spa_video_format spa;
  /// Equivalent DRM four-character code.
  std::uint32_t fourcc;
  /// Packed pixel width in bytes.
  std::uint8_t bytes;
  /// Whether blue precedes red in the byte layout.
  bool bgr;
};

/// Packed color formats eligible for desktop negotiation.
constexpr PackedFormat formats[] = {
  {SPA_VIDEO_FORMAT_BGRx, DRM_FORMAT_XRGB8888, 4, true},
  {SPA_VIDEO_FORMAT_BGRA, DRM_FORMAT_ARGB8888, 4, true},
  {SPA_VIDEO_FORMAT_RGBx, DRM_FORMAT_XBGR8888, 4, false},
  {SPA_VIDEO_FORMAT_RGBA, DRM_FORMAT_ABGR8888, 4, false},
  {SPA_VIDEO_FORMAT_BGR, DRM_FORMAT_RGB888, 3, true},
  {SPA_VIDEO_FORMAT_RGB, DRM_FORMAT_BGR888, 3, false},
};

/// Build a stream failure with the PipeWire component identified.
Status stream_error(std::string message) {
  return {StatusCode::kStreamError, "PipeWire: " + std::move(message)};
}

/// Limits registered buffers, concurrent frame borrows and buffers drained per callback to eight
/// each.
constexpr unsigned max_buffers = 8;

/// Shared reader accounting and format feedback synchronized with the stream owner.
struct ReaderState {
  /// Tracks a DMA layout still eligible for negotiation.
  struct Candidate {
    /// Four-character code and modifier offered as an importable pair.
    ScreenDmaFormat format;
    /// Latest format epoch with a confirmed transfer for this candidate.
    std::uint64_t completed_epoch{};
  };

  /// Seed the eligible layouts and borrow the owner context for wakeups.
  ReaderState(GMainContext* value, const std::vector<ScreenDmaFormat>& dma) : context(value) {
    offered.reserve(dma.size());
    for (auto format : dma)
      offered.push_back({format});
  }

  /// GLib context awakened by reader release and negotiation feedback.
  GMainContext* context;
  /// Protects acquisition, delivery state and changes to the format offers.
  std::mutex mutex;
  /// Wakes shutdown after the last active borrow returns.
  std::condition_variable settled;
  /// Total outstanding frame leases across this stream.
  std::size_t active{};
  /// First device retirement failure requiring the stream to close.
  Status unsafe{};
  /// First unresolved import failure retained across format fallback.
  Status import_error{};
  /// Remaining DMA layouts after consumer rejections.
  std::vector<Candidate> offered;
  /// Highest rejected format epoch, preventing obsolete confirmation.
  std::uint64_t rejected_through{};
  /// Latest confirmed usable epoch among surviving layouts and shared memory.
  std::uint64_t confirmed_epoch{};
  /// Latest shared-memory transfer known to have completed.
  std::uint64_t shm_completed_epoch{};
  /// Signals that releasing a reader reopened admission at the borrow limit.
  bool reopened{};
  /// Requests owner-side negotiation after the candidate set changed.
  bool offers_changed{};
  /// Blocks further rejection feedback once retirement has begun.
  bool closed{};

  /// Borrows a matching offer only while the caller holds the reader mutex.
  Candidate* candidate_locked(ScreenDmaFormat format) noexcept {
    return mmltk::common::find_by_member(offered, format, &Candidate::format);
  }

  /// Check under the reader lock whether a DMA frame’s layout has been removed.
  bool withdrawn_locked(const ScreenFrame& frame) noexcept {
    return frame.storage == ScreenStorage::DmaBuf && !candidate_locked(frame.format);
  }

  /// Withdraw an incompatible pair and wake the owner, returning false after closure. Order
  /// outcomes by the issuing configuration. Rejected pairs stay withdrawn. Only a completed usable
  /// input newer than every unsuccessful candidate resolves the chain.
  bool reject(std::uint64_t issued, ScreenDmaFormat format, Status failure) {
    std::lock_guard lock(mutex);
    if (closed)
      return false;
    const auto removed = std::erase_if(
        offered, [&](const Candidate& candidate) { return candidate.format == format; });
    if (removed) {
      offers_changed = true;
      confirmed_epoch = shm_completed_epoch;
      for (const auto& candidate : offered)
        confirmed_epoch = std::max(confirmed_epoch, candidate.completed_epoch);
    }
    rejected_through = std::max(rejected_through, issued);
    if (confirmed_epoch <= rejected_through && import_error.ok())
      import_error = std::move(failure);
    g_main_context_wakeup(context);
    return true;
  }

  /// Record a completed non-neutral replacement and clear refusal evidence only for an eligible
  /// epoch.
  void confirm(const ScreenFrame& input) {
    std::lock_guard lock(mutex);
    const auto issued = input.format_epoch;
    if (issued == confirmed_epoch || issued <= rejected_through || input.neutral)
      return;
    if (input.storage == ScreenStorage::DmaBuf) {
      auto* candidate = candidate_locked(input.format);
      if (!candidate)
        return;
      candidate->completed_epoch = std::max(candidate->completed_epoch, issued);
    } else {
      shm_completed_epoch = std::max(shm_completed_epoch, issued);
    }
    confirmed_epoch = std::max(confirmed_epoch, issued);
    import_error = {};
  }
};

/// Owns a plane’s descriptor and optional read-only host mapping.
struct Backing {
  /// Duplicate descriptor retained independently of the producer’s handle lifetime.
  ScopedFd fd;
  /// Plane mapping origin in bytes relative to the descriptor.
  std::uint32_t offset{};
  /// Advertised plane capacity in bytes.
  std::uint32_t size{};
  /// Page-aligned mapping base or the failed-mapping sentinel.
  void* mapping = MAP_FAILED;
  /// Mapped length in bytes including any leading alignment adjustment.
  std::size_t mapped{};
  /// Start of the accessible shared-memory plane after alignment correction.
  const std::uint8_t* bytes{};

  /// Unmap any host storage before the descriptor is released.
  ~Backing() {
    if (mapping != MAP_FAILED)
      munmap(mapping, mapped);
  }
};
}  // namespace

/// Retains a PipeWire buffer and its importable plane storage across consumer reads.
struct ScreenBuffer : std::enable_shared_from_this<ScreenBuffer> {
  /// Metadata and plane views for the latest publication of this buffer.
  ScreenFrame frame{};
  /// Per-plane descriptors and mappings owned through the last reader.
  std::array<Backing, 4> backing{};
  /// Shared bookkeeping used when leases settle on other threads.
  std::shared_ptr<ReaderState> readers;
  /// Borrowed PipeWire handle used by the owner to return the buffer.
  pw_buffer* handle{};
  /// Outstanding acquisitions of this specific buffer.
  unsigned borrows{};
  /// Number of backing planes admitted during registration.
  unsigned planes{};
  /// Indicates that the stream owner still owes PipeWire a buffer return.
  bool dequeued{};
  /// Forbids reuse after a consumer cannot prove transfer retirement.
  bool discarded{};
  /// Diagnostic marker distinguishing a transfer attempt from an unused read.
  std::atomic<bool> transfer_attempted{};
};
}  // namespace mmltk::backend::media::capture::detail

namespace mmltk::backend::media::capture {
ScreenFrameLease::ScreenFrameLease(std::shared_ptr<detail::ScreenBuffer> buffer)
    : buffer_(std::move(buffer)) {
}

ScreenFrameLease::ScreenFrameLease(ScreenFrameLease&&) noexcept = default;

ScreenFrameLease& ScreenFrameLease::operator=(ScreenFrameLease&& other) noexcept {
  ScreenFrameLease old(std::move(*this));
  buffer_ = std::move(other.buffer_);
  return *this;
}

ScreenFrameLease::~ScreenFrameLease() {
  if (!buffer_)
    return;
  auto& state = *buffer_->readers;
  std::lock_guard lock(state.mutex);
  --buffer_->borrows;
  if (state.active == detail::max_buffers)
    state.reopened = true;
  --state.active;
  g_main_context_wakeup(state.context);
  if (state.active == 0)
    state.settled.notify_one();
}

std::shared_ptr<const void> ScreenFrameLease::quarantine(Status failure) && {
  if (!buffer_)
    return {};
  auto backing = buffer_;
  {
    std::lock_guard lock(backing->readers->mutex);
    backing->discarded = true;
    if (backing->readers->unsafe.ok())
      backing->readers->unsafe = std::move(failure);
  }
  *this = {};
  return backing;
}

void ScreenFrameLease::observe_transfer_attempt() const noexcept {
  if (buffer_)
    buffer_->transfer_attempted.store(true, std::memory_order_relaxed);
}

void ScreenFrameLease::confirm_transfer() const noexcept {
  if (buffer_)
    buffer_->readers->confirm(buffer_->frame);
}

std::string ScreenFrameLease::dma_refusal() const {
  if (!buffer_)
    return {};
  std::lock_guard lock(buffer_->readers->mutex);
  return buffer_->readers->import_error.message;
}

bool ScreenFrameLease::reject_dma(Status failure) const {
  return buffer_ && buffer_->frame.storage == ScreenStorage::DmaBuf &&
         failure.code == StatusCode::kUnsupported &&
         buffer_->readers->reject(buffer_->frame.format_epoch, buffer_->frame.format,
                                  std::move(failure));
}

const ScreenFrame& ScreenFrameLease::frame() const noexcept {
  return buffer_->frame;
}

std::weak_ptr<const void> ScreenFrameLease::storage_identity() const noexcept {
  return buffer_;
}
}  // namespace mmltk::backend::media::capture

namespace mmltk::backend::media::capture::detail {
/// Runs monitor negotiation, delivery and retirement on the screen session’s GLib context.
struct PipeWireStream::Impl {
  /// Borrowed main context servicing the PipeWire loop.
  GMainContext* main;
  /// Shared synchronization and layout eligibility state for consumer leases.
  std::shared_ptr<ReaderState> readers;
  /// Receives the stream’s first terminal failure.
  std::function<void(Status)> failed;
  /// Signals the consumer when image or acquisition state changes.
  std::function<void()> changed;
  /// Reports usable images before optional delivery filtering.
  SourceArrivalListener arrival;
  /// Source sequence incremented for each observed candidate image.
  std::uint64_t arrival_ordinal{};
  /// Normalized frame ceiling currently applied by the owner.
  SourceRate rate_cap;
  /// Filters images if the producer cannot honor the requested ceiling.
  ArrivalRateLimit rate_limit;
  /// Most recent consumer rate request awaiting service.
  SourceRate requested_rate;
  /// Source and negotiated frame rates exposed to the consumer.
  SourceCadence cadence{};
  /// Source rate observed while probing the authorized monitor’s formats.
  SourceRate inspected_rate{};
  /// Revision distinguishing successive format negotiations and their transfer feedback.
  std::uint64_t format_epoch{};
  /// Prevents repeated failure delivery and marks stream retirement.
  bool stopping{};
  /// PipeWire node proxy bound to the authorized monitor.
  pw_node* monitor{};
  /// Link proxy for the authorized monitor and this capture stream.
  pw_link* connection{};
  /// Registry identifier used to recognize removal of the monitored link.
  std::uint32_t connection_id = PW_ID_ANY;
  /// Keeps the link state listener installed while the link is bound.
  spa_hook connection_hook{};
  /// Tracks the monitor’s parameter and format notifications.
  spa_hook monitor_hook{};
  /// Indicates whether the monitor allows enumeration of raw format offers.
  bool readable_formats{};
  /// Records a monitor response satisfying one of the outstanding layout queries.
  bool compatible{};
  /// Core synchronization sequence delimiting the current format inspection.
  int format_sync = -1;

  /// Correlates an enumeration reply with its expected memory layout.
  struct FormatQuery {
    /// PipeWire sequence number assigned to the format request.
    int sequence;
    /// Requires a reply carrying a format modifier when set.
    bool dma;
  };

  /// Active inspections awaiting matching monitor replies.
  std::vector<FormatQuery> format_queries;
  /// PipeWire event loop dispatched from the GLib owner thread.
  pw_loop* loop{};
  /// PipeWire context created for the portal-provided connection.
  pw_context* context{};
  /// Connected PipeWire core for the authorized remote.
  pw_core* core{};
  /// Remote registry used to identify and monitor the permitted source.
  pw_registry* registry{};
  /// Input stream receiving packed desktop images.
  pw_stream* stream{};
  /// Listener for remote errors and synchronization completions.
  spa_hook core_hook{};
  /// Listener for appearance and removal of graph objects.
  spa_hook registry_hook{};
  /// Listener for stream state, negotiated parameters and buffer delivery.
  spa_hook stream_hook{};
  /// GLib source monitoring the PipeWire loop descriptor.
  GSource* watch{};
  /// Optional portal serial used to distinguish monitor instances.
  std::optional<std::uint64_t> serial;
  /// Authorized PipeWire node identifier.
  std::uint32_t node{};
  /// Initial registry synchronization used to detect a missing target.
  int registry_sync = -1;
  /// Records whether the permitted monitor has appeared in the registry.
  bool target_seen{};
  /// Current negotiated SPA image size, rate, color and modifier.
  spa_video_info_raw raw{};
  /// Matching packed layout or null while the current format is unavailable.
  const PackedFormat* packed{};
  /// Whether the negotiated layout uses DMA-BUF storage.
  bool dma{};
  /// Forbid fallback to shared-memory frames for a direct route.
  bool require_dma{};
  /// Marks the first non-neutral DMA mode as fixed for this stream.
  bool bound_dma{};
  /// Invalidates outstanding format-dependent reads when the layout is withdrawn.
  std::stop_source epoch;
  /// Submit the negotiated monitor and plane layout to the DMA admission owner.
  std::function<void(std::string)> bind_dma;
  /// External stop token for invalidation of the admitted capture route.
  std::stop_token withdrawn;
  /// Live exporter and graphics evidence attached to eligible frames.
  std::optional<frameworks::gpu::CaptureDmaProof> proof;
  /// Reference layout against which later direct frames are checked.
  ScreenFrame bound_frame{};
  /// Optional switch for collecting detailed stream measurements.
  std::function<bool()> observing;
  /// Receives observations of candidate images displaced before transfer.
  SourceReplacementListener observe_replacement;
  /// Most recently delivered source rectangle and transform, cleared on close.
  std::optional<ScreenGeometry> geometry;
  /// Last published DRM layout used to detect a geometry generation change.
  ScreenDmaFormat delivered_format{};
  /// Last published backing type used to detect a storage transition.
  ScreenStorage delivered_storage{};
  /// Process-wide identity shared by this stream’s publications.
  const std::uint64_t session = allocate_capture_session_id();
  /// Advances on a delivered layout, storage, crop or orientation change.
  std::uint64_t generation{};
  /// Monotonic publication number used by readers to skip older images.
  std::uint64_t sequence{};
  /// Registered backing owners awaiting removal by the producer.
  std::vector<std::shared_ptr<ScreenBuffer>> buffers;
  /// Retained image available for fresh reads even when the desktop is stationary.
  std::shared_ptr<ScreenBuffer> latest;

  /// Capture options and callbacks while borrowing the session’s GLib context.
  Impl(GMainContext* main_context, const ScreenCaptureOptions& options,
       std::function<void(Status)> failure)
      : main(main_context),
        readers(std::make_shared<ReaderState>(main, options.dma_formats)),
        failed(std::move(failure)),
        changed(options.changed),
        arrival(options.arrival),
        rate_cap(options.rate_cap.normalized_cap()),
        requested_rate(rate_cap),
        require_dma(options.require_dma),
        bind_dma(options.bind_dma),
        withdrawn(options.withdrawn),
        proof(options.proof),
        observing(options.observing),
        observe_replacement(options.observe_replacement) {}

  /// Revoke the current epoch and report one failure, prioritizing unsafe retirement or unresolved
  /// import errors.
  void fail(Status status) {
    epoch.request_stop();
    if (stopping)
      return;
    stopping = true;
    {
      std::lock_guard lock(readers->mutex);
      if (!readers->unsafe.ok())
        status = readers->unsafe;
      else if (!readers->import_error.ok())
        status = readers->import_error;
    }
    failed(std::move(status));
  }

  /// Emit a gated skip diagnostic and return false to reject the candidate.
  bool skipped(const char* reason) const {
    common::logging::observe("capture", spdlog::level::trace, [&](auto& log) {
      log.trace(
          R"({{"event":"live.screen.buffer_skipped","session":{},"format_epoch":{},"reason":"{}"}})",
          session, format_epoch, reason);
    });
    return false;
  }

  /// Withdraw a negotiable DMA layout or fail when the stream cannot change layouts.
  void unsupported_layout(const char* reason) {
    skipped(reason);
    if (bound_dma)
      return fail(stream_error(reason));
    if (dma && packed)
      readers->reject(format_epoch, {packed->fourcc, raw.modifier},
                      {StatusCode::kUnsupported, reason});
    else
      fail(stream_error(reason));
  }

  /// Translate negative PipeWire return values into stream failures.
  void check(int result, const char* operation) {
    if (result < 0)
      fail(stream_error(std::string(operation) + ": " + spa_strerror(result)));
  }

  /// Run a PipeWire callback and convert standard exceptions to owner failures.
  template <class F>
  static void callback(void* data, F action) noexcept {
    auto& self = *static_cast<Impl*>(data);
    try {
      action(self);
    } catch (const std::exception& e) {
      self.fail(stream_error(e.what()));
    }
  }
  /// Distinguishes initial negotiation, parameter changes and monitor capability checks.
  enum class Offer {
    /// Create the stream connection using current format options.
    Connect,
    /// Refresh an existing stream’s accepted layouts and rate cap.
    Update,
    /// Probe available source formats independently of the consumer rate ceiling.
    Inspect
  };

  /// Build eligible format parameters and dispatch the requested negotiation or inspection.
  int enumerate(Offer purpose) {
    std::vector<ScreenDmaFormat> offered;
    {
      std::lock_guard lock(readers->mutex);
      offered.reserve(readers->offered.size());
      for (const auto& candidate : readers->offered)
        offered.push_back(candidate.format);
    }
    const bool capped = purpose != Offer::Inspect && rate_cap.numerator;
    std::vector<std::uint64_t> words((512 + offered.size() * 2) * (capped ? 2 : 1));
    spa_pod_builder b = SPA_POD_BUILDER_INIT(
        words.data(), static_cast<std::uint32_t>(words.size() * sizeof(words.front())));
    std::array<const spa_pod*, std::size(formats) * 4> params{};
    std::uint32_t count{};
    const spa_rectangle preferred{1920, 1080}, small{1, 1}, large{32768, 32768};
    const spa_fraction rate{rate_cap.numerator, rate_cap.denominator}, low{0, 1};
    // Prefer GPU memory even when the producer cannot honor a requested
    // cap. The arrival limiter still enforces that cap on the received frames.
    for (bool modifiers : {true, false}) {
      for (unsigned pass = 0; pass < (capped ? 2U : 1U); ++pass) {
        if (require_dma && !modifiers)
          continue;
        for (const auto& format : formats) {
          auto matching = [&](const ScreenDmaFormat& f) {
            return f.fourcc == format.fourcc;
          };
          const auto first = std::ranges::find_if(offered, matching);
          if (modifiers && first == offered.end())
            continue;
          spa_pod_frame object{};
          spa_pod_builder_push_object(&b, &object, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
          spa_pod_builder_add(
              &b, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype,
              SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), SPA_FORMAT_VIDEO_format, SPA_POD_Id(format.spa),
              SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&preferred, &small, &large), 0);
          if (capped && pass == 0) {
            spa_pod_builder_add(&b, SPA_FORMAT_VIDEO_framerate,
                                SPA_POD_CHOICE_RANGE_Fraction(&rate, &low, &rate),
                                SPA_FORMAT_VIDEO_maxFramerate,
                                SPA_POD_CHOICE_RANGE_Fraction(&rate, &low, &rate), 0);
          }
          if (modifiers) {
            spa_pod_frame choice{};
            spa_pod_builder_prop(&b, SPA_FORMAT_VIDEO_modifier,
                                 SPA_POD_PROP_FLAG_MANDATORY | SPA_POD_PROP_FLAG_DONT_FIXATE);
            spa_pod_builder_push_choice(&b, &choice, SPA_CHOICE_Enum, 0);
            spa_pod_builder_long(&b, static_cast<std::int64_t>(first->modifier));
            for (const auto& pair : offered)
              if (matching(pair))
                spa_pod_builder_long(&b, static_cast<std::int64_t>(pair.modifier));
            spa_pod_builder_pop(&b, &choice);
          }
          params[count] = static_cast<const spa_pod*>(spa_pod_builder_pop(&b, &object));
          if (!params[count++])
            return -ENOSPC;
        }
      }
    }
    if (require_dma && !count)
      return -ENOTSUP;
    if (purpose == Offer::Inspect) {
      if (!monitor || !readable_formats)
        return 0;
      format_queries.clear();
      compatible = false;
      inspected_rate = {};
      for (std::size_t i = 0; i < count; ++i) {
        const int seq =
            pw_node_enum_params(monitor, 0, SPA_PARAM_EnumFormat, 0, UINT32_MAX, params[i]);
        if (seq < 0)
          return seq;
        format_queries.push_back(
            {seq, spa_pod_find_prop(params[i], nullptr, SPA_FORMAT_VIDEO_modifier) != nullptr});
      }
      // A sync reply follows all enumeration results on this authorized connection.
      // Absence of matching declarations proves exhaustion independently of pixels.
      format_sync = pw_core_sync(core, PW_ID_CORE, 0);
      return format_sync < 0 ? format_sync : 0;
    }
    if (purpose == Offer::Update) {
      int result = pw_stream_update_params(stream, params.data(), count);
      return result < 0 ? result : enumerate(Offer::Inspect);
    }
    return pw_stream_connect(
        stream, PW_DIRECTION_INPUT, serial ? PW_ID_ANY : node,
        static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_DONT_RECONNECT),
        params.data(), count);
  }

  /// Replace the format epoch and validate the negotiated layout before requesting compatible
  /// buffers.
  void configure(const spa_pod* param) {
    if (bound_dma)
      return fail(stream_error("admitted DMA format withdrawn or replaced"));
    epoch.request_stop();
    epoch = std::stop_source{};
    {
      std::lock_guard lock(readers->mutex);
      ++format_epoch;
      cadence.negotiated = {};
      latest.reset();
    }
    packed = nullptr;
    if (!param) {
      common::logging::observe("capture", spdlog::level::debug, [&](auto& log) {
        log.debug(R"({{"event":"live.screen.format_cleared","session":{},"format_epoch":{}}})",
                  session, format_epoch);
      });
      if (changed)
        changed();
      return;
    }
    raw = {};
    if (spa_format_video_raw_parse(param, &raw) < 0 || raw.size.width == 0 ||
        raw.size.height == 0 || raw.size.width > 32768 || raw.size.height > 32768)
      return fail(stream_error("invalid packed-video format or dimensions"));
    const auto* found = std::ranges::find(formats, raw.format, &PackedFormat::spa);
    if (found == std::end(formats) || raw.color_range == SPA_VIDEO_COLOR_RANGE_16_235 ||
        (raw.color_primaries != SPA_VIDEO_COLOR_PRIMARIES_UNKNOWN &&
         raw.color_primaries != SPA_VIDEO_COLOR_PRIMARIES_BT709) ||
        (raw.transfer_function != SPA_VIDEO_TRANSFER_UNKNOWN &&
         raw.transfer_function != SPA_VIDEO_TRANSFER_SRGB &&
         raw.transfer_function != SPA_VIDEO_TRANSFER_BT709 &&
         raw.transfer_function != SPA_VIDEO_TRANSFER_GAMMA22))
      return fail(stream_error("unsupported negotiated SDR pixel format"));
    if (raw.flags & SPA_VIDEO_FLAG_MODIFIER_FIXATION_REQUIRED) {
      // The producer owns modifier selection. This format still contains a
      // choice, so raw.modifier is not a negotiated value. Re-offering here
      // restarts that selection and can starve the producer's allocation.
      common::logging::observe("capture", spdlog::level::debug, [&](auto& log) {
        log.debug(R"({{"event":"live.screen.format_selecting","session":{},"format_epoch":{}}})",
                  session, format_epoch);
      });
      if (changed)
        changed();
      return;
    }
    packed = found;
    dma = spa_pod_find_prop(param, nullptr, SPA_FORMAT_VIDEO_modifier) != nullptr;
    if (require_dma && !dma)
      return fail(stream_error("strict desktop DMA lost its modifier or memory type"));
    if (dma) {
      std::lock_guard lock(readers->mutex);
      if (!readers->candidate_locked({packed->fourcc, raw.modifier}))
        packed = nullptr;
    }
    if (!packed) {
      common::logging::observe("capture", spdlog::level::debug, [&](auto& log) {
        log.debug(
            R"({{"event":"live.screen.format_unoffered","session":{},"format_epoch":{},"fourcc":{},"modifier":{},"flags":{}}})",
            session, format_epoch, found->fourcc, raw.modifier, static_cast<unsigned>(raw.flags));
      });
      check(enumerate(Offer::Update), "renegotiate unsupported modifier");
      return;
    }
    {
      std::lock_guard lock(readers->mutex);
      cadence.negotiated = SourceRate::from(raw.framerate.num, raw.framerate.denom);
      rate_limit.configure(rate_cap, cadence.negotiated);
    }
    common::logging::observe("capture", spdlog::level::debug, [&](auto& log) {
      log.debug(
          R"({{"event":"live.screen.format","session":{},"format_epoch":{},"width":{},"height":{},"rate":[{},{}],"fourcc":{},"dma":{},"modifier":{}}})",
          session, format_epoch, raw.size.width, raw.size.height, raw.framerate.num,
          raw.framerate.denom, packed->fourcc, dma, raw.modifier);
    });
    alignas(8) std::array<std::uint8_t, 1024> bytes{};
    spa_pod_builder b = SPA_POD_BUILDER_INIT(bytes.data(), bytes.size());
    const spa_pod* params[4]{};
    params[0] = static_cast<const spa_pod*>(spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_buffers,
        SPA_POD_CHOICE_RANGE_Int(4, 3, max_buffers), SPA_PARAM_BUFFERS_dataType,
        SPA_POD_CHOICE_FLAGS_Int(1 << (dma ? SPA_DATA_DmaBuf : SPA_DATA_MemFd))));
    params[1] = detail::metadata_parameter(b, SPA_META_Header, sizeof(spa_meta_header));
    params[2] =
        detail::metadata_parameter(b, SPA_META_VideoTransform, sizeof(spa_meta_videotransform));
    params[3] = detail::metadata_parameter(b, SPA_META_VideoCrop, sizeof(spa_meta_region));
    check(pw_stream_update_params(stream, params, 4), "negotiate buffer layout");
    if (changed)
      changed();
  }

  /// Register producer planes, duplicate descriptors and map shared storage after bounds checks.
  void add(pw_buffer* handle) {
    if (buffers.size() >= max_buffers)
      return fail(stream_error("excess negotiated buffers"));
    auto buffer = std::make_shared<ScreenBuffer>();
    buffer->handle = handle;
    buffer->readers = readers;
    const spa_buffer& spa = *handle->buffer;
    common::logging::observe("capture", spdlog::level::debug, [&](auto& log) {
      log.debug(
          R"({{"event":"live.screen.buffer_added","session":{},"format_epoch":{},"planes":{},"buffers":{}}})",
          session, format_epoch, spa.n_datas, buffers.size());
    });
    buffer->planes = spa.n_datas;
    if (spa.n_datas > buffer->backing.size())
      return unsupported_layout("unsupported PipeWire plane or synchronization layout");
    for (unsigned i = 0; i < spa.n_datas; ++i) {
      const auto& data = spa.datas[i];
      auto& backing = buffer->backing[i];
      if (require_dma && data.type != SPA_DATA_DmaBuf)
        return fail(stream_error("desktop DMA producer changed memory type"));
      if (data.fd < 0 || data.fd > std::numeric_limits<int>::max() ||
          (data.type != SPA_DATA_DmaBuf && data.type != SPA_DATA_MemFd))
        return fail(stream_error("invalid negotiated plane descriptor"));
      backing.fd.reset(fcntl(static_cast<int>(data.fd), F_DUPFD_CLOEXEC, 0));
      if (backing.fd.get() < 0)
        return fail(stream_error("duplicate buffer FD: " + std::string(std::strerror(errno))));
      backing.offset = data.mapoffset;
      backing.size = data.maxsize;
      if (data.type == SPA_DATA_MemFd) {
        if (spa.n_datas != 1)
          return fail(stream_error("invalid packed SHM layout"));
        if (!data.maxsize)
          continue;
        struct stat info{};
        if (fstat(backing.fd.get(), &info) < 0 || info.st_size < 0 ||
            static_cast<std::uint64_t>(data.mapoffset) + data.maxsize >
                static_cast<std::uint64_t>(info.st_size))
          return fail(stream_error("SHM plane exceeds backing file"));
        const auto page = static_cast<std::uint32_t>(sysconf(_SC_PAGESIZE));
        const auto delta = data.mapoffset % page;
        backing.mapped = static_cast<std::size_t>(delta) + data.maxsize;
        backing.mapping = mmap(nullptr, backing.mapped, PROT_READ, MAP_SHARED, backing.fd.get(),
                               data.mapoffset - delta);
        if (backing.mapping == MAP_FAILED)
          return fail(stream_error("map SHM: " + std::string(std::strerror(errno))));
        backing.bytes = static_cast<const std::uint8_t*>(backing.mapping) + delta;
      }
    }
    buffers.push_back(buffer);
    handle->user_data = buffer.get();
  }

  /// Retire a removed producer buffer from the registered set and pending delivery.
  void remove(pw_buffer* handle) {
    auto* buffer = static_cast<ScreenBuffer*>(std::exchange(handle->user_data, nullptr));
    if (!buffer)
      return;
    std::lock_guard lock(readers->mutex);
    if (latest.get() == buffer)
      latest.reset();
    std::erase_if(buffers, [buffer](const auto& item) { return item.get() == buffer; });
  }

  /// Validate metadata, crop, transform and plane bounds before exposing borrowed image views.
  bool describe(ScreenBuffer& record, ScreenFrame& frame) {
    const auto& spa = *record.handle->buffer;
    if (spa.n_datas != record.planes) {
      unsupported_layout("PipeWire plane count changed without buffer replacement");
      return false;
    }
    const auto* header = static_cast<const spa_meta_header*>(
        spa_buffer_find_meta_data(&spa, SPA_META_Header, sizeof(spa_meta_header)));
    if (header && (header->flags & SPA_META_HEADER_FLAG_CORRUPTED))
      return skipped("corrupted header");
    frame.neutral = header && (header->flags & SPA_META_HEADER_FLAG_GAP);
    if (header && header->pts > 0)
      frame.produced_ns = frame.capture_ns = static_cast<std::uint64_t>(header->pts);
    auto& g = frame.geometry;
    g.buffer_width = raw.size.width;
    g.buffer_height = raw.size.height;
    g.visible = {0, 0, g.buffer_width, g.buffer_height};
    const auto* crop = static_cast<const spa_meta_region*>(
        spa_buffer_find_meta_data(&spa, SPA_META_VideoCrop, sizeof(spa_meta_region)));
    if (crop && spa_meta_region_is_valid(crop)) {
      const auto& r = crop->region;
      if (r.position.x < 0 || r.position.y < 0 ||
          static_cast<std::uint64_t>(r.position.x) + r.size.width > g.buffer_width ||
          static_cast<std::uint64_t>(r.position.y) + r.size.height > g.buffer_height) {
        fail(stream_error("visible region exceeds source"));
        return false;
      }
      g.visible = {static_cast<unsigned>(r.position.x), static_cast<unsigned>(r.position.y),
                   r.size.width, r.size.height};
    }
    const auto* transform = static_cast<const spa_meta_videotransform*>(
        spa_buffer_find_meta_data(&spa, SPA_META_VideoTransform, sizeof(spa_meta_videotransform)));
    g.transform = transform ? transform->transform : 0;
    if (g.transform > 7) {
      fail(stream_error("invalid orientation"));
      return false;
    }
    frame.storage = dma ? ScreenStorage::DmaBuf : ScreenStorage::SharedMemory;
    frame.format = {packed->fourcc, dma ? raw.modifier : DRM_FORMAT_MOD_INVALID};
    frame.spa_format = static_cast<std::uint32_t>(raw.format);
    frame.color = {
      static_cast<unsigned>(raw.color_range), static_cast<unsigned>(raw.color_primaries),
      static_cast<unsigned>(raw.transfer_function), static_cast<unsigned>(raw.color_matrix)};
    frame.rate = {raw.framerate.num, raw.framerate.denom};
    frame.bytes_per_pixel = packed->bytes;
    frame.bgr = packed->bgr;
    for (unsigned i = 0; i < spa.n_datas; ++i) {
      const auto* chunk = spa.datas[i].chunk;
      if (!chunk || (chunk->flags & SPA_CHUNK_FLAG_CORRUPTED))
        return skipped("missing or corrupted chunk");
      frame.neutral |= (chunk->flags & SPA_CHUNK_FLAG_EMPTY) != 0;
    }
    if (frame.neutral)
      return true;
    if (!spa.n_datas) {
      fail(stream_error("non-neutral screen frame has no pixel planes"));
      return false;
    }
    frame.plane_count = spa.n_datas;
    for (unsigned i = 0; i < spa.n_datas; ++i) {
      const auto& data = spa.datas[i];
      const auto& backing = record.backing[i];
      const auto& c = *data.chunk;
      if (!dma && !c.size)
        return skipped("empty shared-memory payload");
      if (dma != (data.type == SPA_DATA_DmaBuf) || (!dma && (!backing.bytes || !backing.size))) {
        unsupported_layout("PipeWire plane no longer matches negotiated memory");
        return false;
      }
      const auto start = dma ? c.offset : c.offset % backing.size;
      const std::uint64_t offset = std::uint64_t(backing.offset) + start;
      if (offset > INT32_MAX || !c.stride || (dma && c.stride < 0)) {
        unsupported_layout("unsupported PipeWire plane offset, type or stride");
        return false;
      }
      auto& plane = frame.planes[i];
      plane = {backing.fd.get(), static_cast<unsigned>(offset), c.stride, nullptr};
      if (!dma) {
        const auto stride =
            static_cast<std::uint64_t>(std::abs(static_cast<std::int64_t>(c.stride)));
        const auto row = static_cast<std::uint64_t>(g.buffer_width) * packed->bytes;
        const auto last = (g.buffer_height - 1) * stride;
        if (stride < row || last + row > c.size ||
            static_cast<std::uint64_t>(start) + c.size > backing.size) {
          fail(stream_error("packed SHM rows exceed valid chunk"));
          return false;
        }
        plane.first_row = backing.bytes + start + (c.stride < 0 ? last : 0);
      }
    }
    return true;
  }

  /// Drain producer buffers, retain the newest eligible image and return displaced buffers.
  void process() {
    if (stopping)
      return;

    /// Returns a dequeued buffer on early exit unless publication takes ownership.
    struct ReturnBuffer {
      /// Stream that must receive the deferred return.
      pw_stream* stream;
      /// Pending buffer handle cleared when responsibility transfers to the retained image.
      pw_buffer* held{};

      /// Requeue any buffer still held at scope exit.
      ~ReturnBuffer() {
        if (held)
          static_cast<void>(pw_stream_queue_buffer(stream, held));
      }
    } previous{stream};

    ScreenBuffer* buffer{};
    ScreenFrame frame{};
    const bool tracing = common::logging::enabled(spdlog::level::trace);
    unsigned superseded{};
    std::uint64_t ingress_ns{};
    for (unsigned drained = 0; !stopping && drained < max_buffers; ++drained) {
      auto* handle = pw_stream_dequeue_buffer(stream);
      if (!handle)
        break;
      ReturnBuffer current{stream, handle};
      if (require_dma && proof && !proof->current())
        return fail(stream_error("desktop DMA admission withdrawn"));
      const auto entered = observing && observing()
                               ? std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count()
                               : 0;
      auto* candidate = static_cast<ScreenBuffer*>(handle->user_data);
      ScreenFrame description{};
      if (!candidate || !packed || !describe(*candidate, description)) {
        if (!candidate || !packed)
          skipped(!candidate ? "unregistered buffer" : "format unavailable");
        check(pw_stream_queue_buffer(stream, std::exchange(current.held, nullptr)),
              "return skipped buffer");
        continue;
      }
      if (require_dma && !bound_dma && !description.neutral) {
        if (bind_dma) {
          auto mode = std::format(
              "{}/{}/{}x{}:{}:{}:{}/{}:{}:{}:{}:{}:{}:{}", node, serial.value_or(0), raw.size.width,
              raw.size.height, packed->fourcc, raw.modifier, raw.framerate.num, raw.framerate.denom,
              static_cast<unsigned>(raw.color_range), static_cast<unsigned>(raw.color_primaries),
              static_cast<unsigned>(raw.transfer_function), static_cast<unsigned>(raw.color_matrix),
              description.geometry.transform, description.plane_count);
          const auto& visible = description.geometry.visible;
          mode += std::format("/{}:{}:{}:{}", visible.x, visible.y, visible.width, visible.height);
          for (unsigned p = 0; p < description.plane_count; ++p)
            mode +=
                std::format("/{}:{}", description.planes[p].offset, description.planes[p].stride);
          bind_dma(std::move(mode));
        }
        bound_frame = description;
        bound_dma = true;
      }
      if (bound_dma && !description.neutral) {
        bool valid = description.plane_count == bound_frame.plane_count &&
                     description.geometry.transform == bound_frame.geometry.transform &&
                     description.geometry.visible == bound_frame.geometry.visible &&
                     (!proof || proof->current());
        for (unsigned p = 0; valid && p < description.plane_count; ++p)
          valid = description.planes[p].offset == bound_frame.planes[p].offset &&
                  description.planes[p].stride == bound_frame.planes[p].stride;
        if (!valid) {
          return fail(
              stream_error("desktop DMA session, graphics admission or plane layout changed"));
        }
      }
      const auto observed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count();
      description.arrival = {session, ++arrival_ordinal, static_cast<std::uint64_t>(observed),
                             static_cast<std::uint64_t>(entered)};
      if (arrival)
        arrival(description.arrival);
      if (buffer) {
        if (frame.arrival.ingress_ns && observe_replacement)
          observe_replacement(frame.arrival, frame.produced_ns, frame.sequence,
                              description.arrival);
        check(pw_stream_queue_buffer(stream, std::exchange(previous.held, nullptr)),
              "return superseded buffer");
        if (tracing)
          ++superseded;
      }
      previous.held = std::exchange(current.held, nullptr);
      buffer = candidate;
      frame = description;
    }
    if (!buffer)
      return;
    if (stopping || !rate_limit.admit()) {
      check(pw_stream_queue_buffer(stream, std::exchange(previous.held, nullptr)),
            "return unadmitted buffer");
      return;
    }
    {
      std::unique_lock lock(readers->mutex);
      if (readers->withdrawn_locked(frame)) {
        lock.unlock();
        check(pw_stream_queue_buffer(stream, std::exchange(previous.held, nullptr)),
              "return withdrawn DMA format");
        return;
      }
      if (!frame.capture_ns)
        frame.capture_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count();
      auto& g = frame.geometry;
      if (!geometry || frame.format != delivered_format || frame.storage != delivered_storage ||
          geometry->buffer_width != g.buffer_width || geometry->buffer_height != g.buffer_height ||
          geometry->visible != g.visible || geometry->transform != g.transform)
        ++generation;
      g.identity = {session, generation};
      geometry = g;
      delivered_format = frame.format;
      delivered_storage = frame.storage;
      frame.sequence = ++sequence;
      frame.format_epoch = format_epoch;
      // Automatic negotiation can renew the format and cadence. Retire old
      // reads by epoch and keep the exporter lifetime on each DMA-BUF lease.
      if (require_dma || (proof && frame.storage == ScreenStorage::DmaBuf)) {
        frame.withdrawn = epoch.get_token();
        frame.route_withdrawn = withdrawn;
        frame.proof = proof;
      }
      buffer->frame = frame;
      if (frame.arrival.ingress_ns && observe_replacement)
        buffer->transfer_attempted.store(false, std::memory_order_relaxed);
      buffer->dequeued = true;
      previous.held = nullptr;
      latest = buffer->shared_from_this();
      if (tracing)
        ingress_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                         std::chrono::steady_clock::now().time_since_epoch())
                         .count();
    }
    if (tracing)
      common::logging::observe("capture", spdlog::level::trace, [&](auto& log) {
        const auto* header = static_cast<const spa_meta_header*>(spa_buffer_find_meta_data(
            buffer->handle->buffer, SPA_META_Header, sizeof(spa_meta_header)));
        log.trace(
            R"({{"event":"live.screen.delivered","session":{},"sequence":{},"format_epoch":{},"physical_generation":{},"neutral":{},"superseded":{},"has_header":{},"producer_sequence":{},"has_pts":{},"capture_time_from_pts":{},"producer_pts":{},"ingress_ns":{}}})",
            session, frame.sequence, format_epoch, frame.geometry.identity.generation,
            frame.neutral, superseded, header != nullptr, header ? header->seq : 0,
            header && header->pts != SPA_TIME_INVALID, header && header->pts > 0,
            header ? header->pts : SPA_TIME_INVALID, ingress_ns);
      });
    if (changed)
      changed();
  }

  /// Recycle settled images and apply reader feedback, failing if a bound direct mode must change.
  void service() {
    bool update = false, wake_consumer = false;
    Status unsafe;
    {
      std::lock_guard lock(readers->mutex);
      unsafe = readers->unsafe;
      wake_consumer = std::exchange(readers->reopened, false);
      update = std::exchange(readers->offers_changed, false);
      if (update) {
        if (packed && dma && !readers->candidate_locked({packed->fourcc, raw.modifier}))
          packed = nullptr;
        if (latest && readers->withdrawn_locked(latest->frame))
          latest.reset();
      }
      if (rate_cap != requested_rate) {
        rate_cap = requested_rate;
        rate_limit.configure(rate_cap, cadence.negotiated);
        update = true;
      }
    }
    if (!unsafe.ok())
      return fail(std::move(unsafe));
    if (wake_consumer && changed)
      changed();
    // Only the PipeWire owner queues buffers. Last-reader release just wakes it.
    for (const auto& b : buffers) {
      bool queue = false;
      {
        std::lock_guard lock(readers->mutex);
        queue = b->dequeued && !b->discarded && !b->borrows && b != latest;
        if (queue)
          b->dequeued = false;
      }
      if (!queue)
        continue;
      // The PipeWire thread owns both frames here. Once the last borrow has
      // returned, no consumer can begin a read from the retired candidate.
      if (b->frame.arrival.ingress_ns && observe_replacement && latest &&
          latest->frame.format_epoch == b->frame.format_epoch &&
          latest->frame.sequence > b->frame.sequence &&
          !b->transfer_attempted.load(std::memory_order_relaxed))
        observe_replacement(b->frame.arrival, b->frame.produced_ns, b->frame.sequence,
                            latest->frame.arrival);
      check(pw_stream_queue_buffer(stream, b->handle), "return captured buffer");
    }
    if (update && bound_dma)
      return fail(stream_error("admitted desktop DMA offer or rate changed"));
    if (update)
      check(enumerate(Offer::Update), "renegotiate monitor format");
  }

  /// Observe a graph link only when it connects the authorized monitor to this stream.
  void inspect_link(std::uint32_t id, std::uint32_t version, const spa_dict& props) {
    if (!stream || !target_seen || connection)
      return;
    const auto input = pw_stream_get_node_id(stream);
    if (input == PW_ID_ANY)
      return;
    const char* from = spa_dict_lookup(&props, PW_KEY_LINK_OUTPUT_NODE);
    const char* to = spa_dict_lookup(&props, PW_KEY_LINK_INPUT_NODE);
    if (!from || !to || from != std::to_string(node) || to != std::to_string(input))
      return;
    connection = static_cast<pw_link*>(
        pw_registry_bind(registry, id, PW_TYPE_INTERFACE_Link,
                         std::min(version, static_cast<unsigned>(PW_VERSION_LINK)), 0));
    if (!connection)
      return;
    connection_id = id;
    common::logging::observe("capture", spdlog::level::debug, [&](auto& log) {
      log.debug(R"({{"event":"live.screen.link_observed","session":{},"global":{},"proxy":{}}})",
                session, id, pw_proxy_get_id(reinterpret_cast<pw_proxy*>(connection)));
    });
    static const pw_link_events events{
      .version = PW_VERSION_LINK_EVENTS, .info = [](void* data, const pw_link_info* info) {
        if (info->state == PW_LINK_STATE_ERROR)
          callback(data, [&](Impl& s) {
            s.fail(stream_error(info->error ? info->error : "authorized monitor link failed"));
          });
      }};
    pw_link_add_listener(connection, &connection_hook, &events, this);
  }

  /// Detach the current link listener and release its proxy.
  void forget_link() {
    common::logging::observe("capture", spdlog::level::debug, [&](auto& log) {
      log.debug(R"({{"event":"live.screen.link_forgotten","session":{},"global":{},"proxy":{}}})",
                session, connection_id,
                connection ? pw_proxy_get_id(reinterpret_cast<pw_proxy*>(connection)) : PW_ID_ANY);
    });
    if (connection)
      pw_proxy_destroy(reinterpret_cast<pw_proxy*>(std::exchange(connection, nullptr)));
    connection_id = PW_ID_ANY;
  }

  /// Bind the authorized node and track whether it exposes compatible raw formats.
  void inspect_node(std::uint32_t id, std::uint32_t version, std::uint32_t permissions) {
    target_seen = true;
    node = id;
    if (!(permissions & PW_PERM_X))
      return;
    monitor = static_cast<pw_node*>(
        pw_registry_bind(registry, id, PW_TYPE_INTERFACE_Node,
                         std::min(version, static_cast<unsigned>(PW_VERSION_NODE)), 0));
    if (!monitor)
      return;
    static const pw_node_events events{
      .version = PW_VERSION_NODE_EVENTS,
      .info =
          [](void* data, const pw_node_info* info) {
            if (!(info->change_mask & PW_NODE_CHANGE_MASK_PARAMS))
              return;
            callback(data, [&](Impl& s) {
              for (unsigned i = 0; i < info->n_params; ++i) {
                if (info->params[i].id != SPA_PARAM_EnumFormat)
                  continue;
                s.readable_formats = (info->params[i].flags & SPA_PARAM_INFO_READ) != 0;
                if (s.readable_formats)
                  s.check(s.enumerate(Offer::Inspect), "inspect monitor formats");
                else
                  s.format_sync = -1;
                break;
              }
            });
          },
      .param =
          [](void* data, int seq, unsigned parameter_id, unsigned, unsigned, const spa_pod* param) {
            auto& s = *static_cast<Impl*>(data);
            if (parameter_id != SPA_PARAM_EnumFormat || !param)
              return;
            const auto it = std::ranges::find(s.format_queries, seq, &FormatQuery::sequence);
            if (it == s.format_queries.end() ||
                it->dma !=
                    (spa_pod_find_prop(param, nullptr, SPA_FORMAT_VIDEO_modifier) != nullptr))
              return;
            s.compatible = true;
            for (const auto property :
                 {SPA_FORMAT_VIDEO_maxFramerate, SPA_FORMAT_VIDEO_framerate}) {
              const auto* prop = spa_pod_find_prop(param, nullptr, property);
              if (!prop)
                continue;
              std::uint32_t count{}, choice{};
              const auto* values = spa_pod_get_values(&prop->value, &count, &choice);
              if (!values || !spa_pod_is_fraction(values) || !count)
                continue;
              const auto* rates = static_cast<const spa_fraction*>(SPA_POD_BODY_CONST(values));
              const auto preferred = SourceRate::from(rates[0].num, rates[0].denom);
              if (preferred.numerator) {
                if (faster_rate(preferred, s.inspected_rate))
                  s.inspected_rate = preferred;
                break;
              }
            }
          }};
    pw_node_add_listener(monitor, &monitor_hook, &events, this);
  }

  /// Consume the authorized remote, establish graph listeners and attach event dispatch to GLib.
  Status open(AuthorizedMonitor authorized) {
    if (!session)
      return {StatusCode::kUnsupported, "capture session identity space exhausted"};
    static std::once_flag initialized;
    std::call_once(initialized, [] { pw_init(nullptr, nullptr); });
    serial = authorized.serial;
    node = serial ? PW_ID_ANY : authorized.node;
    loop = pw_loop_new(nullptr);
    if (!loop)
      return stream_error("create loop");
    pw_loop_enter(loop);
    context = pw_context_new(loop, nullptr, 0);
    if (!context)
      return stream_error("create context");
    core = pw_context_connect_fd(context, authorized.remote.release(), nullptr, 0);
    if (!core)
      return stream_error("connect authorized remote: " + std::string(std::strerror(errno)));
    static const auto core_events = [] {
      pw_core_events callbacks{};
      callbacks.version = PW_VERSION_CORE_EVENTS;
      callbacks.done = [](void* data, unsigned id, int reply_sequence) {
        callback(data, [&](Impl& s) {
          if (id != PW_ID_CORE)
            return;
          if (reply_sequence == s.registry_sync && !s.target_seen)
            s.fail(stream_error("authorized monitor missing from remote"));
          if (reply_sequence == s.format_sync) {
            if (!s.compatible)
              return s.fail(stream_error("authorized monitor offers no compatible video format"));
            bool cadence_changed;
            {
              std::lock_guard lock(s.readers->mutex);
              cadence_changed =
                  std::exchange(s.cadence.source, s.inspected_rate) != s.inspected_rate;
            }
            if (cadence_changed && s.changed)
              s.changed();
          }
        });
      };
      callbacks.error = [](void* data, std::uint32_t id, int error_sequence, int result,
                           const char* message) {
        callback(data, [&](Impl& s) {
          common::logging::observe("capture", spdlog::level::debug, [&](auto& log) {
            log.debug(
                R"({{"event":"live.screen.core_error","session":{},"object":{},"result":{},"monitor_proxy":{},"link_proxy":{},"monitor_global":{},"link_global":{},"sequence":{}}})",
                s.session, id, result,
                s.monitor ? pw_proxy_get_id(reinterpret_cast<pw_proxy*>(s.monitor)) : PW_ID_ANY,
                s.connection ? pw_proxy_get_id(reinterpret_cast<pw_proxy*>(s.connection))
                             : PW_ID_ANY,
                s.node, s.connection_id, error_sequence);
            log.debug("PipeWire core object={} sequence={} result={}: {}", id, error_sequence,
                      result, message ? message : "");
          });
          // Registry binds and destroys race ordinary link replacement. Their
          // expired resources do not terminate the authorized monitor: node removal,
          // stream state and link info below report that owner's terminal failures.
          if (result == -ENOENT || result == -ESTALE)
            return;
          if (s.monitor && id == pw_proxy_get_id(reinterpret_cast<pw_proxy*>(s.monitor)) &&
              (result == -EACCES || result == -ENOTSUP)) {
            s.readable_formats = false;
            s.format_sync = -1;
            return;
          }
          s.fail(stream_error(std::string(message ? message : "core error") + " (" +
                              std::to_string(result) + ")"));
        });
      };
      return callbacks;
    }();
    // CLEANUP-OFF: These independent C listener registrations bind different callback tables and loop owners.
    pw_core_add_listener(core, &core_hook, &core_events, this);
    registry = pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
    // CLEANUP-ON
    if (!registry)
      return stream_error("open remote registry");
    static const pw_registry_events registry_events{
      .version = PW_VERSION_REGISTRY_EVENTS,
      .global =
          [](void* data, std::uint32_t id, std::uint32_t permissions, const char* type,
             std::uint32_t version, const spa_dict* props) {
            auto& s = *static_cast<Impl*>(data);
            if (!props)
              return;
            if (std::strcmp(type, PW_TYPE_INTERFACE_Link) == 0) {
              callback(data, [&](Impl& owner) { owner.inspect_link(id, version, *props); });
              return;
            }
            if (std::strcmp(type, PW_TYPE_INTERFACE_Node) != 0)
              return;
            if (!s.serial) {
              if (id == s.node)
                s.inspect_node(id, version, permissions);
              return;
            }
            const char* value = spa_dict_lookup(props, PW_KEY_OBJECT_SERIAL);
            if (!value)
              return;
            std::uint64_t parsed{};
            if (std::from_chars(value, value + std::strlen(value), parsed).ec == std::errc{} &&
                parsed == *s.serial) {
              s.inspect_node(id, version, permissions);
            }
          },
      .global_remove =
          [](void* data, std::uint32_t id) {
            callback(data, [&](Impl& s) {
              if (id == s.connection_id)
                s.forget_link();
              if (id == s.node)
                s.fail(stream_error("authorized monitor node removed"));
            });
          }};
    pw_registry_add_listener(registry, &registry_hook, &registry_events, this);
    registry_sync = pw_core_sync(core, PW_ID_CORE, 0);
    pw_properties* props = pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY,
                                             "Capture", PW_KEY_MEDIA_ROLE, "Screen", nullptr);
    if (serial)
      pw_properties_setf(props, PW_KEY_TARGET_OBJECT, "%" PRIu64, *serial);
    stream = pw_stream_new(core, "Live monitor", props);
    if (!stream)
      return stream_error("create monitor stream");
    static const auto events = [] {
      pw_stream_events callbacks{};
      callbacks.version = PW_VERSION_STREAM_EVENTS;
      callbacks.state_changed = [](void* data, pw_stream_state old, pw_stream_state state,
                                   const char* error) {
        callback(data, [&](Impl& s) {
          common::logging::observe("capture", spdlog::level::debug, [&](auto& log) {
            log.debug(R"({{"event":"live.screen.stream_state","session":{},"state":"{}"}})",
                      s.session, pw_stream_state_as_string(state));
          });
          if (state == PW_STREAM_STATE_ERROR ||
              (state == PW_STREAM_STATE_UNCONNECTED && old != PW_STREAM_STATE_UNCONNECTED))
            s.fail(stream_error(error ? error : "monitor disconnected"));
        });
      };
      callbacks.param_changed = [](void* data, std::uint32_t id, const spa_pod* param) {
        if (id == SPA_PARAM_Format)
          callback(data, [&](Impl& s) { s.configure(param); });
      };
      callbacks.add_buffer = [](void* data, pw_buffer* b) {
        callback(data, [b](Impl& s) { s.add(b); });
      };
      callbacks.remove_buffer = [](void* data, pw_buffer* b) {
        callback(data, [b](Impl& s) { s.remove(b); });
      };
      callbacks.process = [](void* data) {
        callback(data, [](Impl& s) { s.process(); });
      };
      return callbacks;
    }();
    pw_stream_add_listener(stream, &stream_hook, &events, this);
    const auto result = enumerate(Offer::Connect);
    if (result < 0)
      return stream_error("connect stream: " + std::string(spa_strerror(result)));
    watch = g_unix_fd_source_new(pw_loop_get_fd(loop),
                                 static_cast<GIOCondition>(G_IO_IN | G_IO_ERR | G_IO_HUP));
    g_source_set_callback(
        watch, G_SOURCE_FUNC(+[](int, GIOCondition condition, gpointer data) -> gboolean {
          callback(data, [&](Impl& s) {
            if (condition & (G_IO_ERR | G_IO_HUP))
              s.fail(stream_error("authorized remote closed"));
            else {
              const int r = pw_loop_iterate(s.loop, 0);
              if (r != -EINTR)
                s.check(r, "dispatch remote");
            }
          });
          return G_SOURCE_CONTINUE;
        }),
        this, nullptr);
    g_source_attach(watch, main);
    return {};
  }

  /// Stop admission, wait for every outstanding borrow and dismantle the graph, reporting unsafe
  /// retirement.
  Status close() {
    stopping = true;
    Status unsafe;
    {
      std::unique_lock lock(readers->mutex);
      readers->closed = true;
      latest.reset();
      geometry.reset();
      readers->settled.wait(lock, [this] { return !readers->active; });
      unsafe = readers->unsafe;
    }
    if (watch) {
      g_source_destroy(watch);
      g_source_unref(watch);
    }
    if (stream)
      pw_stream_destroy(stream);
    forget_link();
    if (monitor)
      pw_proxy_destroy(reinterpret_cast<pw_proxy*>(monitor));
    detail::disconnect_pipewire(registry, core, context);
    if (loop) {
      pw_loop_leave(loop);
      pw_loop_destroy(loop);
    }
    return unsafe;
  }
};

PipeWireStream::PipeWireStream(GMainContext* main, const ScreenCaptureOptions& options,
                               std::function<void(Status)> fail)
    : impl_(std::make_unique<Impl>(main, options, std::move(fail))) {
}

PipeWireStream::~PipeWireStream() = default;

Status PipeWireStream::open(AuthorizedMonitor monitor) {
  return impl_->open(std::move(monitor));
}

void PipeWireStream::service() {
  impl_->service();
}

Status PipeWireStream::close() {
  return impl_->close();
}

CaptureSessionIdentity PipeWireStream::identity() const noexcept {
  return {impl_->session, 1};
}

void PipeWireStream::set_rate_cap(SourceRate rate) {
  rate = rate.normalized_cap();
  {
    std::lock_guard lock(impl_->readers->mutex);
    if (std::exchange(impl_->requested_rate, rate) == rate)
      return;
  }
  g_main_context_wakeup(impl_->main);
}

SourceCadence PipeWireStream::rates() const {
  std::lock_guard lock(impl_->readers->mutex);
  return impl_->cadence;
}

std::optional<ScreenGeometry> PipeWireStream::geometry() const {
  std::lock_guard lock(impl_->readers->mutex);
  return impl_->geometry;
}

ScreenFrameLease PipeWireStream::acquire(std::uint64_t after) const {
  std::lock_guard lock(impl_->readers->mutex);
  auto& b = impl_->latest;
  if (!b || b->discarded || impl_->readers->active >= max_buffers || b->frame.sequence <= after)
    return {};
  if (impl_->readers->offers_changed && impl_->readers->withdrawn_locked(b->frame))
    return {};
  ++b->borrows;
  ++impl_->readers->active;
  return ScreenFrameLease(b);
}
}  // namespace mmltk::backend::media::capture::detail

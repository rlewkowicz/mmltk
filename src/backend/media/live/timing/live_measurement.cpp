#include "live_analysis_measurement.h"
#include "live_measurement.h"
#include "gpu/live_gpu_publication.h"
#include "frameworks/gpu/image/image_source_binding.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "frameworks/gpu/memory/dma_backing.h"
#include "common/io/file_memory.h"
#include "common/io/scoped_fd.h"
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <meta>
#include <type_traits>
#include <tuple>
#include <string>
#include <string_view>
#include "common/system/time_utils.h"
#include <cstdlib>
#include <fcntl.h>
#include <sys/stat.h>
#include <utility>
#include <spdlog/spdlog.h>
import mmltk.common.logging.mmltk_logging;

namespace mmltk::backend::media::live::performance {
namespace {
/// Open the existing base path plus the record suffix without following a final symlink.
/// Return an empty mapping on a failed check of file type, size or signature, or any I/O error.
template <class M>
common::io::MappedByteRegion map_measurement(const char* base) noexcept {
  std::string path;
  try {
    path = base;
    path += M::suffix;
  } catch (...) {
    return {};
  }
  common::io::ScopedFd file{::open(path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW)};
  struct stat status{};
  if (file.get() < 0 || ::fstat(file.get(), &status) || !S_ISREG(status.st_mode) ||
      status.st_size != sizeof(M))
    return {};
  auto region = common::io::MappedByteRegion::map_shared(file.get(), sizeof(M));
  if (!region || static_cast<const M*>(region->address())->version != M::signature)
    return {};
  return std::move(*region);
}

/// Attempt attachment once per record type. Return the same borrowed pointer or null thereafter.
/// Companion records require a configured primary. Only primary mapping failure reports to stderr.
template <class M>
M* attach() noexcept {
  static auto* const instance = []() noexcept -> M* {
    constexpr bool primary = std::is_same_v<M, LiveMeasurement>;
    constexpr bool analysis = std::is_same_v<M, AnalysisMeasurement>;
    const auto* path = std::getenv("MMLTK_LIVE_MEASUREMENT");
    if (!path || !*path || (!primary && !LiveMeasurement::configured()))
      return nullptr;
    static const auto region = map_measurement<M>(path);
    auto* record = static_cast<M*>(region.address());
    if (!record) {
      if constexpr (primary)
        std::fputs("Live measurement mapping unavailable\n", stderr);
      return nullptr;
    }
    if constexpr (analysis)
      record->coverage = AnalysisCoverage::distinct_forward;
    if constexpr (primary || analysis)
      record->attached.store(true, std::memory_order_release);
    return record;
  }();
  return instance;
}

/// Select the companion window by its index in the primary mapping.
/// Pass a primary window or null. A missing window or companion yields null.
template <class M>
typename M::Window* extension_window(const LiveMeasurement::Window* window) noexcept {
  static_assert(std::tuple_size_v<decltype(M::windows)> ==
                std::tuple_size_v<decltype(LiveMeasurement::windows)>);
  auto* mapping = window ? M::configured() : nullptr;
  return mapping ? &mapping->windows[window - LiveMeasurement::configured()->windows.data()]
                 : nullptr;
}
}  // namespace

const std::size_t GpuMeasurement::source_metadata_bytes = sizeof(detail::DeviceFrameGeneration);
const std::size_t GpuMeasurement::ingress_metadata_bytes = sizeof(detail::DeviceFrameAdmission);

SourceMeasurement* SourceMeasurement::configured() noexcept {
  return attach<SourceMeasurement>();
}

void SourceMeasurement::record(capture::SourceArrival arrival, SourceDisposition disposition,
                               std::uint64_t producer_ns,
                               std::uint64_t replacement_ordinal) noexcept {
  common::logging::observe("live", spdlog::level::trace, [&](auto& log) {
    log.trace(
        R"({{"event":"live.source.disposition","source_session":{},"source_ordinal":{},"source_ns":{},"ingress_ns":{},"disposition":"{}","producer_ns":{},"replacement_ordinal":{}}})",
        arrival.session, arrival.ordinal, arrival.monotonic_ns, arrival.ingress_ns,
        frameworks::reflection::enum_name(disposition), producer_ns, replacement_ordinal);
  });
  auto* probe = LiveMeasurement::configured();
  if (!probe)
    return;
  if (auto* rows = extension_window<SourceMeasurement>(
          probe->at(arrival.ingress_ns ? arrival.ingress_ns : arrival.monotonic_ns)))
    rows->add({arrival, disposition, producer_ns, replacement_ordinal});
}

GpuMeasurement* GpuMeasurement::configured() noexcept {
  return attach<GpuMeasurement>();
}

GpuMeasurement::Window* GpuMeasurement::at(const LiveMeasurement::Window* window) noexcept {
  return extension_window<GpuMeasurement>(window);
}

AnalysisMeasurement* AnalysisMeasurement::configured() noexcept {
  return attach<AnalysisMeasurement>();
}

AnalysisMeasurement::Window* AnalysisMeasurement::at(
    const LiveMeasurement::Window* window) noexcept {
  return extension_window<AnalysisMeasurement>(window);
}

void AnalysisMeasurement::SourcePhase::observe(capture::SourceArrival arrival) noexcept {
  const auto stamp = arrival.ingress_ns ? arrival.ingress_ns : arrival.monotonic_ns;
  if (!arrival.session || !arrival.ordinal || !stamp)
    return;
  const auto previous_stamp = previous_.ingress_ns ? previous_.ingress_ns : previous_.monotonic_ns;
  if (previous_.session != arrival.session || arrival.ordinal <= previous_.ordinal ||
      arrival.ordinal - previous_.ordinal != 1 || stamp <= previous_stamp)
    cursor_ = count_ = 0;
  previous_ = arrival;
  constexpr std::uint32_t capacity = std::tuple_size_v<decltype(recent_)>;
  recent_[cursor_] = stamp;
  cursor_ = (cursor_ + 1) % capacity;
  count_ = std::min(count_ + 1, capacity);
  const auto origin = recent_[(cursor_ + capacity - count_) % capacity];
  // All shared fields are atomic: readers need no lock, retry or capture acknowledgement.
  ++revision_;
  stamp_.store(stamp);
  span_.store(stamp - origin);
  intervals_.store(count_ - 1);
  ++revision_;
}

AnalysisMeasurement::SourcePhase::Reading AnalysisMeasurement::SourcePhase::read() const noexcept {
  const auto before = revision_.load();
  if (before & 1U)
    return {};
  const auto stamp = stamp_.load(), span = span_.load(), intervals = intervals_.load();
  if (revision_.load() != before)
    return {};
  return {stamp, intervals ? span / intervals : 0, intervals};
}

std::uint64_t AnalysisMeasurement::SourcePhase::Reading::align(
    std::uint64_t earliest) const noexcept {
  if (intervals < 32 || period < 1'000'000 || period > 1'000'000'000 || earliest < stamp ||
      earliest - stamp > 2'000'000'000)
    return earliest;
  // Place both ends of the unchanged fixed-length sample between source arrivals.
  // This avoids cutting through one frame's request jitter at an arbitrary phase.
  const auto remainder = (earliest - stamp) % period;
  const auto offset =
      remainder <= period / 2 ? period / 2 - remainder : period - remainder + period / 2;
  return earliest <= UINT64_MAX - offset ? earliest + offset : earliest;
}

void AnalysisMeasurement::arrived(capture::SourceArrival arrival) noexcept {
  auto* probe = LiveMeasurement::configured();
  if (!probe)
    return;
  if (auto* measurement = configured())
    measurement->source_phase.observe(arrival);
  auto* primary = probe->at(arrival.ingress_ns ? arrival.ingress_ns : arrival.monotonic_ns);
  if (auto* sample = at(primary))
    sample->arrivals.add(arrival);
  // Keep a bounded tail of validated arrivals even after the inspector
  // disarms collection. The last observed source bounds known drain time.
  for (auto i = probe->published_count(); i > 0; --i) {
    const auto& window = probe->windows[i - 1];
    if (window.end_ns > arrival.monotonic_ns)
      continue;
    if (arrival.monotonic_ns - window.end_ns > 1'000'000'000ULL)
      break;
    if (&window != primary && window.instrumented)
      if (auto* sample = at(&window))
        sample->trailing.add(arrival);
  }
}

AnalysisMeasurement::Window* AnalysisMeasurement::source(capture::SourceArrival arrival) noexcept {
  auto* probe = LiveMeasurement::configured();
  return probe ? at(probe->at(arrival.ingress_ns ? arrival.ingress_ns : arrival.monotonic_ns))
               : nullptr;
}

frameworks::gpu::ImageReadObserver AnalysisMeasurement::read_observer(
    capture::SourceArrival arrival, std::uint64_t model,
    const frameworks::gpu::ImageSourceBinding& binding) noexcept {
  if (!source(arrival))
    return {};
  Window::Release record{.arrival = arrival, .model = model};
  if (binding.read) {
    const auto& grant = binding.read->lease.grant();
    record.source_epoch = grant.ticket.epoch;
    record.source_generation = grant.ticket.generation;
    record.slot = grant.ticket.slot;
    record.useful = grant.request.key.useful_bytes;
    record.padded = grant.request.padded_bytes;
    record.initialized = grant.initialized_bytes;
    record.source_aliases =
        static_cast<std::uint32_t>(std::min<long>(binding.read.use_count(), UINT32_MAX));
    record.independent = binding.read->lease.independently_charged();
    record.callbacks = binding.pool()->available_callbacks();
    record.pool_resident = binding.pool()->backing().resident_bytes;
    record.offset = grant.offset + binding.view.offset;
    record.span = binding.view.covered_bytes(grant.request.key.useful_bytes);
  }
  try {
    // Keep only the scalar facts from capture, even across delayed release.
    return std::make_shared<frameworks::gpu::ImageReadObserver::element_type>(
        [record](frameworks::gpu::ImageReadReceipt receipt) noexcept {
          if (auto* window = source(record.arrival))
            window->observe_read(record, receipt, common::system::steady_clock_now_ns());
        });
  } catch (...) {
    // Diagnostic storage loss leaves the product and all physical reads intact.
    return {};
  }
}

void AnalysisMeasurement::Window::observe_read(Release record,
                                               const frameworks::gpu::ImageReadReceipt& receipt,
                                               std::uint64_t stamp) noexcept {
  [&]<class Receipt>(const Receipt& observed) {
    template for (constexpr auto mapping : receipt_fields) {
      constexpr auto field = mapping.first;
      constexpr auto target = mapping.second;
      /// Preserve the exact arithmetic type when copying a read receipt into the mapped window.
      using Value = typename[:std::meta::type_of(field):];
      static_assert(std::is_arithmetic_v<Value> &&
                        std::is_same_v<Value, typename[:std::meta::type_of(target):]>,
                    "incompatible mapped GPU read receipt field");
      record.[:target:] = observed.[:field:];
    }
  }(receipt);
  record.edited = receipt.sampled && receipt.edited;
  record.settled = stamp;
  (receipt.submission ? submissions : releases).add(record);
}

bool AnalysisMeasurement::Crop::record_ranking(
    const ml::runtime::AnalysisRankingWork& work) noexcept {
  return [this]<class Work>(const Work& ranking) {
    bool complete = ranking.scores.rank == scores.size() && ranking.input_resolution != 0;
    bool required_names = true;
    const auto copy_name = [](std::string_view name, auto& destination) {
      if (name.empty() || name.size() >= destination.size())
        return false;
      std::ranges::copy(name, destination.begin());
      return true;
    };
    template for (constexpr auto field : ml::runtime::kAnalysisRankingMembers) {
      constexpr auto member = ranking_crop_member<field>();
      auto& target = this->[:member:];
      const auto& value = ml::runtime::ranking_report_value<field>(ranking);
      if constexpr (std::is_same_v<typename[:std::meta::type_of(field):], std::string_view>) {
        target = {};
        if constexpr (field == ^^ml::runtime::AnalysisRankingWork::precision) {
          if (!value.empty())
            complete &= copy_name(value, target);
        } else {
          required_names = required_names && copy_name(value, target);
        }
      } else {
        target = value;
      }
    }
    return required_names && complete;
  }(work);
}

void AnalysisMeasurement::Window::observe(const Treatment& next, capture::SourceArrival arrival,
                                          std::uint64_t detector_end, std::uint64_t completed,
                                          bool complete) noexcept {
  if (!provider_frames)
    treatment = next;
  else if (treatment != next)
    ++mismatched_frames;
  if (provider_frames < providers.size())
    providers[provider_frames] = {{arrival, next.model, detector_end}, completed};
  ++provider_frames;
  if (!complete)
    ++incomplete_frames;
}

void AnalysisMeasurement::Window::presented(Frame frame, std::uint64_t produced,
                                            std::uint64_t product, std::uint64_t stamp,
                                            bool estimated) noexcept {
  const Commit next{frame, produced, product, stamp, estimated};
  if (!next.valid())
    return;
  const auto size = std::min<std::uint64_t>(commit_count, capacity);
  const auto end = commits.begin() + size;
  auto position = end;
  if (size && !(commits[size - 1].frame.key() < frame.key())) {
    position = commits[size - 1].frame == frame
                   ? end - 1
                   : std::lower_bound(commits.begin(), end, frame.key(),
                                      [](const Commit& candidate, const auto& key) {
                                        return candidate.frame.key() < key;
                                      });
    if (position->frame == frame) {
      // Equal stamps prefer a confirmed observation. All clocks come from the same physical row.
      if (std::tie(stamp, estimated, product, produced) <
          std::tie(position->stamp, position->estimated, position->product, position->produced))
        *position = next;
      return;
    }
  }
  if (size == capacity) {
    commit_count = capacity + 1;  // Lower bound; known rows still accept earlier physical feedback.
    return;
  }
  ++commit_count;
  if (position != end)
    std::move_backward(position, end, end + 1);
  *position = next;
  if (!display_session) {
    display_session = frame.arrival.session;
    display_model = frame.model;
  } else if (display_session != frame.arrival.session || display_model != frame.model)
    ++display_changes;
}

CaptureNotificationMeasurement* CaptureNotificationMeasurement::configured() noexcept {
  return attach<CaptureNotificationMeasurement>();
}

UsbCaptureMeasurement* UsbCaptureMeasurement::configured() noexcept {
  return attach<UsbCaptureMeasurement>();
}

LiveMeasurement::Samples* ScreenPackMeasurement::active() noexcept {
  auto* mapping = attach<ScreenPackMeasurement>();
  if (!mapping)
    return nullptr;
  auto* window = LiveMeasurement::active();
  return window ? &mapping->windows[window - LiveMeasurement::configured()->windows.data()]
                : nullptr;
}

void UsbCaptureMeasurement::admit(const capture::CaptureFormatInfo& f) noexcept {
  auto i = published.load(std::memory_order_relaxed);
  if (i >= modes.size() || f.link.usb_path.size() >= modes.front().port.size()) {
    published.store(static_cast<unsigned>(modes.size() + 1), std::memory_order_release);
    return;
  }
  auto& m = modes[i];
  m = {.transport = f.transport,
       .width = f.width,
       .height = f.height,
       .stride = f.bytes_per_line,
       .fourcc = f.pixel_format,
       .colorspace = f.colorspace,
       .quantization = f.quantization,
       .encoding = f.ycbcr_encoding,
       .transfer = f.transfer_function,
       .rate = f.cadence.negotiated,
       .speed = f.link.speed_mbps.value_or(0),
       .request_bytes = f.usb_request_bytes,
       .depth = f.usb_request_depth,
       .persistent = f.usb_dma_mapping,
       .registered = f.usb_cuda_registered,
       .active_hdmi = f.active_hdmi,
       .qualification_run = f.qualification_run,
       .input_timing = f.input_timing};
  f.link.usb_path.copy(m.port.data(), m.port.size() - 1);
  published.store(i + 1, std::memory_order_release);
}

void UsbCaptureMeasurement::failed(const capture::Status& status, bool admitted,
                                   bool restored) noexcept {
  if (status.ok() || failure.load(std::memory_order_acquire) != Failure::None)
    return;
  const bool unavailable = status.code == capture::StatusCode::kNoDevice &&
                           status.absence != capture::PhysicalAbsence::Unknown;
  status.message.copy(failure_reason.data(), failure_reason.size() - 1);
  failure.store(!restored                  ? Failure::Restoration
                : !admitted && unavailable ? Failure::Unavailable
                                           : Failure::Capture,
                std::memory_order_release);
}

void UsbCaptureMeasurement::work(capture::UsbWork kind, std::uint64_t stamp, std::size_t bytes,
                                 unsigned unreaped) noexcept {
  auto* probe = LiveMeasurement::configured();
  if (!probe)
    return;
  if (auto* window = probe->at(stamp)) {
    auto& record = windows[window - probe->windows.data()];
    record.work[kind].add(bytes, 1);
    if (kind == capture::UsbWork::Reaped) {
      record.minimum_unreaped.fetch_min(unreaped, std::memory_order_relaxed);
      record.maximum_unreaped.fetch_max(unreaped, std::memory_order_relaxed);
    }
  }
}

void UsbCaptureMeasurement::observe(const capture::UsbFrameObservation& observation) noexcept {
  auto* probe = LiveMeasurement::configured();
  if (!probe)
    return;
  const auto& o = observation;
  auto* w = probe->at(o.arrival.ingress_ns     ? o.arrival.ingress_ns
                      : o.arrival.monotonic_ns ? o.arrival.monotonic_ns
                      : o.ready_ns             ? o.ready_ns
                                               : o.last_request_ns);
  if (!w)
    return;
  windows[w - probe->windows.data()].record(o, w->begin_ns);
}

void UsbCaptureMeasurement::Window::record(const capture::UsbFrameObservation& o,
                                           std::uint64_t window_begin) noexcept {
  const auto index = clock_count.fetch_add(1, std::memory_order_relaxed);
  if (index < clocks.size())
    clocks[index] = {o.arrival,
                     o.ready_ns,
                     o.last_request_ns,
                     o.device_pts.value_or(0),
                     o.device_scr.value_or(0),
                     o.discarded,
                     o.device_sof,
                     o.device_pts.has_value(),
                     o.device_scr.has_value(),
                     o.corrupt,
                     o.dropped,
                     o.batches,
                     o.rounds,
                     o.peak_queued,
                     o.first_chunk_ns,
                     o.dispatched_bytes};
  if (o.batches) {
    timing[UsbDuration::queue_empty_after_reap].add(o.queue_gap_ns);
    timing[UsbDuration::reap].add(o.reap_ns);
    timing[UsbDuration::visibility].add(o.visibility_ns);
    timing[UsbDuration::assembly_wall].add(o.assembly_ns);
    if (o.assembly_timed)
      timing[UsbDuration::assembly_gpu].add(o.assembly_gpu_ns);
  }
  corrupt.fetch_add(std::uint64_t{o.discarded} + o.corrupt, std::memory_order_relaxed);
  if (o.dropped) {
    ++drops;
    return;
  }
  if (o.device_pts) {
    ++pts_frames;
    last_pts.store(*o.device_pts);
  }
  if (o.device_scr) {
    ++scr_frames;
    last_scr.store(*o.device_scr);
    last_sof.store(o.device_sof);
  }
  ++frames;
  bytes.fetch_add(o.dispatched_bytes, std::memory_order_relaxed);
  if (o.first_chunk_ns < window_begin || !o.first_write_ns || o.first_write_ns < o.first_chunk_ns ||
      o.ready_ns < o.last_request_ns)
    return;
  if (o.first_mapped_store_begin_ns && o.first_mapped_store_begin_ns >= o.first_chunk_ns &&
      o.first_mapped_store_begin_ns <= o.first_write_ns)
    timing[UsbDuration::first_mapped_store_wall].add(o.first_write_ns -
                                                     o.first_mapped_store_begin_ns);
  timing[UsbDuration::first_chunk_to_write].add(o.first_write_ns - o.first_chunk_ns);
  if (o.first_write_ns < o.last_request_ns)
    ++early_submissions;
  timing[UsbDuration::write_before_final_request].add(
      o.first_write_ns < o.last_request_ns ? o.last_request_ns - o.first_write_ns : 0);
  if (o.first_settled_ns >= o.first_write_ns && o.first_settled_ns <= o.ready_ns) {
    timing[UsbDuration::first_chunk_to_physical_completion].add(o.first_settled_ns -
                                                                o.first_chunk_ns);
    if (o.first_settled_ns < o.last_request_ns)
      ++early_completions;
    timing[UsbDuration::physical_completion_before_final_request].add(
        o.first_settled_ns < o.last_request_ns ? o.last_request_ns - o.first_settled_ns : 0);
  }
  timing[UsbDuration::final_request_to_ready].add(o.ready_ns - o.last_request_ns);
}

void CaptureNotificationMeasurement::observe(std::uint64_t dequeue_ns) noexcept {
  auto* measurement = LiveMeasurement::configured();
  if (!measurement || !measurement->selected_window())
    return;
  const auto now = common::system::steady_clock_now_ns();
  auto* window = measurement->at(now);
  if (!window || dequeue_ns < window->begin_ns || dequeue_ns > now)
    return;
  windows[window - measurement->windows.data()].add(now - dequeue_ns);
}

LiveMeasurement::Window* LiveMeasurement::active() noexcept {
  auto* probe = configured();
  if (!probe)
    return nullptr;
  auto* window = probe->selected_window();
  if (!window)
    return nullptr;
  const auto now = common::system::steady_clock_now_ns();
  return now >= window->begin_ns && now < window->end_ns ? window : nullptr;
}

LiveMeasurement* LiveMeasurement::configured() noexcept {
  return attach<LiveMeasurement>();
}
}  // namespace mmltk::backend::media::live::performance

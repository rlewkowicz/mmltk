#include "src/backend/data/loading/compiled_source_reader.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cuda.h>
#include <cuda_runtime_api.h>
#include <exception>
#include <functional>
#include <iterator>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>
#include "src/backend/data/compiled/compiled_dataset.h"
#include "src/backend/data/compiled/compiled_file_layout.h"
#include "src/backend/data/compiled/compiled_object_manifest.h"
#include "src/backend/data/compiled/compiled_tensor_format.h"
#include "src/backend/data/detail/tensor_integrity.h"
#include "src/backend/data/loading/compiled_route.h"
#include "src/backend/data/loading/compiled_slice.h"
#include "src/backend/data/loading/compiled_transfer.h"
#include "src/backend/data/loading/data_loading_options.h"
#include "src/backend/data/loading/file_dma_reader.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/gpu/image/image_buffer.h"
#include "src/frameworks/gpu/image/image_geometry.h"
#include "src/frameworks/gpu/memory/device_dma_pool.h"
#include "src/frameworks/gpu/memory/dma_backing.h"
#include "src/frameworks/gpu/memory/dma_capability.h"
namespace mmltk::backend::data {
namespace {
namespace gpu = frameworks::gpu;
using Wave = detail::IntegrityWave;
static_assert(CompiledSourceReader::capacity == Wave::capacity);
static_assert(Wave::ranges >= gpu::kDmaSlots && Wave::ranges <= gpu::DeviceDmaPool::kDeferredCapacity);
}  // namespace
std::atomic<std::shared_ptr<CompiledTransferWindow::Counts>> CompiledTransferWindow::active_{};
CompiledTransferWindow::CompiledTransferWindow() : counts_(std::make_shared<Counts>()) {
 std::shared_ptr<Counts> empty;
 if (!active_.compare_exchange_strong(empty, counts_)) throw std::logic_error("overlapping compiled transfer benchmark windows");
}
CompiledTransferWindow::~CompiledTransferWindow() { active_.store({}); }
struct CompiledSourceReader::State final {
 static inline std::mutex admission_mutex;
 static inline std::list<CompiledRoute> admissions;
 std::list<CompiledRoute>::iterator registration;
 const CompiledDataset& source;
 gpu::DeviceDmaPool& pool;
 SourceTransfer actual;
 std::string reason;
 std::uint64_t shards = UINT64_MAX;
 std::unique_ptr<FileDmaReader> disk;
 std::shared_ptr<CompiledTransferWindow::Counts> counts;
 DiskTransferObservation observation;
 std::stop_token operation;
 std::mutex issuer;
 std::vector<float> raw;
 State(const CompiledDataset& dataset, gpu::DeviceDmaPool& backing, DataLoadingOptions loading, DiskQueue queue, std::stop_token stop)
     : source(dataset),
       pool(backing),
       actual(loading.comparison()),
       counts(queue.counters ? std::move(queue.counters) : CompiledTransferWindow::active_.load()),
       observation(queue.observation),
       operation(stop) {
  if (!loading.valid_source_transfer()) throw std::invalid_argument("invalid compiled source transfer choice");
  if (!pool.available()) throw std::runtime_error("compiled source pool revoked");
  const bool strict = loading.source_transfer == SourceTransfer::DmaRequired;
  if (strict || loading.source_transfer == SourceTransfer::Auto) {
   if (!source.object())
    reason = "format 12 requires legacy transfer";
   else if (pool.backing().kind != gpu::SourceBacking::ExporterDmaBuf) {
    reason = pool.capability().reason;
    if (reason.empty()) reason = "no DMA exporter at application startup";
   } else {
    if (queue.compatible_shards) {
     const auto& object = *source.object();
     std::uint64_t seen{}, accepted{};
     for (const auto slot : source.eligible_slots()) {
      const auto shard = object.manifest().locations.at(object.membership().first + slot).shard;
      const auto bit = 1ULL << shard;
      if ((seen & bit) || !(queue.shards & bit)) continue;
      seen |= bit;
      auto probe = queue;
      probe.shards = bit;
      probe.compatible_shards = false;
      try {
       FileDmaReader candidate(source.object(), pool, FileDmaReader::application_consumer, probe);
       candidate.qualify(stop);
       accepted |= bit;
      } catch (const std::exception& error) {
       if (stop.stop_requested() || !pool.available()) throw;
       if (!reason.empty()) reason += "; ";
       reason += "shard " + std::to_string(shard) + ": " + error.what();
      }
     }
     if (!accepted) throw std::runtime_error("no compatible disk DMA shard: " + reason);
     queue.shards = accepted;
    }
    shards = queue.shards;
    // Only setup failures are eligible for explained Auto compatibility.
    // After the first qualification submission no data error is retried.
    try {
     disk = std::make_unique<FileDmaReader>(source.object(), pool, FileDmaReader::application_consumer, queue);
    } catch (const std::exception& error) {
     if (strict || queue.compatible_shards || !pool.available() || stop.stop_requested()) throw;
     reason = error.what();
    }
    if (disk) {
     disk->qualify(stop);
     actual = SourceTransfer::DmaRequired;
     return;
    }
   }
   if (strict) throw std::runtime_error("required disk DMA unavailable: " + reason);
  }
  if (source.raw()) raw.resize(source.header().image_stride / sizeof(float));
  if (actual == SourceTransfer::GdrCopy)
   pool.PrepareGdr();
  else if (actual != SourceTransfer::H2d)
   throw std::invalid_argument("invalid legacy source preference");
 }
 // The legacy writer and its sole reader share an exclusive grant. It is
 // never published as clean file-DMA cache content.
 TensorRead legacy(std::span<const TensorDraw> draws, std::span<TensorFragment> fragments, bool together) {
  std::array<gpu::DmaRequest, gpu::kDmaSlots> requests{};
  std::array<gpu::DeviceDmaPool::Lease, gpu::kDmaSlots> leases{};
  TensorRead result;
  for (const auto& draw : draws) {
   if (draw.payload != tensor::Payload::Image || draw.sample >= source.slot_count() || !source.eligible(static_cast<std::uint32_t>(draw.sample)))
    throw std::invalid_argument("invalid legacy compiled image selection");
   const auto length = source.header().image_stride;
   if (!length || length > gpu::kDmaSourceBytes || length % sizeof(float)) throw std::invalid_argument("legacy image exceeds source cap");
   if ((length + gpu::kDmaSlotBytes - 1) / gpu::kDmaSlotBytes > requests.size() - result.fragments) {
    if (together) throw FileDmaReader::SourceCapacity{};
    break;
   }
   for (unsigned offset = 0; offset < length; offset += gpu::kDmaSlotBytes) {
    const auto bytes = static_cast<unsigned>(std::min<std::size_t>(length - offset, gpu::kDmaSlotBytes));
    auto& fragment = fragments[result.fragments];
    fragment.relative = offset;
    fragment.draw = result.draws;
    requests[result.fragments++] = legacy_request(bytes, draw.sample, offset);
   }
   ++result.draws;
   if (!together) break;
  }
  const auto admission = pool.AcquireGroup(std::span(requests).first(result.fragments), std::span(leases).first(result.fragments));
  if (admission == gpu::DeviceDmaPool::Admission::Impossible) throw FileDmaReader::SourceCapacity{};
  if (admission == gpu::DeviceDmaPool::Admission::Pressure) return {};
  for (unsigned i = 0; i < result.fragments; ++i) fragments[i].lease = std::move(leases[i]);
  return result;
 }
 using Use = std::function_ref<void(std::span<const CompiledSlice>)>;
 unsigned wave(std::span<const TensorDraw> draws, cudaStream_t stream, Use consume, std::stop_token stop, bool together, bool speculative) {
  if (!stop.stop_possible()) stop = operation;
  if (draws.empty() || draws.size() > capacity) throw std::invalid_argument("invalid compiled source wave");
  std::array<TensorFragment, Wave::ranges> fragments{};
  TensorRead result;
  for (;;) {
   if (stop.stop_requested()) throw ReadCancelled();
   const auto observed = pool.progress();
   try {
    if (disk)
     result = together ? disk->read_group(draws, fragments, stop) : disk->read(draws, fragments, stop);
    else
     result = legacy(draws, fragments, together);
   } catch (const FileDmaReader::SourceCapacity&) {
    if (speculative) return 0;
    throw;
   }
   if (observation.issued) observation.issued(observation.context, result, result.controller_wait);
   if (counts && disk) {
    (source.raw() ? counts->raw : counts->file) += result.padded;
    counts->physical += result.physical;
    counts->hits += result.cache_hits;
    counts->aliases += result.repeats;
   }
   if (speculative && (!together || !result.draws)) return result.draws;
   if (result.draws) break;
   if (!pool.WaitProgress(observed, stop)) {
    if (stop.stop_requested()) throw ReadCancelled();
    throw std::runtime_error("compiled source revoked during pressure");
   }
  }
  std::array<CompiledSlice, capacity> slices{};
  std::array<gpu::DeviceDmaPool::Lease*, Wave::ranges> leases{};
  std::array<gpu::DmaAccess, Wave::ranges> access{};
  for (unsigned i = 0; i < result.fragments; ++i) {
   auto& fragment = fragments[i];
   const auto& key = fragment.lease.grant().request.key;
   const auto& draw = draws[fragment.draw];
   auto& slice = slices[fragment.draw];
   if (fragment.relative != slice.bytes || (draw.payload != tensor::Payload::Semantics && key.sample != draw.sample) || !key.useful_bytes || fragment.relative / gpu::kDmaSlotBytes >= gpu::kDmaSlots ||
       (slice.generation && key.generation != slice.generation))
    throw std::runtime_error("disjoint compiled image range mismatch");
   slice.sample = draw.sample;
   slice.generation = key.generation;
   slice.bytes += key.useful_bytes;
   if (draw.payload == tensor::Payload::Image) {
    slice.row_stride = source.header().image_width * sizeof(float);
    slice.plane_stride = slice.row_stride * source.header().image_height;
    if (disk && (slice.row_stride != fragment.sample.row_stride || slice.plane_stride != fragment.sample.plane_stride)) throw std::runtime_error("compiled image stride mismatch");
   }
   leases[i] = &fragment.lease;
  }
  for (unsigned i = 0; i < result.draws; ++i) {
   const auto expected = draws[i].payload == tensor::Payload::Image ? source.header().image_stride : FileDmaReader::extent(source.object()->select(draws[i].sample), draws[i].payload).useful;
   if (slices[i].bytes != expected) throw std::runtime_error("compiled range length differs from declared extent");
  }
  if (!pool.SubmitReaders(std::span(leases).first(result.fragments), std::span(access).first(result.fragments), stop)) throw ReadCancelled();
  std::exception_ptr primary;
  try {
   std::span<const float> host;
   std::unique_lock lock(issuer, std::defer_lock);
   if (!disk && source.raw()) lock.lock();
   for (unsigned i = 0; i < result.fragments; ++i) {
    const auto& fragment = fragments[i];
    auto& slice = slices[fragment.draw];
    auto* destination = reinterpret_cast<std::uint8_t*>(access[i].address);
    slice.fragments[fragment.relative / gpu::kDmaSlotBytes] = destination;
    if (!disk) {
     if (!fragment.relative) host = source.cpu_pixels(static_cast<unsigned>(slice.sample), raw, stop);
     if (host.empty()) throw ReadCancelled();
     auto bytes = std::as_bytes(host).subspan(fragment.relative, access[i].grant.request.key.useful_bytes);
     if (actual == SourceTransfer::GdrCopy)
      leases[i]->WriteGdr(0, bytes);
     else {
      gpu::ensure_cuda_ok(cudaMemcpyAsync(destination, bytes.data(), bytes.size(), cudaMemcpyHostToDevice, stream), "legacy compiled range H2D");
      if (source.raw()) gpu::ensure_cuda_ok(cudaStreamSynchronize(stream), "reuse raw CPU read buffer");
     }
     if (counts) counts->host += bytes.size();
    }
   }
   if (lock.owns_lock()) lock.unlock();
   if (observation.issued)
    for (unsigned i = 0; i < result.fragments; ++i) pool.ObserveConsumer(access[i].grant);
   consume(std::span(slices).first(result.draws));
  } catch (...) { primary = std::current_exception(); }
  try {
   if (!stream) gpu::ensure_cuda_ok(cudaStreamSynchronize(stream), "default-stream compiled reader completion");
   for (unsigned i = 0; i < result.fragments; ++i) {
    const gpu::DmaCompletion done{.original = true, .visible = true, .valid_payload = disk != nullptr};
    if (stream)
     leases[i]->CompleteAfter(reinterpret_cast<CUstream>(stream), done);
    else
     leases[i]->Complete(done);
   }
  } catch (...) {
   const auto settlement = std::current_exception();
   pool.Quarantine();
   if (!primary) throw;
   try {
    std::rethrow_exception(primary);
   } catch (const ReadCancelled&) { std::rethrow_exception(settlement); } catch (...) {
   }
  }
  if (primary) std::rethrow_exception(primary);
  return result.draws;
 }
};
void CompiledSourceReader::annotations(
 std::uint64_t sample, std::optional<std::uint64_t> donor, bool semantics, cudaStream_t stream, std::function_ref<void(const AnnotationSlices&)> consume, std::stop_token stop) {
 std::array<TensorDraw, 3> draws{{{sample, tensor::Payload::Numeric}}};
 unsigned count = 1;
 if (donor) draws[count++] = {*donor, tensor::Payload::Numeric};
 if (semantics) draws[count++] = {sample, tensor::Payload::Semantics};
 together(std::span(draws).first(count), stream, [&](std::span<const CompiledSlice> slices) {
  const auto& object = source().object();
  if (!object) throw std::runtime_error("stale numeric source");
  const auto generation = object->manifest().control.generation;
  const auto numeric = [&](const CompiledSlice& slice, const tensor::Selection& selected) -> NumericSlice {
   if (slice.generation != generation || slice.sample != selected.sample.sample_id) throw std::runtime_error("stale numeric source");
   const auto& row = selected.numeric.source;
   const auto layout = annotation_layout(row.instances, row.runs, row.joints);
   constexpr auto header = tensor::width<tensor::NumericIdentity>();
   if (slice.bytes != selected.targets.useful || slice.bytes != header + layout.used_bytes || !slice.complete()) throw std::runtime_error("invalid numeric annotation projection");
   return {
    slice, header, static_cast<unsigned>(header + layout.run_offset), static_cast<unsigned>(header + layout.joint_span_offset), static_cast<unsigned>(header + layout.joint_offset), row.instances,
    row.runs, row.joints
   };
  };
  const auto selected = object->select(sample);
  AnnotationSlices views{.source = numeric(slices.front(), selected)};
  if (donor) views.donor = *donor == sample ? views.source : numeric(slices[1], object->select(*donor));
  if (semantics) {
   const auto& table = slices.back();
   views.semantics = {table, tensor::semantic_layout, source().header().num_classes};
   if (table.generation != generation || table.sample != sample) throw std::runtime_error("stale semantic source");
   if (table.bytes != selected.semantics.useful || !views.semantics.valid()) throw std::runtime_error("invalid semantic annotation projection");
  }
  consume(views);
 }, stop);
}
void CompiledSourceReader::copy_output(const CompiledSlice& slice, std::span<float> destination, cudaStream_t stream) {
 if (destination.size_bytes() != slice.bytes || !slice.bytes || slice.bytes > gpu::kDmaSourceBytes) throw std::invalid_argument("invalid retained image output size");
 for (unsigned offset = 0; offset < slice.bytes; offset += gpu::kDmaSlotBytes)
  gpu::ensure_cuda_ok(
   cudaMemcpyAsync(destination.data() + offset / sizeof(float), slice.fragments[offset / gpu::kDmaSlotBytes], std::min(slice.bytes - offset, gpu::kDmaSlotBytes), cudaMemcpyDeviceToDevice, stream),
   "retain compiled image output");
}
gpu::DmaRequest CompiledSourceReader::legacy_request(unsigned bytes, std::uint64_t sample, unsigned offset) {
 return {
  {.generation = 1, .sample = sample, .extent = offset, .useful_bytes = bytes}, {{gpu::SourceLayout::Numeric, gpu::SourceChannels::Scalar, gpu::SourceElement::F32, bytes / 4, 1, bytes}, 0, bytes},
  (bytes + 15U) & ~15U, 16, gpu::DmaProducer::Cuda, false
 };
}
CompiledSourceReader::CompiledSourceReader(const CompiledDataset& source, gpu::DeviceDmaPool& pool, DataLoadingOptions loading, DiskQueue queue, std::stop_token stop)
    : state_(std::make_unique<State>(source, pool, loading, queue, stop)) {
 if (auto& counts = state_->counts) {
  if (state_->disk)
   ++(source.raw() ? counts->raw_readers : counts->file_readers);
  else
   ++(actual() == SourceTransfer::GdrCopy ? counts->gdr_readers : counts->h2d_readers);
  if (!reason().empty()) ++counts->compatibility;
 }
 std::lock_guard lock(State::admission_mutex);
 state_->registration = State::admissions.insert(State::admissions.end(), CompiledRoute{pool.context().device(), queue.rank, loading.source_transfer, actual(), source.raw(), reason().substr(0, 512)});
}
void CompiledSourceReader::observe_host_ingress(std::size_t bytes) const noexcept {
 if (state_->counts) state_->counts->host += bytes;
}
CompiledSourceReader::~CompiledSourceReader() {
 std::lock_guard lock(State::admission_mutex);
 State::admissions.erase(state_->registration);
}
std::vector<CompiledRoute> CompiledSourceReader::active_routes(std::size_t limit, bool& truncated) {
 std::lock_guard lock(State::admission_mutex);
 truncated = State::admissions.size() > limit;
 auto end = State::admissions.begin();
 std::advance(end, std::min(limit, State::admissions.size()));
 return {State::admissions.begin(), end};
}
const gpu::DmaBacking& CompiledSourceReader::backing() const noexcept { return state_->pool.backing(); }
void CompiledSourceReader::require_available() const {
 if (!state_->pool.available()) throw std::runtime_error("compiled source pool revoked");
 if (state_->disk) state_->disk->require_admitted();
}
SourceTransfer CompiledSourceReader::actual() const noexcept { return state_->actual; }
const std::string& CompiledSourceReader::reason() const noexcept { return state_->reason; }
const CompiledDataset& CompiledSourceReader::source() const noexcept { return state_->source; }
std::uint64_t CompiledSourceReader::admitted_shards() const noexcept { return state_->disk ? state_->shards : UINT64_MAX; }
bool CompiledSourceReader::admits(std::uint32_t sample) const {
 if (!state_->source.eligible(sample)) return false;
 if (!state_->disk || state_->shards == UINT64_MAX) return true;
 const auto selected = state_->source.object()->select(sample);
 const auto needed = (1ULL << selected.image.shard) | (1ULL << selected.targets.shard) | (1ULL << selected.semantics.shard);
 return (state_->shards & needed) == needed;
}
DiskResources CompiledSourceReader::resources() const noexcept {
 if (state_->disk) return state_->disk->resources();
 return {.raw_host_bytes = state_->raw.capacity() * sizeof(float), .raw_host_allocations = static_cast<unsigned>(state_->raw.capacity() != 0)};
}
void CompiledSourceReader::prefetch(std::span<const TensorDraw> draws, std::stop_token stop) {
 if (!state_->disk || draws.empty()) return;
 (void)state_->wave(draws.first(std::min<std::size_t>(draws.size(), capacity)), nullptr, [](std::span<const CompiledSlice>) {}, stop, false, true);
}
void CompiledSourceReader::visit(std::span<const TensorDraw> draws, cudaStream_t stream, Visitor consume, std::stop_token stop) {
 std::size_t first{};
 while (!draws.empty()) {
  const auto consumed = state_->wave(draws.first(std::min<std::size_t>(draws.size(), capacity)), stream, [&](std::span<const CompiledSlice> wave) {
   for (unsigned i = 0; i < wave.size(); ++i) consume(first + i, wave[i]);
  }, stop, false, false);
  first += consumed;
  draws = draws.subspan(consumed);
 }
}
void CompiledSourceReader::images(std::span<const std::uint32_t> samples, cudaStream_t stream, Visitor consume, std::stop_token stop) {
 std::array<TensorDraw, capacity> draws{};
 for (std::size_t first = 0; first < samples.size();) {
  const auto count = std::min(draws.size(), samples.size() - first);
  for (unsigned i = 0; i < count; ++i) draws[i] = {samples[first + i], tensor::Payload::Image};
  visit(std::span(draws).first(count), stream, [&](std::size_t i, const CompiledSlice& slice) { consume(first + i, slice); }, stop);
  first += count;
 }
}
void CompiledSourceReader::together(std::span<const TensorDraw> draws, cudaStream_t stream, State::Use consume, std::stop_token stop) { (void)group(draws, stream, consume, stop, false); }
unsigned CompiledSourceReader::prefix(std::span<const TensorDraw> draws, cudaStream_t stream, State::Use consume, std::stop_token stop) { return group(draws, stream, consume, stop, true); }
unsigned CompiledSourceReader::group(std::span<const TensorDraw> draws, cudaStream_t stream, State::Use consume, std::stop_token stop, bool optional) {
 if (draws.empty() || draws.size() > capacity) throw std::invalid_argument("invalid simultaneous draw count");
 std::array<TensorDraw, capacity> unique{};
 std::array<unsigned, capacity> index{};
 unsigned count{};
 for (unsigned i = 0; i < draws.size(); ++i) {
  unsigned match{};
  while (match < count) {
   if (unique[match].payload == draws[i].payload &&
       (unique[match].sample == draws[i].sample ||
        (state_->disk && draws[i].payload == tensor::Payload::Semantics && source().object()->select(draws[i].sample).semantics == source().object()->select(unique[match].sample).semantics)))
    break;
   ++match;
  }
  if (match == count) unique[count++] = draws[i];
  index[i] = match;
 }
 for (;;) {
  const auto issued = state_->wave(std::span(unique).first(count), stream, [&](std::span<const CompiledSlice> slices) {
   if (slices.size() != count) throw std::runtime_error("incomplete simultaneous source group");
   if (count == draws.size()) return consume(slices);
   std::array<CompiledSlice, capacity> alias{};
   for (unsigned i = 0; i < draws.size(); ++i) {
    alias[i] = slices[index[i]];
    alias[i].sample = draws[i].sample;
   }
   consume(std::span(alias).first(draws.size()));
  }, stop, true, optional && count > 1);
  if (issued) {
   if (state_->counts) state_->counts->aliases += draws.size() - count;
   return static_cast<unsigned>(draws.size());
  }
  --count;
  draws = draws.first(static_cast<std::size_t>(std::ranges::find(index, count) - index.begin()));
 }
}
}  // namespace mmltk::backend::data

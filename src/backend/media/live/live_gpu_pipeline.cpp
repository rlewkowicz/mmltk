#include "detail/live_gpu_pipeline.h"
#include "detail/live_gpu_publication.h"
#include "live_analysis_measurement.h"
#include "live_dispatch.h"
#include "live_measurement.h"
#include "src/backend/ml/runtime/analysis_activity.h"
#include "src/backend/ml/runtime/analysis_capture.h"
#include "src/backend/ml/runtime/analysis_provider.h"
#include "src/backend/ml/runtime/analysis_storage.h"
#include "src/backend/ml/runtime/backend_factory.h"
#include "src/backend/ml/runtime/detector_execution.h"
#include "src/common/math/checked_arithmetic.h"
#include "src/frameworks/reflection/reflection_metadata.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/gpu/image/image_failure.h"
#include "src/common/system/time_utils.h"
#include <cuda_runtime.h>
#include <cuda.h>
#include <cstring>
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <meta>
#include <array>
#include <cmath>
#include <cstdlib>
#include <exception>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
namespace mmltk::backend::media::live {
namespace runtime = ml::runtime;
namespace raster = imaging::raster;
namespace {
using common::system::steady_clock_now_ns;
using gpu::ensure_cuda_ok;
struct Graph {
 cudaGraph_t value{};
 Graph() = default;
 Graph(const Graph&) = delete;
 ~Graph() {
  if (value) static_cast<void>(cudaGraphDestroy(value));
 }
 void Record(cudaStream_t stream, auto submit) {
  ensure_cuda_ok(cudaStreamBeginCapture(stream, cudaStreamCaptureModeThreadLocal), "begin Live graph capture");
  std::exception_ptr error;
  try {
   submit();
  } catch (...) { error = std::current_exception(); }
  const auto ended = cudaStreamEndCapture(stream, &value);
  const auto cleanup = ended == cudaSuccess ? std::exception_ptr{} : std::make_exception_ptr(runtime::CudaOperationError(ended, "end Live graph capture"));
  runtime::finish_capture(error, cleanup, runtime::runtime_physical_failure);
 }
 cudaGraphNode_t append(cudaGraph_t child, std::span<const cudaGraphNode_t> after = {}) {
  cudaGraphNode_t node{};
  ensure_cuda_ok(cudaGraphAddChildGraphNode(&node, value, after.data(), after.size(), child), "join Live graph branch");
  return node;
 }
};
// Instantiation remains authoritative for peer access, memory kinds, device
// runtime calls and engine plugin restrictions inside otherwise legal nodes.
struct CapturedCopies {
 std::uint64_t total{}, input{};
 std::span<const runtime::AnalysisInput> bindings;
 void include(const cudaMemcpy3DParms& copy) {
  const auto bytes = copy.extent.width * copy.extent.height * copy.extent.depth;
  total += bytes;
  for (const auto& binding : bindings) {
   const auto base = reinterpret_cast<std::uintptr_t>(binding.tensor.device_data);
   for (const auto* data : {copy.srcPtr.ptr, copy.dstPtr.ptr}) {
    const auto pointer = reinterpret_cast<std::uintptr_t>(data);
    if (pointer >= base && pointer - base < binding.tensor.capacity_bytes) {
     input += bytes;
     return;
    }
   }
  }
 }
};
std::string unsupported_node(cudaGraph_t graph, CapturedCopies* copies = nullptr) {
 std::size_t count{};
 ensure_cuda_ok(cudaGraphGetNodes(graph, nullptr, &count), "count Live graph nodes");
 if (!count) throw std::runtime_error("Empty selected detection graph");
 std::vector<cudaGraphNode_t> nodes(count);
 ensure_cuda_ok(cudaGraphGetNodes(graph, nodes.data(), &count), "read Live graph nodes");
 for (const auto node : nodes) {
  cudaGraphNodeType type{};
  ensure_cuda_ok(cudaGraphNodeGetType(node, &type), "read Live graph node type");
  switch (type) {
   case cudaGraphNodeTypeKernel:
   case cudaGraphNodeTypeMemset: break;
   case cudaGraphNodeTypeMemcpy: {
    cudaMemcpy3DParms copy{};
    ensure_cuda_ok(cudaGraphMemcpyNodeGetParams(node, &copy), "inspect Live graph copy");
    if (copy.srcArray || copy.dstArray || (copy.kind != cudaMemcpyDeviceToDevice && copy.kind != cudaMemcpyDefault)) return "Selected detection graph uses a CUDA array or host copy";
    if (copy.kind == cudaMemcpyDefault)
     for (const auto* address : {copy.srcPtr.ptr, copy.dstPtr.ptr}) {
      cudaPointerAttributes memory{};
      ensure_cuda_ok(cudaPointerGetAttributes(&memory, address), "classify captured copy");
      if (memory.type != cudaMemoryTypeDevice) return "Selected detection graph requires non-device copy storage";
     }
    if (copies) copies->include(copy);
    break;
   }
   case cudaGraphNodeTypeGraph: {
    cudaGraph_t child{};
    ensure_cuda_ok(cudaGraphChildGraphNodeGetGraph(node, &child), "inspect child detection graph");
    auto reason = unsupported_node(child, copies);
    if (!reason.empty()) return reason;
    break;
   }
   default: return "Ineligible CUDA graph node type " + std::to_string(static_cast<int>(type));
  }
 }
 return {};
}
bool declined(cudaError_t status, const char* operation, std::string& reason) {
 if (status == cudaSuccess) return false;
 if (status != cudaErrorNotSupported && status != cudaErrorStreamCaptureUnsupported) ensure_cuda_ok(status, operation);
 const auto pending = cudaGetLastError();
 if (pending != status) ensure_cuda_ok(pending, operation);
 reason = std::string(operation) + " failed with " + cudaGetErrorName(status);
 return true;
}
}  // namespace
struct LiveGpuPipeline::Execution {
 std::vector<runtime::CapturedAnalysis> branches;
 cudaGraphExec_t complete{}, publisher{};
 bool device{}, compared{}, attempted{};
 LiveQualification qualification{};
 std::uint64_t copies{}, input_copies{};
 std::string reason;
 cudaError_t Close() noexcept {
  for (auto* handle : {&publisher, &complete}) {
   if (*handle) {
    const auto status = cudaGraphExecDestroy(*handle);
    if (status != cudaSuccess) return status;
    *handle = nullptr;
   }
  }
  branches.clear();
  return cudaSuccess;
 }
};
LiveGpuPipeline::LiveGpuPipeline() = default;
LiveGpuPipeline::~LiveGpuPipeline() { static_cast<void>(Close()); }
cudaError_t LiveGpuPipeline::Close() noexcept {
 for (auto& slot : slots_)
  if (slot) {
   const auto status = slot->Close();
   if (status != cudaSuccess) return status;
  }
 slots_.clear();
 selected_ = nullptr;
 for (auto& event : observed_)
  if (event) {
   const auto status = cudaEventDestroy(event);
   if (status != cudaSuccess) return status;
   event = nullptr;
  }
 for (auto* event : {&ready_, &begin_, &end_})
  if (*event) {
   const auto status = cudaEventDestroy(*event);
   if (status != cudaSuccess) return status;
   *event = nullptr;
  }
 if (device_) {
  const auto status = cudaFree(device_);
  if (status != cudaSuccess) return status;
  device_ = nullptr;
 }
 if (storage_) {
  const auto status = storage_->ReleaseSettled();
  if (status != CUDA_SUCCESS) return static_cast<cudaError_t>(status);
  storage_.reset();
  host_ = nullptr;
 }
 generation_ = 0;
 admission_owner_.reset();
 admission_ = nullptr;
 facts_ = {};
 inputs_ = {};
 return cudaSuccess;
}
void LiveGpuPipeline::Resize(bool nearest, bool combined) {
 auto configuration = plan_;
 if (!combined) configuration.count = 1;
 for (unsigned i = 0; i < plan_.count; i += configuration.count) {
  const auto status = raster::launch_planar_crops(
   &device_->frame.source, configuration, device_->crops + i, reinterpret_cast<std::uintptr_t>(main_), nearest ? raster::PlanarSampling::Nearest : raster::PlanarSampling::Bilinear);
  ensure_cuda_ok(static_cast<cudaError_t>(status), "prepare final Live tensors");
 }
}
void LiveGpuPipeline::Tune() {
 // Equal work on the very same leased image. This one-time choice is made
 // before any inference reader can begin consuming the destinations.
 float best = std::numeric_limits<float>::max();
 resize_times_ = {};
 comparison_ = LiveDispatchComparison::Automatic;
 if (const char* comparison = std::getenv("MMLTK_LIVE_DISPATCH_COMPARISON"))
  comparison_ = frameworks::reflection::try_enum_from_name<LiveDispatchComparison>(comparison).value_or(LiveDispatchComparison::Automatic);
 for (bool nearest : {true, false})
  for (bool combined : {true, false}) {
   if (!combined && plan_.count == 1) continue;
   Resize(nearest, combined);
   ensure_cuda_ok(cudaEventRecord(begin_, main_), "start Live input comparison");
   for (unsigned i = 0; i < 4; ++i) Resize(nearest, combined);
   ensure_cuda_ok(cudaEventRecord(end_, main_), "end Live input comparison");
   ensure_cuda_ok(cudaEventSynchronize(end_), "settle Live input comparison");
   float ms{};
   ensure_cuda_ok(cudaEventElapsedTime(&ms, begin_, end_), "time Live input comparison");
   resize_times_[(nearest ? 0 : 2) + (combined ? 0 : 1)] = std::llround(ms * 250000.0);
   if (ms < best) {
    best = ms;
    combined_ = combined;
    nearest_ = nearest;
   }
  }
 // Matched comparisons hold sampling and fusion constant across processes.
 if (comparison_ != LiveDispatchComparison::Automatic) combined_ = nearest_ = true;
}
bool LiveGpuPipeline::Prepare(
 const DeviceFrameLease& source, std::uint64_t generation, std::size_t slot, std::span<const Provider> providers, std::span<const cudaStream_t> streams, std::span<Annotation> annotations) {
 installed_ = false;
 publishing_ = false;
 measuring_ = false;
 submitted_ns_ = 0;
 descriptor_bytes_ = 0;
 if (!source) throw std::invalid_argument("Missing Live frame lease");
 const auto& frame = *source;
 if (providers.empty() || providers.size() != annotations.size() || providers.size() > maximum || streams.size() < providers.size()) throw std::invalid_argument("Invalid Live analysis branch count");
 if (!generation_) ensure_cuda_ok(Close(), "retire incomplete Live configuration");
 main_ = streams.front();
 selected_ = nullptr;
 if (generation_ == generation && !host_) return false;
 const bool retained = host_ && generation_ == generation && plan_.count == providers.size() && frame.pitch_bytes == plan_.pitch && frame.width == plan_.width && frame.height == plan_.height &&
                       frame.clean_order == plan_.order;
 if (!retained) {
  Transform transform{.pitch = frame.pitch_bytes, .width = frame.width, .height = frame.height, .count = static_cast<unsigned>(providers.size()), .order = frame.clean_order};
  std::array<Crop, maximum> crops{};
  for (std::size_t i = 0; i < providers.size(); ++i) {
   auto& binding = inputs_[i];
   const auto previous = binding.tensor.device_data;
   binding = providers[i]->AcquireInput(reinterpret_cast<std::uintptr_t>(main_));
   const auto& input = binding.tensor;
   if (!input.device_data) {
    if (storage_) ensure_cuda_ok(Close(), "retire changed provider configuration");
    generation_ = generation;
    facts_ = {.reason = "Provider owns preprocessing"};
    return false;
   }
   if (auto* activity = runtime::AnalysisActivity::current) activity->input_binding_changes += previous != input.device_data;
   const auto& shape = input.shape;
   const auto resolution = shape.extents[2];
   if (resolution <= 0 || resolution > UINT32_MAX || shape != runtime::RuntimeShape{4, {1, 3, resolution, resolution}} ||
       (input.element_type != runtime::RuntimeElementType::Float16 && input.element_type != runtime::RuntimeElementType::Float32))
    throw std::invalid_argument("Unsupported Live final tensor dimensions or type");
   if (!i) {
    transform.target = static_cast<unsigned>(resolution);
    transform.type = input.element_type == runtime::RuntimeElementType::Float16 ? raster::PlanarRgbType::Float16 : raster::PlanarRgbType::Float32;
    std::ranges::copy(binding.mean, transform.mean);
    std::ranges::copy(binding.stddev, transform.stddev);
   } else if (shape != inputs_[0].tensor.shape || input.element_type != inputs_[0].tensor.element_type || binding.mean != inputs_[0].mean || binding.stddev != inputs_[0].stddev)
    throw std::invalid_argument("Live engine input contracts differ");
   const auto& region = annotations[i].source_region;
   crops[i] = {region.x, region.y, region.width, region.height, input.device_data, input.capacity_bytes};
  }
  if (!frame.valid() || frame.pixel_stride() != 3) throw std::invalid_argument("Invalid Live source generation");
  const auto active = std::span(crops).first(providers.size());
  // The source address remains per-publication. All other inputs and
  // placements are immutable under the worker configuration generation.
  if (!raster::valid_planar_crops(transform, active)) throw std::invalid_argument("Live input does not fit its final tensor bindings");
  for (auto& existing : slots_)
   if (existing) ensure_cuda_ok(existing->Close(), "retire previous Live graph");
  slots_.clear();
  generation_ = 0;
  if (!storage_) {
   storage_ = gpu::PinnedHostBuffer::ForCurrentDevice();
   storage_->ensure_bytes(sizeof(Control));
   if (auto* activity = runtime::AnalysisActivity::current) ++activity->control_registrations;
   host_ = std::construct_at(static_cast<Control*>(storage_->data()));
   ensure_cuda_ok(cudaMalloc(&device_, sizeof(Control)), "reserve Live input descriptors");
   if (auto* activity = runtime::AnalysisActivity::current) ++activity->control_allocations;
   ensure_cuda_ok(cudaEventCreateWithFlags(&ready_, cudaEventDisableTiming), "create Live input dependency");
   ensure_cuda_ok(cudaEventCreate(&begin_), "create Live start event");
   ensure_cuda_ok(cudaEventCreate(&end_), "create Live end event");
  }
  plan_ = transform;
  if (!SeparateInputs(frame)) throw std::invalid_argument("Live input overlaps source storage");
  observing_ = performance::GpuMeasurement::configured() != nullptr;
  if (observing_) {
   observed_device_ = {};
   CUdevice ordinal{};
   CUuuid uuid{};
   if (cuCtxGetDevice(&ordinal) == CUDA_SUCCESS && cuDeviceGetUuid(&uuid, ordinal) == CUDA_SUCCESS &&
       cuDeviceGetName(observed_device_.name.data(), static_cast<int>(observed_device_.name.size()), ordinal) == CUDA_SUCCESS) {
    observed_device_.ordinal = ordinal;
    std::memcpy(observed_device_.uuid.data(), uuid.bytes, sizeof(uuid.bytes));
   }
  }
  std::ranges::copy(active, host_->crops);
  host_->frame = {reinterpret_cast<const std::uint8_t*>(frame.pixels), frame.arrival.session, frame.arrival.ordinal, generation};
  ensure_cuda_ok(cudaStreamWaitEvent(main_, frame.ready), "order Live setup after source");
  ensure_cuda_ok(cudaMemcpyAsync(device_, host_, sizeof(Control), cudaMemcpyHostToDevice, main_), "install Live input descriptors");
  if (auto* activity = runtime::AnalysisActivity::current) activity->descriptor_upload_bytes += sizeof(Control);
  Tune();
  generation_ = generation;
  installed_ = true;
 } else if (!frame.valid() || frame.pixel_stride() != 3 || !SeparateInputs(frame))
  throw std::invalid_argument("Invalid Live source generation");
 if (slot >= slots_.size()) slots_.resize(slot + 1);
 auto& current = slots_[slot];
 if (!current) {
  current = std::make_unique<Execution>();
  try {
   try {
    Install(*current, providers, annotations);
   } catch (const gpu::CudaError& error) {
    if (error.status() != cudaErrorStreamCaptureUnsupported) throw;
    const auto original = std::current_exception();
    try {
     const auto pending = cudaGetLastError();
     if (pending != cudaErrorStreamCaptureUnsupported && pending != cudaErrorStreamCaptureInvalidated) ensure_cuda_ok(pending, "inspect unsupported Live capture");
     for (const auto stream : streams) ensure_cuda_ok(cudaStreamSynchronize(stream), "settle declined Live capture");
     ensure_cuda_ok(current->Close(), "discard declined Live capture");
    } catch (...) { throw gpu::ImageStreamExecutionFailure(original, std::current_exception()); }
    current->reason = error.what();
   }
   if (!current->complete && observing_)
    for (unsigned i = 0; i < plan_.count; ++i)
     if (!observed_[i]) ensure_cuda_ok(cudaEventCreateWithFlags(&observed_[i], cudaEventDisableTiming), "observe Live crop");
   selected_ = current.get();
  } catch (...) {
   generation_ = 0;
   throw;
  }
  installed_ = true;
 }
 selected_ = current.get();
 if (selected_->publisher && !selected_->attempted && Independent(source)) {
  try {
   Compare(frame);
  } catch (...) {
   generation_ = 0;
   throw;
  }
  selected_->attempted = true;
  installed_ = true;
 }
 facts_.qualification = selected_->qualification;
 facts_.nearest = nearest_;
 facts_.combined = combined_;
 facts_.device_launched = false;
 facts_.device_eligible = selected_->publisher && selected_->compared && Independent(source);
 if (selected_->publisher && !Independent(source)) {
  facts_.reason = frame.publication ? "Source cannot grant independent analysis retirement" : "No retained producer-ready generation";
  facts_.qualification = LiveQualification::Unsupported;
 } else
  facts_.reason.assign(selected_->reason, 0, 200);
 return true;
}
void LiveGpuPipeline::Install(Execution& result, std::span<const Provider> providers, std::span<Annotation> annotations) {
 for (std::size_t i = 0; i < providers.size(); ++i) {
  auto output = annotations[i];
  if (performance::AnalysisMeasurement::configured()) output.ranking.emplace();
  auto& branch = result.branches.emplace_back(providers[i]->Capture(inputs_[i], std::move(output)));
  if (!branch.refusal.empty()) {
   result.reason = std::move(branch.refusal);
   result.branches.clear();
   return;
  }
  if (!branch.inference || !branch.selection || !branch.scratch || !branch.product.count.pending() || !branch.product.count.valid(branch.product.value_capacity) ||
      branch.product.source_region != annotations[i].source_region || branch.product.value_capacity != annotations[i].value_capacity)
   throw std::runtime_error("Incomplete Live selected detection bindings");
  for (const auto definition : {branch.inference, branch.selection}) {
   result.reason = unsupported_node(reinterpret_cast<cudaGraph_t>(definition));
   if (!result.reason.empty()) {
    // A captured host dependency may borrow CPU storage. Run the ordinary
    // provider instead of cloning any such node into retained execution.
    result.branches.clear();
    return;
   }
  }
 }
 Graph graph;
 ensure_cuda_ok(cudaGraphCreate(&graph.value, 0), "create Live graph");
 Graph input;
 input.Record(main_, [&] {
  Resize(nearest_, combined_);
  ensure_cuda_ok(detail::stamp_frame(&device_->forward_begin, main_), "stamp Live forward start");
 });
 const auto start = graph.append(input.value);
 std::array<cudaGraphNode_t, maximum> ends{};
 for (std::size_t i = 0; i < result.branches.size(); ++i) {
  const auto& branch = result.branches[i];
  auto forward = graph.append(reinterpret_cast<cudaGraph_t>(branch.inference), {&start, 1});
  Graph stop;
  stop.Record(main_, [&] { ensure_cuda_ok(detail::stamp_frame(device_->forward_end + i, main_), "stamp Live forward completion"); });
  const auto boundary = graph.append(stop.value, {&forward, 1});
  auto selected = graph.append(reinterpret_cast<cudaGraph_t>(branch.selection), {&boundary, 1});
  if (observing_) {
   Graph observation;
   observation.Record(main_, [&] { ensure_cuda_ok(detail::stamp_frame(device_->ends + i, main_, nullptr, nullptr, &device_->frame.observe), "end crop GPU observation"); });
   selected = graph.append(observation.value, {&selected, 1});
  }
  ends[i] = selected;
 }
 Graph done;
 done.Record(main_, [&] { ensure_cuda_ok(detail::complete_frame(&device_->frame, main_), "capture Live product completion"); });
 graph.append(done.value, std::span(ends).first(providers.size()));
 CapturedCopies copies{.bindings = std::span(inputs_).first(providers.size())};
 result.reason = unsupported_node(graph.value, observing_ ? &copies : nullptr);
 result.copies = copies.total;
 result.input_copies = copies.input;
 if (result.reason.empty() && !declined(cudaGraphInstantiate(&result.complete, graph.value, cudaGraphInstantiateFlagDeviceLaunch), "instantiate device detection", result.reason)) {
  if (!declined(cudaGraphUpload(result.complete, main_), "upload device detection", result.reason)) {
   Graph publish;
   publish.Record(main_, [&] { ensure_cuda_ok(detail::dispatch_frame(&device_->frame, generation_, result.complete, main_), "capture source publication"); });
   if (!declined(cudaGraphInstantiate(&result.publisher, publish.value, cudaGraphInstantiateFlagDeviceLaunch), "instantiate source publication", result.reason) &&
       declined(cudaGraphUpload(result.publisher, main_), "upload source publication", result.reason)) {
    ensure_cuda_ok(cudaGraphExecDestroy(result.publisher), "retire unsupported publisher");
    result.publisher = nullptr;
   }
  }
 }
 if (!result.publisher && result.complete) {
  ensure_cuda_ok(cudaStreamSynchronize(main_), "retire device upload");
  ensure_cuda_ok(cudaGraphExecDestroy(result.complete), "discard device-only instance");
  result.complete = nullptr;
 }
 if (!result.complete && declined(cudaGraphInstantiate(&result.complete, graph.value, 0), "instantiate host detection", result.reason)) {
  result.branches.clear();
  return;
 }
 ensure_cuda_ok(cudaStreamSynchronize(main_), "settle Live graph uploads");
 // A successful upload permits comparison only. Admission additionally
 // requires the source contract and a settled device-generated product.
}
bool LiveGpuPipeline::Captured() const noexcept { return selected_ && selected_->complete; }
bool LiveGpuPipeline::CanPublish(const DeviceFrameLease& source) const noexcept { return Captured() && selected_->device && Independent(source); }
bool LiveGpuPipeline::SeparateInputs(const DeviceFrameView& frame) const noexcept {
 // Input storage is retained but the physical source allocation changes
 // with every publication. Reject even a partial overlap with that grant.
 for (const auto& input : std::span(inputs_).first(plan_.count)) {
  const auto address = reinterpret_cast<std::uintptr_t>(input.tensor.device_data);
  if (address >= frame.allocation_base ? address - frame.allocation_base < frame.allocation_bytes : frame.allocation_base - address < input.tensor.capacity_bytes) return false;
 }
 return true;
}
bool LiveGpuPipeline::Independent(const DeviceFrameLease& source) const noexcept {
 // Pool-backed publications retain the independent grant. On ordinary
 // ingress the checkout itself retains the dedicated allocation, stream
 // and event. The slot owner cannot reacquire either until the last read.
 if (!source || !source.use_count()) return false;
 const auto& frame = *source;
 return frame.publication && frame.admission && frame.admission_owner && frame.valid() && (!frame.source || frame.source->lease.independently_charged()) && frame.stream && !frame.short_frame &&
        frame.pixel_stride() == 3 && frame.width == plan_.width && frame.height == plan_.height && frame.pitch_bytes == plan_.pitch && frame.clean_order == plan_.order && frame.arrival.session &&
        frame.arrival.ordinal && frame.stream != main_ && SeparateInputs(frame);
}
std::uint64_t LiveGpuPipeline::Fingerprint() {
 ensure_cuda_ok(cudaMemsetAsync(&device_->fingerprint, 0, sizeof(device_->fingerprint), main_), "begin Live qualification");
 for (const auto& branch : selected_->branches) {
  auto product = branch.product;
  product.count.SettleAfterCompletion(product.value_capacity);
  if (!product.valid_planes(runtime::AnalysisPlaneUse::Initialized)) throw std::runtime_error("Invalid Live qualification planes");
  auto append = [&](const void* data, std::size_t size) { ensure_cuda_ok(detail::fingerprint(data, size, &device_->fingerprint, main_), "compare selected detection plane"); };
  append(branch.product.count.device_view(), sizeof(std::int64_t));
  runtime::visit_analysis_planes(product, [&]<std::meta::info>(runtime::AnalysisPlaneRule rule, const runtime::AnalysisDeviceBuffer& plane) {
   using enum runtime::AnalysisPlaneHead;
   if ((rule.head == Proposals && !product.proposals_available) || (rule.head == Masks && !product.masks_available) || (rule.head == Keypoints && !product.keypoints_available)) return;
   const auto bytes = plane.shape.bytes(plane.element_type, product.count.value());
   if (bytes) append(reinterpret_cast<const void*>(plane.address), bytes);
  });
 }
 ensure_cuda_ok(cudaMemcpyAsync(&host_->fingerprint, &device_->fingerprint, sizeof(host_->fingerprint), cudaMemcpyDeviceToHost, main_), "read qualification fingerprint");
 ensure_cuda_ok(cudaStreamSynchronize(main_), "settle qualification fingerprint");
 return host_->fingerprint;
}
void LiveGpuPipeline::Compare(const DeviceFrameView& frame) {
 // Warm and time both entry points on exactly the same immutable reader,
 // complete graph and selected planes. Never mix a change of sampler with
 // the dispatch comparison. Read and verify the issued ordinal every time.
 auto run = [&](bool device) {
  ensure_cuda_ok(cudaEventRecord(begin_, main_), "start Live dispatch qualification");
  if (device) {
   // Replay qualification uses a private producer word. It cannot consume
   // or overwrite an ingress opportunity and never counts as a Live issue.
   Arm(&device_->comparison, frame.arrival.session, 0);
   ensure_cuda_ok(detail::produce_frame(&device_->replay, {&device_->comparison, reinterpret_cast<const std::uint8_t*>(frame.pixels), frame.arrival.session, frame.arrival.ordinal}, false, main_),
    "replay admitted generation");
   Consume(frame, &device_->replay);
  } else
   Publish(frame);
  ensure_cuda_ok(cudaEventRecord(end_, main_), "end Live dispatch qualification");
  if (!Settle(device)) throw std::runtime_error("Live qualification failed to consume the source generation");
  float elapsed{};
  ensure_cuda_ok(cudaEventElapsedTime(&elapsed, begin_, end_), "time Live dispatch qualification");
  return elapsed;
 };
 run(false);
 const auto expected = Fingerprint();
 try {
  run(true);
 } catch (const runtime::CudaOperationError& error) {
  // Settle has already proved parent-stream completion. A rejected child
  // launch is a capability result only during this initial qualification.
  if (error.status() != host_->frame.status || !declined(host_->frame.status, "device detection launch", selected_->reason)) throw;
  return;
 }
 if (Fingerprint() != expected) {
  selected_->qualification = LiveQualification::ParityFailure;
  selected_->reason = "Device-generated selected output differs from the matched host graph";
  return;
 }
 float host{}, generated{};
 for (unsigned i = 0; i < 3; ++i) {
  if (i % 2) generated += run(true);
  host += run(false);
  if (!(i % 2)) generated += run(true);
 }
 selected_->compared = true;
 selected_->device = generated <= host;
 selected_->qualification = selected_->device ? LiveQualification::Matched : LiveQualification::Slower;
 // The performance workload can select either qualified entry point for
 // matched windows. Neither observation nor a browser command changes this.
 switch (comparison_) {
  case LiveDispatchComparison::Host:
   selected_->device = false;
   selected_->reason = "Matched host dispatch comparison";
   return;
  case LiveDispatchComparison::Device: selected_->device = true; break;
  case LiveDispatchComparison::Automatic: break;
 }
 if (!selected_->device) selected_->reason = "Device-generated detection was slower than the same host graph";
}
void LiveGpuPipeline::Arm(detail::DeviceFrameAdmission* admission, std::uint64_t session, std::uint64_t after) {
 static std::atomic_ullong serial{1};
 ticket_ = serial.fetch_add(1, std::memory_order_relaxed);
 admission_ = admission;
 ensure_cuda_ok(detail::arm_frame(&device_->frame, admission, ticket_, session, after, generation_, main_), "arm retained Live execution");
}
void LiveGpuPipeline::Arm(const DeviceFrameLease& prior) {
 if (!CanPublish(prior)) throw std::logic_error("Cannot arm an unqualified Live execution");
 admission_owner_ = prior->admission_owner;
 Arm(prior->admission, prior->arrival.session, prior->arrival.ordinal);
}
void LiveGpuPipeline::Withdraw() {
 if (!admission_) return;
 ensure_cuda_ok(detail::withdraw_frame(admission_, ticket_, main_), "withdraw Live admission");
 ensure_cuda_ok(cudaStreamSynchronize(main_), "retire withdrawn Live admission");
 admission_ = nullptr;
 admission_owner_.reset();
}
template <std::size_t Offset, std::size_t Bytes>
void LiveGpuPipeline::Upload(const DeviceFrameView& frame, const char* wait, const char* copy) {
 static_assert(Offset < sizeof(host_->frame) && Bytes > 0 && Bytes <= sizeof(host_->frame) - Offset);
 ensure_cuda_ok(cudaStreamWaitEvent(main_, frame.ready), wait);
 if (measuring_) ensure_cuda_ok(detail::stamp_frame(&device_->start, main_, frame.visibility_stamp, &device_->visible), "start Live GPU observation");
 auto* target = reinterpret_cast<std::byte*>(&device_->frame) + Offset;
 const auto* source = reinterpret_cast<const std::byte*>(&host_->frame) + Offset;
 ensure_cuda_ok(cudaMemcpyAsync(target, source, Bytes, cudaMemcpyHostToDevice, main_), copy);
 if (measuring_) descriptor_bytes_ = Bytes;
}
void LiveGpuPipeline::Publish(const DeviceFrameView& frame) {
 expected_ = {nullptr, reinterpret_cast<const std::uint8_t*>(frame.pixels), frame.arrival.session, frame.arrival.ordinal};
 host_->frame = {expected_.source, expected_.session, expected_.ordinal, generation_};
 host_->frame.observe = measuring_;
 Upload<0, sizeof(host_->frame)>(frame, "wait for published Live source", "publish Live source address");
 ensure_cuda_ok(cudaGraphLaunch(selected_->complete, main_), "submit host Live graph");
}
void LiveGpuPipeline::Consume(const DeviceFrameView& frame, const detail::DeviceFrameGeneration* publication) {
 expected_ = {admission_, reinterpret_cast<const std::uint8_t*>(frame.pixels), frame.arrival.session, frame.arrival.ordinal, ticket_};
 // The host grants access to an immutable publication only. Identity,
 // pixels, the observed opportunity and newest-ready ordering come from
 // the producer kernel. No descriptor supplied here can start detection.
 host_->frame.publication = publication;
 host_->frame.observe = measuring_;
 constexpr auto offset = offsetof(detail::DeviceFrameContinuation, publication);
 Upload<offset, sizeof(host_->frame) - offset>(frame, "consume independent Live read", "grant producer generation");
 ensure_cuda_ok(cudaGraphLaunch(selected_->publisher, main_), "publish complete source");
}
void LiveGpuPipeline::SourceReady(const DeviceFrameLease& source) {
 if (!source || !admission_ || !selected_->publisher) throw std::logic_error("Missing retained producer subscription");
 publishing_ = true;
 measuring_ = observing_ && performance::LiveMeasurement::configured()->selected_window();
 const auto started = measuring_ ? steady_clock_now_ns() : 0;
 // Deliver withdrawn/incompatible reads as null publications, so the
 // reserved consumer still receives its exact cancellation receipt.
 Consume(*source, Independent(source) && source->admission == admission_ ? source->publication : nullptr);
 if (measuring_) submitted_ns_ = steady_clock_now_ns() - started;
}
void LiveGpuPipeline::Submit(const DeviceFrameView& frame, std::span<const cudaStream_t> streams) {
 measuring_ = observing_ && performance::LiveMeasurement::configured()->selected_window();
 const auto started = measuring_ ? steady_clock_now_ns() : 0;
 publishing_ = false;
 if (Captured()) {
  Publish(frame);
  // Work already waiting at admission uses the host entry point.
 } else {
  branch_start_ns_ = started;
  host_->frame.source = reinterpret_cast<const std::uint8_t*>(frame.pixels);
  Upload<offsetof(detail::DeviceFrameContinuation, source), sizeof(host_->frame.source)>(frame, "order Live input after producer", "publish Live input pointer");
  Resize(nearest_, combined_);
  ensure_cuda_ok(cudaEventRecord(ready_, main_), "publish final Live inputs");
  for (auto lane : streams.first(plan_.count))
   if (lane != main_) ensure_cuda_ok(cudaStreamWaitEvent(lane, ready_), "order crop reader after Live preparation");
 }
 if (measuring_) submitted_ns_ = steady_clock_now_ns() - started;
}
bool LiveGpuPipeline::Settle(bool device) {
 using enum detail::DeviceFrameDisposition;
 for (const auto& branch : selected_->branches) ensure_cuda_ok(static_cast<cudaError_t>(branch.EnqueueCountReadback(reinterpret_cast<std::uintptr_t>(main_))), "read selected Live count");
 const auto bytes = measuring_ ? offsetof(Control, crops) : offsetof(Control, visible);
 ensure_cuda_ok(cudaMemcpyAsync(host_, device_, bytes, cudaMemcpyDeviceToHost, main_), "read Live execution receipt");
 if (auto* activity = runtime::AnalysisActivity::current) activity->receipt_readback_bytes += bytes;
 ensure_cuda_ok(cudaStreamSynchronize(main_), "settle generated Live graph");
 const auto& receipt = host_->frame;
 if (receipt.status != cudaSuccess) throw runtime::CudaOperationError(receipt.status, "device detection launch");
 if (receipt.configuration != generation_ || (device && (receipt.ticket != expected_.ticket || receipt.admission != expected_.admission)))
  throw std::runtime_error("Mismatched Live execution admission");
 if (device && !receipt.issued && !receipt.completed && (receipt.disposition == Cancelled || receipt.disposition == Superseded)) return false;
 if (receipt.disposition != Completed || receipt.source != expected_.source || receipt.session != expected_.session || receipt.ordinal != expected_.ordinal || receipt.completed != expected_.ordinal ||
     receipt.issued != (device ? expected_.ordinal : 0))
  throw std::runtime_error("Live detection graph returned a mismatched source receipt");
 return true;
}
runtime::DetectorExecution LiveGpuPipeline::Finish(std::span<Annotation> annotations) {
 // Both captured entries use the same forward boundaries. This trailing
 // correlation never precedes or authorizes any GPU detection work.
 ensure_cuda_ok(detail::stamp_frame(&device_->correlation, main_), "correlate Live forward clock");
 runtime::DetectorExecution::Stamp(reinterpret_cast<std::uintptr_t>(main_), host_anchor_);
 const bool completed = Settle(publishing_);
 if (publishing_ && !completed) {
  Withdraw();
  return {};
 }
 admission_ = nullptr;
 admission_owner_.reset();
 facts_.device_launched = publishing_;
 for (std::size_t i = 0; i < annotations.size(); ++i) {
  const bool ranking = annotations[i].ranking.has_value();
  annotations[i] = selected_->branches[i].product;
  if (!ranking) annotations[i].ranking.reset();
  auto& output = annotations[i];
  output.count.SettleAfterCompletion(output.value_capacity);
  if (!output.valid_planes(runtime::AnalysisPlaneUse::Initialized)) throw std::runtime_error("Live graph returned invalid output planes");
 }
 const auto latest = std::ranges::max(std::span(host_->forward_end).first(annotations.size()));
 return runtime::DetectorExecution::Correlate(host_->forward_begin, latest, host_->correlation, host_anchor_);
}
void LiveGpuPipeline::EndBranch(std::size_t index, cudaStream_t stream) {
 if (!measuring_) return;
 ensure_cuda_ok(detail::stamp_frame(device_->ends + index, stream), "end Live crop observation");
 ensure_cuda_ok(cudaEventRecord(observed_[index], stream), "record Live crop time");
 if (index + 1 == plan_.count) submitted_ns_ = steady_clock_now_ns() - branch_start_ns_;
}
void LiveGpuPipeline::SettleBranches() {
 if (!measuring_) return;
 for (unsigned i = 0; i < plan_.count; ++i) ensure_cuda_ok(cudaStreamWaitEvent(main_, observed_[i]), "order Live crop time read");
 ensure_cuda_ok(cudaMemcpyAsync(&host_->visible, &device_->visible, offsetof(Control, crops) - offsetof(Control, visible), cudaMemcpyDeviceToHost, main_), "read Live crop times");
 if (auto* activity = runtime::AnalysisActivity::current) activity->receipt_readback_bytes += offsetof(Control, crops) - offsetof(Control, visible);
 ensure_cuda_ok(cudaStreamSynchronize(main_), "settle Live crop observation");
}
void LiveGpuPipeline::Observe(performance::GpuMeasurement::Window* window, const DeviceFrameView& frame, std::uint64_t start, std::uint64_t output_bytes,
 const performance::GpuMeasurement::Provider& provider, const performance::GpuMeasurement::Admission& admission) {
 if (!window) return;
 const auto index = window->count++;
 if (index >= window->frames.size()) return;
 if (!index) {
  window->resize_times = resize_times_;
  window->control_bytes = sizeof(Control);
  window->device = observed_device_;
 }
 auto& sample = window->frames[index];
 sample = {
  .provider = provider,
  .admission = admission,
  .queue_ns = frame.arrival.monotonic_ns && start >= frame.arrival.monotonic_ns ? start - frame.arrival.monotonic_ns : 0,
  .submit_ns = submitted_ns_,
  .output_bytes = output_bytes,
  .crops = plan_.count,
  .qualification = facts_.qualification,
  .nearest = nearest_,
  .combined = combined_,
  .installed = installed_,
  .captured = Captured(),
  .eligible = facts_.device_eligible
 };
 auto& activity = sample.admission.activity;
 activity.descriptor_upload_bytes += descriptor_bytes_;
 activity.input_writes += plan_.count;
 if (Captured()) {
  const auto& receipt = host_->frame;
  sample.issued = receipt.issued;
  sample.settled = receipt.completed;
  sample.ticket = receipt.ticket;
  sample.originated_at_source = receipt.ticket && receipt.publication == frame.publication && receipt.admission == frame.admission &&
                                receipt.disposition == detail::DeviceFrameDisposition::Completed && receipt.issued == frame.arrival.ordinal && receipt.completed == receipt.issued;
  activity.graph_copy_bytes += selected_->copies;
  activity.graph_input_copy_bytes += selected_->input_copies;
  activity.prepared_bindings += plan_.count;
 }
 // Neither read grant permits a disjoint write. Record the actual pitch,
 // address origin and aligned shape cost even for shapes which would fit.
 performance::GpuMeasurement::Layout layout{
  .slot = frame.allocation_bytes,
  .source_bytes = frame.allocation_bytes,
  .offset = frame.pixels - frame.allocation_base,
  .span = common::math::pitched_span_bytes(frame.height, frame.pitch_bytes, std::size_t{frame.width} * frame.pixel_stride()),
  .pitch = frame.pitch_bytes,
  .alignment = 256
 };
 if (frame.source) {
  const auto& request = frame.source->lease.grant().request;
  layout.pool = true;
  layout.independent_read = frame.source->lease.independently_charged();
  layout.grant_alignment = request.alignment;
  layout.slot = request.padded_bytes;
  layout.source_bytes = request.key.useful_bytes;
  layout.offset = frame.pixels - frame.source->address;
 }
 const bool timed = measuring_ && host_->visible && host_->start >= host_->visible;
 if (timed) sample.ready_to_dispatch_ns = host_->start - host_->visible;
 if (!facts_.reason.empty()) *std::ranges::copy(facts_.reason, window->reason.begin()).out = 0;
 for (unsigned i = 0; i < plan_.count; ++i) {
  const auto& tensor = inputs_[i].tensor;
  sample.inputs[i] = reinterpret_cast<std::uintptr_t>(tensor.device_data);
  sample.input_bytes += tensor.capacity_bytes;
  layout.aligned_input_bytes += (tensor.capacity_bytes + layout.alignment - 1) & ~(layout.alignment - 1);
  if (timed && host_->ends[i] >= host_->start) {
   sample.crop_ns[i] = host_->ends[i] - host_->visible;
   sample.elapsed_ns = std::max(sample.elapsed_ns, sample.crop_ns[i]);
  }
 }
 if (!index)
  window->layout = layout;
 else
  window->layout_changes += window->layout != layout;
}
}  // namespace mmltk::backend::media::live

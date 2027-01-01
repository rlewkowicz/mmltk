#pragma once
#include "backend/media/live/analysis/analysis_frame.h"
#include "backend/media/live/decision/live_decision_worker.h"
#include "backend/media/live/decision/live_class_routing.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "backend/data/catalog/tests/keypoint_schema_fixture.h"
#include <array>
#include <bitset>
#include <algorithm>
#include <cstring>
#include <cstddef>
#include <cstdint>
#include <cuda.h>
#include <cuda_runtime_api.h>
#include <initializer_list>
#include <vector>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>

namespace mmltk::backend::media::live::test_support {
// Device-copy injection uses ordinary memory; all layout, count, schema,
// allocation, and publication logic remains in LiveAnalysisProduct.
struct LiveAnalysisFixture final {
  using RuntimeAnnotation = mmltk::backend::ml::runtime::AnalysisAnnotationStorage;
  using Element = mmltk::backend::ml::runtime::AnalysisElementType;
  using Joint = mmltk::backend::ml::runtime::AnalysisKeypoint;
  std::shared_ptr<const mmltk::backend::data::catalog::ClassCatalog> catalog = MakeCatalog();
  std::shared_ptr<std::int64_t> count = std::make_shared<std::int64_t>(2);
  std::array<std::array<float, 4>, 2> boxes{{{1, 1, 2, 2}, {1, 1, 3, 3}}};
  std::array<std::int32_t, 2> classes{0, 1}, joint_counts{2, 0};
  std::array<float, 2> scores{.9F, .8F};
  std::array<std::array<std::uint8_t, 3>, 2> colors{{{255, 0, 0}, {0, 255, 0}}};
  std::array<std::uint8_t, 8> masks{1, 0, 0, 1, 0, 1, 1, 0};
  std::array<Joint, 4> joints{
    {{1.25F, 1.5F, .75F, 4.F, -.5F, 9.F}, {2.F, 2.5F, .6F, 1.F, .25F, 2.F}, {}, {}}};

  static std::shared_ptr<const mmltk::backend::data::catalog::ClassCatalog> MakeCatalog() {
    using namespace mmltk::backend::data::catalog;
    OrderedClassCatalog record{
      .names = {{"person"}, {"box"}},
      .keypoints = std::vector<ClassKeypointSchema>{{.names = {"left", "right"},
                                                     .skeleton = {{0, 1}},
                                                     .horizontal_flip = {1, 0},
                                                     .oks_sigmas = {.1, .1}},
                                                    {}}};
    return std::make_shared<ClassCatalog>(record);
  }

  template <class Range>
  static mmltk::backend::ml::runtime::AnalysisDeviceBuffer Buffer(
      Range& values, std::initializer_list<std::uint32_t> extents, Element type) {
    mmltk::backend::ml::runtime::AnalysisDeviceBuffer result{
      .address = reinterpret_cast<std::uintptr_t>(values.data()),
      .capacity_bytes = std::as_bytes(std::span{values}).size(),
      .shape = {.rank = static_cast<std::uint8_t>(extents.size())},
      .element_type = type};
    std::size_t axis = 0;
    for (const auto extent : extents)
      result.shape.extents[axis++] = extent;
    return result;
  }

  RuntimeAnnotation Annotation(bool pending = true) {
    RuntimeAnnotation result{
      .source_region = {1, 1, 2, 2},
      .value_capacity = 2,
      .boxes_xyxy = Buffer(boxes, {2, 4}, Element::Float32),
      .class_references = Buffer(classes, {2}, Element::Int32),
      .confidences = Buffer(scores, {2}, Element::Float32),
      .colors_rgb = Buffer(colors, {2, 3}, Element::Uint8),
      .masks = Buffer(masks, {2, 2, 2}, Element::Uint8),
      .masks_available = true,
      .keypoint_capacity = 2,
      .keypoints = Buffer(
          joints,
          {2, 2,
           static_cast<std::uint32_t>(mmltk::backend::ml::runtime::kAnalysisKeypointChannels)},
          Element::Float32),
      .keypoint_counts = Buffer(joint_counts, {2}, Element::Int32),
      .keypoints_available = true,
      .class_domain = mmltk::backend::data::catalog::ClassReferenceDomain::Foreground,
      .class_catalog = catalog};
    if (pending)
      result.count.PublishPending(count.get(), count.get(), count, 2);
    else
      result.count.SetKnown(static_cast<std::size_t>(*count), 2);
    return result;
  }

  RuntimeAnnotation Boxes(decltype(RuntimeAnnotation::source_region) region) {
    auto result = Annotation(false);
    result.source_region = region;
    result.masks = {};
    result.masks_available = result.keypoints_available = false;
    return result;
  }

  static void DeliverLargeSchema(LiveAnalysisProduct& product, LiveFrameId frame,
                                 std::uint32_t count) {
    namespace catalog = mmltk::backend::data::catalog;
    constexpr auto capacity =
        static_cast<std::uint32_t>(mmltk::backend::ml::runtime::kMaximumAnalysisRegions);
    if (!count || count > capacity * capacity)
      throw std::invalid_argument("fixture exceeds Live region capacity");
    const auto schema = catalog::test_support::maximum_keypoint_schema();
    auto classes = std::make_shared<const catalog::ClassCatalog>(
        catalog::OrderedClassCatalog{{{"custom"}}, std::vector{schema}});
    std::vector<std::array<float, 4>> boxes(capacity, {0, 0, 3, 3});
    std::vector<std::int32_t> categories(capacity, 0), counts(capacity, 256);
    std::vector<float> scores(capacity, .9F);
    std::vector<std::array<std::uint8_t, 3>> colors(capacity, {255, 0, 0});
    std::vector<Joint> joints(std::size_t(capacity) * 256, {2, 2, .9F, 1, 0, 1});
    RuntimeAnnotation annotation{
      .source_region = {0, 0, 4, 4},
      .value_capacity = capacity,
      .boxes_xyxy = Buffer(boxes, {capacity, 4}, Element::Float32),
      .class_references = Buffer(categories, {capacity}, Element::Int32),
      .confidences = Buffer(scores, {capacity}, Element::Float32),
      .colors_rgb = Buffer(colors, {capacity, 3}, Element::Uint8),
      .keypoint_capacity = 256,
      .keypoints = Buffer(
          joints,
          {capacity, 256,
           static_cast<std::uint32_t>(mmltk::backend::ml::runtime::kAnalysisKeypointChannels)},
          Element::Float32),
      .keypoint_counts = Buffer(counts, {capacity}, Element::Int32),
      .keypoints_available = true,
      .class_domain = catalog::ClassReferenceDomain::Foreground,
      .class_catalog = std::move(classes)};
    // Reach aggregate metadata admission through valid bounded regions.
    std::vector<RuntimeAnnotation> regions;
    for (std::uint32_t begin = 0; begin < count; begin += capacity) {
      regions.push_back(annotation);
      regions.back().count.SetKnown(std::min(count - begin, capacity), capacity);
    }
    DeliverAnnotations(product, frame, regions);
  }

  static cudaError_t Copy(void* target, const void* source, std::size_t bytes,
                          std::uintptr_t) noexcept {
    std::memcpy(target, source, bytes);
    return cudaSuccess;
  }

  static LiveMaskStorage HostMasks(std::shared_ptr<const void> owner) {
    return {std::move(owner), 0,
            [](int, const void* data, std::size_t,
               std::unique_ptr<frameworks::gpu::PinnedHostBuffer>&) { return data; }};
  }

  static LiveCandidateProduct::Settlement DeliverAnnotations(
      LiveCandidateProduct& product, LiveFrameId frame,
      std::span<const RuntimeAnnotation> annotations, std::shared_ptr<const void> masks = {},
      VisualExtent extent = {4, 4}, LiveCandidateProduct::Admission admission = {}) {
    product.PrepareDevice(frame, extent.width, extent.height, annotations,
                          HostMasks(std::move(masks)), std::move(admission));
    if (product.EnqueueDeviceCopy(1, &Copy).status != cudaSuccess)
      throw std::runtime_error("fixture copy failed");
    return product.CompleteDeviceCopy();
  }

  static void DeliverAnnotations(LiveAnalysisProduct& product, LiveFrameId frame,
                                 std::span<const RuntimeAnnotation> annotations,
                                 std::shared_ptr<const void> masks = {},
                                 VisualExtent extent = {4, 4}) {
    product.Reset();
    DeliverAnnotations(product.owned_, frame, annotations, std::move(masks), extent);
  }

  static void DeliverEmpty(LiveAnalysisProduct& product, LiveFrameId frame,
                           decltype(RuntimeAnnotation::source_region) region) {
    RuntimeAnnotation empty{.source_region = region};
    empty.count.SetKnown(0, 0);
    DeliverAnnotations(product, frame, std::span{&empty, 1});
  }

  template <class Product>
  void Deliver(Product& product, LiveFrameId frame, bool pending = true) {
    auto annotation = Annotation(pending);
    auto retained = std::make_shared<decltype(masks)>(masks);
    annotation.masks = Buffer(*retained, {2, 2, 2}, Element::Uint8);
    DeliverAnnotations(product, frame, std::span{&annotation, 1}, std::move(retained));
  }

  // Controller tests retain the clean image in their receiver. Pair its source
  // identity with the same immutable candidate and policy reads as a GPU result.
  static void BindControllerDecisions(LiveAnalysisProduct& product,
                                      const LiveFrameGeometry& geometry,
                                      capture::SourceArrival arrival, std::uint64_t generation,
                                      LivePolicyCompiler& compiler,
                                      std::shared_ptr<const LivePolicyRead> request,
                                      const ml::runtime::AnalysisCatalog& catalog) {
    auto decisions = std::make_shared<LiveFrameDecisions>();
    decisions->frame = product.frame();
    decisions->model = generation;
    decisions->request = std::move(request);
    decisions->policy = compiler.Resolve(decisions->request, catalog, spatial_binding(geometry));
    const auto regions = product.regions();
    for (std::size_t number = 0; number != regions.size(); ++number) {
      const auto& region = regions[number];
      for (std::size_t index = 0; index != region.count; ++index) {
        auto box = region.Instance(index).box;
        for (auto axis : {0, 2}) {
          box[axis] += static_cast<float>(geometry.sampled.x);
          box[axis + 1] += static_cast<float>(geometry.sampled.y);
        }
        auto& decision = decisions->candidates.emplace_back(decisions->policy->Decide(
            region.class_references[index], box, region.confidences[index], {}));
        decision.region = static_cast<std::uint32_t>(number);
        decision.candidate = static_cast<std::uint32_t>(index);
      }
    }
    auto candidates = std::make_shared<LiveCandidateProduct>();
    candidates->CopyFrom(product.owned_);
    auto frame = std::make_shared<DeviceFrameView>();
    frame->frame = product.frame();
    frame->arrival = arrival;
    frame->capture = geometry;
    frame->capture_identity = {geometry.identity.session, geometry.identity.generation};
    frame->capture_sequence = frame->frame.sequence;
    auto completion = std::shared_ptr<LiveDetectionCompletion>(new LiveDetectionCompletion(
        std::move(frame), {}, {}, decisions->model, decisions->policy->catalog));
    completion->candidates_ = std::move(candidates);
    decisions->source = completion->candidates_;
    decisions->refinement_complete = true;
    completion->initial_ = decisions;
    Display(product, LiveAnalyzedInput{.completion = std::move(completion),
                                       .decisions = std::move(decisions)});
  }

  static std::shared_ptr<const LiveDetectionCompletion> WhitePixelCompletion(
      LiveFrameId frame, VisualExtent extent, cudaStream_t stream,
      const gpu::DeviceExecution& execution, std::shared_ptr<LivePolicyCompiler> compiler,
      std::shared_ptr<const LivePolicyRead> policy, std::uint64_t generation = 0,
      ml::runtime::AnalysisCatalog source_catalog = {},
      std::span<const RuntimeAnnotation> annotations = {}, std::uint64_t produced_ns = 0,
      std::optional<std::uint64_t> capture_sequence = {}, bool decide = true,
      capture::SourceArrival arrival = {}, std::shared_ptr<const LiveClassRouting> routing = {}) {
    struct Pixels {
      LiveRetainedCudaStorage storage;
      DeviceFrameView frame;

      Pixels(int device, std::shared_ptr<LiveCudaReleaseStatus> release)
          : storage(device, std::move(release)) {}
    };

    auto release = std::make_shared<LiveCudaReleaseStatus>(gpu::CudaDeviceOwner{execution.device});
    auto storage = std::make_shared<Pixels>(execution.device, release);
    auto& handles = storage->storage.handles();
    const auto [w, h] = extent;
    const auto bytes = std::size_t(w) * h * 3;
    gpu::ensure_cuda_ok(
        handles.allocation.AllocateCandidate([&](auto& p) { return cudaMalloc(&p, bytes); })
            .failure,
        "allocate test BGR");
    gpu::ensure_cuda_ok(handles.allocation.PromoteCandidate(cudaFree).failure, "admit test BGR");
    auto* bgr = static_cast<std::uint8_t*>(handles.allocation.active());
    gpu::ensure_cuda_ok(cudaMemsetAsync(bgr, 0, bytes, stream), "clear test BGR");
    gpu::ensure_cuda_ok(cudaMemsetAsync(bgr, 255, 3, stream), "write white test pixel");
    gpu::ensure_cuda_ok(cudaEventCreateWithFlags(&handles.event, cudaEventDisableTiming),
                        "create test event");
    gpu::ensure_cuda_ok(cudaEventRecord(handles.event, stream), "record test event");
    auto& view = storage->frame;
    view.frame = frame;
    view.produced_ns = produced_ns;
    view.arrival = arrival;
    view.capture_identity = {frame.session, 1};
    view.capture_sequence = capture_sequence.value_or(frame.sequence);
    view.capture = {LiveSource::VideoDevice, {frame.session, 1}, extent, {0, 0, w, h}, false};
    view.region = {0, 0, w, h};
    view.width = w;
    view.height = h;
    view.pitch_bytes = w * 3;
    view.allocation_extent = view.initialized_extent = {w, h};
    view.allocation_bytes = bytes;
    view.pixels = view.allocation_base = reinterpret_cast<CUdeviceptr>(bgr);
    view.ready = handles.event;
    view.stream = stream;
    LiveAnalysisFixture fixture;
    if (routing)
      source_catalog = routing->catalog();
    else if (source_catalog.catalog)
      fixture.catalog = source_catalog.catalog;
    else
      source_catalog = {fixture.catalog, data::catalog::ClassReferenceDomain::Foreground, 2};
    *fixture.count = 0;
    auto candidates = std::make_shared<LiveCandidateProduct>();
    if (routing) {
      std::bitset<kLiveModelSlots> active;
      for (const auto& route : routing->provenance()->routes)
        active.set(route.slot);
      for (const auto& annotation : annotations) {
        const auto& r = annotation.source_region;
        view.capture.crop_regions.push_back({r.x, r.y, r.width, r.height});
      }
      const auto settled = DeliverAnnotations(*candidates, frame, annotations, {}, extent,
                                              {source_catalog, routing, active});
      for (const auto failure : settled.failed)
        if (failure)
          throw std::invalid_argument(failure);
    } else if (annotations.empty())
      fixture.Deliver(*candidates, frame);
    else
      DeliverAnnotations(*candidates, frame, annotations, {}, extent);
    auto origin = std::make_shared<LiveAnalysisOrigin>(execution.device, execution, release,
                                                       std::move(compiler));
    auto completion = std::shared_ptr<LiveDetectionCompletion>(new LiveDetectionCompletion(
        {storage, &view}, {}, origin, generation, std::move(source_catalog), routing.get()));
    completion->candidates_ = std::move(candidates);
    if (decide)
      completion->initial_ = DisplayDecision(completion, std::move(policy));
    return completion;
  }

  static std::shared_ptr<const LiveDetectionCompletion> CopyCompletion(
      const LiveDetectionCompletion& original) {
    auto product = std::make_shared<LiveCandidateProduct>();
    product->CopyFrom(*original.candidates());
    auto copy = std::make_shared<LiveDetectionCompletion>(original);
    copy->candidates_ = std::move(product);
    copy->initial_ = DisplayDecision(copy, original.initial()->request);
    return copy;
  }

  static LiveAnalyzedInput RetainDecision(LiveAnalyzedInput input) {
    auto completion = std::make_shared<LiveDetectionCompletion>(*input.completion);
    completion->initial_ = input.decisions;
    input.completion = std::move(completion);
    return input;
  }

  static void Display(LiveAnalysisProduct& product,
                      std::shared_ptr<const LiveDetectionCompletion> completion,
                      std::shared_ptr<const LivePolicyRead> policy) {
    auto decision = completion->initial()->request == policy
                        ? completion->initial()
                        : DisplayDecision(completion, std::move(policy));
    Display(product, LiveAnalyzedInput{.completion = std::move(completion),
                                       .decisions = std::move(decision)});
  }

  static void Display(LiveAnalysisProduct& product, LiveAnalyzedInput input) {
    product.Bind(std::make_shared<const LiveAnalyzedInput>(std::move(input)));
  }

private:
  static std::shared_ptr<const LiveFrameDecisions> DisplayDecision(
      std::shared_ptr<const LiveDetectionCompletion> completion,
      std::shared_ptr<const LivePolicyRead> policy) {
    LiveAnalyzedInput input{.completion = std::move(completion)};
    const auto& origin = *input.origin();
    LiveDecisionWorker evaluator(origin.device, origin.execution, origin.release);
    evaluator.Evaluate(input, std::move(policy), {});
    return std::move(input.decisions);
  }
};
}  // namespace mmltk::backend::media::live::test_support

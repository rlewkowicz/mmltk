#include "backend/ml/cuda/numa_host_tensor.h"
#include "sample_output.h"
#include "keypoint_layout.h"
#include <c10/cuda/CUDAGuard.h>
#include <c10/cuda/CUDAStream.h>
#include <stb_image_write.h>
#include <torch/torch.h>
#include <cstring>
#include "evaluation.h"
#include "backend/imaging/raster/skeleton_projection.h"
#include <cstddef>
#include <filesystem>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <ATen/cuda/CUDAEvent.h>
#include <vector>
#include "common/concurrency/worker_pool.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include "common/types/string_utils.h"
#include "frameworks/gpu/cuda/cuda_device_scope.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/cuda/cuda_priority.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
import mmltk.backend.imaging.raster;

namespace mmltk::backend::models::rfdetr {
/// Checks CUDA stream and raster results before allowing file output.
using mmltk::frameworks::gpu::ensure_cuda_ok;

namespace {
/// Retains all physical resources for one sample until CUDA completion or terminal retirement.
struct PendingEvalSampleWrite {
  /// Binds the transfer to the device that owns its draw stream.
  explicit PendingEvalSampleWrite(int device) : device_id(device) {}

  /// Preserves the first reported CUDA failure across subsequent cleanup attempts.
  void RecordFailure(cudaError_t status) noexcept {
    if (failure == cudaSuccess)
      failure = status;
  }

  /// Builds a nonowning device guard target that reports failures back to this transfer.
  auto owner() noexcept {
    return mmltk::frameworks::gpu::make_cuda_device_owner<PendingEvalSampleWrite,
                                                          &PendingEvalSampleWrite::RecordFailure>(
        this, device_id);
  }

  /// Specifies the fixed CUDA ordinal for drawing and stream cleanup.
  int device_id;
  /// Retains the first CUDA error, initially success.
  cudaError_t failure = cudaSuccess;
  /// Carries the nonblocking stream used for drawing and host transfer.
  cudaStream_t stream = nullptr;
  /// Stores the destination filename through asynchronous encoding.
  std::string output_path;
  /// Gives the output width in pixels for host encoding.
  int width = 0;
  /// Gives the output height in pixels for host encoding.
  int height = 0;
  /// Orders the draw stream after work queued on the input producer stream.
  at::cuda::CUDAEvent inputs_ready;

  /// Keeps source and temporary tensors alive until transfer completion is known.
  struct {
    /// Retains the original channel-first CUDA image during drawing.
    torch::Tensor image;
    /// Keeps predicted box storage live through conversion and rasterization.
    torch::Tensor boxes;
    /// Holds input category IDs while colors and labels are prepared.
    torch::Tensor labels;
    /// Keeps optional source segmentation masks available for the pending draw.
    torch::Tensor masks;
    /// Retains the optional input joint packets through skeleton preparation.
    torch::Tensor joints;
    /// Stores a contiguous height-by-width image with channels last.
    torch::Tensor image_hwc;
    /// Holds clamped RGB bytes, scaling inputs by 255 when their maximum is at most one.
    torch::Tensor image_u8;
    /// Provides contiguous device float corners to the box rasterizer.
    torch::Tensor boxes_t;
    /// Uses contiguous boolean masks or an all-false plane per instance when masks are absent.
    torch::Tensor masks_t;
    /// Supplies per-instance category colors as device bytes.
    torch::Tensor colors_gpu;
    /// Supplies device int32 category IDs to the mask and box rasterizer.
    torch::Tensor labels_gpu;
    /// Accumulates the transparent RGBA skeleton layer before composition.
    torch::Tensor overlay;
    /// Adds an opaque alpha channel to the annotated image for joint compositing.
    torch::Tensor rgba;
    /// Stores the contiguous RGB result after removing the composition alpha channel.
    torch::Tensor composed;
  } tensors;

  /// Retains reusable host RGB storage until encoding has finished.
  torch::Tensor image_host;
  /// Stages packed skeleton words on the host until their asynchronous upload completes.
  torch::Tensor skeleton_host;
  /// Holds the uploaded word buffer used by projected skeleton draws.
  torch::Tensor skeleton_device;
};
}  // namespace

/// Serializes a single sample transfer between the submitting thread and the file worker.
struct EvaluationSampleWriter::Impl final {
  /// Creates pending storage with injectable synchronization and device operations.
  Impl(int device, decltype(&cudaStreamSynchronize) synchronize_fn,
       mmltk::frameworks::gpu::CudaDeviceApi api)
      : pending(std::make_shared<PendingEvalSampleWrite>(device)),
        synchronize(synchronize_fn),
        device_api(api) {}

  /// Creates a highest-priority nonblocking stream and retires the transfer if setup fails.
  void Initialize() {
    /// Provides device scoping and stream creation for the sample’s owning GPU.
    namespace gpu = mmltk::frameworks::gpu;
    gpu::CudaDeviceScope scope(pending->owner(), device_api);
    const auto status = scope ? scope.FinalizeStatus(gpu::cuda_stream_create_with_highest_priority(
                                    &pending->stream, cudaStreamNonBlocking))
                              : scope.Finalize();
    RetireFailed(status);
    ensure_cuda_ok(status, "create eval sample draw stream");
  }

  /// Waits for file work and attempts to close any remaining draw stream.
  ~Impl() {
    pool.wait_idle();
    if (pending)
      static_cast<void>(Settle(true));
  }

  /// Schedules transfer settlement, temporary release and encoding on the file worker.
  void Enqueue();

  /// Synchronizes the draw stream, optionally destroys it and retires storage if device completion
  /// is uncertain. The caller and file worker take exclusive turns accessing the transfer.
  cudaError_t Settle(bool close = false) noexcept {
    /// Supplies device guards for stream completion and restoration of the prior device.
    namespace gpu = mmltk::frameworks::gpu;
    gpu::CudaDeviceScope scope(pending->owner(), device_api);
    auto status = scope.status();
    if (scope) {
      status = synchronize(pending->stream);
      scope.RecordFailure(status);
      if (close && status == cudaSuccess) {
        status = cudaStreamDestroy(pending->stream);
        scope.RecordFailure(status);
        if (status == cudaSuccess)
          pending->stream = nullptr;
      }
      status = scope.FinalizeStatus(status);
    } else {
      status = scope.Finalize();
    }
    RetireFailed(status);
    return status;
  }

  /// Transfers the pending sample to terminal custody on any CUDA failure.
  void RetireFailed(cudaError_t status) noexcept {
    if (status != cudaSuccess)
      std::move(retirement.lease)
          .Install(mmltk::frameworks::gpu::TerminalCudaCustody::Share(std::move(pending)), status);
  }

  /// Reserves failure capacity before starting asynchronous sample work.
  mmltk::frameworks::gpu::ReservedCudaRetirement retirement;
  /// Shares one in-flight draw until the file worker finishes or ownership moves to retirement.
  std::shared_ptr<PendingEvalSampleWrite> pending;
  /// Supplies the stream completion operation used before host access.
  decltype(&cudaStreamSynchronize) synchronize;
  /// Provides device selection and restoration for the transfer owner.
  mmltk::frameworks::gpu::CudaDeviceApi device_api;
  /// Runs file tasks serially on one dedicated worker.
  mmltk::common::concurrency::WorkerPool pool{1, {}, "rfdwrite"};
  /// Propagates the pending transfer or encoding failure to the next flush.
  std::future<void> future;
  /// Reuses CPU storage for packed skeleton raster data.
  std::vector<std::uint32_t> skeleton_words;
  /// Stores each projected skeleton’s draw parameters into the shared word buffer.
  std::vector<mmltk::backend::imaging::raster::SkeletonProjection> skeletons;
};

namespace {
/// Encodes host RGB as quality-98 JPEG for JPEG filenames and PNG otherwise, throwing on write
/// failure.
void write_eval_sample_image(const PendingEvalSampleWrite& pending) {
  const std::string extension = mmltk::common::types::to_lower(
      std::filesystem::path(pending.output_path).extension().string());
  if (extension == ".jpg" || extension == ".jpeg") {
    if (stbi_write_jpg(pending.output_path.c_str(), pending.width, pending.height, 3,
                       pending.image_host.data_ptr<uint8_t>(), 98) == 0) {
      throw std::runtime_error("failed to write eval sample image: " + pending.output_path);
    }
    return;
  }
  if (stbi_write_png(pending.output_path.c_str(), pending.width, pending.height, 3,
                     pending.image_host.data_ptr<uint8_t>(), pending.width * 3) == 0) {
    throw std::runtime_error("failed to write eval sample image: " + pending.output_path);
  }
}
}  // namespace

void EvaluationSampleWriter::Impl::Enqueue() {
  future = pool.enqueue([this] {
    ensure_cuda_ok(Settle(), "settle eval sample draw completion");
    pending->tensors = {};
    write_eval_sample_image(*pending);
  });
}

EvaluationSampleWriter::EvaluationSampleWriter() = default;
EvaluationSampleWriter::~EvaluationSampleWriter() = default;

const at::Tensor& EvaluationSampleWriter::host_storage() const {
  return impl_->pending->image_host;
}

void build_instance_colors_async(const std::int32_t* labels, const std::size_t count,
                                 const int num_classes, std::uint8_t* colors_rgb,
                                 const cudaStream_t stream) {
  if (count == 0U) {
    return;
  }
  if (labels == nullptr || colors_rgb == nullptr || stream == nullptr) {
    throw std::invalid_argument(
        "RF-DETR instance color generation requires device buffers and a stream");
  }
  ensure_cuda_ok(
      static_cast<cudaError_t>(mmltk::backend::imaging::raster::build_category_colors_cuda(
          {labels, count, num_classes, colors_rgb, stream})),
      "RF-DETR instance color generation");
}

void EvaluationSampleWriter::Draw(const at::Tensor& image_chw, const at::Tensor& result_boxes,
                                  const at::Tensor& result_labels, const at::Tensor& result_masks,
                                  const RenderSampleOptions& options, const at::Tensor* keypoints) {
  if (image_chw.numel() == 0) {
    return;
  }
  const auto device = image_chw.device();
  if (!device.is_cuda())
    throw std::invalid_argument("eval sample writer requires a CUDA image");
  if (!impl_) {
    impl_ = std::make_unique<Impl>(device.index(), synchronize_, device_api_);
    impl_->Initialize();
  }
  Flush();
  if (!impl_->pending)
    throw std::runtime_error("evaluation sample draw has terminal CUDA custody");
  auto& pending = *impl_->pending;
  if (pending.device_id != device.index())
    throw std::invalid_argument("eval sample writer cannot change its owning CUDA device");
  c10::cuda::CUDAGuard guard(device.index());
  const auto draw_stream = c10::cuda::getStreamFromExternal(pending.stream, device.index());
  const int height = static_cast<int>(image_chw.size(1));
  const int width = static_cast<int>(image_chw.size(2));
  const auto labels_t = result_labels.to(torch::kCPU, torch::kInt64).contiguous();
  const int num_instances = static_cast<int>(labels_t.size(0));
  const int64_t* label_data = labels_t.data_ptr<int64_t>();
  std::vector<int> labels_int(num_instances);
  for (int i = 0; i < num_instances; ++i) {
    labels_int[static_cast<std::size_t>(i)] = static_cast<int>(label_data[i]);
  }
  std::vector<uint8_t> colors =
      mmltk::backend::imaging::raster::category_colors(labels_int, options.num_classes);
  std::filesystem::create_directories(options.output_path.parent_path());
  pending.output_path = options.output_path.string();
  pending.width = width;
  pending.height = height;
  auto& tensors = pending.tensors;
  tensors.image = image_chw;
  tensors.boxes = result_boxes;
  tensors.labels = result_labels;
  tensors.masks = result_masks;
  tensors.joints = keypoints ? *keypoints : torch::Tensor{};
  try {
    pending.inputs_ready.record(c10::cuda::getCurrentCUDAStream(device.index()));
    pending.inputs_ready.block(draw_stream);
    c10::cuda::CUDAStreamGuard stream_guard(draw_stream);
    tensors.image_hwc = image_chw.permute({1, 2, 0}).contiguous();
    const auto image_max = tensors.image_hwc.max().item<double>();
    if (image_max <= 1.0) {
      tensors.image_u8 = tensors.image_hwc.mul(255.0f).clamp(0, 255).to(torch::kUInt8);
    } else {
      tensors.image_u8 = tensors.image_hwc.clamp(0, 255).to(torch::kUInt8);
    }
    tensors.boxes_t = result_boxes.to(device, torch::kFloat32).contiguous();
    if (result_masks.defined()) {
      tensors.masks_t = result_masks.to(device, torch::kBool).contiguous();
    } else {
      tensors.masks_t = torch::zeros({num_instances, height, width},
                                     torch::TensorOptions().dtype(torch::kBool).device(device));
    }
    tensors.colors_gpu =
        torch::tensor(colors, torch::TensorOptions().dtype(torch::kUInt8).device(device));
    tensors.labels_gpu =
        torch::tensor(labels_int, torch::TensorOptions().dtype(torch::kInt32).device(device));
    if (num_instances > 0) {
      ensure_cuda_ok(
          static_cast<cudaError_t>(mmltk::backend::imaging::raster::raster_mask_boxes_rgb({
            {tensors.image_u8.data_ptr<uint8_t>(), width, height},
            {
              tensors.masks_t.data_ptr<bool>(),
              tensors.boxes_t.data_ptr<float>(),
              tensors.colors_gpu.data_ptr<uint8_t>(),
              tensors.labels_gpu.data_ptr<int>(),
              num_instances,
            },
            options.mask_alpha,
            static_cast<int>(options.box_thickness),
            draw_stream.stream(),
          })),
          "RF-DETR eval sample raster");
    }
    if (keypoints && keypoints->defined()) {
      if (!options.class_catalog || keypoints->dim() != 3 || keypoints->size(0) != num_instances ||
          keypoints->size(2) != KeypointPredictionPacket::size)
        throw std::invalid_argument("sample keypoints require their admitted class schema");
      /// Provides skeleton projection and RGBA compositing primitives for pose samples.
      namespace raster = mmltk::backend::imaging::raster;
      const auto packets = keypoints->to(torch::kCPU, torch::kFloat32).contiguous();
      impl_->skeleton_words.clear();
      impl_->skeletons.clear();
      for (int index = 0; index < num_instances; ++index) {
        const auto& schema = options.class_catalog->keypoints(labels_int[index]);
        if (schema.names.empty())
          continue;
        if (schema.names.size() > static_cast<size_t>(packets.size(1)))
          throw std::invalid_argument("sample joints exceed tensor capacity");
        auto projection = raster::append_skeleton_projection(
            impl_->skeleton_words, schema,
            [&](std::size_t joint) {
              const auto packet = KeypointPredictionPacket::load(
                  packets.data_ptr<float>() +
                  (index * packets.size(1) + joint) * KeypointPredictionPacket::size);
              const auto point = decode_prediction_keypoint(packet);
              return raster::SkeletonSample{
                point.x, point.y, packet.findable_logit >= 0 ? 1.0F : 0.0F,
                options.uncertainty ? keypoint_covariance(point) : std::array<float, 3>{}};
            },
            {}, {}, raster::SkeletonRounding::ToEven);
        std::copy_n(colors.data() + index * 3, 3, projection.color.data());
        impl_->skeletons.push_back(projection);
      }
      const auto words = static_cast<int64_t>(impl_->skeleton_words.size());
      if (words && (!pending.skeleton_host.defined() || pending.skeleton_host.numel() < words)) {
        pending.skeleton_host =
            mmltk::backend::ml::cuda::numa_empty({words}, torch::kInt32, device.index());
        pending.skeleton_device =
            torch::empty({words}, torch::TensorOptions().dtype(torch::kInt32).device(device));
      }
      tensors.overlay = torch::zeros({height, width, 4}, tensors.image_u8.options());
      tensors.rgba = torch::cat(
          {tensors.image_u8, torch::full({height, width, 1}, 255, tensors.image_u8.options())}, -1);
      if (words) {
        std::memcpy(pending.skeleton_host.data_ptr(), impl_->skeleton_words.data(),
                    words * sizeof(uint32_t));
        pending.skeleton_device.narrow(0, 0, words)
            .copy_(pending.skeleton_host.narrow(0, 0, words), true);
        const raster::MutableBytes surface{tensors.overlay.data_ptr<uint8_t>(),
                                           static_cast<size_t>(width) * 4U, width, height};
        for (const auto& skeleton : impl_->skeletons)
          ensure_cuda_ok(
              static_cast<cudaError_t>(raster::raster_projected_skeleton(
                  surface,
                  reinterpret_cast<const uint32_t*>(pending.skeleton_device.data_ptr<int>()),
                  skeleton, draw_stream.stream(), options.keypoints, options.uncertainty)),
              "RF-DETR sample skeleton raster");
      }
      ensure_cuda_ok(
          static_cast<cudaError_t>(mmltk::backend::imaging::raster::composite_rgba(
              {{tensors.rgba.data_ptr<uint8_t>(), static_cast<size_t>(width) * 4U, width, height},
               {tensors.overlay.data_ptr<uint8_t>(), static_cast<size_t>(width) * 4U, width,
                height},
               draw_stream.stream()})),
          "RF-DETR sample joint composition");
      tensors.composed = tensors.rgba.narrow(-1, 0, 3).contiguous();
    }
    if (!pending.image_host.defined() || pending.image_host.size(0) != height ||
        pending.image_host.size(1) != width) {
      pending.image_host =
          mmltk::backend::ml::cuda::numa_empty({height, width, 3}, torch::kUInt8, device.index());
    }
    pending.image_host.copy_(tensors.composed.defined() ? tensors.composed : tensors.image_u8,
                             true);
    impl_->Enqueue();
  } catch (...) {
    if (impl_->Settle() == cudaSuccess)
      pending.tensors = {};
    throw;
  }
}

void EvaluationSampleWriter::Flush() {
  if (impl_ && impl_->future.valid())
    impl_->future.get();
}
}  // namespace mmltk::backend::models::rfdetr

#include <memory>
#include <ATen/cuda/CUDAEvent.h>
#include <c10/cuda/CUDACachingAllocator.h>
#include "backend/models/rfdetr/core/postprocess.h"
#include "backend/models/rfdetr/inference/analysis/analysis_input.h"
#include "backend/models/rfdetr/inference/prediction/prediction_capacity.h"
#include "backend/models/rfdetr/inference/runtime/runtime_input.h"
#include "backend/imaging/raster/image_operations.h"
#include <c10/cuda/CUDAGuard.h>
#include <c10/cuda/CUDAStream.h>
#include <torch/torch.h>
#include <nlohmann/json.hpp>
#include <exception>
#include <array>
#include <algorithm>
#include <bit>
#include <cstring>
#include <filesystem>
#include <format>
#include <functional>
#include <fstream>
#include <iostream>
#include <numeric>
#include <span>
#include <string_view>
#include "backend/data/compiled/compiled_dataset.h"
#include "backend/data/loading/compiled_slice.h"
#include "backend/data/loading/compiled_source_reader.h"
#include "backend/data/loading/compiled_transfer.h"
#include "backend/data/loading/data_loading_options.h"
#include "frameworks/gpu/image/image_geometry.h"
#include "frameworks/gpu/memory/dma_backing.h"
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cuda_runtime_api.h>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include "backend/models/rfdetr/augmentation/gpu_augment_cuda.h"
#include "frameworks/gpu/memory/device_dma_session.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "backend/models/rfdetr/augmentation/gpu_augment_types.h"
#include "backend/models/rfdetr/core/model.h"
#include "backend/models/rfdetr/core/model_state.h"
#include "backend/models/rfdetr/core/execution_precision.h"
#include "backend/ml/runtime/analysis_provider.h"
#include "backend/ml/runtime/analysis_ranking.h"
#include "backend/ml/runtime/analysis_activity.h"
#include "backend/media/live/gpu/live_gpu_pipeline.h"
#include "common/math/checked_arithmetic.h"
#include "common/types/byte_encoding.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/reflection/reflection_metadata.h"
#include "test_support/profile/profile_runner_common.h"
#include "inference_profile_options.h"
#include "test_support/profile/sample_quantiles.h"
#include "backend/models/rfdetr/inference/validate.h"
import mmltk.backend.models.rfdetr.inference.analysis_provider;
import mmltk.backend.models.rfdetr.inference.runtime_backend;
import mmltk.backend.ml.cuda.torch_scope;
import mmltk.common.logging.mmltk_logging;
import mmltk.common.logging.profile_utils;
#include "common/system/execution_policy.h"
namespace fs = std::filesystem;
using namespace mmltk::testsupport;

namespace {
namespace rf = mmltk::backend::models::rfdetr;
namespace data = mmltk::backend::data;
namespace gpu = mmltk::frameworks::gpu;
namespace runtime = mmltk::backend::ml::runtime;
namespace live = mmltk::backend::media::live;
using mmltk::frameworks::gpu::ensure_cuda_ok;
using Options = mmltk::backend::models::rfdetr::test_support::InferenceProfileOptions;

struct EvaluateRun {
  std::uint64_t elapsed_ns = 0;
  size_t images = 0;
  double bbox_ap = 0.0;
  std::optional<double> mask_ap;
};

Options parse_options(int argc, char** argv) {
  return parse_profile_or_exit(
      argc, argv, mmltk::backend::models::rfdetr::test_support::kInferenceProfileOptions,
      "--compiled-path PATH (--checkpoint-path PATH | --onnx-path PATH | --engine-path PATH) "
      "[--repetitions N] "
      "[--warmup-runs N] [--device-id N] [--workers N] [--batch-size N] "
      "[--cpu-affinity LIST] [--limit-images N] [--deployment-precision "
      "Float32|Float16|MixedInt8Float16] "
      "[--source-transfer Auto|DmaRequired|H2d|GdrCopy] [--calibration-path COMPILED|NPY] "
      "[--calibration-images N] [--calibration-sample-path OUTPUT.npy] [--native-precision "
      "Float32|Float16|BFloat16] "
      "[--preset NAME] [--resolution N] [--save-engine PATH] [--report-path PATH] "
      "[--analysis-frames N --source-size N | --model-frames N --model-inflight 1|2] "
      "[--analysis-crops 1|3 --source-width W "
      "--source-height H "
      "--analysis-regions JSON "
      "--measure-detector 0|1 --live-pipeline 0|1 --selection-method StableSort|Bounded]");
}

// Source groups need not be shuffled. Select reproducible, evenly spaced rows
// using the resident index, outside all measured work.
std::vector<std::uint32_t> representative_slots(const mmltk::backend::data::CompiledDataset& source,
                                                std::size_t limit) {
  const auto count = std::min(source.eligible_count(), limit);
  if (!count)
    throw std::invalid_argument("profile sampling requires eligible images");
  std::vector<std::uint32_t> slots;
  slots.reserve(count);
  std::size_t ordinal = 0;
  for (const auto slot : source.eligible_slots()) {
    if (ordinal++ != ((2 * slots.size() + 1) * source.eligible_count()) / (2 * count))
      continue;
    slots.push_back(slot);
    if (slots.size() == count)
      break;
  }
  return slots;
}

void prepare_calibration_sample(Options& options) {
  if (options.calibration_sample_path.empty())
    return;
  const fs::path output(options.calibration_sample_path);
  if (output.extension() != ".npy" || fs::exists(output))
    throw std::invalid_argument("calibration sample destination must be a new .npy file");
  const auto source = mmltk::backend::data::CompiledDataset::open(options.calibration_path);
  const auto slots =
      representative_slots(source, static_cast<std::size_t>(options.calibration_images));
  const auto count = slots.size();
  if (!output.parent_path().empty())
    fs::create_directories(output.parent_path());
  const auto width = source.header().image_width, height = source.header().image_height;
  auto header =
      std::format("{{'descr': '{}f4', 'fortran_order': False, 'shape': ({}, 3, {}, {}), }}",
                  std::endian::native == std::endian::little ? '<' : '>', count, height, width);
  header.append((64 - (11 + header.size()) % 64) % 64, ' ');
  header += '\n';
  const std::array<unsigned char, 10> prefix{0x93,
                                             'N',
                                             'U',
                                             'M',
                                             'P',
                                             'Y',
                                             1,
                                             0,
                                             static_cast<unsigned char>(header.size()),
                                             static_cast<unsigned char>(header.size() / 256)};
  std::ofstream file(output, std::ios::binary);
  file.exceptions(std::ios::failbit | std::ios::badbit);
  file.write(reinterpret_cast<const char*>(prefix.data()), prefix.size());
  file << header;
  const auto means = torch::tensor(at::ArrayRef<float>(rf::kModelRgbMean)).reshape({3, 1, 1});
  const auto deviations = torch::tensor(at::ArrayRef<float>(rf::kModelRgbStd)).reshape({3, 1, 1});
  auto normalized = torch::empty({3, height, width}, torch::kFloat32);
  std::vector<std::size_t> class_images(source.class_names().size()),
      class_objects(class_images.size());
  std::vector<std::uint8_t> present(class_images.size());
  std::vector<float> scratch;
  for (const auto slot : slots) {
    const auto rgb = source.cpu_pixels(slot, scratch);
    auto pixels =
        torch::from_blob(const_cast<float*>(rgb.data()), {3, height, width}, torch::kFloat32);
    torch::sub_out(normalized, pixels, means);
    normalized.div_(deviations);
    file.write(reinterpret_cast<const char*>(normalized.const_data_ptr()), normalized.nbytes());
    std::ranges::fill(present, false);
    for (const auto row = source.annotations(slot); const auto& label : row.labels) {
      ++class_objects.at(label.class_id);
      present.at(label.class_id) = true;
    }
    for (std::size_t i = 0; i < present.size(); ++i)
      class_images[i] += present[i];
  }
  file.close();
  nlohmann::json coverage = nlohmann::json::array();
  for (std::size_t i = 0; i < class_images.size(); ++i)
    coverage.push_back({{"class", source.class_names()[i]},
                        {"images", class_images[i]},
                        {"objects", class_objects[i]}});
  const nlohmann::json manifest{
    {"source", options.calibration_path},
    {"selection", "midpoint of each equal-sized interval in eligible source order"},
    {"eligible_images", source.eligible_count()},
    {"slots", slots},
    {"width", width},
    {"height", height},
    {"classes", coverage},
    {"source_route", "CPU-only normalized-array export"},
    {"output_bytes", fs::file_size(output)}};
  std::ofstream metadata(output.string() + ".json");
  metadata.exceptions(std::ios::failbit | std::ios::badbit);
  metadata << manifest.dump(2) << '\n';
  metadata.close();
  options.calibration_path = output.string();
}

rf::ValidateRequest validation_request(const Options& options) {
  rf::ValidateRequest request;
  request.compiled_path = options.compiled_path;
  request.source_transfer =
      mmltk::frameworks::reflection::enum_from_name<data::SourceTransfer>(options.transfer);
  request.weights_path = options.checkpoint_path;
  request.preset_name = options.preset_name;
  request.resolution = options.resolution;
  request.onnx_path = options.onnx_path;
  request.tensorrt_path = options.engine_path;
  request.save_engine_path = options.save_engine_path;
  request.batch_size = static_cast<std::size_t>(options.batch_size);
  request.limit_images = static_cast<std::size_t>(options.limit_images);
  request.device_id = options.device_id;
  request.workers = options.workers;
  request.cpu_affinity = options.cpu_affinity;
  request.precision =
      mmltk::frameworks::reflection::enum_from_name<rf::ComputePrecision>(options.native_precision);
  request.eval_order = rf::inference_backend_spelling(request.single_input_kind());
  request.report_json_path = options.report_path;
  if (!options.deployment_precision.empty()) {
    request.deployment.emplace();
    request.deployment->precision =
        mmltk::frameworks::reflection::enum_from_name<rf::DeploymentPrecision>(
            options.deployment_precision);
    request.deployment->batch_size = options.batch_size;
    if (!options.calibration_path.empty())
      request.deployment->calibration = rf::DeploymentCalibration{
        fs::path(options.calibration_path).extension() == ".npy"
            ? rf::CalibrationSource::NormalizedArray
            : rf::CalibrationSource::CompiledDataset,
        options.calibration_path, options.calibration_images, request.source_transfer};
    request.deployment->validate();
    request.eval_order = "tensorrt";
  }
  return request;
}

EvaluateRun run_selected_backend(const Options& options) {
  const auto request = validation_request(options);
  const auto started = std::chrono::steady_clock::now();
  const auto result = rf::run_validation(request);
  const std::uint64_t elapsed_ns = elapsed_ns_since(started);
  rf::write_validation_report(request, result);
  rf::print_validation_run_summary(request, result);
  if (result.cancelled || result.backends.size() != 1)
    throw std::runtime_error("profile evaluation did not complete one backend");
  const auto& measured = result.backends.begin()->second;
  return EvaluateRun{
    elapsed_ns,
    measured.timing.images,
    measured.summary.bbox.ap,
    measured.summary.mask.has_value() ? std::optional<double>(measured.summary.mask->ap)
                                      : std::nullopt,
  };
}

struct FrameInterval final {
  FrameInterval(const Options& options, int frames)
      : first(static_cast<std::size_t>(options.warmup_runs)),
        window(static_cast<std::size_t>(frames)),
        measured(mmltk::common::math::checked_multiply(
            window, static_cast<std::size_t>(options.repetitions), "profile frame count overflow")),
        end(mmltk::common::math::checked_add(first, measured, "profile frame interval overflow")) {}

  [[nodiscard]] bool retain(std::size_t frame) const noexcept { return frame >= first; }

  std::size_t first, window, measured, end;
};

auto allocation_sample(c10::DeviceIndex device) {
  return c10::cuda::CUDACachingAllocator::getDeviceStats(device)
      .allocated_bytes[static_cast<std::size_t>(c10::CachingAllocator::StatType::AGGREGATE)];
}

class AllocationWindow final {
public:
  explicit AllocationWindow(c10::DeviceIndex device) : device_(device) {
    c10::cuda::CUDACachingAllocator::resetPeakStats(device_);
    baseline_ = allocation_sample(device_).current;
  }

  void begin_measurement() {
    warm_ = allocation_sample(device_);
    c10::cuda::CUDACachingAllocator::resetPeakStats(device_);
  }

  void finish() { end_ = allocation_sample(device_); }

  void report(nlohmann::json& result, const std::string& prefix) const {
    result[prefix + "peak_additional_allocated_bytes"] =
        std::max(warm_.peak, end_.peak) - baseline_;
    result[prefix + "warmup_peak_additional_bytes"] = warm_.peak - baseline_;
    result[prefix + "warmed_allocated_bytes"] = warm_.current;
    result[prefix + "warmed_peak_additional_bytes"] = end_.peak - warm_.current;
    result[prefix + "measured_cumulative_allocated_bytes"] = end_.allocated - warm_.allocated;
  }

private:
  c10::DeviceIndex device_;
  std::int64_t baseline_;
  decltype(allocation_sample(0)) warm_{}, end_{};
};

class FrameTiming {
public:
  explicit FrameTiming(const FrameInterval& frames) : window_size_(frames.window) {
    wall_.reserve(frames.measured);
    stream_.reserve(frames.measured);
  }

  template <class Enqueue, class Settle>
  void measure(const c10::cuda::CUDAStream& stream, bool retain, Enqueue&& enqueue,
               Settle&& settle) {
    const auto started = std::chrono::steady_clock::now();
    begin_.record(stream);
    auto result = enqueue();
    end_.record(stream);
    end_.synchronize();
    settle(std::move(result));
    if (retain) {
      wall_.push_back(static_cast<double>(elapsed_ns_since(started)) / 1e6);
      stream_.push_back(begin_.elapsed_time(end_));
    }
  }

  nlohmann::json report() const {
    auto summarize = [](std::span<const double> wall, std::span<const double> gpu) {
      const auto wall_mean =
          std::accumulate(wall.begin(), wall.end(), 0.) / static_cast<double>(wall.size());
      nlohmann::json row = {{"measured_frames", wall.size()},
                            {"wall_mean_ms", wall_mean},
                            {"stream_mean_ms", std::accumulate(gpu.begin(), gpu.end(), 0.) /
                                                   static_cast<double>(gpu.size())},
                            {"frames_per_second", 1000. / wall_mean}};
      for (const auto& [label, samples] : {std::pair{"wall", wall}, std::pair{"stream", gpu}}) {
        std::vector<double> sorted(samples.begin(), samples.end());
        std::ranges::sort(sorted);
        row[std::format("{}_max_ms", label)] = sorted.back();
        for (const auto& [p, value] : sample_quantiles(sorted))
          row[std::format("{}_p{}_ms", label, p)] = value;
        if (label == std::string_view{"wall"})
          row["wall_median_ms"] = sorted[sorted.size() / 2];
      }
      return row;
    };
    auto report = summarize(wall_, stream_);
    auto windows = nlohmann::json::array();
    if (window_size_ == wall_.size()) {
      windows.push_back(report);
    } else {
      for (std::size_t offset = 0; offset < wall_.size(); offset += window_size_)
        windows.push_back(summarize(std::span{wall_}.subspan(offset, window_size_),
                                    std::span{stream_}.subspan(offset, window_size_)));
    }
    report["windows"] = std::move(windows);
    report["quantile_method"] =
        "nearest rank per settled invocation; p95 needs 20 and p99 needs 100; wall_median_ms "
        "retains the upper middle sample";
    return report;
  }

private:
  std::size_t window_size_;
  at::cuda::CUDAEvent begin_{cudaEventDefault}, end_{cudaEventDefault};
  std::vector<double> wall_, stream_;
};

void write_latency_report(const Options& options, const nlohmann::json& report) {
  std::cout << report.dump(2) << '\n';
  if (!options.report_path.empty()) {
    std::ofstream file(options.report_path);
    file.exceptions(std::ios::failbit | std::ios::badbit);
    file << report.dump(2) << '\n';
    file.close();
  }
}

struct LatencyContext {
  const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
  rf::ValidateRequest request;
  c10::DeviceIndex device;
  c10::cuda::CUDAGuard guard;
  c10::cuda::CUDAStream stream;
  c10::cuda::CUDAStreamGuard stream_guard;

  explicit LatencyContext(const Options& options)
      : request(validation_request(options)),
        device(static_cast<c10::DeviceIndex>(options.device_id)),
        guard(device),
        stream(c10::cuda::getStreamFromPool(false, device)),
        stream_guard(stream) {}

  rf::RfdetrRuntimeBackendOptions backend(const Options& options) const {
    rf::RfdetrRuntimeBackendOptions result;
    result.artifacts = static_cast<const rf::ModelArtifactRequest&>(request);
    result.backend =
        request.deployment ? rf::InferenceArtifactKind::TensorRt : request.single_input_kind();
    result.deployment = request.deployment;
    result.lane.device = options.device_id;
    result.lane.save_compiled_model_path = options.save_engine_path;
    result.lane.command_stream = {reinterpret_cast<std::uintptr_t>(stream.stream()), true};
    return result;
  }
};

struct ProfileInputs final {
  std::shared_ptr<data::CompiledTransferWindow::Counts> transfers =
      std::make_shared<data::CompiledTransferWindow::Counts>();
  std::uint64_t converted_frames{};
  gpu::DeviceDmaPool& pool;
  data::CompiledSourceReader reader;
  const LatencyContext& latency;
  std::vector<std::uint32_t> slots;
  unsigned width, height;
  gpu::DeviceDmaPool::Lease converted;
  std::uint8_t* bgr{};
  std::uint64_t conversion_ns{};

  static gpu::DeviceDmaPool& require_pool(int device) {
    auto* result = gpu::DeviceDmaSession::Application().Find(device);
    if (!result || !result->current_context())
      throw std::runtime_error("profile source context unavailable");
    return *result;
  }

  ProfileInputs(const Options& options, const data::CompiledDataset& source,
                const LatencyContext& context)
      : pool(require_pool(options.device_id)),
        reader(source, pool, context.request, {.counters = transfers}),
        latency(context),
        slots(representative_slots(source,
                                   std::min(32, options.limit_images ? options.limit_images : 32))),
        width(options.source_width),
        height(options.source_height) {}

  // The same exclusive grant is overwritten only after all previous provider
  // receipts settle, or on the same ordered preparation stream for model-only.
  const std::uint8_t* prepare(std::size_t frame) {
    const auto start = std::chrono::steady_clock::now();
    if (!converted) {
      if (std::uint64_t(width) * height > gpu::kDmaSlotBytes / 3 ||
          reader.source().header().image_stride > gpu::kDmaSourceBytes - gpu::kDmaSlotBytes)
        throw std::invalid_argument(
            "profile BGR and compiled input exceed the source grant budget");
      const auto bytes = width * height * 3U;
      const gpu::DmaRequest request{.key = {.generation = 1, .useful_bytes = bytes},
                                    .view = {{gpu::SourceLayout::Packed, gpu::SourceChannels::Bgr,
                                              gpu::SourceElement::U8, width, height, width * 3U},
                                             0,
                                             bytes},
                                    .padded_bytes = bytes,
                                    .alignment = 1,
                                    .producer = gpu::DmaProducer::Cuda};
      for (;;) {
        const auto progress = pool.progress();
        converted = pool.Reserve(request);
        if (converted)
          break;
        if (!pool.WaitProgress(progress))
          throw std::runtime_error("profile BGR grant revoked");
      }
      bgr = reinterpret_cast<std::uint8_t*>(converted.Submit().address);
    }
    const auto slot = slots[frame % slots.size()];
    reader.images({&slot, 1}, latency.stream.stream(),
                  [&](std::size_t, const data::CompiledSlice& slice) {
                    rf::resize_compiled_bgr(slice, bgr, width, height, latency.stream.stream());
                  });
    latency.stream.synchronize();
    ++converted_frames;
    conversion_ns += elapsed_ns_since(start);
    return bgr;
  }

  void finish() {
    latency.stream.synchronize();
    if (converted)
      converted.Complete({.original = true, .visible = true, .valid_payload = false});
  }

  void report(nlohmann::json& report) const {
    const auto& counts = *transfers;
    report["source_conversion_ns"] = conversion_ns;
    report["source_conversion_scope"] =
        "includes warmup and input acquisition, excludes detector execution";
    report["source_selection"] =
        mmltk::frameworks::reflection::enum_name(latency.request.source_transfer);
    report["source_route"] = reader.actual() == data::SourceTransfer::DmaRequired
                                 ? (reader.source().raw() ? "raw" : "file")
                             : reader.actual() == data::SourceTransfer::GdrCopy ? "GdrCopy"
                                                                                : "H2d";
    report["source_host_bytes"] = counts.host.load();
    report["source_file_bytes"] = counts.file.load();
    report["source_raw_bytes"] = counts.raw.load();
    report["source_physical_requests"] = counts.physical.load();
    report["source_cache_hits"] = counts.hits.load();
    report["source_repeat_aliases"] = counts.aliases.load();
    report["bgr_conversions"] = converted_frames;
    report["source_transfer"] = mmltk::frameworks::reflection::enum_name(reader.actual());
    report["source_transfer_reason"] = reader.reason();
    report["source_pool_epoch"] = pool.backing().epoch;
    report["bgr_grant_bytes"] = bgr ? width * height * 3U : 0;
  }
};

// The producer owns one reusable source grant through every completed graph.
// Publication uses the same GPU admission words as Live ingress; disk loading
// and the fixture's BGR conversion remain outside the detection interval.
struct ProfilePublication final {
  std::shared_ptr<torch::Tensor> control;
  std::shared_ptr<live::DeviceFrameView> frame = std::make_shared<live::DeviceFrameView>();
  live::detail::DeviceFrameGeneration* marker{};
  at::cuda::CUDAEvent ordered{cudaEventDisableTiming};
  const c10::cuda::CUDAStream producer;
  at::cuda::CUDAEvent& ready;

  ProfilePublication(ProfileInputs& samples, const c10::cuda::CUDAStream& stream,
                     at::cuda::CUDAEvent& dependency)
      : producer(stream), ready(dependency) {
    control = std::make_shared<torch::Tensor>(torch::zeros(
        {sizeof(live::detail::DeviceFrameAdmission) + sizeof(live::detail::DeviceFrameGeneration)},
        torch::TensorOptions().device(stream.device()).dtype(torch::kUInt8)));
    auto* words = control->data_ptr<std::uint8_t>();
    frame->admission = reinterpret_cast<live::detail::DeviceFrameAdmission*>(words);
    marker = reinterpret_cast<live::detail::DeviceFrameGeneration*>(
        words + sizeof(live::detail::DeviceFrameAdmission));
    frame->publication = marker;
    frame->admission_owner = control;
    frame->capture_identity = {1, 1};
    frame->capture.identity = {1, 1};
    frame->capture.source_extent = frame->allocation_extent =
        frame->initialized_extent = {samples.width, samples.height};
    frame->capture.sampled = {0, 0, samples.width, samples.height};
    frame->width = frame->region.width = samples.width;
    frame->height = frame->region.height = samples.height;
    frame->pixels = frame->allocation_base = reinterpret_cast<CUdeviceptr>(samples.bgr);
    frame->pitch_bytes = std::size_t(samples.width) * 3;
    frame->allocation_bytes = frame->pitch_bytes * samples.height;
    frame->stream = producer.stream();
    publish(1);
  }

  void publish(std::uint64_t ordinal) {
    frame->arrival = {1, ordinal, 1, 1};
    frame->frame = {1, ordinal};
    ensure_cuda_ok(
        live::detail::produce_frame(
            marker,
            {frame->admission, reinterpret_cast<const std::uint8_t*>(frame->pixels), 1, ordinal},
            false, producer.stream()),
        "publish profile source generation");
    ready.record(producer);
    frame->ready = ready.event();
  }

  void after(const c10::cuda::CUDAStream& consumer) {
    ordered.record(consumer);
    ordered.block(producer);
  }
};

std::vector<runtime::AnalysisRegion> profile_regions(const Options& options) {
  const auto count = static_cast<unsigned>(options.analysis_crops);
  std::vector<runtime::AnalysisRegion> regions;
  const auto w = static_cast<std::uint32_t>(options.source_width),
             h = static_cast<std::uint32_t>(options.source_height);
  nlohmann::json geometry = nlohmann::json::array();
  if (!options.analysis_regions.empty())
    geometry = nlohmann::json::parse(options.analysis_regions);
  else
    for (unsigned i = 0; i < count; ++i) {
      const unsigned width = count == 1 ? w : std::min(w, 432U),
                     height = count == 1 ? h : std::min(h, 432U);
      geometry.push_back({std::uint64_t(w - width) * i / 2, (h - height) / 2, width, height});
    }
  if (!geometry.is_array() || geometry.size() != count)
    throw std::invalid_argument("one source-space rectangle required per analysis crop");
  for (unsigned i = 0; i < count; ++i) {
    const auto& row = geometry.at(i);
    if (!row.is_array() || row.size() != 4 ||
        !std::ranges::all_of(row, [](const nlohmann::json& v) {
          return v.is_number_integer() && v >= 0 && v <= UINT32_MAX;
        }))
      throw std::invalid_argument("analysis rectangle requires four unsigned source pixels");
    const auto rectangle = geometry.at(i).get<std::array<std::uint32_t, 4>>();
    const runtime::AnalysisRegion region{rectangle[0], rectangle[1], rectangle[2], rectangle[3]};
    if (!region.valid() || region.width > w || region.height > h || region.x > w - region.width ||
        region.y > h - region.height)
      throw std::invalid_argument("analysis rectangle outside source");
    regions.push_back(region);
  }
  return regions;
}

void run_model(const Options& options) {
  LatencyContext latency(options);
  const auto& request = latency.request;
  const auto device = latency.device;
  const auto& stream = latency.stream;
  auto selection = latency.backend(options);
  const auto source = mmltk::backend::data::CompiledDataset::open(options.compiled_path);
  auto side = source.header().image_width;
  const bool matched = options.analysis_crops != 1 || options.method.has_value() ||
                       !options.analysis_regions.empty();
  const bool batched = matched && options.batch_size != 1;
  if (batched && options.batch_size != options.analysis_crops)
    throw std::invalid_argument("matched model-only batch must contain one row per crop");
  if (!source.eligible_count() || (!matched && source.header().image_height != side))
    throw std::invalid_argument("model profile requires square eligible compiled images");
  ProfileInputs samples(options, source, latency);
  const auto first = *source.eligible_slots().begin();
  const auto device_options = torch::TensorOptions().device(torch::Device(torch::kCUDA, device));
  torch::Tensor input;
  if (!matched) {
    input = torch::empty({options.batch_size, 3, source.header().image_height, side},
                         device_options.dtype(torch::kFloat32));
    const auto started = std::chrono::steady_clock::now();
    samples.reader.images(
        {&first, 1}, stream.stream(), [&](std::size_t, const data::CompiledSlice& slice) {
          for (int row = 0; row < options.batch_size; ++row)
            rf::normalize_gpu_batch(nullptr, input[row].data_ptr(), 1, 1,
                                    source.header().image_height, side,
                                    rf::GpuPreprocessOutputType::Float32, stream.stream(), slice);
        });
    stream.synchronize();
    samples.conversion_ns += elapsed_ns_since(started);
  }
  torch::Tensor mask;
  // Borrowed addresses and crop samples outlive every model and serialized lane, including exceptional retirement.
  std::vector<torch::Tensor> bindings;
  std::vector<std::vector<torch::Tensor>> prepared(batched ? 1 : options.analysis_crops);
  std::shared_ptr<rf::NativeRfDetrModel> native;
  rf::ModelTask task{};
  std::array<std::int64_t, 3> shape{};
  std::size_t model_candidates{};
  std::shared_ptr<rf::RfdetrRuntimeBackend> serialized;
  std::shared_ptr<const rf::ClassArtifactAdmission> admission;
  bool include_masks = false;
  if (*selection.backend == rf::InferenceArtifactKind::Weights) {
    auto resolved = rf::resolve_model_state(request.weights_path, request.preset_name,
                                            request.resolution, request.class_layout_path);
    admission = resolved.model_state.class_artifact;
    if (matched)
      side = resolved.artifacts.config.resolution;
    task = resolved.artifacts.config.task;
    shape = {options.batch_size, resolved.artifacts.config.num_queries,
             resolved.artifacts.config.num_classes};
    if (resolved.artifacts.config.resolution != static_cast<int>(side))
      throw std::invalid_argument("model profile compiled size differs from model resolution");
    include_masks = resolved.artifacts.config.has_masks();
    native = std::make_unique<rf::NativeRfDetrModel>(resolved.artifacts.config,
                                                     resolved.artifacts.class_layout);
    native->commit_normalized_state(native->stage_normalized_state(
        resolved.model_state.entries(), rf::detail::NormalizedModelStateAdmission::RequiredCore));
    native->to(torch::Device(torch::kCUDA, device));
    native->eval();
    native->freeze_inference_weights();
    native->optimize_for_inference(options.batch_size, false, request.compilation_mode);
    model_candidates = rf::PredictionCapacity::Resolve(
                           selection.lane.maximum_detections, options.batch_size, shape[1],
                           shape[2], side, side, false, native->class_layout()->eligible_count())
                           .candidates;
  } else {
    serialized = rf::make_rfdetr_runtime_backend(selection);
    admission = serialized->class_artifact();
    const auto& binding = serialized->model_info().input;
    if (matched)
      side = serialized->static_resolution();
    task = serialized->output_contract().task;
    model_candidates = serialized->analysis_capacity().candidates;
    std::copy_n(serialized->logits_shape().extents.begin(), 3, shape.begin());
    if (binding.shape.rank != 4 || binding.shape.extents[0] != options.batch_size ||
        binding.shape.extents[1] != 3 || binding.shape.extents[2] != side ||
        binding.shape.extents[3] != side)
      throw std::invalid_argument(
          "model profile compiled size or batch differs from runtime binding");
  }
  const auto execution = native ? rf::resolve_cuda_precision(request.precision, options.device_id)
                                : rf::torch_type(serialized->input_element_type());
  if (!matched)
    input = input.to(execution);
  mask = torch::zeros({options.batch_size, side, side}, device_options.dtype(torch::kBool));
  std::vector<c10::cuda::CUDAStream> workers{stream};
  std::vector<std::shared_ptr<rf::NativeRfDetrModel>> models;
  std::vector<std::shared_ptr<rf::RfdetrRuntimeBackend>> engines;
  if (native)
    models.push_back(native);
  else
    engines.push_back(serialized);
  std::vector<std::uint32_t> slots{static_cast<std::uint32_t>(first)};
  nlohmann::json geometry = nlohmann::json::array();
  if (matched) {
    namespace raster = mmltk::backend::imaging::raster;
    const auto format = rf::analysis_input_format(execution);
    const auto crop_options = device_options.dtype(format.storage);
    slots = samples.slots;
    const auto regions = profile_regions(options);
    for (const auto& r : regions)
      geometry.push_back({r.x, r.y, r.width, r.height});
    for (std::size_t sample = 0; sample < slots.size(); ++sample) {
      const auto* image = samples.prepare(sample);
      if (batched)
        prepared.front().push_back(torch::empty({options.batch_size, 3, side, side}, crop_options));
      for (unsigned i = 0; i < regions.size(); ++i) {
        const auto& r = regions[i];
        auto normalized = batched ? prepared.front().back()[i].unsqueeze(0)
                                  : torch::empty({1, 3, side, side}, crop_options);
        const auto offset = (std::size_t(r.y) * options.source_width + r.x) * 3;
        ensure_cuda_ok(static_cast<cudaError_t>(raster::launch_bgr_to_normalized_planar_rgb(
                           image + offset, std::size_t(options.source_width) * 3, r.width, r.height,
                           normalized.data_ptr(), side, side, format.writer,
                           {rf::kModelRgbMean, rf::kModelRgbStd},
                           reinterpret_cast<std::uintptr_t>(stream.stream()))),
                       "prepare matched model-only crop input");
        if (!batched)
          prepared[i].push_back(std::move(normalized));  // Match provider input precisely.
      }
    }
    samples.finish();
    for (std::size_t i = 1; i < prepared.size() * options.model_inflight; ++i) {
      auto worker = c10::cuda::getStreamFromPool(false, device);
      workers.push_back(worker);
      const c10::cuda::CUDAStreamGuard guard(worker);
      if (native)
        models.push_back(
            native->make_inference_clone(options.batch_size, request.compilation_mode));
      else
        engines.push_back(
            serialized->MakeLane({reinterpret_cast<std::uintptr_t>(worker.stream()), true}));
      worker.synchronize();
    }
    for (unsigned i = 0; i < workers.size(); ++i) {
      const c10::cuda::CUDAStreamGuard guard(workers[i]);
      bindings.push_back(torch::empty_like(prepared[i % prepared.size()].front()));
    }
  } else
    bindings.push_back(input);
  std::vector<runtime::RuntimeTensorBuffer> serialized_inputs;
  if (serialized) {
    serialized_inputs.reserve(bindings.size());
    for (const auto& tensor : bindings)
      serialized_inputs.push_back(rf::input_buffer(tensor));
  }
  stream.synchronize();
  const auto preparation_seconds = seconds_from_ns(elapsed_ns_since(latency.started));
  const FrameInterval frames(options, options.model_frames);
  FrameTiming timing(frames);
  namespace cuda_scope = mmltk::backend::ml::cuda;
  auto execute = [&] {
    at::cuda::CUDAEvent begin(cudaEventDisableTiming);
    std::vector<at::cuda::CUDAEvent> finished(workers.size());
    std::vector<rf::ModelOutputs> outputs;
    outputs.reserve(workers.size());
    std::vector<runtime::RuntimeSubmission> receipts;
    receipts.reserve(workers.size());
    for (std::size_t frame = 0; frame < frames.end; ++frame) {
      outputs.clear();
      receipts.clear();
      if (matched) {
        for (std::size_t i = 0; i < bindings.size(); ++i) {
          const auto& lane_inputs = prepared[i % prepared.size()];
          const auto sample = frame * options.model_inflight + i / prepared.size();
          bindings[i].copy_(lane_inputs[sample % lane_inputs.size()], true);
        }
        stream.synchronize();  // Source staging precedes both the wall and CUDA forward intervals.
      }
      timing.measure(
          stream, frames.retain(frame),
          [&] {
            if (workers.size() > 1)
              begin.record(stream);
            for (unsigned i = 0; i < workers.size(); ++i) {
              c10::cuda::CUDAStreamGuard worker(workers[i]);
              if (i)
                begin.block(workers[i]);
              if (native) {
                outputs.push_back(models[i]->forward({bindings[i], mask}, include_masks,
                                                     rf::ModelOutputSelection::Final));
                if (i)
                  finished[i].record(workers[i]);
              } else
                receipts.push_back(engines[i]->Prime(serialized_inputs[i]));
            }
            for (unsigned i = 1; i < workers.size(); ++i) {
              if (native)
                finished[i].block(stream);
              else
                ensure_cuda_ok(
                    cudaStreamWaitEvent(
                        stream.stream(),
                        reinterpret_cast<cudaEvent_t>(receipts[i].completion_event()), 0),
                    "join model-only forward");
            }
            return std::span(receipts);
          },
          [&](auto batch) {
            for (unsigned i = 0; i < batch.size(); ++i)
              engines[i]->ReleaseAfterCompletion(std::move(batch[i]));
          });
    }
  };
  cuda_scope::run_with_torch_cuda_scope(
      {.device = options.device_id,
       .stream = reinterpret_cast<std::uintptr_t>(stream.stream()),
       .inference_mode = true,
       .autocast = native && execution != at::kFloat,
       .precision = execution},
      execute);
  for (auto& engine : engines)
    if (engine->Close() != runtime::kRuntimeSuccess)
      throw std::runtime_error("model profile runtime retirement failed");
  cudaDeviceProp properties{};
  ensure_cuda_ok(cudaGetDeviceProperties(&properties, options.device_id), "profile GPU properties");
  auto report = timing.report();
  report["provider"] = rf::inference_backend_spelling(*selection.backend);
  report["scores"] = shape;
  report["task"] = mmltk::frameworks::reflection::enum_name(task);
  report["candidate_capacity"] = model_candidates;
  report["forwards_per_frame"] = workers.size() / options.model_inflight;
  report["concurrent_lanes"] = workers.size();
  report["inflight_frames"] = options.model_inflight;
  const auto report_dispatch_groups = [&](nlohmann::json& row) {
    row["dispatch_groups"] = row.at("measured_frames");
    row["dispatch_groups_per_second"] = row.at("frames_per_second");
    row["measured_frames"] = row.at("dispatch_groups").get<std::size_t>() * options.model_inflight;
    row["frames_per_second"] =
        row.at("dispatch_groups_per_second").get<double>() * options.model_inflight;
  };
  report_dispatch_groups(report);
  for (auto& window : report["windows"])
    report_dispatch_groups(window);
  report["source_slots"] = slots;
  if (matched) {
    report["source_extent"] = {options.source_width, options.source_height};
    report["ordered_regions"] = geometry;
  }
  if (admission->companion_digest())
    report["companion_sha256"] = mmltk::common::types::hex_encode(*admission->companion_digest());
  if (admission->descriptor_digest())
    report["descriptor_sha256"] = mmltk::common::types::hex_encode(*admission->descriptor_digest());
  report.update(
      {{"scope",
        "model forward group with every task head on preloaded normalized GPU inputs; excludes "
        "preprocessing, copies, postprocessing, capture and drawing"},
       {"cuda_device", options.device_id},
       {"gpu_name", properties.name},
       {"gpu_uuid", mmltk::common::types::hex_encode(
                        {reinterpret_cast<const std::uint8_t*>(properties.uuid.bytes),
                         sizeof(properties.uuid.bytes)})},
       {"compiled_path", options.compiled_path},
       {"source_slot", first},
       {"input_size", side},
       {"batch_size", options.batch_size},
       {"artifact", admission->artifact_path().string()},
       {"artifact_sha256", mmltk::common::types::hex_encode(admission->file()->sha256)},
       {"images_per_second", report.at("frames_per_second").get<double>() * options.batch_size *
                                 static_cast<double>(workers.size() / options.model_inflight)},
       {"native_precision", options.native_precision},
       {"deployment_precision", options.deployment_precision},
       {"warmup_frames", frames.first},
       {"preparation_seconds", preparation_seconds}});
  samples.report(report);
  write_latency_report(options, report);
}

// Exercise the actual Live provider with a bounded, prepared BGR grant.
// Charge disk and BGR conversion outside the matched provider interval.
void run_analysis(const Options& options) {
  LatencyContext latency(options);
  const auto& request = latency.request;
  const auto device = latency.device;
  const auto& stream = latency.stream;
  cudaDeviceProp properties{};
  ensure_cuda_ok(cudaGetDeviceProperties(&properties, options.device_id), "profile GPU properties");
  const auto uuid = mmltk::common::types::hex_encode(
      {reinterpret_cast<const std::uint8_t*>(properties.uuid.bytes),
       sizeof(properties.uuid.bytes)});
  auto backend = latency.backend(options);
  backend.lane.native_precision = request.precision;
  backend.lane.selection_method = options.method;
  // Keep inputs and output storage alive until provider shutdown, including exceptional retirement.
  const auto source = data::CompiledDataset::open(options.compiled_path);
  ProfileInputs samples(options, source, latency);
  const auto& slots = samples.slots;
  const auto output_options =
      torch::TensorOptions().device(torch::Device(torch::kCUDA, device)).dtype(torch::kUInt8);
  std::vector<torch::Tensor> planes;
  std::vector<runtime::AnalysisAnnotationStorage> outputs(options.analysis_crops);
  std::vector<c10::cuda::CUDAStream> streams;
  std::vector<std::shared_ptr<runtime::AnalysisProvider>> providers;
  for (unsigned i = 0; i < outputs.size(); ++i) {
    const auto worker = c10::cuda::getStreamFromPool(false, device);
    streams.push_back(worker);
    backend.lane.command_stream = {reinterpret_cast<std::uintptr_t>(worker.stream()), true};
    providers.push_back(rf::MakeRfdetrAnalysisProvider(backend, 0.F));
    providers.back()->VerifyAdmission({});
  }
  const auto meaning = providers.front()->catalog();
  const auto width = source.header().image_width, height = source.header().image_height;
  const auto w = static_cast<std::uint32_t>(options.source_width),
             h = static_cast<std::uint32_t>(options.source_height);
  const auto regions = profile_regions(options);
  nlohmann::json geometry = nlohmann::json::array();
  for (unsigned i = 0; i < outputs.size(); ++i) {
    const auto& region = regions[i];
    geometry.push_back({region.x, region.y, region.width, region.height});
    auto& output = outputs[i];
    const auto capacity = providers[i]->capacity(region);
    output = {.source_region = region,
              .value_capacity = capacity.candidates,
              .keypoint_capacity = capacity.joints};
    output.ranking.emplace();
    runtime::visit_analysis_planes(output, [&]<std::meta::info>(auto rule, auto& buffer) {
      if (rule.head == runtime::AnalysisPlaneHead::Keypoints && !capacity.joints)
        return;
      if (rule.head == runtime::AnalysisPlaneHead::Masks && !capacity.mask_width)
        return;
      buffer = rule.describe(capacity);
      auto& allocation = planes.emplace_back(
          torch::empty({static_cast<std::int64_t>(buffer.capacity_bytes)}, output_options));
      buffer.address = reinterpret_cast<std::uintptr_t>(allocation.data_ptr());
    });
  }
  at::cuda::CUDAEvent ready(cudaEventDisableTiming);
  ready.record(stream);
  ready.synchronize();
  std::vector<cudaStream_t> commands;
  for (const auto& worker : streams)
    commands.push_back(worker.stream());
  std::optional<ProfilePublication> publication;
  live::LiveGpuPipeline pipeline;
  runtime::AnalysisActivity setup_activity, measured_activity;
  bool captured = false, generated = false;
  if (options.live_pipeline) {
    samples.prepare(0);
    publication.emplace(samples, stream, ready);
    const runtime::AnalysisActivity::Scope observation(&setup_activity);
    if (!pipeline.Prepare(publication->frame, 1, 0, providers, commands, outputs) ||
        !pipeline.Captured())
      throw std::runtime_error("Live profile graph unavailable: " + pipeline.facts().reason);
    captured = true;
    generated = pipeline.CanPublish(publication->frame);
  }
  const auto preparation_seconds = seconds_from_ns(elapsed_ns_since(latency.started));
  const FrameInterval frames(options, options.analysis_frames);
  FrameTiming timing(frames);
  std::vector<runtime::AnalysisRankingWork> ranking(outputs.size());
  std::vector<runtime::AnalysisResult> results;
  results.reserve(outputs.size());
  AllocationWindow provider_allocations(device);
  std::vector<double> callback_span;
  callback_span.reserve(frames.measured);
  std::vector<std::uint64_t> ingress_to_retirement;
  ingress_to_retirement.reserve(frames.measured);
  for (std::size_t frame = 0; frame < frames.end; ++frame) {
    const bool retain = frames.retain(frame);
    if (frame == frames.first)
      provider_allocations.begin_measurement();
    results.clear();
    for (auto& output : outputs)
      output.count.Reset();
    const auto ingress_start = std::chrono::steady_clock::now();
    const auto* image = samples.prepare(frame);
    runtime::DetectorExecution detector{};
    if (captured) {
      runtime::AnalysisActivity activity;
      const runtime::AnalysisActivity::Scope observation(&activity);
      if (!pipeline.Prepare(publication->frame, 1, 0, providers, commands, outputs))
        throw std::runtime_error("Live profile lost its prepared inputs");
      if (pipeline.CanPublish(publication->frame) != generated)
        throw std::runtime_error("Live profile dispatch changed within a treatment");
      timing.measure(
          streams.front(), retain,
          [&] {
            if (generated)
              pipeline.Arm(publication->frame);
            publication->after(streams.front());
            publication->publish(frame + 2);
            if (generated)
              pipeline.SourceReady(publication->frame);
            else
              pipeline.Submit(*publication->frame, commands);
            return generated;
          },
          [&](bool device_launch) {
            detector = pipeline.Finish(outputs);
            if (!detector.valid() || pipeline.facts().device_launched != device_launch)
              throw std::runtime_error("Live profile did not complete its selected GPU path");
          });
      if (retain)
        measured_activity += activity;
    } else
      timing.measure(
          stream, retain,
          [&] {
            ready.record(stream);  // Every lane starts after the common timing marker.
            for (unsigned i = 0; i < outputs.size(); ++i) {
              auto& output = outputs[i];
              results.push_back(providers[i]->Analyze(
                  {.identity = {frame + 1, 1},
                   .source = {runtime::AnalysisDeviceBuffer::describe(
                                  {3, {h, w, 3}}, runtime::AnalysisElementType::Uint8,
                                  reinterpret_cast<std::uintptr_t>(image)),
                              std::size_t(w) * 3, w, h, 3, options.device_id},
                   .source_ready = {options.device_id,
                                    reinterpret_cast<std::uintptr_t>(ready.event()),
                                    reinterpret_cast<std::uintptr_t>(stream.stream())},
                   .regions = {&output.source_region, 1},
                   .annotations = {&output, 1},
                   .measure_detector = bool(options.measure_detector)}));
            }
            for (const auto& result : results) {
              if (result.terminal() != runtime::AnalysisTerminal::Completed)
                throw std::runtime_error("analysis profile submission failed");
              ensure_cuda_ok(
                  cudaStreamWaitEvent(stream.stream(),
                                      reinterpret_cast<cudaEvent_t>(result.completion().event), 0),
                  "join actual crop completion");
            }
            return std::span(results);
          },
          [&](auto receipts) {
            for (unsigned i = 0; i < receipts.size(); ++i) {
              runtime::DetectorExecution interval{};
              if (!providers[i]->ReleaseAfterCompletion(std::move(receipts[i]), &interval))
                throw std::runtime_error("analysis profile settlement failed");
              if (options.measure_detector && !detector.include(interval))
                throw std::runtime_error("physical detector interval missing");
            }
          });
    if (retain)
      ingress_to_retirement.push_back(elapsed_ns_since(ingress_start));
    if (retain && detector.valid())
      callback_span.push_back(double(detector.end_ns - detector.begin_ns) / 1e6);
    for (unsigned i = 0; i < outputs.size(); ++i) {
      const auto& work = *outputs[i].ranking;
      if (frame && work != ranking[i])
        throw std::runtime_error("physical ranking treatment changed within a profile");
      ranking[i] = work;
    }
  }
  provider_allocations.finish();
  const auto dispatch = pipeline.facts();
  ensure_cuda_ok(pipeline.Close(), "retire profiled Live graph");
  for (auto& provider : providers)
    if (!provider->Shutdown())
      throw std::runtime_error("analysis profile shutdown failed");
  samples.finish();
  auto report = timing.report();
  samples.report(report);
  report["source_through_provider_retirement_ns"] = ingress_to_retirement;
  report["source_extent"] = {w, h};
  report["ordered_regions"] = geometry;
  report["measure_detector"] = bool(options.measure_detector);
  report["dispatch"] =
      captured ? (generated ? "device-generated Live graph" : "host-launched Live graph")
               : "provider submission";
  report["producer"] = "prepared compiled-data BGR grant; physical capture is not measured";
  if (captured) {
    report["nearest_neighbor"] = dispatch.nearest;
    report["combined_resize"] = dispatch.combined;
    report["dispatch_qualification"] =
        mmltk::frameworks::reflection::enum_name(dispatch.qualification);
    report["dispatch_reason"] = dispatch.reason;
    const auto activity_report = [&](const runtime::AnalysisActivity& activity, const char* key) {
      auto& counters = report[key];
      runtime::visit_analysis_activity(activity,
                                       [&](auto name, auto value) { counters[name] = value; });
    };
    activity_report(setup_activity, "setup_activity");
    activity_report(measured_activity, "measured_activity");
  }
  provider_allocations.report(report, "provider_");
  report["requested_selection"] =
      options.method ? nlohmann::json(options.selection_method) : nlohmann::json(nullptr);
  for (unsigned i = 0; i < ranking.size(); ++i) {
    const auto& work = ranking[i];
    const auto& artifact = providers[i]->catalog().artifact;
    if (!artifact || !artifact->file)
      throw std::runtime_error("profile crop artifact unavailable");
    nlohmann::json crop{
      {"artifact_sha256", mmltk::common::types::hex_encode(artifact->file->sha256)},
      {"companion_sha256",
       artifact->companion ? nlohmann::json(mmltk::common::types::hex_encode(*artifact->companion))
                           : nlohmann::json(nullptr)},
      {"descriptor_sha256", artifact->descriptor ? nlohmann::json(mmltk::common::types::hex_encode(
                                                       *artifact->descriptor))
                                                 : nlohmann::json(nullptr)}};
    runtime::visit_analysis_ranking(work, [&](auto key, const auto& value) { crop[key] = value; });
    report["crop_work"].push_back(std::move(crop));
  }
  std::ranges::sort(callback_span);
  if (!callback_span.empty())
    for (const auto& [p, value] : sample_quantiles(std::span<const double>(callback_span)))
      report["detector_span_ms"]["p" + std::to_string(p)] = value;
  if (options.method && !ranking.front().operation.empty()) {
    const auto& work = ranking.front();
    const auto rows = work.scores.extents[0], queries = work.scores.extents[1],
               classes = work.scores.extents[2];
    auto probabilities =
        torch::arange(std::int64_t(rows) * queries * classes, output_options.dtype(torch::kFloat32))
            .mul_(0.37)
            .sin_()
            .mul_(24)
            .sigmoid_()
            .reshape({rows, std::int64_t(queries) * classes});
    rf::PostprocessLane lane(
        std::make_shared<const rf::ResolvedClassLayout>(rf::unresolved_class_layout(classes)),
        options.method);
    runtime::AnalysisRankingWork observed{};
    FrameTiming selector(frames);
    stream.synchronize();
    AllocationWindow selector_allocations(device);
    for (std::size_t frame = 0; frame < frames.end; ++frame) {
      if (frame == frames.first)
        selector_allocations.begin_measurement();
      selector.measure(
          stream, frames.retain(frame),
          [&] { return lane.Rank(probabilities, work.selected_per_row, &observed); },
          [](auto&&) {});
    }
    selector_allocations.finish();
    auto& scope = report["selector_only"] = selector.report();
    scope["operation"] = observed.operation;
    scope["ordered"] = observed.ordered_per_row;
    scope["key_bytes"] = observed.key_storage_bytes;
    scope["eager_key_bytes"] = observed.eager_key_bytes;
    scope["captured_key_bytes"] = observed.captured_key_bytes;
    selector_allocations.report(scope, "");
    scope["input"] = "fixed FP32 post-sigmoid probabilities at the admitted crop ranking shape";
  }
  report.update(
      {{"scope",
        "Live provider: GPU BGR source through preprocessing, model, postprocessing and settled "
        "annotations; excludes capture and drawing"},
       {"cuda_device", options.device_id},
       {"gpu_name", properties.name},
       {"gpu_uuid", uuid},
       {"artifact", meaning.artifact ? meaning.artifact->path.string() : ""},
       {"artifact_sha256", meaning.artifact && meaning.artifact->file
                               ? mmltk::common::types::hex_encode(meaning.artifact->file->sha256)
                               : ""},
       {"compiled_path", options.compiled_path},
       {"compiled_width", width},
       {"compiled_height", height},
       {"native_precision", options.native_precision},
       {"deployment_precision", options.deployment_precision},
       {"source_size", options.source_size},
       {"source_images", slots.size()},
       {"source_slots", slots},
       {"batch_size", 1},
       {"warmup_frames", frames.first},
       {"preparation_seconds", preparation_seconds}});
  write_latency_report(options, report);
}

void record_evaluate_metrics(const EvaluateRun& run) {
  record_duration_metric("rfdetr.evaluate.total", run.elapsed_ns);
  record_value_metric("rfdetr.evaluate.images", run.images);
  record_value_metric("rfdetr.evaluate.img_per_sec_x100",
                      img_per_sec_x100(run.elapsed_ns, run.images));
  record_value_metric("rfdetr.evaluate.bbox_ap_x10000", x10000_metric(run.bbox_ap));
  record_optional_x10000_metric("rfdetr.evaluate.mask_ap_x10000", run.mask_ap);
}

void print_iteration_line(const char* phase, int index, int total, const EvaluateRun& run) {
  std::printf("%s=rfdetr.evaluate %d/%d total=%.3fs bbox=%.4f mask=%s\n", phase, index, total,
              seconds_from_ns(run.elapsed_ns), run.bbox_ap,
              optional_metric_text(run.mask_ap).c_str());
  std::fflush(stdout);
}
}  // namespace

int main(int argc, char** argv) {
  try {
    const mmltk::common::system::ExecutionPolicySnapshot execution_snapshot =
        mmltk::common::system::apply_process_execution_policy();
    mmltk::common::logging::trace([&](auto& logger) {
      logger.trace(
          "event=profile.execution_policy executable=mmltk_rfdetr_profile_runner "
          "online_cpu_count={} "
          "nice_value={} scheduler_policy={} scheduler_priority={} io_class={} io_priority_data={}",
          execution_snapshot.online_cpu_count, execution_snapshot.nice_value,
          execution_snapshot.scheduler_policy, execution_snapshot.scheduler_priority,
          execution_snapshot.io_class, execution_snapshot.io_priority_data);
    });
    Options options = parse_options(argc, argv);
    ensure_file_exists("compiled dataset", options.compiled_path);
    prepare_calibration_sample(options);
    if (options.model_frames) {
      run_model(options);
      return 0;
    }
    if (options.analysis_frames) {
      run_analysis(options);
      return 0;
    }
    mmltk::common::logging::profile_enable();
    mmltk::common::logging::profile_set_process_label("profile.rfdetr.evaluate");
    mmltk::common::logging::profile_set_run_label("rfdetr.evaluate");
    run_profile_phases(
        "rfdetr.evaluate", options.warmup_runs, options.repetitions,
        [&options](bool, int) { return run_selected_backend(options); }, record_evaluate_metrics,
        print_iteration_line);
    mmltk::common::logging::profile_flush();
    return 0;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "mmltk_rfdetr_profile_runner error: %s\n", error.what());
    return 1;
  }
}

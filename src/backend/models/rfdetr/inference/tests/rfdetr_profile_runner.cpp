#include <ATen/cuda/CUDAEvent.h>
#include <c10/cuda/CUDAGuard.h>
#include <c10/cuda/CUDAStream.h>
#include <torch/torch.h>
#include <nlohmann/json.hpp>
#include <exception>
#include <array>
#include <algorithm>
#include <bit>
#include <cstring>
#include <format>
#include <fstream>
#include <iostream>
#include <numeric>
#include <span>
#include <string_view>
#include "src/backend/data/compiled/compiled_dataset.h"
#include "src/backend/models/rfdetr/augmentation/gpu_augment_types.h"
#include "src/backend/models/rfdetr/core/model.h"
#include "src/backend/models/rfdetr/core/model_state.h"
#include "src/backend/models/rfdetr/core/execution_precision.h"
#include "src/backend/ml/runtime/analysis_provider.h"
#include "src/common/types/byte_encoding.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/reflection/reflection_metadata.h"
#include "src/test_support/profile_runner_common.h"
#include "src/test_support/sample_quantiles.h"
#include "src/backend/models/rfdetr/inference/validate.h"
import mmltk.backend.models.rfdetr.inference.analysis_provider;
import mmltk.backend.models.rfdetr.inference.runtime_backend;
import mmltk.backend.ml.cuda.torch_scope;
import mmltk.common.logging.mmltk_logging;
import mmltk.common.logging.profile_utils;
#include "src/common/system/execution_policy.h"
using namespace mmltk::testsupport;
namespace {
namespace rf = mmltk::backend::models::rfdetr;
namespace runtime = mmltk::backend::ml::runtime;
using mmltk::frameworks::gpu::ensure_cuda_ok;
struct Options : CommonProfileOptions {
 std::string compiled_path;
 std::string checkpoint_path;
 std::string onnx_path, engine_path, save_engine_path, deployment_precision, calibration_path, report_path;
 std::string calibration_sample_path;
 std::string preset_name;
 std::string native_precision = "Float16";
 int calibration_images = 100;
 int analysis_frames = 0;
 int model_frames = 0;
 int source_size = 640;
 int limit_images = 0;
};
struct EvaluateRun {
 std::uint64_t elapsed_ns = 0;
 size_t images = 0;
 double bbox_ap = 0.0;
 std::optional<double> mask_ap;
};
Options parse_options(int argc, char** argv) {
 Options options;
 CliOptionTable table;
 table.add_string("--compiled-path", options.compiled_path);
 table.add_string("--checkpoint-path", options.checkpoint_path);
 table.add_string("--onnx-path", options.onnx_path);
 table.add_string("--engine-path", options.engine_path);
 table.add_string("--save-engine", options.save_engine_path);
 table.add_string("--deployment-precision", options.deployment_precision);
 table.add_string("--native-precision", options.native_precision);
 table.add_string("--preset", options.preset_name);
 table.add_string("--calibration-path", options.calibration_path);
 table.add_string("--calibration-sample-path", options.calibration_sample_path);
 table.add_string("--report-path", options.report_path);
 table.add_integer("--calibration-images", options.calibration_images);
 table.add_integer("--analysis-frames", options.analysis_frames);
 table.add_integer("--model-frames", options.model_frames);
 table.add_integer("--source-size", options.source_size);
 add_common_profile_options(table, options);
 table.add_integer("--limit-images", options.limit_images);
 table.parse_or_exit(argc, argv,
  "--compiled-path PATH (--checkpoint-path PATH | --onnx-path PATH | --engine-path PATH) [--repetitions N] "
  "[--warmup-runs N] [--device-id N] [--workers N] [--batch-size N] "
  "[--cpu-affinity LIST] [--limit-images N] [--deployment-precision Float32|Float16|MixedInt8Float16] "
  "[--calibration-path COMPILED|NPY] [--calibration-images N] [--calibration-sample-path OUTPUT.npy] [--native-precision Float32|Float16|BFloat16] "
  "[--preset NAME] [--save-engine PATH] [--report-path PATH] [--analysis-frames N --source-size N | --model-frames N]");
 if (options.compiled_path.empty() || int(!options.checkpoint_path.empty()) + int(!options.onnx_path.empty()) + int(!options.engine_path.empty()) != 1) {
  throw std::runtime_error("RF-DETR profile runner requires a compiled dataset and exactly one model artifact");
 }
 if (options.repetitions <= 0 || options.warmup_runs < 0 || options.batch_size <= 0 || options.limit_images < 0 || options.analysis_frames < 0 || options.model_frames < 0 ||
     options.calibration_images <= 0 || options.source_size <= 0) {
  throw std::runtime_error("repetitions, warmup-runs, and batch-size must be positive/non-negative");
 }
 if (options.analysis_frames && options.batch_size != 1) throw std::invalid_argument("Live analysis profiling requires batch size one");
 if (options.analysis_frames && options.model_frames) throw std::invalid_argument("select one latency scope");
 return options;
}
// Source groups need not be shuffled. Select reproducible, evenly spaced rows
// using the resident index, outside all measured work.
std::vector<std::uint32_t> representative_slots(const mmltk::backend::data::CompiledDataset& source, std::size_t limit) {
 const auto count = std::min(source.eligible_count(), limit);
 if (!count) throw std::invalid_argument("profile sampling requires eligible images");
 std::vector<std::uint32_t> slots;
 slots.reserve(count);
 std::size_t ordinal = 0;
 for (const auto slot : source.eligible_slots()) {
  if (ordinal++ != ((2 * slots.size() + 1) * source.eligible_count()) / (2 * count)) continue;
  slots.push_back(slot);
  if (slots.size() == count) break;
 }
 return slots;
}
void prepare_calibration_sample(Options& options) {
 if (options.calibration_sample_path.empty()) return;
 const fs::path output(options.calibration_sample_path);
 if (output.extension() != ".npy" || fs::exists(output)) throw std::invalid_argument("calibration sample destination must be a new .npy file");
 const auto source = mmltk::backend::data::CompiledDataset::open(options.calibration_path);
 const auto slots = representative_slots(source, static_cast<std::size_t>(options.calibration_images));
 const auto count = slots.size();
 if (!output.parent_path().empty()) fs::create_directories(output.parent_path());
 const auto width = source.header().image_width, height = source.header().image_height;
 auto header = std::format("{{'descr': '{}f4', 'fortran_order': False, 'shape': ({}, 3, {}, {}), }}", std::endian::native == std::endian::little ? '<' : '>', count, height, width);
 header.append((64 - (11 + header.size()) % 64) % 64, ' ');
 header += '\n';
 const std::array<unsigned char, 10> prefix{0x93, 'N', 'U', 'M', 'P', 'Y', 1, 0, static_cast<unsigned char>(header.size()), static_cast<unsigned char>(header.size() / 256)};
 std::ofstream file(output, std::ios::binary);
 file.exceptions(std::ios::failbit | std::ios::badbit);
 file.write(reinterpret_cast<const char*>(prefix.data()), prefix.size());
 file << header;
 const auto means = torch::tensor(at::ArrayRef<float>(rf::kModelRgbMean)).reshape({3, 1, 1});
 const auto deviations = torch::tensor(at::ArrayRef<float>(rf::kModelRgbStd)).reshape({3, 1, 1});
 auto normalized = torch::empty({3, height, width}, torch::kFloat32);
 std::vector<std::size_t> class_images(source.class_names().size()), class_objects(class_images.size());
 std::vector<std::uint8_t> present(class_images.size());
 for (const auto slot : slots) {
  auto pixels = torch::from_blob(const_cast<float*>(source.image_pixels(slot)), {3, height, width}, torch::kFloat32);
  torch::sub_out(normalized, pixels, means);
  normalized.div_(deviations);
  file.write(reinterpret_cast<const char*>(normalized.const_data_ptr()), normalized.nbytes());
  std::ranges::fill(present, false);
  for (const auto& label : source.image_labels(slot)) {
   ++class_objects.at(label.class_id);
   present.at(label.class_id) = true;
  }
  for (std::size_t i = 0; i < present.size(); ++i) class_images[i] += present[i];
 }
 file.close();
 nlohmann::json coverage = nlohmann::json::array();
 for (std::size_t i = 0; i < class_images.size(); ++i) coverage.push_back({{"class", source.class_names()[i]}, {"images", class_images[i]}, {"objects", class_objects[i]}});
 const nlohmann::json manifest{
  {"source", options.calibration_path}, {"selection", "midpoint of each equal-sized interval in eligible source order"}, {"eligible_images", source.eligible_count()}, {"slots", slots},
  {"width", width}, {"height", height}, {"classes", coverage}
 };
 std::ofstream metadata(output.string() + ".json");
 metadata.exceptions(std::ios::failbit | std::ios::badbit);
 metadata << manifest.dump(2) << '\n';
 metadata.close();
 options.calibration_path = output.string();
}
rf::ValidateRequest validation_request(const Options& options) {
 rf::ValidateRequest request;
 request.compiled_path = options.compiled_path;
 request.weights_path = options.checkpoint_path;
 request.preset_name = options.preset_name;
 request.onnx_path = options.onnx_path;
 request.tensorrt_path = options.engine_path;
 request.save_engine_path = options.save_engine_path;
 request.batch_size = static_cast<std::size_t>(options.batch_size);
 request.limit_images = static_cast<std::size_t>(options.limit_images);
 request.device_id = options.device_id;
 request.workers = options.workers;
 request.cpu_affinity = options.cpu_affinity;
 request.precision = mmltk::frameworks::reflection::enum_from_name<rf::ComputePrecision>(options.native_precision);
 request.eval_order = rf::inference_backend_spelling(request.single_input_kind());
 request.report_json_path = options.report_path;
 if (!options.deployment_precision.empty()) {
  request.deployment.emplace();
  request.deployment->precision = mmltk::frameworks::reflection::enum_from_name<rf::DeploymentPrecision>(options.deployment_precision);
  request.deployment->batch_size = options.batch_size;
  if (!options.calibration_path.empty())
   request.deployment->calibration = rf::DeploymentCalibration{
    fs::path(options.calibration_path).extension() == ".npy" ? rf::CalibrationSource::NormalizedArray : rf::CalibrationSource::CompiledDataset, options.calibration_path, options.calibration_images
   };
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
 if (result.cancelled || result.backends.size() != 1) throw std::runtime_error("profile evaluation did not complete one backend");
 const auto& measured = result.backends.begin()->second;
 return EvaluateRun{
  elapsed_ns,
  measured.timing.images,
  measured.summary.bbox.ap,
  measured.summary.mask.has_value() ? std::optional<double>(measured.summary.mask->ap) : std::nullopt,
 };
}
class FrameTiming {
public:
 explicit FrameTiming(std::size_t frames) {
  wall_.reserve(frames);
  stream_.reserve(frames);
 }
 template <class Enqueue, class Settle>
 void measure(const c10::cuda::CUDAStream& stream, bool retain, Enqueue&& enqueue, Settle&& settle) {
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
 nlohmann::json report(std::size_t window_size) const {
  auto summarize = [](std::span<const double> wall, std::span<const double> gpu) {
   const auto wall_mean = std::accumulate(wall.begin(), wall.end(), 0.) / wall.size();
   nlohmann::json row = {{"measured_frames", wall.size()}, {"wall_mean_ms", wall_mean},
                        {"stream_mean_ms", std::accumulate(gpu.begin(), gpu.end(), 0.) / gpu.size()}, {"frames_per_second", 1000. / wall_mean}};
   for (const auto& [label, samples] : {std::pair{"wall", wall}, std::pair{"stream", gpu}}) {
    std::vector<double> sorted(samples.begin(), samples.end());
    std::ranges::sort(sorted);
    for (const auto& [p, value] : sample_quantiles(sorted)) row[std::format("{}_p{}_ms", label, p)] = value;
    if (label == std::string_view{"wall"}) row["wall_median_ms"] = sorted[sorted.size() / 2];
   }
   return row;
  };
  auto report = summarize(wall_, stream_);
  auto windows = nlohmann::json::array();
  if (window_size == wall_.size()) {
   windows.push_back(report);
  } else {
   for (std::size_t offset = 0; offset < wall_.size(); offset += window_size)
    windows.push_back(summarize(std::span{wall_}.subspan(offset, window_size), std::span{stream_}.subspan(offset, window_size)));
  }
  report["windows"] = std::move(windows);
  report["quantile_method"] = "nearest rank per settled invocation; p95 needs 20 and p99 needs 100; wall_median_ms retains the upper middle sample";
  return report;
 }

private:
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
     : request(validation_request(options)), device(static_cast<c10::DeviceIndex>(options.device_id)), guard(device), stream(c10::cuda::getStreamFromPool(false, device)), stream_guard(stream) {}
 rf::RfdetrRuntimeBackendOptions backend(const Options& options) const {
  rf::RfdetrRuntimeBackendOptions result;
  result.artifacts = static_cast<const rf::ModelArtifactRequest&>(request);
  result.backend = request.deployment ? rf::InferenceArtifactKind::TensorRt : request.single_input_kind();
  result.deployment = request.deployment;
  result.lane.device = options.device_id;
  result.lane.save_compiled_model_path = options.save_engine_path;
  result.lane.command_stream = {reinterpret_cast<std::uintptr_t>(stream.stream()), true};
  return result;
 }
};
void run_model(const Options& options) {
 LatencyContext latency(options);
 const auto& request = latency.request;
 const auto device = latency.device;
 const auto& stream = latency.stream;
 auto selection = latency.backend(options);
 const auto source = mmltk::backend::data::CompiledDataset::open(options.compiled_path);
 const auto side = source.header().image_width;
 if (!source.eligible_count() || source.header().image_height != side) throw std::invalid_argument("model profile requires square eligible compiled images");
 auto host = torch::empty({options.batch_size, 3, side, side}, torch::TensorOptions().dtype(torch::kFloat32).pinned_memory(true));
 const auto first = *source.eligible_slots().begin();
 const auto image_bytes = host.nbytes() / static_cast<std::size_t>(options.batch_size);
 for (int row = 0; row < options.batch_size; ++row) std::memcpy(static_cast<std::byte*>(host.data_ptr()) + static_cast<std::size_t>(row) * image_bytes, source.image_pixels(first), image_bytes);
 host.sub_(torch::tensor(at::ArrayRef<float>(rf::kModelRgbMean)).reshape({1, 3, 1, 1})).div_(torch::tensor(at::ArrayRef<float>(rf::kModelRgbStd)).reshape({1, 3, 1, 1}));
 auto input = host.to(torch::Device(torch::kCUDA, device), true);
 const auto mask = torch::zeros({options.batch_size, side, side}, input.options().dtype(torch::kBool));
 std::unique_ptr<rf::NativeRfDetrModel> native;
 std::shared_ptr<rf::RfdetrRuntimeBackend> serialized;
 std::shared_ptr<const rf::ClassArtifactAdmission> admission;
 bool include_masks = false;
 if (*selection.backend == rf::InferenceArtifactKind::Weights) {
  auto resolved = rf::resolve_model_state(request.weights_path, request.preset_name, request.resolution, request.class_layout_path);
  admission = resolved.model_state.class_artifact;
  if (resolved.artifacts.config.resolution != static_cast<int>(side)) throw std::invalid_argument("model profile compiled size differs from model resolution");
  include_masks = resolved.artifacts.config.has_masks();
  native = std::make_unique<rf::NativeRfDetrModel>(resolved.artifacts.config, resolved.artifacts.class_layout);
  native->commit_normalized_state(native->stage_normalized_state(resolved.model_state.entries(), rf::detail::NormalizedModelStateAdmission::RequiredCore));
  native->to(torch::Device(torch::kCUDA, device));
  native->eval();
  native->freeze_inference_weights();
  native->optimize_for_inference(options.batch_size, false, request.compilation_mode);
  input = input.to(rf::resolve_cuda_precision(request.precision, options.device_id));
 } else {
  serialized = rf::make_rfdetr_runtime_backend(selection);
  admission = serialized->class_artifact();
  const auto& binding = serialized->model_info().input;
  if (binding.shape.rank != 4 || binding.shape.extents[0] != options.batch_size || binding.shape.extents[1] != 3 || binding.shape.extents[2] != side || binding.shape.extents[3] != side)
   throw std::invalid_argument("model profile compiled size or batch differs from runtime binding");
  input = input.to(binding.element_type == runtime::RuntimeElementType::Float16 ? torch::kFloat16 : torch::kFloat32);
 }
 stream.synchronize();
 const auto preparation_seconds = seconds_from_ns(elapsed_ns_since(latency.started));
 const auto measured_frames = static_cast<std::size_t>(options.model_frames) * static_cast<std::size_t>(options.repetitions);
 FrameTiming timing(measured_frames);
 namespace cuda_scope = mmltk::backend::ml::cuda;
 cuda_scope::TorchCudaPrecision precision{};
 switch (request.precision) {
  case rf::ComputePrecision::Float32: precision = cuda_scope::TorchCudaPrecision::Float32; break;
  case rf::ComputePrecision::Float16: precision = cuda_scope::TorchCudaPrecision::Float16; break;
  case rf::ComputePrecision::BFloat16: precision = cuda_scope::TorchCudaPrecision::BFloat16; break;
 }
 auto execute = [&] {
  for (std::size_t frame = 0; frame < measured_frames + static_cast<std::size_t>(options.warmup_runs); ++frame) {
   const bool retain = frame >= static_cast<std::size_t>(options.warmup_runs);
   if (native)
    timing.measure(stream, retain, [&] { return native->forward({input, mask}, include_masks, rf::ModelOutputSelection::Final); }, [](auto&&) {});
   else
    timing.measure(stream, retain, [&] {
     const auto& binding = serialized->model_info().input;
     return serialized->Prime({input.data_ptr(), input.nbytes(), binding.shape, binding.element_type});
    }, [&](auto&& receipt) { serialized->ReleaseAfterCompletion(std::move(receipt)); });
  }
 };
 cuda_scope::run_with_torch_cuda_scope({.device = options.device_id,
                                        .stream = reinterpret_cast<std::uintptr_t>(stream.stream()),
                                        .inference_mode = true,
                                        .autocast = native && request.precision != rf::ComputePrecision::Float32,
                                        .precision = precision},
  &execute, [](void* context) { (*static_cast<const decltype(execute)*>(context))(); });
 if (serialized && serialized->Close() != runtime::kRuntimeSuccess) throw std::runtime_error("model profile runtime retirement failed");
 cudaDeviceProp properties{};
 ensure_cuda_ok(cudaGetDeviceProperties(&properties, options.device_id), "profile GPU properties");
 auto report = timing.report(options.model_frames);
 report.update(
  {{"scope", "model forward with every task head; fixed normalized GPU input; excludes preprocessing, copies, postprocessing, capture and drawing"}, {"cuda_device", options.device_id},
   {"gpu_name", properties.name}, {"gpu_uuid", mmltk::common::types::hex_encode({reinterpret_cast<const std::uint8_t*>(properties.uuid.bytes), sizeof(properties.uuid.bytes)})},
   {"compiled_path", options.compiled_path}, {"source_slot", first}, {"input_size", side}, {"batch_size", options.batch_size}, {"artifact", admission->artifact_path().string()},
   {"artifact_sha256", mmltk::common::types::hex_encode(admission->file()->sha256)}, {"images_per_second", report.at("frames_per_second").get<double>() * options.batch_size},
   {"native_precision", options.native_precision}, {"deployment_precision", options.deployment_precision}, {"warmup_frames", options.warmup_runs}, {"preparation_seconds", preparation_seconds}});
 write_latency_report(options, report);
}
// Exercise the actual Live provider with a bounded, preloaded set of source images.
// No disk, host transfer, engine construction or JSON work enters the measured loop.
void run_analysis(const Options& options) {
 LatencyContext latency(options);
 const auto& request = latency.request;
 const auto device = latency.device;
 const auto& stream = latency.stream;
 cudaDeviceProp properties{};
 ensure_cuda_ok(cudaGetDeviceProperties(&properties, options.device_id), "profile GPU properties");
 const auto uuid = mmltk::common::types::hex_encode({reinterpret_cast<const std::uint8_t*>(properties.uuid.bytes), sizeof(properties.uuid.bytes)});
 auto backend = latency.backend(options);
 backend.lane.native_precision = request.precision;
 // Keep inputs and output storage alive until provider shutdown, including exceptional retirement.
 std::vector<torch::Tensor> images, planes;
 runtime::AnalysisAnnotationStorage output;
 auto provider = rf::MakeRfdetrAnalysisProvider(backend, 0.0F);
 provider->VerifyAdmission({});
 const auto meaning = provider->catalog();
 const auto source = mmltk::backend::data::CompiledDataset::open(options.compiled_path);
 const auto width = source.header().image_width, height = source.header().image_height;
 const auto staging = torch::empty({3, height, width}, torch::TensorOptions().dtype(torch::kFloat).pinned_memory(true));
 const auto slots = representative_slots(source, std::min(std::size_t{32}, options.limit_images ? static_cast<std::size_t>(options.limit_images) : std::size_t{32}));
 for (auto slot : slots) {
  std::memcpy(staging.data_ptr(), source.image_pixels(slot), staging.nbytes());
  auto rgb = staging.to(torch::Device(torch::kCUDA, device), true);
  rgb = torch::nn::functional::interpolate(
   rgb.unsqueeze(0), torch::nn::functional::InterpolateFuncOptions().size(std::vector<std::int64_t>{options.source_size, options.source_size}).mode(torch::kBilinear).align_corners(false))
         .squeeze(0);
  images.push_back(rgb.flip({0}).permute({1, 2, 0}).mul(255).round().clamp(0, 255).to(torch::kUInt8).contiguous());
  stream.synchronize();  // The staging allocation can now be filled for the next source.
 }
 const auto side = static_cast<std::uint32_t>(options.source_size);
 const runtime::AnalysisRegion region{0, 0, side, side};
 const auto capacity = provider->capacity(region);
 output = {.source_region = region, .value_capacity = capacity.candidates, .keypoint_capacity = capacity.joints};
 runtime::visit_analysis_planes(output, [&]<std::meta::info>(auto rule, auto& buffer) {
  if (rule.head == runtime::AnalysisPlaneHead::Keypoints && !capacity.joints) return;
  if (rule.head == runtime::AnalysisPlaneHead::Masks && !capacity.mask_width) return;
  buffer = rule.describe(capacity);
  auto& allocation = planes.emplace_back(torch::empty({static_cast<std::int64_t>(buffer.capacity_bytes)}, images.front().options()));
  buffer.address = reinterpret_cast<std::uintptr_t>(allocation.data_ptr());
 });
 at::cuda::CUDAEvent ready(cudaEventDisableTiming);
 ready.record(stream);
 ready.synchronize();
 const auto preparation_seconds = seconds_from_ns(elapsed_ns_since(latency.started));
 const auto measured_frames = static_cast<std::size_t>(options.analysis_frames) * static_cast<std::size_t>(options.repetitions);
 FrameTiming timing(measured_frames);
 for (std::size_t frame = 0; frame < measured_frames + static_cast<std::size_t>(options.warmup_runs); ++frame) {
  output.count.Reset();
  const auto& image = images[frame % images.size()];
  timing.measure(stream, frame >= static_cast<std::size_t>(options.warmup_runs), [&] {
   return provider->Analyze(
    {.identity = {frame + 1, frame + 1},
     .source =
      {runtime::AnalysisDeviceBuffer::describe({3, {side, side, 3}}, runtime::AnalysisElementType::Uint8, reinterpret_cast<std::uintptr_t>(image.data_ptr())), std::size_t(side) * 3, side, side, 3,
       options.device_id},
     .source_ready = {options.device_id, reinterpret_cast<std::uintptr_t>(ready.event()), reinterpret_cast<std::uintptr_t>(stream.stream())},
     .regions = {&region, 1},
     .annotations = {&output, 1}});
  }, [&](auto&& result) {
   if (result.terminal() != runtime::AnalysisTerminal::Completed || !provider->ReleaseAfterCompletion(std::move(result))) throw std::runtime_error("analysis profile submission failed");
  });
 }
 if (!provider->Shutdown()) throw std::runtime_error("analysis profile shutdown failed");
 auto report = timing.report(options.analysis_frames);
 report.update(
  {{"scope", "Live provider: GPU BGR source through preprocessing, model, postprocessing and settled annotations; excludes capture and drawing"}, {"cuda_device", options.device_id},
   {"gpu_name", properties.name}, {"gpu_uuid", uuid}, {"artifact", meaning.artifact ? meaning.artifact->path.string() : ""},
   {"artifact_sha256", meaning.artifact && meaning.artifact->file ? mmltk::common::types::hex_encode(meaning.artifact->file->sha256) : ""}, {"compiled_path", options.compiled_path},
   {"compiled_width", width}, {"compiled_height", height}, {"native_precision", options.native_precision}, {"deployment_precision", options.deployment_precision}, {"source_size", options.source_size},
   {"source_images", images.size()}, {"source_slots", slots}, {"batch_size", 1}, {"warmup_frames", options.warmup_runs}, {"preparation_seconds", preparation_seconds}});
 write_latency_report(options, report);
}
void record_evaluate_metrics(const EvaluateRun& run) {
 record_duration_metric("rfdetr.evaluate.total", run.elapsed_ns);
 record_value_metric("rfdetr.evaluate.images", run.images);
 record_value_metric("rfdetr.evaluate.img_per_sec_x100", img_per_sec_x100(run.elapsed_ns, run.images));
 record_value_metric("rfdetr.evaluate.bbox_ap_x10000", x10000_metric(run.bbox_ap));
 record_optional_x10000_metric("rfdetr.evaluate.mask_ap_x10000", run.mask_ap);
}
void print_iteration_line(const char* phase, int index, int total, const EvaluateRun& run) {
 std::printf("%s=rfdetr.evaluate %d/%d total=%.3fs bbox=%.4f mask=%s\n", phase, index, total, seconds_from_ns(run.elapsed_ns), run.bbox_ap, optional_metric_text(run.mask_ap).c_str());
 std::fflush(stdout);
}
}  // namespace
int main(int argc, char** argv) {
 try {
  const mmltk::common::system::ExecutionPolicySnapshot execution_snapshot = mmltk::common::system::apply_process_execution_policy();
  mmltk::common::logging::trace([&](auto& logger) {
   logger.trace(
    "event=profile.execution_policy executable=mmltk_rfdetr_profile_runner online_cpu_count={} "
    "nice_value={} scheduler_policy={} scheduler_priority={} io_class={} io_priority_data={}",
    execution_snapshot.online_cpu_count, execution_snapshot.nice_value, execution_snapshot.scheduler_policy, execution_snapshot.scheduler_priority, execution_snapshot.io_class,
    execution_snapshot.io_priority_data);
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
  run_profile_phases("rfdetr.evaluate", options.warmup_runs, options.repetitions, [&options](bool, int) { return run_selected_backend(options); }, record_evaluate_metrics, print_iteration_line);
  mmltk::common::logging::profile_flush();
  return 0;
 } catch (const std::exception& error) {
  std::fprintf(stderr, "mmltk_rfdetr_profile_runner error: %s\n", error.what());
  return 1;
 }
}

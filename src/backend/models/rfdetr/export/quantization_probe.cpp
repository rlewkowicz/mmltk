#include "quantization_probe.h"
#include "calibration_reader.h"
#include "onnx_graph.h"
#include "precision_graph.h"
#include "quantization_probe_ort.h"
#include "src/backend/data/loading/compiled_slice.h"
#include "src/backend/data/loading/compiled_slice_integrity.h"
#include "src/backend/data/loading/compiled_source_reader.h"
#include "src/backend/data/loading/compiled_transfer.h"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <stop_token>
#include <string>
#include <vector>
#include "src/backend/models/rfdetr/augmentation/gpu_augment_cuda.h"
#include "src/backend/ml/cuda/numa_host_tensor.h"
#include "src/backend/ml/cuda/torch_cuda_utils.h"
#include "src/backend/ml/runtime/onnx_cuda_session.h"
#include "src/backend/ml/runtime/onnx_environment.h"
#include "src/backend/models/rfdetr/core/gpu_batch_preprocessor.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "src/common/math/checked_arithmetic.h"
#include <ATen/ATen.h>
#include <cuda_runtime_api.h>
#include <onnxruntime_cxx_api.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>
import mmltk.common.logging.mmltk_logging;
namespace mmltk::backend::models::rfdetr::precision {
namespace {
namespace gpu = frameworks::gpu;
using gpu::ensure_cuda_ok;
struct Resources {
 ml::runtime::OnnxEnvironment environment{ORT_LOGGING_LEVEL_ERROR, "mmltk_calibration"};
 Ort::RunOptions run;
 std::optional<ml::runtime::OnnxCudaSession> session;
 std::optional<GpuBatchPreprocessor> normalizer;
 at::Tensor input, invalid, host_input, output, host_output;
 unsigned first_invalid{};
 std::vector<Ort::Value> tensors;
 std::optional<Ort::IoBinding> bindings;
};
class ProbeCustody {
public:
 explicit ProbeCustody(cudaStream_t stream) : stream_(stream) {}
 ~ProbeCustody() {
  if (resources) settle();
 }
 cudaError_t settle() noexcept {
  auto status = cudaStreamSynchronize(stream_);
  if (status == cudaSuccess) {
   const auto release_bindings = [&]() noexcept {
    resources->bindings.reset();
    resources->tensors.clear();
   };
   try {
    // Preserve final stream settlement even when probe preparation failed before load.
    status = resources->session ? resources->session->retire(release_bindings) : cudaStreamSynchronize(stream_);
   } catch (...) {
    allocator_failure = std::current_exception();
    status = cudaErrorUnknown;
   }
  }
  if (status == cudaSuccess)
   resources.reset();
  else
   std::move(lease_).Install(gpu::TerminalCudaCustody::Share(std::move(resources)), status);
  return status;
 }
 std::exception_ptr allocator_failure;
 std::shared_ptr<Resources> resources = std::make_shared<Resources>();

private:
 cudaStream_t stream_;
 gpu::TerminalCudaRetirementOwner retirement_{1};
 gpu::TerminalCudaRetirementLease lease_ = gpu::ReserveTerminalCudaLease(retirement_);
};
void check_placement(Ort::Session& session, const Model& probe) {
 // Follow shape-only values even through concat/arithmetic. Only shape work
 // or computations with scalar operands may remain on the host.
 Names host_allowed;
 auto visit = [&](const Graph& graph) {
  Names shape;
  const Index index(graph);
  for (const auto& node : graph.node()) {
   bool scalar_or_shape = std::ranges::all_of(node.input(), [&](const auto& name) {
    if (name.empty() || shape.contains(name)) return true;
    if (const auto* t = index.constant(name)) return element_count(*t) == 1 || (t->data_type() == Tensor::INT64 && t->dims_size() <= 1);
    const auto* value = index.declaration(name);
    return value && value->type().tensor_type().has_shape() && value->type().tensor_type().shape().dim_size() == 0;
   });
   const bool shape_calculation =
    scalar_or_shape && one_of(node.op_type(), {"Identity", "Cast", "Unsqueeze", "Squeeze", "Concat", "Gather", "Slice", "Reshape", "Add", "Sub", "Mul", "Div", "Mod", "Neg", "Min", "Max", "Equal",
                                               "Less", "Greater", "And", "Or", "Not", "Where", "ReduceSum", "ReduceProd", "ReduceMin", "ReduceMax"});
   if (node.op_type() == "Shape" || node.op_type() == "Size" || shape_calculation) {
    host_allowed.insert(node.name());
    shape.insert(node.output().begin(), node.output().end());
   }
  }
 };
 visit_graphs(probe.graph(), visit);
 for (const auto& group : session.GetEpGraphAssignmentInfo()) {
  if (group.GetEpName() == "CUDAExecutionProvider") continue;
  for (const auto& node : group.GetNodes()) {
   if (!host_allowed.contains(node.GetName()) && !one_of(node.GetOperatorType(), {"Shape", "Size", "Constant"}))
    throw std::runtime_error("calibration computation assigned to " + group.GetEpName() + ": " + node.GetName() + " (" + node.GetOperatorType() + ")");
  }
 }
}
}  // namespace
Ort::Session load_probe_session(const Ort::Env& environment, std::string_view bytes, Ort::SessionOptions& options, std::stop_token stop) {
 std::stop_callback cancel(stop, [&]() noexcept {
  if (auto* status = Ort::GetApi().SessionOptionsSetLoadCancellationFlag(options, true)) Ort::GetApi().ReleaseStatus(status);
 });
 try {
  return Ort::Session(environment, bytes.data(), bytes.size(), options);
 } catch (const Ort::Exception& error) {
  if (stop.stop_requested() && error.GetOrtErrorCode() == ORT_MODEL_LOAD_CANCELED) throw CalibrationCancelled{};
  throw;
 }
}
void run_probe_session(Ort::Session& session, Ort::IoBinding& bindings, Ort::RunOptions& options, std::stop_token stop) {
 std::stop_callback cancel(stop, [&]() noexcept {
  if (auto* status = Ort::GetApi().RunOptionsSetTerminate(options)) Ort::GetApi().ReleaseStatus(status);
 });
 try {
  session.Run(options, bindings);
 } catch (const Ort::Exception& error) {
  // The pinned ORT stream executor reports termination through ORT_FAIL.
  if (stop.stop_requested() && error.GetOrtErrorCode() == ORT_FAIL && std::string_view(error.what()) == "Exiting due to terminate flag being set to true.") throw CalibrationCancelled{};
  throw;
 }
}
void finish_calibration_probe(std::exception_ptr operation, cudaError_t retirement, std::exception_ptr allocator_failure) {
 if (operation) {
  try {
   std::rethrow_exception(operation);
  } catch (const CalibrationCancelled&) {
   if (retirement == cudaSuccess && !allocator_failure) throw;
  }
 }
 if (allocator_failure) std::rethrow_exception(allocator_failure);
 ensure_cuda_ok(retirement, "calibration session retirement");
}
std::size_t ProbeOutput::elements(std::int64_t batch) const {
 std::size_t size = 1;
 for (auto d : shape) {
  if (d <= 0) throw std::invalid_argument("invalid calibration reduction shape");
  size = common::math::checked_multiply(size, d, "calibration reduction size overflow");
 }
 if (reduction == ProbeReduction::PerImageMean) {
  if (shape.size() != 2 || shape.front() != batch || std::size_t(shape.back()) != accumulator.size()) throw std::invalid_argument("calibration mean shape differs from its accumulator: " + input);
 } else if (size != accumulator.size()) {
  throw std::invalid_argument("calibration maximum shape differs from its accumulator: " + input);
 }
 return size;
}
void ProbeOutput::accumulate(std::span<const float> values, std::size_t real) const {
 if (reduction == ProbeReduction::Maximum) {
  for (std::size_t i = 0; i < accumulator.size(); ++i) {
   const double value = values[i];
   if (!std::isfinite(value)) throw std::invalid_argument("nonfinite calibration maximum for " + input);
   accumulator[i] = std::max(accumulator[i], value);
  }
 } else {
  for (std::size_t row = 0; row < real; ++row) {
   for (std::size_t c = 0; c < accumulator.size(); ++c) {
    const double value = values[row * accumulator.size() + c];
    if (!std::isfinite(value)) throw std::invalid_argument("nonfinite calibration mean: " + input);
    accumulator[c] += value;
   }
  }
 }
}
void run_calibration_probe(
 Model probe, const std::vector<ProbeOutput>& outputs, CalibrationReader& reader, int device, cudaStream_t stream, std::stop_token stop, std::function_ref<void(std::size_t)> progress) {
 check_calibration_stop(stop);
 if (outputs.empty()) return;
 const auto& input = reader.input();
 const ml::cuda::TorchCudaStreamGuard guard(ml::cuda::getStreamFromExternal(stream, ml::cuda::checked_device_index(device)));
 int stream_device = -1;
 ensure_cuda_ok(cudaStreamGetDevice(stream, &stream_device), "calibration stream device");
 if (stream_device != device) throw std::invalid_argument("calibration stream/device mismatch");
 reader.require_sources_unchanged();
 check_calibration_stop(stop);
 ProbeCustody custody(stream);
 std::exception_ptr operation;
 try {
  auto& r = *custody.resources;
  Ort::SessionOptions options;
  // ORT interprets a null provider option as an absent user stream. Use the
  // explicit CUDA legacy stream handle when the worker admitted stream zero.
  ml::runtime::configure_onnx_cuda(options, r.run, device, stream ? stream : cudaStreamLegacy, false);
  common::logging::debug(
   [&](auto& log) { log.debug("RF-DETR calibration provider=CUDAExecutionProvider device={} use_tf32=0 graph_optimization=ORT_ENABLE_ALL reductions={}", device, outputs.size()); });
  options.SetLogSeverityLevel(ORT_LOGGING_LEVEL_ERROR);
  options.AddConfigEntry("session.record_ep_graph_assignment_info", "1");
  auto& graph = *probe.mutable_graph();
  // Keep the original outputs as internal declarations. The checker still sees
  // their types, while execution can discard branches unused by the reductions.
  Names declared;
  for (const auto& v : graph.value_info()) declared.insert(v.name());
  for (auto& out : *graph.mutable_output())
   if (declared.insert(out.name()).second) graph.add_value_info()->Swap(&out);
  graph.clear_output();
  struct PackedOutput {
   const ProbeOutput& measurement;
   std::size_t offset, length;
  };
  std::vector<PackedOutput> packed;
  packed.reserve(outputs.size());
  std::size_t total = 0;
  for (const auto& output : outputs) {
   auto* value = graph.add_output();
   value->set_name(output.name);
   auto* tensor = value->mutable_type()->mutable_tensor_type();
   tensor->set_elem_type(Tensor::FLOAT);
   auto* shape = tensor->mutable_shape();
   for (auto extent : output.shape) shape->add_dim()->set_dim_value(extent);
   const auto length = output.elements(input.graph_batch);
   packed.push_back({output, total, length});
   total = common::math::checked_add(total, length, "calibration output size overflow");
  }
  // Assignment evidence refers to node names. Name ambiguous or anonymous
  // operations on this private probe alone so a CPU shape op cannot cover a matrix.
  Names taken = tensor_names(graph), seen;
  visit_graphs(std::as_const(graph), [&](const Graph& scope) {
   for (const auto& n : scope.node()) taken.insert(n.name());
  });
  visit_graphs(graph, [&](Graph& scope) {
   for (auto& n : *scope.mutable_node()) {
    if (n.name().empty() || !seen.insert(n.name()).second) {
     n.set_name(unique_name("calibration_" + n.op_type(), taken));
     seen.insert(n.name());
    }
   }
  });
  const auto input_name = image_input(graph).name();
  {
   check_calibration_stop(stop);
   const auto bytes = probe.SerializeAsString();
   r.session.emplace(load_probe_session(r.environment.get(), bytes, options, stop), device, stream);
  }
  check_calibration_stop(stop);
  r.session->retain_pinned_allocator();
  auto& session = r.session->get();
  check_placement(session, probe);
  Model().Swap(&probe);
  const auto memory = Ort::MemoryInfo("Cuda", OrtArenaAllocator, device, OrtMemTypeDefault);
  const auto placement = session.GetMemoryInfoForInputs();
  if (placement.size() != 1 || !placement.front() || placement.front().GetDeviceType() != memory.GetDeviceType() || placement.front().GetDeviceId() != device)
   throw std::runtime_error("calibration image is not assigned to the selected CUDA device");
  check_calibration_stop(stop);
  const auto device_options = at::TensorOptions().dtype(at::kFloat).device(ml::cuda::cuda_device(device));
  const auto shape = std::array{input.graph_batch, input.channels, input.height, input.width};
  const auto image_height = common::math::checked_cast<int>(input.height, "calibration height overflow");
  const auto image_width = common::math::checked_cast<int>(input.width, "calibration width overflow");
  if (reader.compiled_source()) {
   (void)reader.compiled_reader(device, stream, stop);
   r.invalid = at::empty({1}, device_options.dtype(at::kInt));
   r.normalizer.emplace(input.graph_batch, input.height, input.width, device, at::kFloat);
   r.input = r.normalizer->acquire_output(input.graph_batch, stream);
  } else
   r.input = at::empty(shape, device_options);
  if (!r.normalizer) r.host_input = ml::cuda::numa_empty(shape, at::kFloat, device);
  const auto length = common::math::checked_cast<std::int64_t>(total, "calibration reduction size overflow");
  r.output = at::empty({length}, device_options);
  r.host_output = ml::cuda::numa_empty({length}, at::kFloat, device);
  r.bindings.emplace(session);
  r.tensors.reserve(outputs.size() + 1);
  r.tensors.push_back(Ort::Value::CreateTensor<float>(memory, r.input.data_ptr<float>(), reader.batch_elements(), shape.data(), shape.size()));
  r.bindings->BindInput(input_name.c_str(), r.tensors.back());
  for (const auto& [output, offset, count] : packed) {
   r.tensors.push_back(Ort::Value::CreateTensor<float>(memory, r.output.data_ptr<float>() + offset, count, output.shape.data(), output.shape.size()));
   r.bindings->BindOutput(output.name.c_str(), r.tensors.back());
  }
  const auto result = std::span(r.host_output.data_ptr<float>(), total);
  for (std::size_t first = 0; first < reader.size();) {
   std::size_t real{};
   if (r.normalizer) {
    const auto rows = reader.compiled_slots();
    real = std::min<std::size_t>(input.graph_batch, rows.size() - first);
    auto& route = reader.compiled_reader(device, stream, stop);
    auto output = r.normalizer->acquire_output(input.graph_batch, stream);
    auto* invalid = reinterpret_cast<unsigned*>(r.invalid.data_ptr());
    ensure_cuda_ok(cudaMemsetAsync(invalid, 0xff, sizeof(unsigned), stream), "clear calibration finite check");
    route.images(rows.subspan(first, real), stream, [&](std::size_t row, const data::CompiledSlice& image) {
     check_calibration_stop(stop);
     ensure_cuda_ok(data::check_calibration(image, static_cast<unsigned>(row), invalid, stream), "check compiled calibration values");
     const auto end = row + 1 == real ? static_cast<std::size_t>(input.graph_batch) : row + 1;
     for (auto i = row; i < end; ++i) normalize_gpu_batch(nullptr, output[static_cast<std::int64_t>(i)].data_ptr(), 1, 1, image_height, image_width, GpuPreprocessOutputType::Float32, stream, image);
    }, stop);
    ensure_cuda_ok(cudaMemcpyAsync(&r.first_invalid, invalid, sizeof(unsigned), cudaMemcpyDeviceToHost, stream), "compiled finite check result");
    ensure_cuda_ok(cudaStreamSynchronize(stream), "compiled finite admission before calibration");
    if (r.first_invalid < real) throw std::invalid_argument("nonfinite calibration sample " + std::to_string(first + r.first_invalid) + " in " + input.calibration->path.string());
   } else {
    const auto host = std::span(r.host_input.data_ptr<float>(), reader.batch_elements());
    real = reader.read_batch(first, host, stop);
    check_calibration_stop(stop);
    ensure_cuda_ok(cudaMemcpyAsync(r.input.data_ptr<float>(), host.data(), host.size_bytes(), cudaMemcpyHostToDevice, stream), "calibration image upload");
   }
   check_calibration_stop(stop);
   run_probe_session(session, *r.bindings, r.run, stop);
   if (r.normalizer) r.normalizer->record_consumer(stream);
   ensure_cuda_ok(cudaMemcpyAsync(result.data(), r.output.data_ptr(), result.size_bytes(), cudaMemcpyDeviceToHost, stream), "calibration reduction readback");
   ensure_cuda_ok(cudaStreamSynchronize(stream), "calibration reduction completion");
   check_calibration_stop(stop);
   for (const auto& [output, offset, count] : packed) output.accumulate(result.subspan(offset, count), real);
   first += real;
   progress(first);
   check_calibration_stop(stop);
  }
 } catch (const data::ReadCancelled&) { operation = std::make_exception_ptr(CalibrationCancelled{}); } catch (...) {
  operation = std::current_exception();
 }
 const auto status = custody.settle();
 finish_calibration_probe(operation, status, custody.allocator_failure);
 check_calibration_stop(stop);
 reader.require_sources_unchanged();
}
}  // namespace mmltk::backend::models::rfdetr::precision

#include "src/backend/ml/runtime/tensorrt_runtime.h"
#include "src/common/io/file_digest.h"
#include "src/common/io/file_memory.h"
#include "src/common/io/staging_directory.h"
#include <fcntl.h>
#include <sys/stat.h>
#include "src/frameworks/process/subprocess_utils.h"
#include <NvInfer.h>
#include <NvInferVersion.h>
#include <NvOnnxParser.h>
#include <cuda_runtime.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "detail/tensorrt_engine_access.h"
#include "src/backend/ml/runtime/analysis_provider.h"
#include "src/backend/ml/runtime/backend_factory.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/gpu/image/image_failure.h"
namespace mmltk::backend::ml::runtime {
static_assert(NV_TENSORRT_MAJOR == 11, "mmltk requires TensorRT 11");
std::string tensorrt_engine_compatibility(int device) {
 cudaDeviceProp properties{};
 int driver{}, runtime{};
 frameworks::gpu::ensure_cuda_ok(cudaGetDeviceProperties(&properties, device), "inspect TensorRT engine device");
 frameworks::gpu::ensure_cuda_ok(cudaDriverGetVersion(&driver), "inspect TensorRT driver");
 frameworks::gpu::ensure_cuda_ok(cudaRuntimeGetVersion(&runtime), "inspect TensorRT CUDA runtime");
 const std::string uuid(properties.uuid.bytes, sizeof(properties.uuid.bytes));
 return uuid + std::to_string(properties.major) + "." + std::to_string(properties.minor) + "/" + std::to_string(getInferLibVersion()) + "." + std::to_string(NV_TENSORRT_BUILD) + "/" +
        std::to_string(driver) + "/" + std::to_string(runtime);
}
namespace detail {
int32_t EngineErrors::getNbErrors() const noexcept {
 std::scoped_lock lock(mutex_);
 return std::min(reports_.count, kCapacity);
}
nvinfer1::ErrorCode EngineErrors::getErrorCode(int32_t index) const noexcept {
 std::scoped_lock lock(mutex_);
 return index >= 0 && index < std::min(reports_.count, kCapacity) ? reports_.codes[index] : nvinfer1::ErrorCode::kUNSPECIFIED_ERROR;
}
bool EngineErrors::hasOverflowed() const noexcept {
 std::scoped_lock lock(mutex_);
 return reports_.overflow;
}
void EngineErrors::clear() noexcept {
 std::scoped_lock lock(mutex_);
 reports_ = {};
 cancellation_only_ = true;
}
bool EngineErrors::reportError(nvinfer1::ErrorCode code, ErrorDesc description) noexcept {
 using Code = nvinfer1::ErrorCode;
 const bool physical = code == Code::kINTERNAL_ERROR;
 const bool allocation = code == Code::kFAILED_ALLOCATION;
 {
  std::scoped_lock lock(mutex_);
  const std::string_view message = description ? description : "";
  const auto contains = [&](std::string_view word) { return std::ranges::search(message, word, [](unsigned char a, unsigned char b) { return std::tolower(a) == b; }).begin() != message.end(); };
  cancellation_only_ = cancellation_only_ && code == Code::kFAILED_EXECUTION && (contains("cancel") || contains("abort") || contains("interrupted"));
  const bool full = reports_.count >= kCapacity;
  if (!full || (physical && !reports_.physical) || (allocation && !reports_.allocation)) reports_.codes[reports_.count++] = code;
  reports_.overflow |= full;
  reports_.physical |= physical;
  reports_.allocation |= allocation;
 }
 logger_.log(nvinfer1::ILogger::Severity::kERROR, description);
 return physical;
}
std::optional<EngineErrors::Reports> EngineErrors::Observe() const noexcept {
 std::scoped_lock lock(mutex_);
 if (!reports_.count) return {};
 return reports_;
}
std::exception_ptr EngineErrors::Reports::Failure(cudaError_t cuda, std::string_view operation, bool cache) const {
 using Code = nvinfer1::ErrorCode;
 namespace gpu = frameworks::gpu;
 bool integrity = cache && count != 0 && !overflow;
 std::exception_ptr reported;
 for (const auto code : recorded()) {
  integrity = integrity && (code == Code::kINVALID_ARGUMENT || code == Code::kINVALID_CONFIG);
  reported = gpu::combine_image_failures(reported, std::make_exception_ptr(TensorRtOperationError(static_cast<std::int32_t>(code), operation)));
 }
 if (cuda == cudaSuccess && allocation && !physical) cuda = cudaErrorMemoryAllocation;
 if (cuda != cudaSuccess) {
  const auto primary = std::make_exception_ptr(gpu::CudaError(cuda, std::string(operation).c_str()));
  if (physical || gpu::cuda_shared_failure(cuda)) return std::make_exception_ptr(gpu::ImageStreamExecutionFailure(primary, reported));
  return std::make_exception_ptr(gpu::ImageFailure(primary, reported));
 }
 if (physical) return std::make_exception_ptr(gpu::ImageStreamExecutionFailure(reported));
 if (integrity) return std::make_exception_ptr(TensorRtCacheIntegrityError(std::string(operation)));
 return reported ? reported : std::make_exception_ptr(std::runtime_error(std::string(operation)));
}
void EngineErrors::Check(bool succeeded, std::string_view operation, bool cache) const {
 const auto reports = Observe();
 if (!succeeded || reports) std::rethrow_exception(reports.value_or(Reports{}).Failure(cudaPeekAtLastError(), operation, cache));
}
bool EngineErrors::cancellation_failure_only() const noexcept {
 std::scoped_lock lock(mutex_);
 return !reports_.overflow && cancellation_only_;
}
bool EngineErrors::CheckCapture(bool issued, cudaError_t submitted, cudaError_t ended, cudaError_t pending) const {
 const std::array<std::pair<cudaError_t, const char*>, 3> statuses{
  {{submitted, "enqueue TensorRT inference capture"}, {ended, "end TensorRT inference capture"}, {pending, "finish TensorRT inference capture"}}
 };
 const auto reports = Observe();
 std::exception_ptr failure;
 const auto append_cuda = [&](
                           cudaError_t status, const char* operation) { failure = frameworks::gpu::combine_image_failures(failure, std::make_exception_ptr(CudaOperationError(status, operation))); };
 bool refused = false;
 bool unsupported = false;
 for (const auto& [status, operation] : statuses) {
  if (capture_refusal(status)) {
   refused = true;
   unsupported |= status == cudaErrorStreamCaptureUnsupported;
  } else if (status != cudaSuccess)
   append_cuda(status, operation);
 }
 if (refused && !failure && (issued || unsupported || reports)) {
  if (!reports || (!reports->overflow && std::ranges::all_of(reports->recorded(), [](auto code) { return code == nvinfer1::ErrorCode::kUNSUPPORTED_STATE; }))) return false;
 }
 constexpr auto enqueue_operation = "TensorRT captured enqueueV3 failed";
 if (reports) failure = frameworks::gpu::combine_image_failures(failure, reports->Failure(cudaSuccess, enqueue_operation, false));
 // An invalidated capture is expected after an independent failure and does
 // not turn a recoverable allocation refusal into a lost CUDA lane.
 if (refused && !failure) {
  for (const auto& [status, operation] : statuses)
   if (capture_refusal(status)) append_cuda(status, operation);
 }
 if (failure) std::rethrow_exception(failure);
 if (!issued) throw std::runtime_error(enqueue_operation);
 return true;
}
}  // namespace detail
using detail::EngineErrors;
namespace {
void destroy_builder(nvinfer1::IBuilder* pointer) noexcept { delete pointer; }
void destroy_network(nvinfer1::INetworkDefinition* pointer) noexcept { delete pointer; }
void destroy_config(nvinfer1::IBuilderConfig* pointer) noexcept { delete pointer; }
void destroy_parser(nvonnxparser::IParser* pointer) noexcept { delete pointer; }
void destroy_runtime(nvinfer1::IRuntime* pointer) noexcept { delete pointer; }
void destroy_engine(nvinfer1::ICudaEngine* pointer) noexcept { delete pointer; }
void destroy_host_memory(nvinfer1::IHostMemory* pointer) noexcept { delete pointer; }
using BuilderOwner = std::unique_ptr<nvinfer1::IBuilder, decltype(&destroy_builder)>;
using NetworkOwner = std::unique_ptr<nvinfer1::INetworkDefinition, decltype(&destroy_network)>;
using ConfigOwner = std::unique_ptr<nvinfer1::IBuilderConfig, decltype(&destroy_config)>;
using ParserOwner = std::unique_ptr<nvonnxparser::IParser, decltype(&destroy_parser)>;
using RuntimeOwner = std::unique_ptr<nvinfer1::IRuntime, decltype(&destroy_runtime)>;
using EngineOwner = std::unique_ptr<nvinfer1::ICudaEngine, decltype(&destroy_engine)>;
using HostMemoryOwner = std::unique_ptr<nvinfer1::IHostMemory, decltype(&destroy_host_memory)>;
[[nodiscard]] std::string tensor_rt_data_type_name(nvinfer1::DataType data_type);
[[nodiscard]] nvinfer1::ProfilingVerbosity profiling_verbosity(const TensorRtProfilingVerbosity value) noexcept {
 switch (value) {
  case TensorRtProfilingVerbosity::Detailed: return nvinfer1::ProfilingVerbosity::kDETAILED;
  case TensorRtProfilingVerbosity::Disabled: return nvinfer1::ProfilingVerbosity::kNONE;
  case TensorRtProfilingVerbosity::LayerNames:
  default: return nvinfer1::ProfilingVerbosity::kLAYER_NAMES_ONLY;
 }
}
[[nodiscard]] std::streamsize checked_stream_size(const std::size_t size, const std::string_view context) {
 if (size > static_cast<std::size_t>(std::numeric_limits<std::streamsize>::max())) { throw std::overflow_error(std::string(context) + " exceeds std::streamsize"); }
 return static_cast<std::streamsize>(size);
}
void write_binary(const std::filesystem::path& path, const void* data, const std::size_t size, const std::string_view context) {
 std::ofstream stream(path, std::ios::binary | std::ios::trunc);
 if (!stream.is_open()) { throw std::runtime_error(std::string(context) + " failed to open " + path.string()); }
 if (size != 0U) { stream.write(static_cast<const char*>(data), checked_stream_size(size, context)); }
 stream.close();
 if (!stream) { throw std::runtime_error(std::string(context) + " failed to write " + path.string()); }
}
[[nodiscard]] std::string format_dimensions(const nvinfer1::Dims& dimensions) {
 std::ostringstream output;
 output << '[';
 for (std::int32_t axis = 0; axis < dimensions.nbDims; ++axis) {
  if (axis != 0) { output << 'x'; }
  output << dimensions.d[axis];
 }
 output << ']';
 return output.str();
}
[[nodiscard]] nvinfer1::Dims profile_dimensions(const std::vector<std::int64_t>& values, const std::string_view context) {
 if (values.empty() || values.size() > static_cast<std::size_t>(nvinfer1::Dims::MAX_DIMS)) { throw std::invalid_argument(std::string(context) + " has an invalid rank"); }
 nvinfer1::Dims dimensions{};
 dimensions.nbDims = static_cast<std::int32_t>(values.size());
 for (std::size_t axis = 0U; axis < values.size(); ++axis) {
  if (values[axis] <= 0 || values[axis] > std::numeric_limits<std::int32_t>::max()) { throw std::invalid_argument(std::string(context) + " contains an invalid dimension"); }
  dimensions.d[axis] = static_cast<std::int32_t>(values[axis]);
 }
 return dimensions;
}
[[nodiscard]] const nvinfer1::ITensor& profile_input(const nvinfer1::INetworkDefinition& network, const std::string_view name, const std::string_view context) {
 for (std::int32_t index = 0; index < network.getNbInputs(); ++index) {
  const nvinfer1::ITensor* input = network.getInput(index);
  if (input != nullptr && input->getName() != nullptr && name == input->getName()) { return *input; }
 }
 throw std::invalid_argument(std::string(context) + " references unknown input " + std::string(name));
}
void configure_optimization_profiles(nvinfer1::IBuilder& builder, nvinfer1::INetworkDefinition& network, nvinfer1::IBuilderConfig& config, const TensorRtEngineOptions& options) {
 std::unordered_set<std::string> dynamic_inputs;
 for (std::int32_t index = 0; index < network.getNbInputs(); ++index) {
  const nvinfer1::ITensor* input = network.getInput(index);
  if (input == nullptr || input->getName() == nullptr || input->isShapeTensor()) { continue; }
  const nvinfer1::Dims dimensions = input->getDimensions();
  for (std::int32_t axis = 0; axis < dimensions.nbDims; ++axis) {
   if (dimensions.d[axis] < 0) {
    dynamic_inputs.emplace(input->getName());
    break;
   }
  }
 }
 if (options.optimization_profiles.empty()) {
  if (!dynamic_inputs.empty()) { throw std::invalid_argument(options.context + " requires optimization profiles for every dynamic input"); }
  return;
 }
 nvinfer1::IOptimizationProfile* profile = builder.createOptimizationProfile();
 if (profile == nullptr) { throw std::runtime_error(options.context + " failed to create an optimization profile"); }
 std::unordered_set<std::string> configured_inputs;
 for (const TensorRtOptimizationProfile& definition : options.optimization_profiles) {
  if (definition.input_name.empty()) { throw std::invalid_argument(options.context + " optimization profile input name is empty"); }
  if (!configured_inputs.emplace(definition.input_name).second) { throw std::invalid_argument(options.context + " contains duplicate optimization profiles for " + definition.input_name); }
  const nvinfer1::ITensor& input = profile_input(network, definition.input_name, options.context);
  if (input.isShapeTensor()) { throw std::invalid_argument(options.context + " does not support value profiles for shape tensor " + definition.input_name); }
  const nvinfer1::Dims minimum = profile_dimensions(definition.minimum, options.context + " minimum optimization profile");
  const nvinfer1::Dims optimum = profile_dimensions(definition.optimum, options.context + " optimum optimization profile");
  const nvinfer1::Dims maximum = profile_dimensions(definition.maximum, options.context + " maximum optimization profile");
  if (minimum.nbDims != optimum.nbDims || optimum.nbDims != maximum.nbDims || minimum.nbDims != input.getDimensions().nbDims) {
   throw std::invalid_argument(options.context + " optimization profile rank does not match input " + definition.input_name);
  }
  const nvinfer1::Dims network_dimensions = input.getDimensions();
  for (std::int32_t axis = 0; axis < minimum.nbDims; ++axis) {
   if (minimum.d[axis] > optimum.d[axis] || optimum.d[axis] > maximum.d[axis]) {
    throw std::invalid_argument(options.context + " optimization profile ordering is invalid for " + definition.input_name);
   }
   if (network_dimensions.d[axis] > 0 && (minimum.d[axis] != network_dimensions.d[axis] || optimum.d[axis] != network_dimensions.d[axis] || maximum.d[axis] != network_dimensions.d[axis])) {
    throw std::invalid_argument(options.context + " optimization profile changes a static dimension for " + definition.input_name);
   }
  }
  if (!profile->setDimensions(definition.input_name.c_str(), nvinfer1::OptProfileSelector::kMIN, minimum) ||
      !profile->setDimensions(definition.input_name.c_str(), nvinfer1::OptProfileSelector::kOPT, optimum) ||
      !profile->setDimensions(definition.input_name.c_str(), nvinfer1::OptProfileSelector::kMAX, maximum)) {
   throw std::runtime_error(options.context + " failed to configure optimization profile for " + definition.input_name);
  }
 }
 for (const std::string& input_name : dynamic_inputs) {
  if (!configured_inputs.contains(input_name)) { throw std::invalid_argument(options.context + " has no optimization profile for dynamic input " + input_name); }
 }
 if (!profile->isValid() || config.addOptimizationProfile(profile) < 0) { throw std::runtime_error(options.context + " rejected the optimization profile"); }
}
class TimingCache final {
public:
 TimingCache(TensorRtTimingCache files, std::stop_token stop) : files_(std::move(files)), stop_(stop) {}
 std::unique_ptr<nvinfer1::ITimingCache> Load(nvinfer1::IBuilderConfig& config, EngineErrors& errors) const {
  std::unique_ptr<nvinfer1::ITimingCache> cache;
  files_.WithLock(stop_, [&](const auto& path) {
   cache = Read(path, config, errors);
   if (!cache || !config.setTimingCache(*cache, false)) {
    if (cache) DiscardIncompatible(errors);
    cache.reset(config.createTimingCache(nullptr, 0));
    errors.Check(cache && config.setTimingCache(*cache, false), "install empty TensorRT timing cache");
   }
  });
  return cache;
 }
 void Save(nvinfer1::IBuilderConfig& config, nvinfer1::ITimingCache& built, EngineErrors& errors) const {
  if (files_.paths().empty()) return;
  files_.WithLock(stop_, [&](const auto& path) {
   const auto observed = common::io::FileSnapshot::ReadIfRegular(path);
   if (const auto previous = Read(path, config, errors); previous && !built.combine(*previous, true)) DiscardIncompatible(errors);
   const auto serialized = std::unique_ptr<nvinfer1::IHostMemory>(built.serialize());
   errors.Check(serialized != nullptr, "serialize TensorRT timing cache");
   common::io::StagingDirectory stage(path, ".", ".timing-XXXXXX", "stage TensorRT timing cache");
   const auto candidate = stage.path() / "cache";
   const auto file = common::io::FileHandle::create_output(candidate.string(), serialized->size());
   file.pwrite_all(serialized->data(), serialized->size(), 0);
   file.sync_data();
   files_.RequireUnchanged();
   if (observed != common::io::FileSnapshot::ReadIfRegular(path)) throw std::runtime_error("TensorRT timing-cache generation changed under its lock");
   std::filesystem::rename(candidate, path);
   common::io::sync_parent_directory(path);
  });
 }

private:
 static void DiscardIncompatible(EngineErrors& errors) {
  if (!errors.getNbErrors() && !errors.hasOverflowed() && cudaPeekAtLastError() == cudaSuccess) return;
  try {
   errors.Check(false, "read TensorRT timing cache", true);
  } catch (const TensorRtCacheIntegrityError&) { errors.clear(); }
 }
 static std::unique_ptr<nvinfer1::ITimingCache> Read(const std::filesystem::path& path, nvinfer1::IBuilderConfig& config, EngineErrors& errors) {
  if (path.empty()) return {};
  const common::io::FileHandle file(::open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW));
  if (file.get() < 0) {
   if (errno == ENOENT) return {};
   throw common::io::errno_error("open TensorRT timing cache", path.string());
  }
  struct stat info{};
  if (::fstat(file.get(), &info) < 0) throw common::io::errno_error("inspect TensorRT timing cache", path.string());
  if (!S_ISREG(info.st_mode) || info.st_nlink != 1) throw std::invalid_argument("expected singly-linked regular TensorRT timing cache");
  const auto snapshot = common::io::FileSnapshot::Read(file.get(), path);
  if (!snapshot.bytes) return {};
  std::vector<char> bytes(snapshot.bytes);
  file.pread_all(bytes.data(), bytes.size(), 0);
  snapshot.RequireUnchanged(file.get(), path);
  auto cache = std::unique_ptr<nvinfer1::ITimingCache>(config.createTimingCache(bytes.data(), bytes.size()));
  if (!cache) DiscardIncompatible(errors);
  return cache;
 }
 TensorRtTimingCache files_;
 std::stop_token stop_;
};
class Logger final : public nvinfer1::ILogger {
public:
 Logger(std::string context, std::function<void(std::string_view)> sink) : context_(std::move(context)), sink_(std::move(sink)) {}
 void set_threshold(const Severity threshold) noexcept { threshold_.store(static_cast<int>(threshold), std::memory_order_relaxed); }
 void log(const Severity severity, const char* message) noexcept override {
  if (severity > static_cast<Severity>(threshold_.load(std::memory_order_relaxed)) || !sink_) { return; }
  try {
   std::string line;
   line.reserve(context_.size() + 32U + (message != nullptr ? std::char_traits<char>::length(message) : 0U));
   line += '[';
   line += context_;
   line += ":trt";
   switch (severity) {
    case Severity::kINTERNAL_ERROR:
    case Severity::kERROR: line += ":error"; break;
    case Severity::kWARNING: line += ":warn"; break;
    case Severity::kVERBOSE: line += ":verbose"; break;
    case Severity::kINFO:
    default: break;
   }
   line += "] ";
   line += message != nullptr ? message : "";
   sink_(line);
  } catch (...) { return; }
 }

private:
 std::string context_;
 std::function<void(std::string_view)> sink_;
 std::atomic<int> threshold_{static_cast<int>(Severity::kWARNING)};
};
class BuildProgressMonitor final : public nvinfer1::IProgressMonitor {
public:
 explicit BuildProgressMonitor(std::function<void(std::string_view)> sink, std::function<bool()> continue_build) : sink_(std::move(sink)), continue_build_(std::move(continue_build)) {}
 void phaseStart(const char* phase_name, const char* parent_phase, const std::int32_t steps) noexcept override {
  if (!sink_) return;
  try {
   std::lock_guard lock(mutex_);
   const std::string phase = phase_name != nullptr ? phase_name : "<unnamed>";
   phase_steps_[phase] = steps;
   std::ostringstream message;
   message << "[trt:build] phase start ";
   if (parent_phase != nullptr && parent_phase[0] != '\0') { message << parent_phase << " -> "; }
   message << phase << " steps=" << steps;
   sink_(message.str());
  } catch (...) { return; }
 }
 bool stepComplete(const char* phase_name, const std::int32_t step) noexcept override {
  try {
   if (sink_) {
    std::lock_guard lock(mutex_);
    const std::string phase = phase_name != nullptr ? phase_name : "<unnamed>";
    const auto found = phase_steps_.find(phase);
    std::ostringstream message;
    message << "[trt:build] phase step " << phase << ' ' << step + 1;
    if (found != phase_steps_.end() && found->second > 0) { message << '/' << found->second; }
    sink_(message.str());
   }
  } catch (...) { return should_continue(); }
  return should_continue();
 }
 void phaseFinish(const char* phase_name) noexcept override {
  if (!sink_) return;
  try {
   std::lock_guard lock(mutex_);
   const std::string phase = phase_name != nullptr ? phase_name : "<unnamed>";
   phase_steps_.erase(phase);
   sink_("[trt:build] phase finish " + phase);
  } catch (...) { return; }
 }
 [[nodiscard]] bool cancelled() const noexcept { return cancelled_.load(std::memory_order_acquire); }

private:
 [[nodiscard]] bool should_continue() noexcept {
  if (!continue_build_) { return true; }
  try {
   const bool proceed = continue_build_();
   if (!proceed) cancelled_.store(true, std::memory_order_release);
   return proceed;
  } catch (...) {
   cancelled_.store(true, std::memory_order_release);
   return false;
  }
 }
 std::function<void(std::string_view)> sink_;
 std::function<bool()> continue_build_;
 std::mutex mutex_;
 std::unordered_map<std::string, std::int32_t> phase_steps_;
 std::atomic_bool cancelled_{false};
};
[[nodiscard]] std::string parser_errors(const nvonnxparser::IParser& parser) {
 std::ostringstream output;
 for (std::int32_t index = 0; index < parser.getNbErrors(); ++index) {
  const nvonnxparser::IParserError* error = parser.getError(index);
  if (error == nullptr) { continue; }
  if (output.tellp() > 0) { output << '\n'; }
  output << '[' << index << "] code=" << static_cast<int>(error->code()) << " op=" << (error->nodeOperator() != nullptr ? error->nodeOperator() : "<unknown>")
         << " node=" << (error->nodeName() != nullptr ? error->nodeName() : "<unnamed>") << " desc=" << (error->desc() != nullptr ? error->desc() : "<no description>");
 }
 return output.str();
}
void configure_tf32(nvinfer1::IBuilderConfig& config, const bool allow_tf32) {
 if (!allow_tf32) { config.clearFlag(nvinfer1::BuilderFlag::kTF32); }
}
}  // namespace
struct TensorRtEngine::Impl {
 explicit Impl(std::filesystem::path path, TensorRtEngineOptions engine_options)
     : model_path(std::move(path)), options(std::move(engine_options)), logger(options.context, options.log), errors(logger) {
  if (!admitted()) return;
  const bool parse_onnx = !options.parser_input.empty();
  if (parse_onnx && options.serialized_engine_file) throw std::invalid_argument("ONNX parser input conflicts with serialized engine evidence");
  const cudaError_t set_device = cudaSetDevice(options.device);
  mmltk::frameworks::gpu::ensure_cuda_ok(set_device, (options.context + " cudaSetDevice").c_str());
  if (!admitted()) return;
  std::string extension = model_path.extension().string();
  std::transform(extension.begin(), extension.end(), extension.begin(), [](const unsigned char character) { return static_cast<char>(std::tolower(character)); });
  if (!parse_onnx && extension == ".engine") {
   load_engine();
  } else if (parse_onnx || extension == ".onnx") {
   if (options.serialized_engine_file) throw std::invalid_argument("serialized engine evidence requires a TensorRT file load");
   built_from_onnx = true;
   try {
    build_engine();
   } catch (const frameworks::process::CapturedChildAborted& abort) {
    if (abort.reason() != frameworks::process::CapturedChildAbortReason::Cancelled || !options.stop.stop_requested()) throw;
    if (cudaPeekAtLastError() != cudaSuccess || errors.getNbErrors() != 0 || errors.hasOverflowed()) errors.Check(false, options.context + " wait for TensorRT timing cache");
    cancelled = true;
   }
  } else {
   throw std::invalid_argument(options.context + " expects a .engine or .onnx model");
  }
  options.continue_build = {};
 }
 bool admitted() {
  cancelled = options.continue_build && !options.continue_build();
  return !cancelled;
 }
 bool create_runtime() {
  if (!admitted()) return false;
  runtime.reset(nvinfer1::createInferRuntime(logger));
  if (runtime == nullptr) { throw std::runtime_error(options.context + " failed to create TensorRT runtime"); }
  runtime->setErrorRecorder(&errors);
  return admitted();
 }
 void load_engine() {
  const auto& admitted_file = options.serialized_engine_file;
  std::string bytes;
  static_cast<void>(common::io::FileSnapshot::ReadContents(model_path, bytes, bytes.max_size(), admitted_file ? &admitted_file->snapshot : nullptr));
  if (admitted_file && common::io::sha256_bytes({reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()}) != admitted_file->sha256)
   throw std::runtime_error(options.context + " serialized engine bytes differ from the admitted SHA-256: " + model_path.string());
  if (bytes.empty()) throw TensorRtCacheIntegrityError(options.context + " empty TensorRT engine");
  if (!create_runtime()) return;
  engine.reset(runtime->deserializeCudaEngine(bytes.data(), bytes.size()));
  errors.Check(engine != nullptr, options.context + " deserialize TensorRT engine", true);
 }
 void build_engine() {
  if (!admitted()) return;
  const auto severity = options.log ? nvinfer1::ILogger::Severity::kVERBOSE : nvinfer1::ILogger::Severity::kERROR;
  logger.set_threshold(severity);
  std::unique_ptr<nvinfer1::ITimingCache> cache;  // Must outlive this builder and its configuration.
  BuilderOwner builder(nvinfer1::createInferBuilder(logger), destroy_builder);
  if (builder == nullptr) { throw std::runtime_error(options.context + " failed to create TensorRT builder"); }
  builder->setErrorRecorder(&errors);
  if (!admitted()) return;
  NetworkOwner network(builder->createNetworkV2(0), destroy_network);
  if (network == nullptr) throw std::runtime_error(options.context + " failed to create TensorRT network");
  if (!admitted()) return;
  ConfigOwner config(builder->createBuilderConfig(), destroy_config);
  if (config == nullptr) { throw std::runtime_error(options.context + " failed to create TensorRT build objects"); }
  if (!admitted()) return;
  ParserOwner parser(nvonnxparser::createParser(*network, logger), destroy_parser);
  if (parser == nullptr) { throw std::runtime_error(options.context + " failed to create ONNX parser"); }
  if (!admitted()) return;
  if (options.log) options.log("[trt:build] parsing ONNX " + model_path.string());
  if (!parser->parseFromFile((options.parser_input.empty() ? model_path : options.parser_input).c_str(), static_cast<int>(severity))) {
   const std::string diagnostics = parser_errors(*parser);
   throw std::runtime_error(options.context + " failed to parse ONNX" + (diagnostics.empty() ? std::string{} : ":\n" + diagnostics));
  }
  if (options.log) {
   options.log("[trt:build] parsed layers=" + std::to_string(network->getNbLayers()) + " inputs=" + std::to_string(network->getNbInputs()) + " outputs=" + std::to_string(network->getNbOutputs()));
   const auto log_tensor = [&](const char* role, const nvinfer1::ITensor* tensor) {
    if (tensor)
     options.log("[trt:build] " + std::string(role) + " " + (tensor->getName() ? tensor->getName() : "<unnamed>") + " dtype=" + tensor_rt_data_type_name(tensor->getType()) +
                 " dims=" + format_dimensions(tensor->getDimensions()));
   };
   for (std::int32_t i = 0; i < network->getNbInputs(); ++i) log_tensor("input", network->getInput(i));
   for (std::int32_t i = 0; i < network->getNbOutputs(); ++i) log_tensor("output", network->getOutput(i));
  }
  if (!admitted()) return;
  configure_optimization_profiles(*builder, *network, *config, options);
  if (options.workspace_bytes) config->setMemoryPoolLimit(nvinfer1::MemoryPoolType::kWORKSPACE, *options.workspace_bytes);
  std::optional<TimingCache> timing;
  if (options.timing_cache) {
   timing.emplace(*options.timing_cache, options.stop);
   cache = timing->Load(*config, errors);
  }
  config->setProfilingVerbosity(profiling_verbosity(options.profiling_verbosity));
  BuildProgressMonitor progress(options.log, options.continue_build);
  config->setProgressMonitor(&progress);
  configure_tf32(*config, options.allow_tf32);
  if (options.log) {
   options.log("[trt:build] precision=model-defined automatic_fp16_lowering=not-applied fp16_permission=" + std::string(options.allow_fp16 ? "allowed" : "disabled") +
               " tf32_permission=" + std::string(options.allow_tf32 ? "allowed" : "disabled"));
   options.log("[trt:build] building serialized engine");
  }
  if (!admitted()) return;
  serialized.reset(builder->buildSerializedNetwork(*network, *config));
  const auto cuda_status = cudaPeekAtLastError();
  if (progress.cancelled() && cuda_status == cudaSuccess && errors.cancellation_failure_only()) {
   errors.clear();
   cancelled = true;
   serialized.reset();
   return;
  }
  // Inspect reported failures before cancellation: an OOM/context loss
  // concurrent with withdrawal is not a successful cancellation.
  if (errors.getNbErrors() != 0 || errors.hasOverflowed() || cuda_status != cudaSuccess) errors.Check(false, options.context + " build TensorRT engine");
  if (serialized == nullptr) { throw std::runtime_error(options.context + " TensorRT buildSerializedNetwork failed"); }
  if (!admitted()) return;
  if (options.log) options.log("[trt:build] serialized bytes=" + std::to_string(serialized->size()));
  if (!options.save_engine_path.empty()) { write_binary(options.save_engine_path, serialized->data(), serialized->size(), options.context); }
  if (!create_runtime()) return;
  engine.reset(runtime->deserializeCudaEngine(serialized->data(), serialized->size()));
  errors.Check(engine != nullptr, options.context + " deserialize built TensorRT engine");
  if (cache) timing->Save(*config, *cache, errors);
  if (options.log) options.log("[trt:build] engine ready");
  logger.set_threshold(nvinfer1::ILogger::Severity::kWARNING);
 }
 std::filesystem::path model_path;
 TensorRtEngineOptions options;
 Logger logger;
 EngineErrors errors;
 std::mutex engine_mutex;
 RuntimeOwner runtime{nullptr, destroy_runtime};
 EngineOwner engine{nullptr, destroy_engine};
 HostMemoryOwner serialized{nullptr, destroy_host_memory};
 bool built_from_onnx = false;
 bool cancelled = false;
};
TensorRtEngine::TensorRtEngine(const std::filesystem::path& model_path, TensorRtEngineOptions options) : impl_(std::make_unique<Impl>(model_path, std::move(options))) {}
TensorRtEngine::~TensorRtEngine() = default;
TensorRtEngine::TensorRtEngine(TensorRtEngine&&) noexcept = default;
TensorRtEngine& TensorRtEngine::operator=(TensorRtEngine&&) noexcept = default;
bool TensorRtEngine::cancelled() const noexcept { return impl_->cancelled; }
std::int32_t TensorRtEngine::device() const noexcept { return impl_->options.device; }
detail::TensorRtEngineAccess::TensorRtEngineAccess(const TensorRtEngine& owner, EngineErrors* creation_errors)
    : lock_(owner.impl_->engine_mutex), engine_(*owner.impl_->engine), creation_errors_(creation_errors) {
 if (creation_errors_) {
  creation_errors_->clear();
  previous_ = engine_.getErrorRecorder();
  engine_.setErrorRecorder(creation_errors_);
 }
}
detail::TensorRtEngineAccess::~TensorRtEngineAccess() {
 if (creation_errors_) engine_.setErrorRecorder(previous_);
}
std::unique_ptr<nvinfer1::IExecutionContext> detail::TensorRtEngineAccess::CreateContext() const {
 if (!creation_errors_) throw std::logic_error("TensorRT context creation requires a lane error recorder");
 auto context = std::unique_ptr<nvinfer1::IExecutionContext>(engine_.createExecutionContext());
 // TensorRT children inherit the recorder when created. On failure destroy a
 // partial context here, while its recorder and the engine lock are both live.
 creation_errors_->Check(context != nullptr, "TensorRT failed to create an execution context");
 return context;
}
detail::EngineErrors detail::TensorRtEngineAccess::ContextErrors(const TensorRtEngine& owner) noexcept { return EngineErrors(owner.impl_->logger); }
const std::filesystem::path& TensorRtEngine::model_path() const noexcept { return impl_->model_path; }
bool TensorRtEngine::built_from_onnx() const noexcept { return impl_->built_from_onnx; }
std::uintptr_t TensorRtEngine::native_engine_handle() const noexcept { return reinterpret_cast<std::uintptr_t>(impl_->engine.get()); }
void TensorRtEngine::CheckOperation(const bool succeeded, const std::string_view operation) const { impl_->errors.Check(succeeded, operation); }
std::string TensorRtEngine::InspectLayers() const {
 const std::lock_guard lock(impl_->engine_mutex);
 const auto inspector = std::unique_ptr<nvinfer1::IEngineInspector>(impl_->engine->createEngineInspector());
 if (!inspector) return {};
 const auto* info = inspector->getEngineInformation(nvinfer1::LayerInformationFormat::kJSON);
 return info ? info : "";
}
void TensorRtEngine::Save(const std::filesystem::path& path) const {
 if (impl_->serialized == nullptr) { throw std::runtime_error(impl_->options.context + " has no serialized engine available to save"); }
 write_binary(path, impl_->serialized->data(), impl_->serialized->size(), impl_->options.context);
}
namespace {
std::string tensor_rt_data_type_name(const nvinfer1::DataType data_type) {
 switch (data_type) {
  case nvinfer1::DataType::kFLOAT: return "float32";
  case nvinfer1::DataType::kHALF: return "float16";
  case nvinfer1::DataType::kINT8: return "int8";
  case nvinfer1::DataType::kINT32: return "int32";
  case nvinfer1::DataType::kBOOL: return "bool";
  case nvinfer1::DataType::kUINT8: return "uint8";
  case nvinfer1::DataType::kFP8: return "float8";
  case nvinfer1::DataType::kBF16: return "bfloat16";
  case nvinfer1::DataType::kINT64: return "int64";
  case nvinfer1::DataType::kINT4: return "int4";
  case nvinfer1::DataType::kFP4: return "float4";
  default: return "unsupported";
 }
}
}  // namespace
}  // namespace mmltk::backend::ml::runtime

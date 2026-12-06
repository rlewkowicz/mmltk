#include "src/controller/subsystems/system/dataset_system.h"
#include <atomic>
#include <cerrno>
#include <fcntl.h>
#include <system_error>
#include "src/backend/data/compiled/compiled_file_utils.h"
#include "src/common/io/file_memory.h"
#include <limits>
#include <stdexcept>
#include <utility>
#include "src/controller/contracts/compute.h"
#include "src/common/concurrency/event_cancellation.h"
namespace mmltk::controller {
ArtifactDatasetRuntime::ArtifactDatasetRuntime() = default;
ArtifactDatasetRuntime::ArtifactDatasetRuntime(services::ArtifactStore store, services::RuntimeDiagnosticTarget diagnostics) : store_(std::move(store)), diagnostics_(std::move(diagnostics)) {}
services::ArtifactCompileResult ArtifactDatasetRuntime::Compile(
 const services::ArtifactCompileRequest& request, const std::stop_token stop, const std::function<void(const contracts::ArtifactProgress&)>& progress) {
 mmltk::common::concurrency::ScopedEventCancellation<services::ArtifactCancellationSource> cancellation{stop};
 services::ArtifactProgressObserver observer{
  .context = const_cast<std::function<void(const contracts::ArtifactProgress&)>*>(&progress), .report = [](void* context, const contracts::ArtifactProgress& value) noexcept {
  try {
   (*static_cast<std::function<void(const contracts::ArtifactProgress&)>*>(context))(value);
  } catch (...) {}
 }
 };
 services::ArtifactDiagnosticObserver diagnostics;
 if (diagnostics_.benchmark_trace_enabled()) {
  diagnostics.benchmark = {
   .context = &diagnostics_,
   .report = [](const void* context, const std::string_view event, const std::string_view fields) noexcept {
   static_cast<const services::RuntimeDiagnosticTarget*>(context)->write_benchmark_trace(event, fields);
  },
  };
 }
 return store_.compile(request, cancellation.token(), observer, diagnostics);
}
contracts::ArtifactInspection ArtifactDatasetRuntime::Inspect(
 const std::array<std::filesystem::path, contracts::kArtifactSplitCapacity>& paths, const std::string_view preset, const std::uint32_t resolution, const std::stop_token stop) {
 mmltk::common::concurrency::ScopedEventCancellation<services::ArtifactCancellationSource> cancellation{stop};
 return store_.inspect(paths, preset, resolution, cancellation.token());
}
DatasetSystem::DatasetSystem(SettingsSystem& settings, RuntimeFactory factory, SystemEventSink<event_type> events) : settings_(settings), factory_(std::move(factory)), events_(std::move(events)) {
 if (!factory_) throw contracts::UnavailableError("dataset runtime factory is unavailable");
}
DatasetSystem::~DatasetSystem() = default;
direct::LocalRun::Notification DatasetSystem::changed(std::optional<contracts::ArtifactUiState> settled) {
 if (!settled) return {};
 return [this, settled = std::move(*settled)]() mutable noexcept { direct::PublishLazyNoexcept(events_, [&] { return event_type{DatasetChanged{std::move(settled)}}; }); };
}
contracts::ArtifactUiState DatasetSystem::Compile(contracts::WorkflowIntent<contracts::FeatureId::Train>) {
 const auto settings = settings_.materialization_facts();
 if (!settings.loaded) throw contracts::UnavailableError("settings are unavailable");
 auto request = services::materialize_artifact_compile(settings.settings);
 if (!request) throw contracts::InvalidIntentError(request.error().detail);
 run_.Start({
  .prepare =
   [this] {
  std::scoped_lock lock(mutex_);
  if (activity_ != DatasetActivity::None) throw contracts::BusyError("dataset operation is active");
  const auto next = contracts::next_compute_generation(state_.generation);
  if (!next) throw contracts::FailedError("dataset operation generation exhausted");
  if (state_.revision > std::numeric_limits<std::uint64_t>::max() - 3U) throw contracts::FailedError("dataset observation revision exhausted");
  activity_ = DatasetActivity::Compile;
  ++state_.revision;
  state_.generation = *next;
  state_.active = true;
  state_.progress = {};
  state_.terminal = {
   .outcome = contracts::ArtifactTerminalOutcome::Idle,
   .artifact = {},
   .detail = {},
  };
 },
  .work = [this, request = std::move(*request)](const std::stop_token stop) -> direct::LocalRun::Notification {
  services::ArtifactCompileResult result;
  std::string detail;
  bool failed = false;
  std::atomic_bool malformed_progress = false;
  try {
   if (!runtime_) runtime_ = factory_();
   if (!runtime_) throw std::runtime_error("dataset runtime is unavailable");
   result = runtime_->Compile(request, stop, [this, &malformed_progress](const contracts::ArtifactProgress& value) {
    if (!value.valid()) {
     malformed_progress.store(true, std::memory_order_relaxed);
     return;
    }
    progress(value);
   });
   failed = malformed_progress.load(std::memory_order_relaxed) || result.output.string().size() > contracts::kArtifactPathCapacity || !result.inspection.valid() ||
            (!result.cancelled && (result.output.empty() || !result.inspection.available()));
   if (failed)
    detail = contracts::bounded_artifact_detail(malformed_progress.load(std::memory_order_relaxed) ? "dataset compiler returned invalid progress"
                                                : !result.inspection.valid()                       ? "dataset compiler returned an invalid inspection"
                                                 : result.inspection.detail.empty()                ? "dataset compiler returned no compatible artifact"
                                                                                                   : result.inspection.detail);
  } catch (const std::exception& error) {
   failed = true;
   detail = contracts::bounded_artifact_detail(error.what());
  } catch (...) {
   failed = true;
   detail = "dataset compile failed";
  }
  contracts::ArtifactTerminal terminal;
  if (failed) {
   runtime_.reset();
   terminal = {
    .outcome = contracts::ArtifactTerminalOutcome::Failed,
    .artifact = {},
    .detail = detail,
   };
  } else if (result.cancelled || stop.stop_requested()) {
   terminal = {
    .outcome = contracts::ArtifactTerminalOutcome::Cancelled,
    .artifact = {},
    .detail = {},
   };
  } else {
   terminal = {.outcome = contracts::ArtifactTerminalOutcome::Succeeded, .artifact = result.output.string().substr(0, contracts::kArtifactPathCapacity), .detail = {}};
  }
  std::optional<contracts::ArtifactUiState> settled;
  {
   std::scoped_lock lock(mutex_);
   if (activity_ == DatasetActivity::Compile) {
    ++state_.revision;
    state_.active = false;
    state_.inspection = failed ? contracts::ArtifactInspection{} : result.inspection;
    state_.terminal = terminal;
    activity_ = DatasetActivity::None;
    settled = state_;
   }
  }
  return changed(std::move(settled));
 },
  .failure = [this](std::exception_ptr) -> direct::LocalRun::Notification {
  runtime_.reset();
  std::optional<contracts::ArtifactUiState> settled;
  {
   std::scoped_lock lock(mutex_);
   if (activity_ == DatasetActivity::Compile) {
    ++state_.revision;
    state_.active = false;
    state_.terminal.outcome = contracts::ArtifactTerminalOutcome::Failed;
    state_.terminal.detail = "dataset worker failed";
    state_.inspection.compatible = false;
    state_.inspection.splits.clear();
    state_.inspection.detail.clear();
    activity_ = DatasetActivity::None;
    settled = state_;
   }
  }
  return changed(std::move(settled));
 },
 });
 return snapshot();
}
contracts::ArtifactUiState DatasetSystem::Stop() noexcept {
 std::stop_source stopping{std::nostopstate};
 contracts::ArtifactUiState stopped;
 {
  std::scoped_lock lock(mutex_);
  stopping = run_.CurrentStopSource();
  if (state_.active && state_.terminal.outcome != contracts::ArtifactTerminalOutcome::CancellationRequested) {
   ++state_.revision;
   state_.terminal = {.outcome = contracts::ArtifactTerminalOutcome::CancellationRequested, .artifact = {}, .detail = {}};
  }
  stopped = state_;
 }
 // The captured generation can settle while cancellation callbacks execute;
 // its reply keeps that revision and cannot mark a newly admitted run stopped.
 static_cast<void>(stopping.request_stop());
 return stopped;
}
void DatasetSystem::Shutdown() noexcept {
 static_cast<void>(Stop());
 run_.StopAndJoin();
}
std::optional<CompiledImageGeometry> DatasetSystem::ReadImageGeometry(const std::filesystem::path& path) const {
 if (path.empty()) return {};
 common::io::FileHandle file(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK));
 if (file.get() < 0) {
  const int error = errno;
  if (error == ENOENT || error == ENOTDIR) return {};
  throw std::system_error(error, std::generic_category(), "open compiled dataset " + path.string());
 }
 const auto header = backend::data::read_compiled_header(file);
 (void)backend::data::validate_compiled_file_sections(header, file.size());
 return CompiledImageGeometry{{header.image_width, header.image_height}, header.resize_mode};
}
contracts::ArtifactInspection DatasetSystem::Inspect(
 std::array<std::filesystem::path, contracts::kArtifactSplitCapacity> paths, std::string preset, const std::uint32_t resolution, const std::stop_token stop) {
 for (std::size_t index = 0; index < paths.size(); ++index) {
  if (paths[index].empty()) continue;
  paths[index] = paths[index].lexically_normal();
  for (std::size_t previous = 0; previous < index; ++previous) {
   if (paths[index] == paths[previous]) {
    paths[index].clear();
    break;
   }
  }
 }
 {
  std::scoped_lock lock(mutex_);
  if (activity_ != DatasetActivity::None) throw contracts::BusyError("dataset operation is active");
  activity_ = DatasetActivity::Inspect;
 }
 const auto retire = [this] {
  std::scoped_lock lock(mutex_);
  if (activity_ == DatasetActivity::Inspect) activity_ = DatasetActivity::None;
 };
 contracts::ArtifactInspection result;
 try {
  if (stop.stop_requested()) {
   retire();
   return {};
  }
  if (!runtime_) runtime_ = factory_();
  if (!runtime_) throw contracts::UnavailableError("dataset runtime is unavailable");
  result = runtime_->Inspect(paths, preset, resolution, stop);
 } catch (const contracts::ApplicationError&) {
  runtime_.reset();
  retire();
  throw;
 } catch (const std::exception& error) {
  runtime_.reset();
  retire();
  throw contracts::FailedError(contracts::bounded_artifact_detail(error.what()));
 } catch (...) {
  runtime_.reset();
  retire();
  throw contracts::FailedError("dataset inspection failed");
 }
 if (stop.stop_requested()) {
  retire();
  return {};
 }
 if (!result.available()) {
  runtime_.reset();
  if (!result.valid()) {
   retire();
   throw contracts::FailedError("dataset runtime returned an invalid inspection");
  }
  retire();
  throw contracts::UnavailableError(result.detail.empty() ? "dataset artifact is unavailable" : result.detail);
 }
 {
  std::scoped_lock lock(mutex_);
  state_.inspection = result;
 }
 retire();
 return result;
}
contracts::ArtifactUiState DatasetSystem::snapshot() const {
 std::scoped_lock lock(mutex_);
 return state_;
}
void DatasetSystem::progress(const contracts::ArtifactProgress& value) noexcept {
 contracts::ArtifactCompileState snapshot;
 {
  std::scoped_lock lock(mutex_);
  if (!state_.active || state_.progress == value || state_.revision >= std::numeric_limits<std::uint64_t>::max() - 2U) return;
  ++state_.revision;
  state_.progress = value;
  snapshot = state_;
 }
 direct::PublishLazyNoexcept(events_, [&] { return event_type{DatasetProgress{std::move(snapshot)}}; });
}
}  // namespace mmltk::controller

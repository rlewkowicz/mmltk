#include "common/types/generation.h"
#include "dataset_system.h"
#include <stdexcept>
#include <utility>
#include "controller/contracts/compute.h"
#include "common/concurrency/event_cancellation.h"

namespace mmltk::controller {
ArtifactDatasetRuntime::ArtifactDatasetRuntime() = default;

ArtifactDatasetRuntime::ArtifactDatasetRuntime(services::ArtifactStore store,
                                               services::RuntimeDiagnosticTarget diagnostics)
    : store_(std::move(store)), diagnostics_(std::move(diagnostics)) {
}

services::ArtifactCompileResult ArtifactDatasetRuntime::Compile(
    const services::ArtifactCompileRequest& request, const std::stop_token stop,
    const std::function<void(const contracts::ArtifactProgress&)>& progress) {
  mmltk::common::concurrency::ScopedEventCancellation<services::ArtifactCancellationSource>
      cancellation{stop};
  const auto observer = services::ArtifactProgressObserver::Borrow(progress);
  services::ArtifactDiagnosticObserver diagnostics;
  if (diagnostics_.benchmark_trace_enabled()) {
    diagnostics.benchmark = {
      .context = &diagnostics_,
      .report =
          [](const void* context, const std::string_view event,
             const std::string_view fields) noexcept {
            static_cast<const services::RuntimeDiagnosticTarget*>(context)->write_benchmark_trace(
                event, fields);
          },
    };
  }
  return store_.compile(request, cancellation.token(), observer, diagnostics);
}

contracts::ArtifactInspection ArtifactDatasetRuntime::Inspect(
    const std::array<std::filesystem::path, contracts::kArtifactSplitCapacity>& paths,
    const std::string_view preset, const std::uint32_t resolution, const std::stop_token stop) {
  mmltk::common::concurrency::ScopedEventCancellation<services::ArtifactCancellationSource>
      cancellation{stop};
  return store_.inspect(paths, preset, resolution, cancellation.token());
}

DatasetSystem::DatasetSystem(SettingsSystem& settings, RuntimeFactory factory,
                             SystemEventSink<event_type> events)
    : settings_(settings), factory_(std::move(factory)), events_(std::move(events)) {
  if (!factory_)
    throw contracts::UnavailableError("dataset runtime factory is unavailable");
}

DatasetSystem::~DatasetSystem() = default;

DatasetRuntime& DatasetSystem::runtime() {
  if (!runtime_)
    runtime_ = factory_();
  if (!runtime_)
    throw contracts::UnavailableError("dataset runtime is unavailable");
  return *runtime_;
}

contracts::ArtifactUiState DatasetSystem::Compile(
    contracts::WorkflowIntent<contracts::FeatureId::Train>) {
  const auto settings = settings_.capture_workflow();
  auto request = services::materialize_artifact_compile(settings.settings);
  if (!request)
    throw contracts::InvalidIntentError(request.error().detail);
  const auto settle = [this](auto apply) {
    std::optional<contracts::ArtifactUiState> settled;
    {
      std::scoped_lock lock(mutex_);
      if (activity_ == DatasetActivity::Compile) {
        ++state_.revision;
        state_.active = false;
        apply(state_);
        activity_ = DatasetActivity::None;
        settled = state_;
      }
    }
    if (!settled)
      return direct::LocalRun::Notification{};
    return direct::DeferredEvent(events_, DatasetChanged{std::move(*settled)});
  };
  run_.Start({
    .prepare =
        [this] {
          std::scoped_lock lock(mutex_);
          if (activity_ != DatasetActivity::None)
            throw contracts::BusyError("dataset operation is active");
          const auto next = common::types::next_generation(state_.generation);
          if (!next)
            throw contracts::FailedError("dataset operation generation exhausted");
          const auto revision = common::types::next_generation(state_.revision, 2U);
          if (!revision)
            throw contracts::FailedError("dataset observation revision exhausted");
          activity_ = DatasetActivity::Compile;
          state_.revision = *revision;
          state_.generation = *next;
          state_.active = true;
          state_.progress = {};
          state_.terminal = {
            .outcome = contracts::ArtifactTerminalOutcome::Idle,
            .artifact = {},
            .detail = {},
          };
        },
    .work = [this, settle, request = std::move(*request)](
                const std::stop_token stop) -> direct::LocalRun::Notification {
      services::ArtifactCompileResult result;
      std::string detail;
      bool failed = false;
      direct::ProgressValidation validation;
      try {
        result = runtime().Compile(request, stop,
                                   [this, &validation](const contracts::ArtifactProgress& value) {
                                     if (validation.Accept(value))
                                       progress(value);
                                   });
        failed = validation.invalid() ||
                 result.output.string().size() > contracts::kArtifactPathCapacity ||
                 !result.inspection.valid() ||
                 (!result.cancelled && (result.output.empty() || !result.inspection.available()));
        if (failed)
          detail = contracts::bounded_artifact_detail(
              validation.invalid()         ? "dataset compiler returned invalid progress"
              : !result.inspection.valid() ? "dataset compiler returned an invalid inspection"
              : result.inspection.detail.empty()
                  ? "dataset compiler returned no compatible artifact"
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
        terminal = {.outcome = contracts::ArtifactTerminalOutcome::Succeeded,
                    .artifact = result.output.string().substr(0, contracts::kArtifactPathCapacity),
                    .detail = {}};
      }
      return settle([&](contracts::ArtifactUiState& state) {
        state.inspection = failed ? contracts::ArtifactInspection{} : std::move(result.inspection);
        state.terminal = std::move(terminal);
      });
    },
    .failure = [this, settle](std::exception_ptr) -> direct::LocalRun::Notification {
      runtime_.reset();
      return settle([](contracts::ArtifactUiState& state) {
        state.terminal.outcome = contracts::ArtifactTerminalOutcome::Failed;
        state.terminal.detail = "dataset worker failed";
        state.inspection = {};
      });
    },
  });
  return snapshot();
}

contracts::ArtifactUiState DatasetSystem::Stop() noexcept {
  return run_.Cancel(
      mutex_,
      [this](bool) {
        if (state_.active &&
            state_.terminal.outcome != contracts::ArtifactTerminalOutcome::CancellationRequested) {
          ++state_.revision;
          state_.terminal = {.outcome = contracts::ArtifactTerminalOutcome::CancellationRequested,
                             .artifact = {},
                             .detail = {}};
        }
        return true;
      },
      [this] { return state_; });
}

void DatasetSystem::Shutdown() noexcept {
  static_cast<void>(Stop());
  run_.StopAndJoin();
}

std::optional<backend::data::CompiledImageGeometry> DatasetSystem::ReadImageGeometry(
    const std::filesystem::path& path) const {
  if (const auto read = backend::data::read_compiled_image_geometry(path))
    return read->geometry;
  return std::nullopt;
}

contracts::ArtifactInspection DatasetSystem::Inspect(
    std::array<std::filesystem::path, contracts::kArtifactSplitCapacity> paths, std::string preset,
    const std::uint32_t resolution, const std::stop_token stop) {
  for (std::size_t index = 0; index < paths.size(); ++index) {
    if (paths[index].empty())
      continue;
    paths[index] = paths[index].lexically_normal();
    for (std::size_t previous = 0; previous < index; ++previous) {
      if (paths[index] == paths[previous]) {
        paths[index].clear();
        break;
      }
    }
  }

  /// Reserves exclusive inspection activity until the synchronous operation leaves scope.
  struct Inspection final {
    /// Borrows the dataset controller whose activity is guarded.
    DatasetSystem& owner;

    /// Rejects competing operations before marking inspection active.
    explicit Inspection(DatasetSystem& system) : owner(system) {
      std::scoped_lock lock(owner.mutex_);
      if (owner.activity_ != DatasetActivity::None)
        throw contracts::BusyError("dataset operation is active");
      owner.activity_ = DatasetActivity::Inspect;
    }

    /// Restores idle activity on return, cancellation or exception.
    ~Inspection() {
      std::scoped_lock lock(owner.mutex_);
      owner.activity_ = DatasetActivity::None;
    }
  } inspection{*this};

  if (stop.stop_requested())
    return {};
  contracts::ArtifactInspection result;
  try {
    result = runtime().Inspect(paths, preset, resolution, stop);
  } catch (const contracts::ApplicationError&) {
    runtime_.reset();
    throw;
  } catch (const std::exception& error) {
    runtime_.reset();
    throw contracts::FailedError(contracts::bounded_artifact_detail(error.what()));
  } catch (...) {
    runtime_.reset();
    throw contracts::FailedError("dataset inspection failed");
  }
  if (stop.stop_requested())
    return {};
  if (!result.available()) {
    runtime_.reset();
    if (!result.valid()) {
      throw contracts::FailedError("dataset runtime returned an invalid inspection");
    }
    throw contracts::UnavailableError(result.detail.empty() ? "dataset artifact is unavailable"
                                                            : result.detail);
  }
  {
    std::scoped_lock lock(mutex_);
    state_.inspection = result;
  }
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
    const auto next = common::types::next_generation(state_.revision, 2U);
    if (!state_.active || state_.progress == value || !next)
      return;
    state_.revision = *next;
    state_.progress = value;
    snapshot = state_;
  }
  direct::PublishLazyNoexcept(events_,
                              [&] { return event_type{DatasetProgress{std::move(snapshot)}}; });
}
}  // namespace mmltk::controller

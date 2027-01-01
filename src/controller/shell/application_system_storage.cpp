#include "frameworks/gpu/cuda/device_inventory.h"
#include "backend/imaging/upscale/upscale_execution.h"
#include "controller/presentation/visual/visual_training_document.h"
#include "application_system_storage.h"
#include <algorithm>
#include <cstdint>
#include <format>
#include <meta>
#include <stdexcept>
#include <tuple>
#include "frameworks/reflection/reflection_metadata.h"
#include <utility>
#include <variant>
#include "common/system/execution_policy.h"
#include "controller/browser/application_materializer.h"
#include "controller/browser/application_event_publisher.h"
#include "controller/browser/schema/application_schema.h"
#include "controller/application_systems.h"
#include "controller/presentation/visual/visual_document.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "controller/contracts/visual_source.h"
#include "controller/presentation/runtime/visual_runtime.h"
#include "controller/subsystems/validate/validation_system.h"
#include "controller/subsystems/validate/validation_runtime.h"
#include "controller/subsystems/export/export_system.h"
#include "controller/subsystems/system/prediction/predict_system.h"
#include "frameworks/gpu/runtime/system_image_runtime.h"

namespace mmltk::controller::shell {
SystemEventSink<ExploreSystem::event_type> make_explore_upscale_event_sink(
    browser::ApplicationEventPublisher<&ApplicationSystems::explore> publisher,
    UpscaleSystem& upscale) {
  return [&upscale, publisher = std::move(publisher)](ExploreSystem::event_type event) noexcept {
    if (const auto* changed = std::get_if<ExploreChanged>(&event);
        changed != nullptr && changed->snapshot.ready && !changed->snapshot.busy &&
        (changed->snapshot.mode != ExploreMode::Gallery ||
         std::ranges::all_of(changed->snapshot.gallery.slots,
                             [](const bool ready) { return ready; })))
      upscale.Warm({changed->snapshot.dataset.image_width, changed->snapshot.dataset.image_height});
    publisher(std::move(event));
  };
}

std::unique_ptr<ExploreSystem> make_shell_explore_system(
    SettingsSystem& settings, const ApplicationSystemConfiguration& configuration,
    const mmltk::frameworks::gpu::DeviceExecution& execution,
    SystemEventSink<ExploreSystem::event_type> events, const VisualDiagnosticSink diagnostics) {
  const auto nproc =
      normalize_explore_parallelism(configuration.explore_nproc, execution.placement);
  return std::make_unique<ExploreSystem>(
      settings, configuration.base_visual, nproc,
      [&settings, visual = configuration.base_visual, native = configuration.explore,
       nproc](auto revisions) mutable {
        const auto selected = settings.explore_settings_candidate();
        visual.device = selected.device_id;
        visual.numa_node = selected.loading.numa_node;
        native.loading = selected.loading;
        return make_native_explore_runtime_factory(visual, nproc, native)(std::move(revisions));
      },
      std::move(events), diagnostics);
}

ApplicationSystemStorage::ApplicationSystemStorage(ApplicationSystemConfiguration configuration,
                                                   EventSink events,
                                                   const VisualDiagnosticSink diagnostics,
                                                   ContinuitySink continuity,
                                                   browser::VisualControlDelivery* delivery)
    : events_(std::move(events)), continuity_(std::move(continuity)) {
  const auto install = [this, delivery]<auto Member>(auto& owner, auto construct) {
    /// Project events from the specific application member being installed.
    using Publisher = browser::ApplicationEventPublisher<Member>;
    /// Determine whether this member also needs visual source notification and queued delivery.
    using Cell = typename Publisher::system_cell;
    constexpr bool visual =
        Cell::produces_visual_source || Cell::member == ^^ApplicationSystems::presentation;
    typename Publisher::SourceSink source;
    if constexpr (Cell::produces_visual_source) {
      source = [this](const PresentationSourceIdentity identity) {
        if (auto* presentation = presentation_notifications_.load(std::memory_order_acquire))
          presentation->SourceChanged(identity);
      };
    }
    owner =
        construct(Publisher{events_, continuity_, std::move(source), visual ? delivery : nullptr});
    systems_.*Member = owner.get();
  };
  const auto borrow_exact = [this](const VisualFrame& frame) {
    return BorrowDocument(frame);
  };
  configuration.live.graphics_session = [this]() -> frameworks::gpu::CaptureGraphics {
    const auto* owner = presentation_notifications_.load(std::memory_order_acquire);
    if (!owner)
      return {};
    const auto snapshot = owner->snapshot();
    const auto& graphics = snapshot.graphics;
    if (!graphics.valid())
      return {};
    return {std::format("{:016x}{:016x}/{}", graphics.session_high, graphics.session_low,
                        graphics.generation),
            snapshot.withdrawn};
  };
  install.operator()<&ApplicationSystems::settings>(settings_, [&](auto publisher) {
    return std::make_unique<SettingsSystem>(
        [this, publisher = std::move(publisher)](SettingsSystem::event_type event) noexcept {
          const bool persisted = std::holds_alternative<SettingsChanged>(event);
          publisher(std::move(event));
          if (!persisted)
            return;
          if (live_)
            live_->SettingsChanged();
          if (explore_)
            explore_->ExecutionSettingsChanged();
          if (validation_)
            validation_->DisplaySettingsChanged();
        },
        mmltk::frameworks::gpu::discover_cuda_devices(), configuration.source_memory,
        configuration.live.graphics_session);
  });
  const auto initial_settings =
      settings_->Load(configuration.settings_location, configuration.source_transfer);
  if (!initial_settings.applied())
    throw std::runtime_error(initial_settings.detail.empty()
                                 ? "initial settings load was not applied"
                                 : initial_settings.detail);
  install.operator()<&ApplicationSystems::file_dialog>(file_dialog_, [&](auto publisher) {
    return std::make_unique<FileDialogSystem>(
        *settings_, std::move(configuration.file_dialog_launch_directory), std::move(publisher));
  });
  install.operator()<&ApplicationSystems::dataset>(dataset_, [&](auto publisher) {
    return std::make_unique<DatasetSystem>(
        *settings_,
        [diagnostics = configuration.runtime_diagnostics] {
          return std::make_unique<ArtifactDatasetRuntime>(services::ArtifactStore{}, diagnostics);
        },
        std::move(publisher));
  });
  install.operator()<&ApplicationSystems::model>(model_, [&](auto publisher) {
    return std::make_unique<ModelSystem>(
        *settings_, [] { return std::make_unique<ArtifactModelRuntime>(); }, std::move(publisher));
  });
  const DirectComputeConfiguration compute{
    .execution = resolve_visual_device_execution(configuration.base_visual),
  };
  // Tensor checks start an OpenMP team on the archive reader's CPU mask.
  auto inspection_policy = mmltk::common::system::ExecutionPolicyRequest::compute_group(
      compute.execution->placement, "train-inspect");
  inspection_policy.storage_worker = true;
  install.operator()<&ApplicationSystems::training>(training_, [&](auto publisher) {
    return std::make_unique<TrainingSystem>(
        *settings_, *dataset_, *model_, inspection_policy,
        [provider = configuration.provider,
         executable = std::move(configuration.training_executable),
         diagnostics = configuration.runtime_diagnostics,
         source_memory = configuration.source_memory] {
          return std::make_unique<NativeTrainingRuntime>(NativeTrainingConfiguration{
            .provider = provider,
            .training_executable = executable,
            .diagnostics = diagnostics,
            .source_memory = source_memory,
          });
        },
        std::move(publisher), configuration.runtime_diagnostics);
  });
  install.operator()<&ApplicationSystems::validation>(validation_, [&](auto publisher) {
    return std::make_unique<ValidationSystem>(
        *settings_, *dataset_, *model_,
        [diagnostics = configuration.runtime_diagnostics](DirectComputeConfiguration selected) {
          return std::make_unique<CudaValidationRuntime>(selected, diagnostics);
        },
        std::move(publisher), resolve_compute_configuration, configuration.base_visual);
  });
  install.operator()<&ApplicationSystems::export_system>(export_, [&](auto publisher) {
    return std::make_unique<ExportSystem>(
        *settings_, *model_,
        [diagnostics = configuration.runtime_diagnostics](DirectComputeConfiguration selected) {
          return std::make_unique<CudaExportRuntime>(selected, diagnostics);
        },
        std::move(publisher), resolve_compute_configuration);
  });
  install.operator()<&ApplicationSystems::predict>(predict_, [&](auto publisher) {
    return std::make_unique<PredictSystem>(
        *settings_, *dataset_, *model_, configuration.base_visual,
        [diagnostics = configuration.runtime_diagnostics](DirectComputeConfiguration selected) {
          return std::make_unique<CudaPredictRuntime>(selected, diagnostics);
        },
        std::move(publisher));
  });
  mmltk::backend::imaging::upscale::ImageUpscalerExecutionCheckpoint upscale_checkpoint;
  if (diagnostics.valid()) {
    upscale_checkpoint = [diagnostics,
                          device = configuration.output_visual.device](const auto stage) {
      diagnostics.Emit([&] {
        return VisualDiagnosticFact{
          .system = contracts::DiagnosticOwner::Upscale,
          .operation = VisualDiagnosticOperation::UpscaleExecutionCheckpoint,
          .device = device,
          .value = static_cast<std::uint64_t>(stage),
          .failure_detail = mmltk::frameworks::reflection::enum_name(stage),
        };
      });
    };
  }
  install.operator()<&ApplicationSystems::upscale>(upscale_, [&](auto publisher) {
    return std::make_unique<UpscaleSystem>(
        configuration.output_visual,
        make_native_upscale_runtime_factory(configuration.output_visual,
                                            std::move(upscale_checkpoint)),
        borrow_exact, std::move(publisher), diagnostics);
  });
  install.operator()<&ApplicationSystems::explore>(explore_, [&](auto publisher) {
    return make_shell_explore_system(
        *settings_, configuration, *compute.execution,
        make_explore_upscale_event_sink(std::move(publisher), *upscale_), diagnostics);
  });
  install.operator()<&ApplicationSystems::live>(live_, [&](auto publisher) {
    return std::make_unique<LiveSystem>(
        configuration.base_visual, make_native_live_runtime, std::move(publisher), diagnostics,
        settings_.get(), model_.get(), std::move(configuration.live), dataset_.get());
  });
  install.operator()<&ApplicationSystems::annotation>(annotation_, [&](auto publisher) {
    return std::make_unique<AnnotationSystem>(
        configuration.output_visual,
        make_native_annotation_runtime_factory(configuration.output_visual), borrow_exact,
        [live = live_.get()](const VisualFrame& frame) {
          return live->BorrowHeldTrainingDocument(frame);
        },
        std::move(publisher), diagnostics);
  });
  static_assert(browser::ApplicationSchema<ApplicationSystems>::VisualSourceCount() ==
                    std::tuple_size_v<decltype(source_readers_)>,
                "every nonempty visual source requires a producer");
  source_readers_ = browser::materialize_visual_source_readers(systems_);
  install.operator()<&ApplicationSystems::presentation>(presentation_, [&](auto publisher) {
    return std::make_unique<PresentationSystem>(
        configuration.output_visual,
        make_native_presentation_writer_factory(configuration.output_visual,
                                                std::move(configuration.presentation), diagnostics),
        source_readers_, std::move(publisher), diagnostics);
  });
  presentation_notifications_.store(presentation_.get(), std::memory_order_release);
}

ApplicationSystemStorage::~ApplicationSystemStorage() {
  settings_->StopSetup();
  settings_->JoinSetup();
  presentation_notifications_.store(nullptr, std::memory_order_release);
}

VisualDocumentRead ApplicationSystemStorage::BorrowDocument(const VisualFrame& frame) const {
  /// Find the source whose declared kind and identity match the exact requested frame.
  using Schema = browser::ApplicationSchema<ApplicationSystems>;
  if (!frame.valid())
    return {};
  VisualDocumentRead result;
  Schema::VisitVisualSource(frame.source.kind, [&]<class Cell, class Projection>() {
    if (frame.source != Projection::identity)
      return;
    const auto* system = systems_.*Cell::pointer;
    if (system)
      result = system->BorrowDocument(frame);
  });
  return result;
}

ApplicationSystems& ApplicationSystemStorage::application_systems() noexcept {
  return systems_;
}

PresentationSystem& ApplicationSystemStorage::presentation() noexcept {
  return *presentation_;
}

LiveSystem& ApplicationSystemStorage::live() noexcept {
  return *live_;
}
}  // namespace mmltk::controller::shell

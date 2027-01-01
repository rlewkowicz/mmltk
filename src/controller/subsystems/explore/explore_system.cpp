#include "backend/data/loading/compiled_transfer.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>
#include "controller/presentation/runtime/workspace_input.h"
#include "explore_system.h"
#include "explore_algorithm.h"
#include "controller/presentation/runtime/visual_runtime_owner.h"
#include "frameworks/gpu/runtime/system_image_runtime.h"
#include "frameworks/gpu/image/image_failure.h"
#include "controller/presentation/visual/visual_document.h"
#include <algorithm>
#include <array>
#include <bit>
#include <condition_variable>
#include <cstdio>
#include "controller/runtime/local_run.h"
#include "controller/services/training/run_output.h"
#include <exception>
#include <functional>
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include "common/types/generation.h"
#include "controller/services/settings/settings_system.h"
#include "common/system/cpu_affinity.h"
#include "common/system/execution_policy.h"
#include "backend/models/rfdetr/contract/augmentation_config.h"
#include "frameworks/gpu/memory/gdr_mapped_buffer.h"

namespace mmltk::controller {
/// Names compiled image selection and export facilities used by Explore.
namespace explore = backend::imaging::explore;

namespace {
static_assert(std::is_nothrow_move_assignable_v<ExploreSnapshot>);
static_assert(std::is_nothrow_move_constructible_v<ExploreOrderCandidate>);

/// Requires an Explore model in the supplied image runtime.
[[nodiscard]] ExploreAlgorithm& explore_algorithm(
    mmltk::frameworks::gpu::SystemImageRuntime& runtime) {
  auto* const algorithm = dynamic_cast<ExploreAlgorithm*>(runtime.model());
  if (algorithm == nullptr)
    throw std::runtime_error("Explore compiled renderer is unavailable");
  return *algorithm;
}

/// Wraps runtime construction to bind shared demand before image admission.
[[nodiscard]] VisualRuntimeFactory bind_explore_demand(VisualRuntimeFactory factory,
                                                       ExploreDemandCheck demand) {
  if (!factory)
    return {};
  return [factory = std::move(factory), demand = std::move(demand)](auto revisions) {
    auto runtime = factory(std::move(revisions));
    if (runtime) {
      explore_algorithm(*runtime).SetCurrentDemand(demand);
    }
    return runtime;
  };
}

/// Freezes current display preferences, selection, dataset identity and render direction.
[[nodiscard]] ExploreRenderPlan make_render_plan(
    const ExploreSnapshot& requested,
    const mmltk::backend::models::rfdetr::GpuAugmentationConfig& augmentation_config,
    const std::uint64_t dataset_identity, const std::uint64_t generation,
    ExploreScrollDirection direction) {
  return {.viewport = requested.viewport,
          .scroll_direction = direction,
          .overlay = requested.overlay,
          .mode = requested.mode,
          .selected_image = requested.selected_image,
          .augmentation_config = augmentation_config,
          .augmentation = requested.augmentation,
          .detail = requested.detail,
          .dataset_identity = dataset_identity,
          .generation = generation};
}

/// Requires a nonempty, bounded and strictly increasing subset of in-range indices or an empty list
/// for All and None.
[[nodiscard]] bool selection_valid(const ExploreClassSelection& selection,
                                   const std::uint32_t class_count) {
  if (selection.mode == ExploreClassSelectionMode::All ||
      selection.mode == ExploreClassSelectionMode::None)
    return selection.classes.empty();
  return selection.mode == ExploreClassSelectionMode::Subset && !selection.classes.empty() &&
         selection.classes.size() <= kExploreClassCapacity &&
         std::ranges::all_of(selection.classes,
                             [class_count](const auto value) { return value < class_count; }) &&
         std::ranges::adjacent_find(selection.classes, std::greater_equal{}) ==
             selection.classes.end();
}

/// Checks inclusive filter bounds, ordering mode and class selection structure.
[[nodiscard]] bool filter_valid(const ExploreFilter& filter, const std::uint32_t class_count) {
  if (filter.minimum_instances > filter.maximum_instances ||
      filter.minimum_compiled_index > filter.maximum_compiled_index ||
      (filter.order != ExploreOrder::Sequential && filter.order != ExploreOrder::Shuffled))
    return false;
  return selection_valid(filter.class_selection, class_count);
}

/// Validates overlay class references against the current catalog size.
[[nodiscard]] bool overlay_valid(const ExploreOverlay& overlay, const std::uint32_t class_count) {
  return selection_valid(overlay.class_selection, class_count);
}

/// Requires valid compiled slots or the unbounded upper index sentinel.
[[nodiscard]] bool range_valid(const ExploreFilter& filter, const std::uint32_t slot_count) {
  return slot_count != 0U && filter.minimum_compiled_index < slot_count &&
         (filter.maximum_compiled_index == std::numeric_limits<std::uint64_t>::max() ||
          filter.maximum_compiled_index < slot_count);
}

/// Rejects incompatible filter, class or slot ranges with the supplied diagnostic.
void require_policy_valid(const ExploreFilterUpdate& policy, const std::uint32_t class_count,
                          const std::uint32_t slot_count, const std::string_view detail) {
  if (!filter_valid(policy.filter, class_count) || !overlay_valid(policy.overlay, class_count) ||
      !range_valid(policy.filter, slot_count))
    throw contracts::InvalidIntentError(std::string{detail});
}

/// Clips stored preferences to available slots and drops unavailable class references.
[[nodiscard]] ExploreFilterUpdate normalize_policy(ExploreFilterUpdate policy,
                                                   const std::uint32_t class_count,
                                                   const std::uint32_t slot_count) {
  const auto normalize_selection = [class_count](ExploreClassSelection& selection) {
    if (selection.mode != ExploreClassSelectionMode::Subset) {
      selection.classes.clear();
      return;
    }
    std::erase_if(selection.classes,
                  [class_count](const auto value) { return value >= class_count; });
    if (selection.classes.empty())
      selection.mode = ExploreClassSelectionMode::None;
  };
  normalize_selection(policy.filter.class_selection);
  normalize_selection(policy.overlay.class_selection);
  const auto last = static_cast<std::uint64_t>(slot_count - 1U);
  policy.filter.minimum_compiled_index = std::min(policy.filter.minimum_compiled_index, last);
  if (policy.filter.maximum_compiled_index != std::numeric_limits<std::uint64_t>::max())
    policy.filter.maximum_compiled_index = std::min(policy.filter.maximum_compiled_index, last);
  if (policy.filter.maximum_compiled_index < policy.filter.minimum_compiled_index)
    policy.filter.minimum_compiled_index = policy.filter.maximum_compiled_index;
  return policy;
}

/// Protects gallery wakeups against teardown while callbacks are still executing.
class GalleryWakeGate final {
public:
  /// Retains the wake operation until all admitted invocations have returned.
  explicit GalleryWakeGate(std::function<void()> wake) : wake_(std::move(wake)) {}

  /// Invokes the worker wakeup only while connected and contains callback failures.
  void Invoke() noexcept {
    auto users = users_.load(std::memory_order_acquire);
    do {
      if ((users & kDisconnected) != 0U)
        return;
    } while (!users_.compare_exchange_weak(users, users + 1U, std::memory_order_acq_rel,
                                           std::memory_order_acquire));
    try {
      wake_();
    } catch (...) {
    }
    users_.fetch_sub(1U, std::memory_order_acq_rel);
    users_.notify_all();
  }

  /// Closes further admission and waits for all current wakeups to finish.
  void Disconnect() noexcept {
    auto users = users_.fetch_or(kDisconnected, std::memory_order_acq_rel) | kDisconnected;
    while (users != kDisconnected) {
      users_.wait(users, std::memory_order_acquire);
      users = users_.load(std::memory_order_acquire);
    }
  }

private:
  /// Reserves the highest counter bit to disable further callback admission.
  static constexpr std::uint64_t kDisconnected = std::uint64_t{1U} << 63U;
  /// Combines the active invocations and disconnect bit in one atomic counter.
  std::atomic<std::uint64_t> users_{0U};
  /// Provides the immutable worker notification invoked by gallery completions.
  const std::function<void()> wake_;
};
}  // namespace

std::size_t normalize_explore_parallelism(const std::size_t requested) {
  const auto allowed = mmltk::common::system::allowed_cpu_set().size();
  const auto available = std::clamp(allowed, std::size_t{1U}, kExploreMaximumParallelism);
  return requested == 0U ? available : std::clamp(requested, std::size_t{1U}, available);
}

std::size_t normalize_explore_parallelism(
    const std::size_t requested, const mmltk::common::system::ExecutionPlacement& placement) {
  if (placement.cpus.empty())
    throw contracts::InvalidIntentError("Explore has no local CPU eligibility");
  return std::clamp(requested == 0U ? placement.cpus.size() : requested, std::size_t{1U},
                    kExploreMaximumParallelism);
}

/// Coordinates render admission, retained products and independently leased exports.
class ExploreSystem::Impl final {
  friend class ExploreSystem;
  /// Validates Explore interactions against the workspace peer.
  WorkspaceInput input_;

  /// Keeps a completed image and its metadata for reselection without redrawing.
  struct RetainedProduct final {
    /// Retains physical receiver ownership while this product remains cached.
    mmltk::frameworks::gpu::SystemImageRuntime::CompletedOutput output;
    /// Identifies the retained image and underlying clean revision.
    VisualFrame frame{};
    /// Preserves the atlas mapping and tile availability associated with this product.
    ExploreGalleryReadiness gallery{};
    /// Shares immutable image observations across unlocked visitor calls.
    std::shared_ptr<const ExploreImageMetadata> metadata{};
    /// Matches metadata refreshes independently of the physical image revision.
    std::uint64_t observation_revision = 0U;

    /// Updates shared metadata and the associated observation revision together.
    void InstallMetadata(std::shared_ptr<const ExploreImageMetadata> value,
                         std::uint64_t revision) noexcept {
      metadata = std::move(value);
      observation_revision = revision;
    }
  };

  /// Selects retained gallery or detail storage by presentation mode.
  [[nodiscard]] auto& Retained(this auto& self, ExploreMode mode) noexcept {
    return mode == ExploreMode::Gallery ? self.retained_gallery_ : self.retained_detail_;
  }

  /// Controls how a display request combines with existing pending demand.
  struct DesiredOptions final {
    /// Accumulates signed movement through the current filtered order.
    std::int64_t navigation = 0;
    /// Requests persistence of preferences associated with the proposed output.
    bool persist = false;
    /// Samples current settings and refreshes the requested augmentation configuration.
    bool check_settings = false;
    /// Tracks viewport changes for direction and capacity reporting.
    bool viewport_update = false;
    /// Discards queued relative navigation when explicitly selecting an image.
    bool reset_navigation = false;
  };

  /// Detects changes to the configured GPU or native loading options.
  [[nodiscard]] bool RequiresReconstruction(
      const ExploreSettingsCandidate& selected) const noexcept {
    return runtime_settings_ && (runtime_settings_->device_id != selected.device_id ||
                                 runtime_settings_->loading != selected.loading);
  }

  /// Rejects settings candidates whose installed version has advanced.
  void RequireCurrentSettings(const ExploreSettingsCandidate& candidate) const {
    if (settings_system_.explore_settings_candidate().version != candidate.version)
      throw contracts::BusyError("Explore settings candidate is stale");
  }

  /// Switches the requested mode to gallery and removes any selected image.
  static void ChooseGallery(auto& target) noexcept {
    target.mode = ExploreMode::Gallery;
    target.selected_image.reset();
  }

  /// Retains export leases and promotes the corresponding prepared order.
  void InstallCandidate(ExploreAlgorithm& algorithm, ExploreOrderCandidate&& candidate) noexcept {
    committed_selection_ = std::move(candidate.selection);
    algorithm.Commit(std::move(candidate));
  }

public:
  /// Validates processing limits and installs demand-aware rendering and gallery wakeups.
  Impl(SettingsSystem& settings_system, const VisualDeviceSettings settings,
       const std::size_t nproc, VisualRuntimeFactory factory, SystemEventSink<event_type> events,
       const VisualDiagnosticSink diagnostics)
      : settings_system_(settings_system),
        settings_(settings),
        events_(std::move(events)),
        diagnostics_(diagnostics),
        state_{control::ExploreSnapshot{
          .nproc = nproc,
          .maximum_atlas_extent = {settings.maximum_width, settings.maximum_height}}},
        gallery_wake_(std::make_shared<GalleryWakeGate>([this] { SubmitGalleryContinuation(); })),
        worker_(
            bind_explore_demand(std::move(factory), ExploreDemandCheck{latest_generation_}),
            [this](const std::exception_ptr failure) { Failed(failure); },
            diagnostics_.valid()
                ? detail::VisualRuntimeOwner::
                      ActivityObservation{[diagnostics](
                                              const detail::VisualRuntimeOwner::ActivityStage stage,
                                              const std::uint64_t value) noexcept {
                        diagnostics.Emit([&] {
                          return VisualDiagnosticFact{
                            .system = contracts::DiagnosticOwner::Explore,
                            .operation = VisualDiagnosticOperation::ExploreContinuationStarted,
                            .value = value,
                            .detail = 30U + static_cast<std::uint64_t>(stage)};
                        });
                      }}
                : detail::VisualRuntimeOwner::ActivityObservation{}) {
    if (!settings_.valid() || nproc == 0U || nproc > kExploreMaximumParallelism)
      throw contracts::InvalidIntentError("Explore device settings or nproc are invalid");
    RegisterGalleryContinuation();
  }

  /// Drains gallery callbacks before stopping workers and releasing products.
  ~Impl() {
    gallery_wake_->Disconnect();
    Shutdown();
  }

  /// Defers reentrant notifications and reopens idle sources when execution placement changes.
  void ExecutionSettingsChanged() noexcept {
    try {
      // Settings persistence can synchronously notify this system while
      // an admission transaction is active. Its completion rechecks facts.
      std::unique_lock admission(desired_admission_mutex_, std::try_to_lock);
      if (!admission.owns_lock())
        return;
      const auto selected = settings_system_.explore_settings_candidate();
      ExploreOpen request;
      bool reconstruct = false;
      bool augmentation_changed = false;
      {
        std::scoped_lock lock(mutex_);
        if (committed_source_.empty() || !state_.ready || state_.busy || worker_.busy() ||
            worker_.stopped() || !runtime_settings_)
          return;
        reconstruct = RequiresReconstruction(selected);
        augmentation_changed =
            state_.augmentation.enabled && augmentation_config_ != selected.augmentation;
        request = {.viewport = state_.viewport,
                   .compiled_source = committed_source_,
                   .selection = committed_split_};
      }
      admission.unlock();
      if (reconstruct)
        (void)Open(std::move(request));
      else if (augmentation_changed)
        (void)QueueDesired([](ExploreSnapshot&) {}, {.check_settings = true});
    } catch (const contracts::BusyError&) {
      // The next completion notification rechecks the saved execution facts.
    } catch (...) {
      Failed(std::current_exception());
    }
  }

  /// Stages dataset replacement and preserves the incumbent until successful product admission.
  [[nodiscard]] ExploreSnapshot Open(ExploreOpen request) {
    GuardIdle();
    ValidateViewport(request.viewport);
    if (request.compiled_source.empty())
      throw contracts::InvalidIntentError("Explore compiled source is unavailable");
    settings_system_.require_loaded();
    ExploreSnapshot admitted;
    {
      std::scoped_lock transaction(desired_admission_mutex_);
      std::scoped_lock admission_lock(mutex_);
      RequireIdle();
      auto prior = state_;
      state_.viewport_result.reset();
      Admit();
      const auto generation = ReserveGeneration();
      const auto nproc = state_.nproc;
      const auto selected = settings_system_.explore_settings_candidate();
      const bool reconstruct = RequiresReconstruction(selected);
      admitted = QueueAdmitted(
          [this, request = std::move(request), generation, nproc](
              mmltk::frameworks::gpu::SystemImageRuntime& runtime,
              const std::stop_token stop) mutable -> detail::VisualRuntimeOwner::Notification {
            ActivateGeneration(generation);
            auto& algorithm = explore_algorithm(runtime);
            auto settings_candidate = settings_system_.explore_settings_candidate();
            const auto* placement = runtime.execution();
            if (!algorithm.UsesLoadingOptions(settings_candidate.loading) ||
                (placement &&
                 (placement->device != settings_candidate.device_id ||
                  (settings_candidate.loading.numa_node >= 0 &&
                   placement->placement.numa_node != settings_candidate.loading.numa_node))))
              throw contracts::BusyError(
                  "Explore execution settings changed during initialization; reopen Explore");
            if (!mmltk::backend::models::rfdetr::gpu_augmentation_config_valid(
                    settings_candidate.augmentation))
              throw contracts::InvalidIntentError("persisted Explore augmentation is invalid");
            bool had_committed_product;
            {
              std::scoped_lock state_lock(mutex_);
              had_committed_product = state_.ready && state_.frame.valid();
            }
            const auto cancel_open = [&]() {
              return RollbackOpenCancellation(algorithm, had_committed_product);
            };
            try {
              if (had_committed_product)
                algorithm.PrepareOutputPublication(ExploreOutputChange::Initialize);
              auto dataset = algorithm.Open(request.compiled_source, stop);
              if (dataset.image_count == 0U)
                return cancel_open();
              dataset.class_catalog_identity = explore_class_catalog_identity(dataset.class_names);
              const auto class_count = static_cast<std::uint32_t>(dataset.class_names.size());
              auto preferences = normalize_policy(settings_candidate.preferences.policy,
                                                  class_count, dataset.slot_count);
              const bool catalog_changed = settings_candidate.preferences.class_catalog_identity !=
                                           dataset.class_catalog_identity;
              if (catalog_changed) {
                preferences.filter.class_selection = {};
                preferences.overlay.class_selection = {};
              }
              require_policy_valid(preferences, class_count, dataset.slot_count,
                                   "persisted Explore filter is invalid");
              std::uint64_t seed;
              {
                std::scoped_lock policy_lock(mutex_);
                seed = ResolveSeed(preferences.filter, false);
              }
              auto candidate = algorithm.PrepareFilter(preferences.filter, seed, nproc, stop);
              if (stop.stop_requested())
                return cancel_open();
              ExploreRenderPlan plan{
                .viewport = request.viewport,
                .overlay = preferences.overlay,
                .augmentation_config = settings_candidate.augmentation,
                .augmentation = {.enabled = settings_candidate.augmentation_preview_enabled,
                                 .seed = 0U},
                .detail = {.show_original_dimensions = settings_candidate.show_original_dimensions},
                .dataset_identity = dataset.identity,
                .generation = generation,
              };
              auto rendered =
                  RenderGallery(runtime, algorithm, plan, candidate, generation, stop, true);
              if (!rendered || stop.stop_requested())
                return cancel_open();
              ExploreSnapshot settled;
              {
                std::scoped_lock finalization_lock(mutex_);
                settled = state_;
              }
              settled.dataset = std::move(dataset);
              settled.order = candidate.order;
              settled.viewport = plan.viewport;
              settled.filter = preferences.filter;
              settled.overlay = preferences.overlay;
              settled.augmentation = plan.augmentation;
              settled.detail = plan.detail;
              ChooseGallery(settled);
              CompleteProduct(settled, *rendered);
              std::optional<common::system::ExecutionPolicyRequest> export_placement;
              if (placement)
                export_placement.emplace(common::system::ExecutionPolicyRequest{
                  placement->placement.cpus, "explore-export", 0, placement->placement.numa_node});
              ExploreSettingsCandidate runtime_settings;
              const auto catalog_identity = settled.dataset.class_catalog_identity;
              auto notification = CommitPreparedProduct(
                  runtime, algorithm, std::move(*rendered), std::move(settled),
                  [&] {
                    if (catalog_changed) {
                      settings_candidate = settings_system_.Update(
                          settings_candidate,
                          {.preferences = preferences, .class_catalog_identity = catalog_identity});
                    } else
                      RequireCurrentSettings(settings_candidate);
                    runtime_settings = settings_candidate;
                  },
                  [&] noexcept {
                    committed_split_ = request.selection;
                    export_placement_ = std::move(export_placement);
                    InstallCandidate(algorithm, std::move(candidate));
                    committed_source_ = std::move(request.compiled_source);
                    scroll_direction_ = ExploreScrollDirection::Forward;
                    runtime_settings_ = std::move(runtime_settings);
                    settings_.device = settings_candidate.device_id;
                    settings_.numa_node = settings_candidate.loading.numa_node;
                    installed_settings_ = std::move(settings_candidate);
                    augmentation_config_ = plan.augmentation_config;
                  });
              if (!notification)
                return cancel_open();
              return notification;
            } catch (...) {
              if (mmltk::frameworks::gpu::is_image_execution_failure(std::current_exception()))
                throw;
              if (!had_committed_product) {
                RollbackOutput(algorithm);
                algorithm.DiscardCandidate();
                throw;
              }
              return RestoreCommittedProduct(
                  algorithm,
                  visual_failure_detail(std::current_exception(),
                                        "Explore dataset candidate failed"),
                  false, true);
            }
          },
          std::move(prior), reconstruct);
      CancelExportLocked();
      admitted = state_;
    }
    return admitted;
  }

  /// Checks square geometry, reports capacity refusals and coalesces equivalent row windows.
  void UpdateViewport(const ExploreViewportUpdate request) {
    if (!request.valid())
      throw contracts::InvalidIntentError("Explore viewport requires exact square cells");
    const auto outcome =
        request.viewport.Capacity({settings_.maximum_width, settings_.maximum_height});
    if (outcome != ExploreViewportOutcome::Ready) {
      ExploreSnapshot changed;
      {
        std::scoped_lock admission(desired_admission_mutex_);
        std::scoped_lock lock(mutex_);
        RequireReady();
        state_.viewport_result = ExploreViewportResult{request, outcome};
        AdvanceRevision();
        changed = state_;
      }
      Publish(ExploreChanged{std::move(changed)});
      return;
    }
    {
      std::scoped_lock admission(desired_admission_mutex_);
      std::scoped_lock lock(mutex_);
      RequireReady();
      auto& desired = desired_ ? desired_->snapshot : state_;
      if (ClampViewport(request.viewport, desired.order.matching_count) == desired.viewport &&
          (desired_ || desired.mode != ExploreMode::Gallery || active_gallery_generation_ != 0U)) {
        desired.viewport_result = ExploreViewportResult{request, ExploreViewportOutcome::Ready};
        if (desired.viewport == state_.viewport)
          state_.viewport_result = desired.viewport_result;
        return;
      }
    }
    static_cast<void>(QueueDesired(
        [&](ExploreSnapshot& desired) {
          desired.viewport = ClampViewport(request.viewport, desired.order.matching_count);
          desired.viewport_result = ExploreViewportResult{request, ExploreViewportOutcome::Ready};
        },
        {.viewport_update = true}));
  }

  /// Samples the shared demand generation under the admission state lock.
  [[nodiscard]] std::uint64_t LastInteractionGeneration() const {
    std::scoped_lock lock(mutex_);
    return latest_generation_->generation.load(std::memory_order_acquire);
  }

  /// Validates the dataset policy and skips order rebuilding for overlay-only changes.
  [[nodiscard]] ExploreSnapshot UpdateFilter(ExploreFilterUpdate request) {
    if (request.filter == snapshot().filter)
      return UpdateOverlay(request.overlay);
    GuardIdle();
    std::uint64_t seed;
    {
      std::scoped_lock lock(mutex_);
      RequireReady();
      require_policy_valid(request, static_cast<std::uint32_t>(state_.dataset.class_names.size()),
                           state_.dataset.slot_count, "Explore filter is invalid");
      seed = ResolveSeed(request.filter, false);
    }
    settings_system_.require_loaded();
    return SubmitCandidateMutation(std::move(request.filter), seed, std::move(request.overlay),
                                   "Explore filter candidate failed");
  }

  /// Selects a fresh shuffle seed while preserving current filter criteria.
  [[nodiscard]] ExploreSnapshot Reroll() {
    GuardIdle();
    ExploreFilter filter;
    std::uint64_t shuffle_seed;
    {
      std::scoped_lock lock(mutex_);
      RequireReady();
      if (state_.filter.order != ExploreOrder::Shuffled)
        throw contracts::UnavailableError("Explore reroll requires shuffled order");
      filter = state_.filter;
      shuffle_seed = ResolveSeed(filter, true);
    }
    return SubmitCandidateMutation(std::move(filter), shuffle_seed, std::nullopt,
                                   "Explore order candidate failed");
  }

  /// Updates persisted preview enablement and requests rendering when a source is available.
  [[nodiscard]] ExploreSnapshot UpdateAugmentation(const ExploreAugmentationUpdate request) {
    return UpdateRenderSetting(
        [request](ExploreSnapshot& state) { state.augmentation.enabled = request.enabled; },
        [this, request](const ExploreSettingsCandidate& candidate) {
          return settings_system_.Update(candidate, {.augmentation_enabled = request.enabled});
        });
  }

  /// Persists label-only preferences directly and schedules new pixels for semantic changes.
  [[nodiscard]] ExploreSnapshot UpdateOverlay(const ExploreOverlay request) {
    std::unique_lock transaction(desired_admission_mutex_);
    std::optional<ExploreFilterUpdate> label_only;
    bool augmentation = false;
    {
      std::scoped_lock lock(mutex_);
      RequireReady();
      if (!overlay_valid(request, static_cast<std::uint32_t>(state_.dataset.class_names.size())))
        throw contracts::InvalidIntentError("Explore overlay is invalid");
      const auto& target = desired_ ? desired_->snapshot : state_;
      if (request.SameSemantics(target.overlay)) {
        label_only = ExploreFilterUpdate{.filter = target.filter, .overlay = request};
        augmentation = target.augmentation.enabled;
      }
    }
    if (!label_only) {
      transaction.unlock();
      return QueueDesired([&](ExploreSnapshot& desired) { desired.overlay = request; },
                          {.persist = true});
    }
    auto refreshed =
        settings_system_.Update(settings_system_.explore_settings_candidate(),
                                {.preferences = *label_only, .augmentation_enabled = augmentation});
    return InstallRetainedSetting(transaction, std::move(refreshed), request.show_labels,
                                  [](auto& target) -> auto& { return target.overlay.show_labels; });
  }

  /// Queues the next preview seed and refuses rerolls when augmentation is disabled.
  [[nodiscard]] ExploreSnapshot RerollAugmentation() {
    return QueueDesired(
        [](ExploreSnapshot& desired) {
          if (!desired.augmentation.enabled)
            throw contracts::UnavailableError("Explore augmentation reroll requires preview");
          desired.augmentation.seed =
              mmltk::common::types::advance_monotonic_identity(desired.augmentation.seed);
        },
        {.check_settings = true});
  }

  /// Refreshes retained metadata with the persisted dimension preference.
  [[nodiscard]] ExploreSnapshot UpdateDetail(const ExploreDetailUpdate request) {
    std::unique_lock transaction(desired_admission_mutex_);
    auto refreshed =
        settings_system_.Update(settings_system_.explore_settings_candidate(),
                                {.show_original_dimensions = request.show_original_dimensions});
    return InstallRetainedSetting(
        transaction, std::move(refreshed), request.show_original_dimensions,
        [](auto& target) -> auto& { return target.detail.show_original_dimensions; });
  }

  /// Requires an explicitly visible compiled slot before resetting pending navigation.
  [[nodiscard]] ExploreSnapshot Select(const ExploreSelect request) {
    return QueueDesired(
        [&](ExploreSnapshot& desired) {
          if (std::ranges::find(desired.order.visible_indices, request.compiled_index) ==
              desired.order.visible_indices.end())
            throw contracts::InvalidIntentError(
                "Explore selection is outside the visible filtered order");
          desired.selected_image = request.compiled_index;
          desired.mode = ExploreMode::Detail;
        },
        {.reset_navigation = true});
  }

  /// Accumulates signed navigation steps only when detail selection exists.
  [[nodiscard]] ExploreSnapshot Navigate(const ExploreNavigate request) {
    if (request.direction != ExploreNavigation::Previous &&
        request.direction != ExploreNavigation::Next)
      throw contracts::InvalidIntentError("Explore navigation direction is invalid");
    return QueueDesired(
        [](ExploreSnapshot& desired) {
          if (!desired.selected_image)
            throw contracts::UnavailableError("Explore detail selection is unavailable");
          desired.mode = ExploreMode::Detail;
        },
        {.navigation = request.direction == ExploreNavigation::Next ? 1 : -1});
  }

  /// Queues gallery display demand without carrying forward a selected slot.
  [[nodiscard]] ExploreSnapshot CloseDetail() {
    return QueueDesired([](ExploreSnapshot& desired) { ChooseGallery(desired); }, {});
  }

  /// Admits one export using immutable dataset and order leases plus current annotation choices.
  [[nodiscard]] ExploreExportState StartExport() {
    std::scoped_lock transaction(desired_admission_mutex_);
    const auto output = settings_system_.explore_settings_candidate().output;
    const auto root = contracts::workflow_output_root(output, contracts::FeatureId::Explore);
    if (root.empty())
      throw contracts::InvalidIntentError("select an Explore export output directory");
    ExploreExportState admitted;
    {
      std::scoped_lock finalization(open_finalization_mutex_);
      std::scoped_lock lock(mutex_);
      RequireReady();
      // Viewport, navigation and augmentation work cannot change this immutable
      // selection. Only pending annotation choices can invalidate its export policy.
      if (shutting_down_ || export_stop_.stop_possible() ||
          (desired_ && desired_->snapshot.overlay != state_.overlay))
        throw contracts::BusyError("Explore export or annotation choices are pending");
      if (!committed_selection_.dataset || !committed_selection_.order)
        throw contracts::UnavailableError("Explore has no committed export source");
      const auto& overlay = state_.overlay;
      if (overlay.class_selection.mode == ExploreClassSelectionMode::None ||
          !(overlay.show_boxes || overlay.show_masks || overlay.show_keypoints))
        throw contracts::InvalidIntentError(
            "select visible classes and at least one annotation type");
      ExportJob job{
        .selection = committed_selection_,
        .options = {std::vector<bool>(state_.dataset.class_names.size()), overlay.show_boxes,
                    overlay.show_masks, overlay.show_keypoints},
        .split = committed_split_ == contracts::ExploreDatasetSource::Validation ? "val"
                 : committed_split_ == contracts::ExploreDatasetSource::Test     ? "test"
                                                                                 : "train",
        .root = root,
      };
      if (export_placement_)
        job.placement.emplace(common::system::ExecutionPlacement{
          .numa_node = export_placement_->numa_node, .cpus = export_placement_->cpu_affinity});
      job.result.status = ExploreExportStatus::Failed;
      job.result.failure = "Explore dataset export failed";
      auto& flags = job.options.visible_classes;
      const auto visible = overlay.class_selection.Project(
          flags.size(), [&](std::size_t id, bool enabled) { flags[id] = enabled; });
      if (overlay.class_selection.mode == ExploreClassSelectionMode::Subset &&
          visible < overlay.class_selection.classes.size())
        static_cast<void>(flags.at(overlay.class_selection.classes[visible]));
      ExploreExportState running{};
      running.revision = common::types::advance_monotonic_identity(state_.dataset_export.revision);
      running.status = ExploreExportStatus::Running;
      running.total = state_.order.matching_count;
      admitted = running;
      std::list<direct::LocalRun> candidate(1);
      auto& run = candidate.front();
      run.Start({
        .policy = export_placement_,
        .prepare =
            [&] noexcept {
              export_stop_ = run.CurrentStopSource();
              state_.dataset_export = std::move(running);
              export_workers_.splice(export_workers_.end(), candidate);
            },
        .work = [this, job = std::move(job)](
                    std::stop_token stop) mutable -> direct::LocalRun::Notification {
          RunExport(std::move(job), stop);
          return {};
        },
      });
    }
    return admitted;
  }

  /// Serializes cancellation against finalization and returns the resulting export observation.
  [[nodiscard]] ExploreExportState CancelExport() {
    std::scoped_lock finalization(open_finalization_mutex_);
    std::scoped_lock lock(mutex_);
    CancelExportLocked();
    return state_.dataset_export;
  }

  /// Withdraws active demand and schedules unload once any outstanding export settles.
  [[nodiscard]] ExploreSnapshot Stop() noexcept {
    std::unique_lock transaction(desired_admission_mutex_);
    std::unique_lock open_finalization_lock(open_finalization_mutex_);
    ExploreSnapshot result;
    {
      std::scoped_lock lock(mutex_);
      if (closing_ || worker_.stopped())
        return state_;
      closing_ = true;
      CancelExportLocked();
      active_gallery_generation_ = 0U;
      latest_generation_->publish(ReserveGeneration());
      pending_discrete_.reset();
      desired_.reset();
      state_.render_pending = false;
      state_.busy = true;
      state_.cancellation_requested = true;
      AdvanceRevision();
      result = state_;
    }
    worker_.Unload([this] {
      {
        std::unique_lock lock(mutex_);
        export_wake_.wait(lock, [this] { return !export_stop_.stop_possible(); });
        ReleaseProductsLocked();
        state_ = UnavailableSnapshotLocked();
      }
      return [this] {
        ExploreSnapshot closed;
        {
          std::scoped_lock lock(mutex_);
          closing_ = false;
          Complete(state_);
          closed = state_;
        }
        Publish(ExploreChanged{std::move(closed)});
      };
    });
    open_finalization_lock.unlock();
    transaction.unlock();
    Publish(ExploreChanged{result});
    return result;
  }

  /// Joins active exports and image work before reaffirming demand invalidation and retiring
  /// storage.
  void Shutdown() noexcept {
    std::list<direct::LocalRun> exports;
    std::uint64_t generation;
    {
      std::scoped_lock lock(mutex_);
      shutting_down_ = true;
      CancelExportLocked();
      exports.splice(exports.end(), export_workers_);
      generation = ReserveGeneration();
      latest_generation_->publish(generation);
    }
    worker_.RequestStop();
    exports.clear();
    worker_.StopAndWait();
    // A cancelled replacement may restore the incumbent while joining.
    // Reapply the same issued invalidation before releasing the issuer.
    {
      std::scoped_lock admission(desired_admission_mutex_);
      std::scoped_lock lock(mutex_);
      latest_generation_->publish(generation);
      ReleaseProductsLocked();
      if (state_.render_pending) {
        state_.render_pending = false;
        AdvanceRevision();
      }
    }
    worker_.FinishStoppedRetirement();
  }

  /// Copies the synchronized subsystem state for immediate observers.
  [[nodiscard]] ExploreSnapshot snapshot() const {
    std::scoped_lock lock(mutex_);
    return state_;
  }

  /// Builds a source observation from the currently selected retained product.
  [[nodiscard]] VisualSourceObservation ObserveSource() const {
    std::scoped_lock lock(mutex_);
    return ObservationLocked(Retained(state_.mode));
  }

  /// Shares metadata only for an exact valid observation of the active mode.
  [[nodiscard]] std::shared_ptr<const ExploreImageMetadata> ImageMetadata(
      const VisualSourceObservation& observation) const {
    std::scoped_lock lock(mutex_);
    const auto& retained = Retained(state_.mode);
    if (!observation.valid() || ObservationLocked(retained) != observation)
      return {};
    return retained.metadata;
  }

  /// Searches both retained products for matching frame metadata.
  [[nodiscard]] std::optional<ExploreImageMetadata> ImageSnapshot(const VisualFrame& frame) const {
    std::scoped_lock lock(mutex_);
    for (const auto* retained : {&retained_gallery_, &retained_detail_})
      if (retained->frame == frame && retained->metadata)
        return *retained->metadata;
    return std::nullopt;
  }

  /// Returns an empty borrow when the published product is unavailable or mismatched.
  [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageProductReadView BorrowFrame() const {
    VisualFrame published;
    {
      std::scoped_lock lock(mutex_);
      if (!state_.ready)
        return {};
      published = state_.frame;
    }
    return borrow_matching_visual_product(published, worker_);
  }

  /// Borrows the selected detail document and verifies metadata projection for its pixels.
  [[nodiscard]] VisualDocumentRead BorrowDocument(const VisualFrame& frame) const {
    std::shared_ptr<const VisualDocument> document;
    std::shared_ptr<const ExploreImageMetadata> metadata;
    {
      std::scoped_lock lock(mutex_);
      if (!state_.ready || state_.mode != ExploreMode::Detail || state_.frame != frame)
        return {};
      document = document_;
      metadata = retained_detail_.metadata;
    }
    if (!metadata || metadata->frame != frame)
      return {};
    auto read =
        borrow_visual_document(*metadata, std::move(document), [this] { return worker_.Borrow(); });
    if (!read.image_metadata)
      throw std::runtime_error("visual document image metadata cannot be projected");
    return read;
  }

private:
  /// Freezes the dataset and preferences needed by an independent export worker.
  struct ExportJob final {
    /// Holds immutable compiled storage and ordered index leases through export.
    explore::CompiledExploreSelection selection;
    /// Selects exported classes and box, mask or keypoint content.
    explore::ExploreExportOptions options;
    /// Names the output dataset partition selected at admission.
    std::string_view split;
    /// Supplies the workflow directory beneath which a run is reserved.
    std::filesystem::path root;
    /// Optionally restricts export execution to the selected CPU and NUMA placement.
    std::optional<common::system::ExecutionPlacement> placement{};
    /// Accumulates progress and starts with a fallback failure for exceptional termination.
    ExploreExportState result{};
  };

  static_assert(std::is_nothrow_move_constructible_v<ExportJob>);

  /// Moves eligible export work to cancelling before its publication decision.
  void CancelExportLocked() {
    if (!publishing_export_ && export_stop_.request_stop()) {
      state_.dataset_export.status = ExploreExportStatus::Cancelling;
      state_.dataset_export.revision =
          common::types::advance_monotonic_identity(state_.dataset_export.revision);
    }
  }

  /// Reaps completed runs on a new worker so terminal observers may immediately restart.
  void RetireDeliveredExports() {
    std::list<direct::LocalRun> delivered;
    {
      std::scoped_lock lock(mutex_);
      for (auto it = export_workers_.begin(); it != export_workers_.end();) {
        auto current = it++;
        if (!current->active())
          delivered.splice(delivered.end(), export_workers_, current);
      }
    }
  }

  /// Installs progress and advances export identity before delivering the event outside locks.
  template <class Update>
  void UpdateExport(Update update) noexcept {
    static_assert(std::is_nothrow_invocable_v<Update>);
    try {
      std::optional<ExploreExportState> changed;
      {
        std::scoped_lock finalization(open_finalization_mutex_);
        std::scoped_lock lock(mutex_);
        const auto revision =
            common::types::advance_monotonic_identity(state_.dataset_export.revision);
        update();
        state_.dataset_export.revision = revision;
        if (!events_)
          return;
        changed.emplace(state_.dataset_export);
      }
      Publish(ExploreExportChanged{std::move(*changed)});
    } catch (...) {
      // Custody and logical state are settled before composing an outward event.
    }
  }

  /// Publishes a frozen selection with progress callbacks and a final cancellation boundary.
  void RunExport(ExportJob job, std::stop_token stop) {
    auto& result = job.result;
    result.total = static_cast<std::uint32_t>(job.selection.order->size());
    try {
      RetireDeliveredExports();
      bool published = false;
      if (!stop.stop_requested() && result.total) {
        const auto run = services::reserve_run_output(job.root);
        const auto destination = run / "dataset";
        result.dataset_path = destination.string();
        if (result.dataset_path.size() > frameworks::reflection::kMaximumPathBytes)
          throw std::invalid_argument("Explore export dataset path is too long");
        published = explore::export_compiled_selection(
            job.selection, job.options, job.split, destination, stop,
            [&](explore::ExploreExportProgress progress) {
              static_cast<explore::ExploreExportProgress&>(result) = progress;
              UpdateExport([&] noexcept {
                static_cast<explore::ExploreExportProgress&>(state_.dataset_export) = progress;
              });
            },
            [&] {
              std::scoped_lock lock(mutex_);
              if (stop.stop_requested())
                return false;
              publishing_export_ = true;
              return true;
            },
            job.placement ? &*job.placement : nullptr);
      }
      result.status = published               ? ExploreExportStatus::Succeeded
                      : stop.stop_requested() ? ExploreExportStatus::Cancelled
                                              : ExploreExportStatus::Empty;
      result.failure.clear();
    } catch (...) {
      try {
        result.failure = visual_failure_detail(std::current_exception(), result.failure);
      } catch (...) {
      }  // The fallback was allocated before admission.
      std::fprintf(stderr, "Explore dataset export failed: %s\n", result.failure.c_str());
    }
    if (result.status != ExploreExportStatus::Succeeded)
      result.dataset_path.clear();
    job.selection = {};
    UpdateExport([&] noexcept {
      if (result.status == ExploreExportStatus::Empty && stop.stop_requested())
        result.status = ExploreExportStatus::Cancelled;
      state_.dataset_export = std::move(result);
      publishing_export_ = false;
      export_stop_ = std::stop_source{std::nostopstate};
      export_wake_.notify_all();
    });
  }

  /// Clears both cached modes and records the runtime now supplying images.
  void ClearRetainedProductsLocked(const mmltk::frameworks::gpu::SystemImageRuntime* runtime) {
    retained_gallery_ = {};
    retained_detail_ = {};
    retained_runtime_ = runtime;
  }

  /// Marks all issued committed products withdrawn and relinquishes cached images.
  void WithdrawCommittedProductsLocked() {
    withdrawn_through_ = committed_product_revision_;
    ClearRetainedProductsLocked(nullptr);
  }

  /// Resets dataset leases, atlas geometry and pending work during runtime release.
  void ReleaseProductsLocked() {
    active_gallery_generation_ = 0U;
    desired_.reset();
    pending_discrete_.reset();
    reserved_output_ = {};
    WithdrawCommittedProductsLocked();
    configured_algorithm_ = nullptr;
    document_.reset();
    committed_source_.clear();
    committed_selection_ = {};
    export_placement_.reset();
    runtime_settings_.reset();
    installed_settings_ = {};
    runtime_initialized_ = false;
    atlas_columns_ = atlas_side_ = atlas_rows_ = 0U;
  }

  /// Refreshes retained and pending preferences together before publishing a new control revision.
  template <class Field>
  ExploreSnapshot InstallRetainedSetting(std::unique_lock<std::mutex>& transaction,
                                         ExploreSettingsCandidate refreshed, bool value,
                                         Field field) {
    ExploreSnapshot changed;
    {
      std::scoped_lock lock(mutex_);
      const auto revision = common::types::advance_monotonic_identity(state_.revision);
      RefreshRetainedMetadata(field, value, revision);
      installed_settings_ = std::move(refreshed);
      if (desired_ && desired_->settings)
        desired_->settings = installed_settings_;
      field(state_) = value;
      if (desired_)
        field(desired_->snapshot) = value;
      state_.revision = revision;
      changed = state_;
    }
    transaction.unlock();
    Publish(ExploreChanged{changed});
    ExecutionSettingsChanged();
    return changed;
  }

  /// Prepares all changed metadata copies before replacing either cached observation.
  template <class Field>
  void RefreshRetainedMetadata(Field field, bool value, std::uint64_t revision) {
    const std::array retained{&retained_gallery_, &retained_detail_};
    std::array<std::shared_ptr<const ExploreImageMetadata>, 2U> replacements;
    for (std::size_t i = 0; i < retained.size(); ++i) {
      if (!retained[i]->metadata || field(*retained[i]->metadata) == value)
        continue;
      auto metadata = std::make_shared<ExploreImageMetadata>(*retained[i]->metadata);
      field(*metadata) = value;
      replacements[i] = std::move(metadata);
    }
    for (std::size_t i = 0; i < retained.size(); ++i)
      if (replacements[i])
        retained[i]->InstallMetadata(std::move(replacements[i]), revision);
  }

  /// Queues changed settings for active rendering or persists them directly while unopened.
  template <class Install, class Persist>
  [[nodiscard]] ExploreSnapshot UpdateRenderSetting(Install install, Persist persist) {
    bool ready;
    {
      std::scoped_lock lock(mutex_);
      RequireIdle();
      ready = state_.ready;
    }
    if (ready)
      return QueueDesired(std::move(install), {.persist = true, .check_settings = true});
    auto refreshed = persist(settings_system_.explore_settings_candidate());
    std::scoped_lock lock(mutex_);
    installed_settings_ = std::move(refreshed);
    install(state_);
    AdvanceRevision();
    return state_;
  }

  /// Captures the latest replaceable rendering request and its retained baseline.
  struct DesiredRequest final {
    /// Holds proposed presentation state including the target selection and row range.
    ExploreSnapshot snapshot;
    /// Freezes GPU transformations sampled for this demand.
    mmltk::backend::models::rfdetr::GpuAugmentationConfig augmentation_config;
    /// Optionally guards persistence against intervening settings changes.
    std::optional<ExploreSettingsCandidate> settings;
    /// Carries outstanding persistence intent across coalesced display requests.
    bool persist = false;
    /// Stores accumulated relative motion modulo the matching population.
    std::int64_t navigation = 0;
    /// Binds producer work to the latest cancellable demand.
    std::uint64_t generation = 0U;
    /// Identifies the particular pending request independently of render generation.
    std::uint64_t ticket = 0U;
    /// Records the last observed vertical scroll direction for read prioritization.
    ExploreScrollDirection direction = ExploreScrollDirection::Forward;
    /// Preserves the completed output across receiver acquisition retries.
    mmltk::frameworks::gpu::SystemImageRuntime::CompletedOutput baseline;
  };

  /// Requires both the current work ticket and latest published generation. The caller holds the
  /// mutex and only render requests carry demand tickets.
  [[nodiscard]] bool CurrentDesired(const DesiredRequest& request) const noexcept {
    return desired_ && desired_->ticket == request.ticket &&
           request.generation == latest_generation_->generation.load(std::memory_order_acquire);
  }

  /// Coalesces display mutations, retires older demand and submits only the latest request.
  template <class Install>
  [[nodiscard]] ExploreSnapshot QueueDesired(Install install, DesiredOptions options) {
    std::scoped_lock desired_admission(desired_admission_mutex_);
    std::scoped_lock admission_lock(mutex_);
    RequireReady();
    auto request = std::make_shared<DesiredRequest>();
    request->snapshot = desired_ ? desired_->snapshot : state_;
    request->augmentation_config = desired_ ? desired_->augmentation_config : augmentation_config_;
    if (desired_) {
      request->settings = desired_->settings;
      request->persist = desired_->persist;
      request->navigation = desired_->navigation;
    }
    const auto previous_viewport = request->snapshot.viewport;
    const auto previous_selection = request->snapshot.selected_image;
    install(request->snapshot);
    if (options.viewport_update &&
        request->snapshot.viewport.first_row != previous_viewport.first_row)
      scroll_direction_ = request->snapshot.viewport.first_row > previous_viewport.first_row
                              ? ExploreScrollDirection::Forward
                              : ExploreScrollDirection::Backward;
    if (options.persist || options.check_settings) {
      request->settings = settings_system_.explore_settings_candidate();
      if (options.check_settings)
        request->augmentation_config = request->settings->augmentation;
    }
    request->persist = request->persist || options.persist;
    if (options.reset_navigation || request->snapshot.selected_image != previous_selection)
      request->navigation = 0;
    const auto count =
        static_cast<std::int64_t>(std::max(1U, request->snapshot.order.matching_count));
    request->navigation = (request->navigation + options.navigation) % count;
    request->generation = NextGeneration();
    request->ticket = desired_work_sequence_ =
        mmltk::common::types::advance_monotonic_identity(desired_work_sequence_);
    request->direction = scroll_direction_;
    worker_.SetOutputRetry(false);
    desired_ = std::move(request);
    if (!worker_.SubmitLatest(
            [this](auto& runtime, auto stop) { return RunDesired(runtime, stop); })) {
      desired_.reset();
      if (state_.render_pending) {
        state_.render_pending = false;
        AdvanceRevision();
      }
      throw contracts::UnavailableError("Explore desired-product ingress is stopped");
    }
    if (options.viewport_update)
      state_.viewport_result = desired_->snapshot.viewport_result;
    if (options.viewport_update || !state_.render_pending) {
      state_.render_pending = true;
      AdvanceRevision();
    }
    return state_;
  }

  /// Stages a new order and renders its clipped viewport before committing preferences.
  [[nodiscard]] ExploreSnapshot SubmitCandidateMutation(
      ExploreFilter filter, std::uint64_t seed, std::optional<ExploreOverlay> requested_overlay,
      std::string_view failure_fallback) {
    std::scoped_lock transaction(desired_admission_mutex_);
    std::scoped_lock lock(mutex_);
    RequireReady();
    auto prior = state_;
    Admit();
    const auto generation = ReserveGeneration();
    return QueueAdmitted(
        [this, filter = std::move(filter), seed, requested_overlay = std::move(requested_overlay),
         failure_fallback, generation](
            mmltk::frameworks::gpu::SystemImageRuntime& runtime,
            const std::stop_token stop) mutable -> detail::VisualRuntimeOwner::Notification {
          auto execution = BeginExecution(generation);
          auto& render_plan = execution.requested;
          auto& algorithm = explore_algorithm(runtime);
          try {
            algorithm.PrepareOutputPublication(ExploreOutputChange::Initialize);
            auto candidate = algorithm.PrepareFilter(filter, seed, execution.nproc, stop);
            if (stop.stop_requested())
              return RestoreCommittedProduct(algorithm, {}, false, true);
            if (requested_overlay)
              render_plan.overlay = *requested_overlay;
            auto rendered =
                RenderGallery(runtime, algorithm, render_plan, candidate, generation, stop);
            if (!rendered || stop.stop_requested())
              return RestoreCommittedProduct(algorithm, {}, false, true);
            bool stale;
            {
              std::scoped_lock decision_lock(mutex_);
              stale = stop.stop_requested() ||
                      generation != latest_generation_->generation.load(std::memory_order_acquire);
            }
            if (stale)
              return RestoreCommittedProduct(algorithm, {}, false, true);
            ExploreSnapshot settled;
            {
              std::scoped_lock snapshot_lock(mutex_);
              settled = state_;
            }
            if (requested_overlay) {
              settled.filter = filter;
              settled.overlay = std::move(render_plan.overlay);
            }
            settled.order = candidate.order;
            ChooseGallery(settled);
            settled.viewport = render_plan.viewport;
            CompleteProduct(settled, *rendered);
            std::optional<ExploreSettingsCandidate> refreshed_settings;
            auto notification = CommitPreparedProduct(
                runtime, algorithm, std::move(*rendered), std::move(settled),
                [&] {
                  if (requested_overlay)
                    refreshed_settings = settings_system_.Update(
                        execution.settings, {.preferences = ExploreFilterUpdate{
                                               std::move(filter), std::move(*requested_overlay)}});
                },
                [&] noexcept {
                  InstallCandidate(algorithm, std::move(candidate));
                  if (refreshed_settings)
                    installed_settings_ = std::move(*refreshed_settings);
                });
            if (!notification)
              return RestoreCommittedProduct(algorithm, {}, false, true);
            return notification;
          } catch (...) {
            if (mmltk::frameworks::gpu::is_image_execution_failure(std::current_exception()))
              throw;
            return RestoreCommittedProduct(
                algorithm, visual_failure_detail(std::current_exception(), failure_fallback), false,
                true);
          }
        },
        std::move(prior));
  }

  /// Ends pending demand and wakes any deferred gallery or exclusive work.
  void FinishDesiredLocked() noexcept {
    worker_.SetOutputRetry(false);
    desired_.reset();
    SubmitGalleryContinuation();
  }

  /// Releases admission serialization before restoring the previous output for obsolete work.
  [[nodiscard]] detail::VisualRuntimeOwner::Notification RollbackSuperseded(
      std::unique_lock<std::mutex>& transaction, ExploreAlgorithm& algorithm) {
    worker_.SetOutputRetry(false);
    transaction.unlock();
    RollbackOutput(algorithm);
    return {};
  }

  /// Renders the newest navigation and settings proposal, discarding superseded results before
  /// commit.
  [[nodiscard]] detail::VisualRuntimeOwner::Notification RunDesired(
      mmltk::frameworks::gpu::SystemImageRuntime& runtime, std::stop_token stop) {
    std::shared_ptr<DesiredRequest> request;
    ExploreSnapshot requested;
    ExploreRenderPlan plan;
    std::optional<ExploreSettingsCandidate> settings;
    std::int64_t offset = 0;
    {
      std::scoped_lock lock(mutex_);
      request = desired_;
      if (!request)
        return {};
      requested = request->snapshot;
      plan = make_render_plan(requested, request->augmentation_config, state_.dataset.identity,
                              request->generation, request->direction);
      settings = request->settings;
      offset = request->navigation;
    }
    const auto generation = request->generation;
    const auto persist = request->persist;
    std::uint64_t committed_generation = generation;
    {
      std::scoped_lock lock(mutex_);
      if (!CurrentDesired(*request))
        return {};
    }
    auto& algorithm = explore_algorithm(runtime);
    try {
      auto order = algorithm.Visible(plan.viewport);
      if (offset != 0 && requested.selected_image) {
        const auto selected = algorithm.Adjacent(*requested.selected_image, offset);
        if (!selected)
          throw contracts::UnavailableError("Explore filtered order is empty");
        std::scoped_lock lock(mutex_);
        if (!CurrentDesired(*request))
          return {};
        requested.selected_image = selected;
        plan.selected_image = selected;
        desired_->snapshot.selected_image = selected;
        request->navigation = 0;
      }
      auto rendered =
          Render(runtime, algorithm, plan, generation, nullptr, stop, false, &request->baseline);
      std::unique_lock transaction(desired_admission_mutex_);
      bool superseded = false;
      {
        std::scoped_lock lock(mutex_);
        if (!CurrentDesired(*request) || stop.stop_requested()) {
          if (desired_ || state_.busy)
            superseded = true;
          else
            committed_generation = latest_generation_->generation.load(std::memory_order_acquire);
        } else {
          if (desired_)
            requested.overlay.show_labels = desired_->snapshot.overlay.show_labels;
          if (settings && desired_ && desired_->settings &&
              desired_->augmentation_config == plan.augmentation_config) {
            // View-only preferences can refresh the checked
            // settings version while these pixels are pending.
            settings = desired_->settings;
          }
        }
      }
      if (superseded)
        return RollbackSuperseded(transaction, algorithm);
      if (!rendered && committed_generation == generation && !stop.stop_requested())
        return {};
      if (committed_generation != generation || !rendered) {
        transaction.unlock();
        return RestoreCommittedProduct(algorithm);
      }
      ExploreSnapshot settled;
      {
        std::scoped_lock lock(mutex_);
        // Only request-owned render inputs replace committed
        // facts; dataset, filter, settings and operation state
        // come from the current committed observation.
        settled = state_;
        settled.viewport = requested.viewport;
        settled.overlay = requested.overlay;
        settled.augmentation = requested.augmentation;
        settled.mode = requested.mode;
        settled.selected_image = requested.selected_image;
        settled.order = std::move(order);
        const bool discrete_pending = state_.busy;
        CompleteProduct(settled, *rendered);
        settled.busy = discrete_pending;
        settled.render_pending = false;
      }
      std::optional<ExploreFilterUpdate> policy;
      if (settings && persist)
        policy.emplace(settled.filter, settled.overlay);
      const auto augmentation = settled.augmentation.enabled;
      auto notification = CommitPreparedProduct(
          runtime, algorithm, std::move(*rendered), std::move(settled),
          [&] {
            if (policy)
              settings = settings_system_.Update(*settings, {.preferences = std::move(policy),
                                                             .augmentation_enabled = augmentation});
            else if (settings)
              RequireCurrentSettings(*settings);
          },
          [&] noexcept {
            augmentation_config_ = plan.augmentation_config;
            if (settings)
              installed_settings_ = std::move(*settings);
            FinishDesiredLocked();
          });
      if (!notification) {
        transaction.unlock();
        return RestoreCommittedProduct(algorithm);
      }
      return notification;
    } catch (...) {
      if (mmltk::frameworks::gpu::is_image_execution_failure(std::current_exception()))
        throw;
      const auto detail =
          visual_failure_detail(std::current_exception(), "Explore render mutation failed");
      std::unique_lock transaction(desired_admission_mutex_);
      bool superseded = false;
      {
        std::scoped_lock lock(mutex_);
        superseded = !CurrentDesired(*request) && (desired_ || state_.busy);
        if (!superseded) {
          FinishDesiredLocked();
          request->navigation = 0;
        }
      }
      if (superseded)
        return RollbackSuperseded(transaction, algorithm);
      transaction.unlock();
      return RestoreCommittedProduct(algorithm, detail, true);
    }
  }

  /// Groups proposed image ownership with the facts required for atomic publication.
  struct PreparedProduct final {
    /// Carries a writable receiver candidate when fresh drawing was necessary.
    mmltk::frameworks::gpu::SystemImageRuntime::OutputCandidate output;
    /// Keeps an already completed product for reuse or reselection.
    mmltk::frameworks::gpu::SystemImageRuntime::CompletedOutput retained;
    /// Describes the proposed output identity including clean plane revision.
    VisualFrame frame{};
    /// Tracks the proposed layout and current tile completion state.
    ExploreGalleryReadiness gallery{};
    /// Retains the projected visual document associated with detail rendering.
    std::shared_ptr<const VisualDocument> document;
    /// Collects image labels before the incumbent product is replaced.
    std::vector<ExploreLabel> labels;
  };

  /// Prepares metadata before admission and commits output meaning before the candidate order.
  template <class Persist, class Install>
  [[nodiscard]] detail::VisualRuntimeOwner::Notification CommitPreparedProduct(
      mmltk::frameworks::gpu::SystemImageRuntime& runtime, ExploreAlgorithm& algorithm,
      PreparedProduct&& product, ExploreSnapshot settled, Persist persist, Install install) {
    static_assert(std::is_nothrow_invocable_v<Install>);
    // Every allocating projection is prepared while the incumbent is still
    // selected. Stop and finalization share this boundary for every route.
    std::scoped_lock finalization(open_finalization_mutex_);
    {
      std::scoped_lock lock(mutex_);
      settled.dataset_export = state_.dataset_export;
      settled.revision = common::types::advance_monotonic_identity(state_.revision);
    }
    auto notification = ChangedNotification(settled);
    auto metadata = std::make_shared<const ExploreImageMetadata>(
        ExploreSystem::visual_source::ImageOf(settled));
    if (!worker_.TryCompleteActiveWork())
      return {};
    persist();
    const bool continue_gallery = product.gallery.generation != 0U;
    {
      std::scoped_lock lock(mutex_);
      if (product.output.valid()) {
        runtime.FinalizeWorkspace(product.output,
                                  algorithm.WorkspaceCoverage(product.output.ObserveWorkspace()));
        product.retained = runtime.CommitOutput(std::move(product.output));
      } else
        runtime.SelectOutput(product.retained);
      algorithm.CommitOutputPublication();
      if (retained_runtime_ != &runtime)
        ClearRetainedProductsLocked(&runtime);
      auto& retained = Retained(settled.mode);
      retained.output = std::move(product.retained);
      retained.frame = product.frame;
      committed_product_revision_ = std::max(committed_product_revision_, product.frame.revision);
      retained.gallery = std::move(product.gallery);
      retained.InstallMetadata(std::move(metadata), settled.revision);
      install();
      document_ = std::move(product.document);
      active_gallery_generation_ = retained.gallery.generation;
      state_ = std::move(settled);
    }
    if (continue_gallery)
      SubmitGalleryContinuation();
    return notification;
  }

  /// Prepares reusable or fresh image output with separate native semantic and demand identities.
  [[nodiscard]] std::optional<PreparedProduct> Render(
      mmltk::frameworks::gpu::SystemImageRuntime& runtime, ExploreAlgorithm& algorithm,
      ExploreRenderPlan& plan, const std::uint64_t generation,
      const ExploreOrderCandidate* candidate = nullptr, const std::stop_token stop = {},
      const bool new_artifact = false,
      mmltk::frameworks::gpu::SystemImageRuntime::CompletedOutput* pending_baseline = nullptr) {
    if (stop.stop_possible() && stop.stop_requested())
      return std::nullopt;
    const auto admitted = latest_generation_->token(generation);
    if (admitted.stop_requested())
      return std::nullopt;
    try {
      // This worker is the sole issuer. Demand and presentation changes do
      // not invalidate native semantics, and failed candidates cannot recycle
      // an identity previously attached to retained cache pixels.
      if (semantic_identity_ == 0U || !semantic_overlay_.SameSemantics(plan.overlay)) {
        const auto identity =
            mmltk::common::types::take_monotonic_identity(next_semantic_identity_);
        semantic_overlay_ = plan.overlay;
        semantic_identity_ = identity;
      }
      plan.semantic_identity = semantic_identity_;
      if (configured_algorithm_ != &algorithm) {
        algorithm.SetGalleryReadySink(
            ExploreAlgorithm::GalleryReadySink{[wake = std::weak_ptr{gallery_wake_}] {
              if (const auto gate = wake.lock())
                gate->Invoke();
            }});
        configured_algorithm_ = &algorithm;
      }
      const auto change = algorithm.OutputChange(plan, candidate);
      ExploreGalleryPublication publication;
      auto product_extent = ProductExtent(algorithm, plan);
      std::size_t nproc = 0U;
      std::uint64_t previous_clean_revision = 0U;
      std::shared_ptr<const VisualDocument> previous_document;
      bool preserve_gallery_clean = false;
      const bool has_committed_physical_product = runtime.OutputFacts().revision != 0U;
      {
        std::scoped_lock lock(mutex_);
        nproc = state_.nproc;
        previous_clean_revision = state_.frame.clean_revision;
        previous_document = document_;
        const bool same_gallery_clean =
            state_.ready && state_.mode == ExploreMode::Gallery &&
            plan.mode == ExploreMode::Gallery && plan.dataset_identity == state_.dataset.identity &&
            plan.viewport == state_.viewport && plan.augmentation_config == augmentation_config_ &&
            plan.augmentation == state_.augmentation;
        preserve_gallery_clean = !new_artifact && has_committed_physical_product &&
                                 same_gallery_clean &&
                                 (candidate == nullptr ||
                                  candidate->order.visible_indices == state_.order.visible_indices);
      }
      mmltk::frameworks::gpu::SystemImageRuntime::OutputCandidate output;
      mmltk::frameworks::gpu::SystemImageRuntime::CompletedOutput retained;
      const auto& prior = Retained(plan.mode);
      if (change == ExploreOutputChange::Unchanged) {
        worker_.SetOutputRetry(false);
        algorithm.PrepareOutputPublication(change, plan.mode);
        retained = prior.output.valid() ? prior.output : runtime.Completed();
        if (prior.output.valid())
          product_extent = prior.frame.extent;
        if (plan.mode == ExploreMode::Gallery)
          publication = algorithm.BeginGallery(plan, candidate, nproc, {}, {}, 0U);
        else
          algorithm.RenderDetail(plan, nproc, {}, {}, 0U);
        if (plan.mode == ExploreMode::Gallery && prior.output.valid())
          publication.ready_slots = prior.gallery.slots;
      } else {
        mmltk::frameworks::gpu::SystemImageRuntime::CompletedOutput empty_baseline;
        auto& baseline = pending_baseline ? *pending_baseline : empty_baseline;
        if (plan.mode == ExploreMode::Detail && change == ExploreOutputChange::Semantic &&
            !baseline.valid()) {
          if (!pending_baseline)
            throw std::logic_error("Explore semantic detail requires pending baseline custody");
          baseline = retained_detail_.output;
        }
        output = reserved_output_.valid() ? std::move(reserved_output_)
                                          : worker_.TryAcquireOutput(runtime, baseline);
        if (!output.valid()) {
          return std::nullopt;
        }
        algorithm.PrepareOutputPublication(change, plan.mode);
        const auto submit = [&](const auto clean, const auto semantic, const auto stream) {
          if (plan.mode == ExploreMode::Gallery)
            publication = algorithm.BeginGallery(plan, candidate, nproc, clean, semantic, stream);
          else
            algorithm.RenderDetail(plan, nproc, clean, semantic, stream);
        };
        if (plan.mode == ExploreMode::Gallery)
          runtime.PublishRetained(output, product_extent.width, product_extent.height, submit);
        else {
          algorithm.PrepareDetailOutput(output.allocations()[0U]);
          runtime.Publish(output, product_extent.width, product_extent.height, submit);
        }
      }
      DiagnoseStorage(runtime, algorithm, generation);
      auto document = plan.mode == ExploreMode::Detail ? algorithm.Document() : nullptr;
      const bool clean_changed = plan.mode == ExploreMode::Gallery
                                     ? !preserve_gallery_clean
                                     : !document || document != previous_document;
      // A changed clean product takes its identity from the producer's
      // lifetime sequence; semantic-only output retains the selected identity.
      const auto revision = retained.valid() ? retained.revision() : output.revision();
      const auto clean_revision = retained.valid() && prior.output.valid()
                                      ? prior.frame.clean_revision
                                  : clean_changed ? revision
                                                  : previous_clean_revision;
      auto frame = visual_frame(visual_source::identity, product_extent, revision);
      frame.content =
          plan.mode == ExploreMode::Detail ? algorithm.DetailContent(plan) : VisualRegion{};
      frame.source_extent =
          plan.mode == ExploreMode::Detail ? algorithm.DetailSourceExtent(plan) : VisualExtent{};
      frame.resize_mode =
          plan.mode == ExploreMode::Detail ? algorithm.DetailResizeMode(plan) : std::nullopt;
      frame.clean_revision = clean_revision;
      PreparedProduct rendered{
        .output = std::move(output),
        .retained = std::move(retained),
        .frame = frame,
        .gallery = plan.mode == ExploreMode::Gallery
                       ? ExploreGalleryReadiness{.generation = publication.generation,
                                                 .layout = publication.layout,
                                                 .slots = publication.ready_slots}
                       : ExploreGalleryReadiness{},
        .document = std::move(document),
        .labels = algorithm.Labels(),
      };
      if (plan.mode == ExploreMode::Gallery) {
        bool stale = false;
        {
          std::scoped_lock lock(mutex_);
          stale = generation != latest_generation_->generation.load(std::memory_order_acquire);
        }
        if (stale) {
          return std::nullopt;
        }
        if (change != ExploreOutputChange::Unchanged) {
          diagnostics_.Emit([&] {
            return VisualDiagnosticFact{
              .system = contracts::DiagnosticOwner::Explore,
              .operation = VisualDiagnosticOperation::PlaceholderPublished,
              .device = settings_.device,
              .generation = generation,
              .value = plan.viewport.first_row,
              .context = {.capacity_width = plan.viewport.extent.width,
                          .capacity_height = plan.viewport.extent.height,
                          .staging_bytes = publication.active_pinned_bytes}};
          });
          if (publication.cumulative_tiles != 0U)
            DiagnoseTileBatch(publication, generation);
        }
      } else {
        rendered.gallery = {};
      }
      if (change != ExploreOutputChange::Unchanged)
        DiagnoseFrame(rendered.frame, generation);
      diagnostics_.Emit([&] {
        return VisualDiagnosticFact{.system = contracts::DiagnosticOwner::Explore,
                                    .operation = VisualDiagnosticOperation::RenderCompleted,
                                    .device = settings_.device,
                                    .generation = generation,
                                    .value = nproc,
                                    .detail = (plan.augmentation.enabled ? 1U : 0U) |
                                              (plan.augmentation_config.enabled ? 2U : 0U)};
      });
      if (admitted.stop_requested())
        return std::nullopt;
      return rendered;
    } catch (const mmltk::backend::data::ReadCancelled&) {
      if (!admitted.stop_requested() && !stop.stop_requested())
        throw;
      return std::nullopt;
    }
  }

  /// Requests another serial image worker turn without propagating wake failures.
  void SubmitGalleryContinuation() noexcept { static_cast<void>(worker_.NotifyContinuation()); }

  /// Requires an active gallery and matching nonzero demand and publication generations.
  [[nodiscard]] bool CurrentGalleryLocked(std::uint64_t generation) const noexcept {
    return generation != 0U && generation == active_gallery_generation_ &&
           generation == latest_generation_->generation.load(std::memory_order_acquire) &&
           state_.mode == ExploreMode::Gallery;
  }

  /// Installs progressive tile processing behind newer display or pending exclusive work.
  void RegisterGalleryContinuation() {
    worker_.RegisterContinuation(
        [this](mmltk::frameworks::gpu::SystemImageRuntime& runtime,
               const std::stop_token stop) -> detail::VisualRuntimeOwner::Notification {
          diagnostics_.Emit([&] {
            return VisualDiagnosticFact{
              .system = contracts::DiagnosticOwner::Explore,
              .operation = VisualDiagnosticOperation::ExploreContinuationStarted,
              .device = settings_.device};
          });
          if (stop.stop_requested()) {
            worker_.SetOutputRetry(false);
            return {};
          }
          bool desired;
          {
            std::scoped_lock lock(mutex_);
            desired = static_cast<bool>(desired_);
            if (!desired && pending_discrete_) {
              // Submission establishes a separate stop/completion boundary.
              // In particular a reconstructing Open cannot run its
              // predecessor on the replacement runtime.
              auto pending = std::move(*pending_discrete_);
              pending_discrete_.reset();
              if (!SubmitDiscrete(std::move(pending)))
                throw contracts::UnavailableError("Explore discrete continuation is stopped");
              return {};
            }
          }
          if (desired)
            return RunDesired(runtime, stop);
          auto& algorithm = explore_algorithm(runtime);
          std::uint64_t generation;
          VisualExtent extent;
          {
            std::scoped_lock lock(mutex_);
            generation = active_gallery_generation_;
            if (!CurrentGalleryLocked(generation)) {
              worker_.SetOutputRetry(false);
              return {};
            }
            extent = state_.frame.extent;
          }
          const auto admitted = latest_generation_->token(generation);
          ExploreGalleryPublication advanced;
          try {
            advanced = algorithm.AdvanceGallery();
          } catch (const mmltk::backend::data::ReadCancelled&) {
            if (!admitted.stop_requested() && !stop.stop_requested())
              throw;
            worker_.SetOutputRetry(false);
            return {};
          }
          if (admitted.stop_requested())
            return {};
          DiagnoseStorage(runtime, algorithm, generation);
          diagnostics_.Emit([&] {
            return VisualDiagnosticFact{
              .system = contracts::DiagnosticOwner::Explore,
              .operation = VisualDiagnosticOperation::ExploreContinuationStarted,
              .device = settings_.device,
              .generation = advanced.generation,
              .value = advanced.cumulative_tiles,
              .detail = 20U,
              .context = {.capacity_width = static_cast<std::uint32_t>(advanced.remaining_tiles),
                          .staging_bytes = advanced.active_pinned_bytes}};
          });
          if (stop.stop_requested())
            return {};
          if (advanced.stale_discarded != 0U)
            diagnostics_.Emit([&] {
              return VisualDiagnosticFact{
                .system = contracts::DiagnosticOwner::Explore,
                .operation = VisualDiagnosticOperation::StaleThumbnailDiscarded,
                .device = settings_.device,
                .generation = advanced.generation,
                .value = advanced.stale_discarded,
                .context = {.capacity_width = extent.width,
                            .capacity_height = extent.height,
                            .staging_bytes = advanced.active_pinned_bytes}};
            });
          {
            std::scoped_lock lock(mutex_);
            if (!CurrentGalleryLocked(generation) || advanced.generation != generation ||
                stop.stop_requested() || admitted.stop_requested())
              return {};
            if (advanced.ready_slots != state_.gallery.slots) {
              auto changed = state_;
              changed.gallery = {.generation = advanced.generation,
                                 .layout = advanced.layout,
                                 .slots = advanced.ready_slots};
              changed.labels = algorithm.Labels();
              changed.revision = mmltk::common::types::advance_monotonic_identity(changed.revision);
              auto readiness = changed.gallery;
              auto metadata = std::make_shared<ExploreImageMetadata>(
                  ExploreSystem::visual_source::ImageOf(changed));
              metadata->revision = retained_gallery_.metadata->revision;
              auto notification = ChangedNotification(changed);
              retained_gallery_.gallery = std::move(readiness);
              retained_gallery_.InstallMetadata(std::move(metadata), changed.revision);
              state_ = std::move(changed);
              DiagnoseTileBatch(advanced, generation, extent);
              // Completion freed physical lanes. Preserve this capacity
              // event while the current notification leaves the worker.
              SubmitGalleryContinuation();
              return notification;
            }
          }
          const bool ready_tiles = algorithm.HasGalleryTiles();
          diagnostics_.Emit([&] {
            return VisualDiagnosticFact{
              .system = contracts::DiagnosticOwner::Explore,
              .operation = VisualDiagnosticOperation::ExploreContinuationStarted,
              .device = settings_.device,
              .generation = generation,
              .value = ready_tiles ? 1U : 0U,
              .detail = 21U};
          });
          if (!ready_tiles)
            return {};
          ExploreGalleryPublication published;
          diagnostics_.Emit([&] {
            return VisualDiagnosticFact{
              .system = contracts::DiagnosticOwner::Explore,
              .operation = VisualDiagnosticOperation::TileBatchPublishStarted,
              .device = settings_.device,
              .generation = generation,
              .value = advanced.cumulative_tiles,
              .context = {.capacity_width = extent.width,
                          .capacity_height = extent.height,
                          .staging_bytes = advanced.active_pinned_bytes}};
          });
          mmltk::frameworks::gpu::SystemImageRuntime::CompletedOutput baseline;
          auto output = worker_.TryAcquireOutput(runtime, baseline);
          if (!output.valid())
            return {};
          algorithm.PrepareOutputPublication(ExploreOutputChange::Semantic);
          try {
            runtime.PublishRetained(
                output, extent.width, extent.height,
                [&](const auto clean, const auto semantic, const auto stream) {
                  services::RuntimeDiagnosticSpan compose_span{
                    diagnostics_, [&] {
                      return visual_diagnostic_boundary(
                          {.system = contracts::DiagnosticOwner::Explore,
                           .operation = VisualDiagnosticOperation::TileBatchComposeStarted,
                           .device = settings_.device,
                           .generation = generation,
                           .value = advanced.cumulative_tiles,
                           .context = {.capacity_width = extent.width,
                                       .capacity_height = extent.height,
                                       .staging_bytes = advanced.active_pinned_bytes,
                                       .demand = {.demand_generation = generation}}},
                          VisualDiagnosticOperation::TileBatchComposeCompleted);
                    }};
                  published = algorithm.PublishGalleryTiles(clean, semantic, stream);
                  compose_span.FinishWith([&](auto& fact) {
                    fact.value = published.cumulative_tiles;
                    fact.context.staging_bytes = published.active_pinned_bytes;
                  });
                });
            DiagnoseStorage(runtime, algorithm, generation);
            auto frame = visual_frame(visual_source::identity, extent, output.revision());
            PreparedProduct product{
              .output = std::move(output),
              .retained = {},
              .frame = frame,
              .gallery = {.generation = published.generation,
                          .layout = published.layout,
                          .slots = published.ready_slots},
              .document = {},
              .labels = algorithm.Labels(),
            };
            ExploreSnapshot changed;
            std::unique_lock transaction(desired_admission_mutex_);
            bool stale = false;
            {
              std::scoped_lock lock(mutex_);
              stale = admitted.stop_requested() || stop.stop_requested() ||
                      !CurrentGalleryLocked(generation) || published.generation != generation;
              if (!stale) {
                frame.clean_revision = frame.revision;
                product.frame = frame;
                changed = state_;
                ProjectProduct(changed, product);
                changed.revision =
                    mmltk::common::types::advance_monotonic_identity(changed.revision);
              }
            }
            if (stale) {
              transaction.unlock();
              RollbackOutput(algorithm);
              return {};
            }
            auto notification = CommitPreparedProduct(
                runtime, algorithm, std::move(product), std::move(changed), [] {}, [] noexcept {});
            if (!notification) {
              transaction.unlock();
              return RestoreCommittedProduct(algorithm);
            }
            DiagnoseFrame(frame, generation);
            DiagnoseTileBatch(published, published.generation, extent);
            return notification;
          } catch (const mmltk::backend::data::ReadCancelled&) {
            if (!admitted.stop_requested() && !stop.stop_requested())
              throw;
            worker_.SetOutputRetry(false);
            RollbackOutput(algorithm);
            return {};
          } catch (...) {
            if (mmltk::frameworks::gpu::is_image_execution_failure(std::current_exception()))
              throw;
            return RestoreCommittedProduct(
                algorithm, visual_failure_detail(std::current_exception(),
                                                 "Explore progressive publication failed"));
          }
        },
        [this]() noexcept {
          diagnostics_.Emit([&] {
            return VisualDiagnosticFact{
              .system = contracts::DiagnosticOwner::Explore,
              .operation = VisualDiagnosticOperation::ExploreContinuationStarted,
              .device = settings_.device,
              .detail = 22U};
          });
        },
        true, detail::VisualRuntimeOwner::ContinuationCancellation::Cancel);
  }

  /// Reports cumulative and reused tile counts with pinned staging bytes when enabled.
  void DiagnoseTileBatch(const ExploreGalleryPublication& publication,
                         const std::uint64_t generation,
                         const VisualExtent extent = {}) const noexcept {
    diagnostics_.Emit([&] {
      return VisualDiagnosticFact{.system = contracts::DiagnosticOwner::Explore,
                                  .operation = VisualDiagnosticOperation::TileBatchPublished,
                                  .device = settings_.device,
                                  .generation = generation,
                                  .value = publication.cumulative_tiles,
                                  .detail = publication.reused_tiles,
                                  .context = {.capacity_width = extent.width,
                                              .capacity_height = extent.height,
                                              .staging_bytes = publication.active_pinned_bytes}};
    });
  }

  /// Reports renderer and output capacity in bytes with cache and augmentation subsets.
  void DiagnoseStorage(const mmltk::frameworks::gpu::SystemImageRuntime& runtime,
                       const ExploreAlgorithm& algorithm,
                       const std::uint64_t generation) const noexcept {
    diagnostics_.Emit([&] {
      const auto renderer = algorithm.StorageFootprint();
      const auto outputs = runtime.OutputStorageFootprint();
      return VisualDiagnosticFact{
        .system = contracts::DiagnosticOwner::Explore,
        .operation = VisualDiagnosticOperation::ExploreCacheStorage,
        .device = settings_.device,
        .generation = generation,
        .value = renderer.host_bytes,
        .detail = renderer.device_bytes + outputs.device_bytes,
        .context = {.capacity_width = renderer.cache_cards,
                    .staging_bytes = renderer.pinned_bytes + outputs.pinned_bytes,
                    .cache_bytes = renderer.host_bytes + renderer.cache_device_bytes,
                    .descriptor_bytes = renderer.descriptor_bytes,
                    .gpu_bytes = renderer.device_bytes + outputs.device_bytes,
                    .augmentation_device_bytes = renderer.augmentation_device_bytes,
                    .augmentation_pinned_bytes = renderer.augmentation_pinned_bytes}};
    });
  }

  /// Correlates a published image revision and pixel extent with its demand.
  void DiagnoseFrame(const VisualFrame& frame, const std::uint64_t generation) const noexcept {
    if (!diagnostics_.valid())
      return;
    diagnostics_.Emit([&] {
      return VisualDiagnosticFact{.system = contracts::DiagnosticOwner::Explore,
                                  .operation = VisualDiagnosticOperation::ExploreFramePublished,
                                  .device = settings_.device,
                                  .generation = generation,
                                  .value = frame.revision,
                                  .context = {.capacity_width = frame.extent.width,
                                              .capacity_height = frame.extent.height,
                                              .source = visual_diagnostic_source({.frame = frame}),
                                              .demand = {.demand_generation = generation}}};
    });
  }

  /// Clips the candidate viewport and updates visible indices before gallery rendering.
  [[nodiscard]] std::optional<PreparedProduct> RenderGallery(
      mmltk::frameworks::gpu::SystemImageRuntime& runtime, ExploreAlgorithm& algorithm,
      ExploreRenderPlan& plan, ExploreOrderCandidate& candidate, const std::uint64_t generation,
      const std::stop_token stop, const bool new_artifact = false) {
    plan.viewport = ClampViewport(plan.viewport, candidate.order.matching_count);
    ChooseGallery(plan);
    candidate.order = algorithm.Visible(plan.viewport, &candidate);
    return Render(runtime, algorithm, plan, generation, &candidate, stop, new_artifact);
  }

  /// Preserves exclusive work and cancellation across delayed runtime admission.
  struct PendingDiscrete final {
    /// Runs the admitted dataset or order operation after output reservation.
    detail::VisualRuntimeOwner::Work work;
    /// Settles control state if queued work is withdrawn before execution.
    std::function<void()> cancellation;
    /// Requests runtime replacement before executing this operation.
    bool reconstruct = false;
  };

  /// Submits exclusive work with a separate cancellation and reconstruction boundary.
  [[nodiscard]] bool SubmitDiscrete(PendingDiscrete pending) {
    auto cancellation = pending.cancellation;
    const auto reconstruct = pending.reconstruct;
    return worker_.SubmitDiscrete(
        [this, pending = std::move(pending)](auto& runtime, auto stop) mutable {
          return RunDiscrete(runtime, stop, std::move(pending));
        },
        std::move(cancellation), reconstruct);
  }

  /// Defers work behind active display demand or restores prior state if admission fails.
  [[nodiscard]] ExploreSnapshot QueueAdmitted(detail::VisualRuntimeOwner::Work work,
                                              ExploreSnapshot prior, bool reconstruct = false) {
    PendingDiscrete pending{
      .work = std::move(work),
      .cancellation =
          [this] {
            auto publication = FinalizeQueuedCancellation();
            if (publication)
              publication();
          },
      .reconstruct = reconstruct,
    };
    if (desired_) {
      pending_discrete_ = std::move(pending);
    } else if (!SubmitDiscrete(std::move(pending))) {
      state_ = std::move(prior);
      throw contracts::BusyError("Explore is busy");
    }
    return state_;
  }

  /// Reserves output before exclusive work and parks uncancelled requests on receiver pressure.
  [[nodiscard]] detail::VisualRuntimeOwner::Notification RunDiscrete(
      mmltk::frameworks::gpu::SystemImageRuntime& runtime, const std::stop_token stop,
      PendingDiscrete pending) {
    mmltk::frameworks::gpu::SystemImageRuntime::CompletedOutput baseline;
    reserved_output_ = worker_.TryAcquireOutput(runtime, baseline);
    if (!reserved_output_.valid()) {
      {
        std::scoped_lock lock(mutex_);
        if (!state_.busy) {
          worker_.SetOutputRetry(false);
          return {};
        }
        if (!stop.stop_requested() && !state_.cancellation_requested) {
          pending_discrete_ = std::move(pending);
          return {};
        }
      }
      worker_.SetOutputRetry(false);
      return FinalizeQueuedCancellation();
    }
    try {
      auto notification = pending.work(runtime, stop);
      reserved_output_ = {};
      return notification;
    } catch (...) {
      reserved_output_ = {};
      throw;
    }
  }

  /// Combines the runtime inputs sampled at the beginning of admitted work.
  struct Execution final {
    /// Freezes render choices and demand identity from current controller observations.
    ExploreRenderPlan requested;
    /// Captures dataset execution preferences and their version for finalization.
    ExploreSettingsCandidate settings;
    /// Reports the number of processing workers assigned to this operation.
    std::size_t nproc;
  };

  /// Activates demand and samples rendering and settings facts under lock.
  [[nodiscard]] Execution BeginExecution(const std::uint64_t generation) {
    std::scoped_lock lock(mutex_);
    latest_generation_->publish(generation);
    return {
      .requested = make_render_plan(state_, augmentation_config_, state_.dataset.identity,
                                    generation, scroll_direction_),
      .settings = settings_system_.explore_settings_candidate(),
      .nproc = state_.nproc,
    };
  }

  /// Chooses detail dimensions or grows a bounded atlas for the current card geometry.
  [[nodiscard]] VisualExtent ProductExtent(ExploreAlgorithm& algorithm,
                                           const ExploreRenderPlan& plan) {
    if (plan.mode != ExploreMode::Gallery)
      return algorithm.DetailExtent(plan);
    const auto side = explore_atlas_card_extent(plan.viewport);
    std::uint32_t maximum_height;
    {
      std::scoped_lock lock(mutex_);
      maximum_height = state_.maximum_atlas_extent.height;
    }
    const auto maximum = plan.viewport.MaximumRows(maximum_height);
    const auto rows = std::min(std::bit_ceil(plan.viewport.row_count), maximum);
    if (atlas_columns_ != plan.viewport.columns || atlas_side_ != side)
      atlas_rows_ = 0U;
    atlas_columns_ = plan.viewport.columns;
    atlas_side_ = side;
    atlas_rows_ = std::max(atlas_rows_, rows);
    return {plan.viewport.extent.width, atlas_rows_ * side};
  }

  /// Clips rows to the matching population, retaining one row for an empty order.
  [[nodiscard]] ExploreViewport ClampViewport(ExploreViewport viewport,
                                              const std::uint32_t matching_count) const {
    const auto card_extent = explore_atlas_card_extent(viewport);
    const auto rows = matching_count == 0U
                          ? 1U
                          : static_cast<std::uint32_t>((static_cast<std::uint64_t>(matching_count) +
                                                        viewport.columns - 1U) /
                                                       viewport.columns);
    viewport.first_row = std::min(viewport.first_row, rows - 1U);
    viewport.row_count = std::min(viewport.row_count, rows - viewport.first_row);
    viewport.extent.height = card_extent * viewport.row_count;
    ValidateViewport(viewport);
    return viewport;
  }

  /// Allocates a nonzero permutation seed while reserving zero for sequential ordering.
  [[nodiscard]] std::uint64_t NextShuffleSeed() {
    auto seed = next_shuffle_seed_++;
    if (seed == 0U)
      seed = next_shuffle_seed_++;
    return seed;
  }

  /// Uses zero for sequential order and preserves explicit shuffle seeds unless rerolled.
  [[nodiscard]] std::uint64_t ResolveSeed(const ExploreFilter& filter, const bool reroll) {
    if (filter.order == ExploreOrder::Sequential)
      return 0U;
    return !reroll && filter.shuffle_seed != 0U ? filter.shuffle_seed : NextShuffleSeed();
  }

  /// Rejects gallery requests exceeding square geometry, item or device texture limits.
  void ValidateViewport(const ExploreViewport& viewport) const {
    if (viewport.Capacity({settings_.maximum_width, settings_.maximum_height}) !=
        ExploreViewportOutcome::Ready)
      throw contracts::InvalidIntentError(
          "Explore viewport is outside the configured device bounds");
  }

  /// Rejects exclusive work during closure or another busy operation.
  void RequireIdle() const {
    if (closing_ || state_.busy)
      throw contracts::BusyError("Explore is busy");
  }

  /// Checks idle admission under the shared controller state lock.
  void GuardIdle() const {
    std::scoped_lock lock(mutex_);
    RequireIdle();
  }

  /// Requires idle state and a valid image from an open dataset.
  void RequireReady() const {
    RequireIdle();
    if (!state_.ready || !state_.frame.valid())
      throw contracts::UnavailableError("Explore is not open");
  }

  /// Marks exclusive work busy and clears cancellation and previous failures.
  void Admit() {
    state_.busy = true;
    state_.cancellation_requested = false;
    state_.failure.clear();
    state_.failure_kind = ExploreFailureKind::None;
    AdvanceRevision();
  }

  /// Issues a unique render generation independently of control revision.
  [[nodiscard]] std::uint64_t ReserveGeneration() {
    // CLEANUP-IGNORE: Explore owns its render-generation frontier separately from its observable snapshot revision.
    return mmltk::common::types::take_monotonic_identity(next_generation_);
  }

  /// Publishes a newly issued generation and returns its demand identity.
  [[nodiscard]] std::uint64_t NextGeneration() {
    latest_generation_->publish(ReserveGeneration());
    return latest_generation_->generation.load(std::memory_order_acquire);
  }

  /// Marks the runtime initialized while publishing its selected generation.
  void ActivateGeneration(const std::uint64_t generation) {
    std::scoped_lock lock(mutex_);
    latest_generation_->publish(generation);
    runtime_initialized_ = true;
  }

  /// Advances the externally observable controller revision with overflow checking.
  void AdvanceRevision() {
    state_.revision = mmltk::common::types::advance_monotonic_identity(state_.revision);
  }

  /// Updates operation settlement while preserving cancellation throughout closure.
  void Complete(ExploreSnapshot& snapshot) const {
    snapshot.busy = closing_;
    snapshot.cancellation_requested = closing_;
    snapshot.revision = mmltk::common::types::advance_monotonic_identity(snapshot.revision);
  }

  /// Installs product facts and settles the snapshot with successful availability.
  void CompleteProduct(ExploreSnapshot& snapshot, const PreparedProduct& product) {
    snapshot.ready = true;
    snapshot.failure.clear();
    snapshot.failure_kind = ExploreFailureKind::None;
    ProjectProduct(snapshot, product);
    Complete(snapshot);
  }

  /// Projects image, document, gallery readiness and label data into the snapshot.
  static void ProjectProduct(ExploreSnapshot& snapshot, const PreparedProduct& product) {
    snapshot.frame = product.frame;
    snapshot.gallery = product.gallery;
    snapshot.document = product.document ? product.document->facts() : VisualDocumentFacts{};
    snapshot.scene =
        product.document ? product.document->scene : contracts::AnnotationSceneContent{};
    snapshot.labels = product.labels;
  }

  /// Settles an admitted operation cancelled before work and prepares its notification.
  [[nodiscard]] detail::VisualRuntimeOwner::Notification FinalizeQueuedCancellation() {
    std::scoped_lock lock(mutex_);
    Complete(state_);
    return ChangedNotification(state_);
  }

  /// Clears browsing facts while preserving export status and configured rendering limits.
  [[nodiscard]] ExploreSnapshot UnavailableSnapshotLocked() const {
    ExploreSnapshot unavailable{};
    unavailable.dataset_export = state_.dataset_export;
    unavailable.revision = state_.revision;
    Complete(unavailable);
    unavailable.nproc = state_.nproc;
    unavailable.maximum_atlas_extent = state_.maximum_atlas_extent;
    return unavailable;
  }

  /// Raises a stream failure if rollback cannot establish physical completion.
  static void RollbackOutput(ExploreAlgorithm& algorithm) {
    if (!algorithm.RollbackOutputPublication()) {
      const auto initiating_failure = std::current_exception();
      auto rollback_failure = std::make_exception_ptr(
          std::runtime_error("Explore candidate rollback could not establish physical completion"));
      throw mmltk::frameworks::gpu::ImageStreamExecutionFailure(
          initiating_failure ? initiating_failure : rollback_failure,
          initiating_failure ? rollback_failure : std::exception_ptr{});
    }
  }

  /// Restores an incumbent product or resets an uncommitted opening after cancellation.
  [[nodiscard]] detail::VisualRuntimeOwner::Notification RollbackOpenCancellation(
      ExploreAlgorithm& algorithm, const bool had_committed_product) {
    if (had_committed_product) {
      return RestoreCommittedProduct(algorithm, {}, false, true);
    }
    RollbackOutput(algorithm);
    algorithm.DiscardCandidate();
    algorithm.Reset();
    std::scoped_lock lock(mutex_);
    return FinalizeUnavailableOpenLocked();
  }

  /// Installs the unavailable snapshot and disables progressive gallery publication.
  [[nodiscard]] detail::VisualRuntimeOwner::Notification FinalizeUnavailableOpenLocked() {
    auto unavailable = UnavailableSnapshotLocked();
    auto notification = ChangedNotification(unavailable);
    state_ = std::move(unavailable);
    active_gallery_generation_ = 0U;
    return notification;
  }

  /// Checks rollback and restores retained display demand with optional operation failure
  /// reporting.
  [[nodiscard]] detail::VisualRuntimeOwner::Notification RestoreCommittedProduct(
      ExploreAlgorithm& algorithm, std::string failure = {}, const bool preserve_busy = false,
      const bool discard_order = false) {
    worker_.SetOutputRetry(false);
    RollbackOutput(algorithm);
    if (discard_order)
      algorithm.DiscardCandidate();
    std::scoped_lock lock(mutex_);
    configured_algorithm_ = nullptr;
    if (!desired_)
      latest_generation_->publish(active_gallery_generation_);
    auto restored = state_;
    restored.render_pending = desired_ != nullptr;
    const bool was_busy = restored.busy;
    Complete(restored);
    if (preserve_busy)
      restored.busy = was_busy;
    detail::VisualRuntimeOwner::Notification notification;
    if (failure.empty()) {
      notification = ChangedNotification(restored);
    } else {
      restored.failure = failure;
      restored.failure_kind = ExploreFailureKind::Operation;
      notification = [this, published = restored, failure = std::move(failure)]() mutable noexcept {
        Publish(ExploreFailed{std::move(published), std::move(failure)});
        ExecutionSettingsChanged();
      };
    }
    state_ = std::move(restored);
    if (active_gallery_generation_ != 0U)
      SubmitGalleryContinuation();
    return notification;
  }

  /// Preserves readable products and finishes deferred retirement before announcing a recoverable
  /// failure.
  void Failed(const std::exception_ptr failure) noexcept {
    worker_.SetOutputRetry(false);
    ExploreSnapshot retained;
    {
      std::scoped_lock lock(mutex_);
      retained = state_;
    }
    const bool retain_product = retained.ready && retained.frame.valid() &&
                                visual_product_matches_frame(retained.frame, worker_.Borrow());
    if (!retain_product) {
      std::scoped_lock lock(mutex_);
      WithdrawCommittedProductsLocked();
    }
    // Releasing the last domain product can complete healthy retirement.
    // Establish admission before publishing the failure that permits reopen.
    const auto reported =
        mmltk::frameworks::gpu::combine_image_failures(failure, worker_.FinishDeferredRetirement());
    auto detail = visual_failure_detail(reported, "Explore GPU worker failed");
    ExploreFailureKind kind = ExploreFailureKind::Operation;
    if (mmltk::frameworks::gpu::find_image_failure<mmltk::frameworks::gpu::GdrTransportUnavailable>(
            reported))
      kind = ExploreFailureKind::SelectedTransportUnavailable;
    ExploreSnapshot failed;
    bool resume_gallery = false;
    {
      std::scoped_lock lock(mutex_);
      if (retain_product) {
        failed = state_;
        Complete(failed);
      } else {
        // CLEANUP-IGNORE: Shared failure formatting and diagnostics are consolidated; Explore alone rebuilds its
        // unavailable snapshot before publishing its typed failure.
        failed = UnavailableSnapshotLocked();
      }
      failed.failure = detail;
      failed.render_pending = false;
      failed.failure_kind =
          kind == ExploreFailureKind::Operation && !runtime_initialized_ && !closing_
              ? ExploreFailureKind::RuntimeInitialization
              : kind;
      state_ = failed;
      pending_discrete_ = {};
      desired_.reset();
      configured_algorithm_ = nullptr;
      if (!retain_product) {
        active_gallery_generation_ = 0U;
        runtime_initialized_ = false;
        committed_selection_ = {};
        export_placement_.reset();
      }
      resume_gallery = retain_product && active_gallery_generation_ != 0U;
    }
    report_visual_worker_failure(diagnostics_, contracts::DiagnosticOwner::Explore,
                                 settings_.device, detail);
    Publish(ExploreFailed{std::move(failed), std::move(detail)});
    if (resume_gallery)
      SubmitGalleryContinuation();
  }

  /// Delivers a typed Explore event through the nonthrowing visual event path.
  template <class Event>
  void Publish(Event event) noexcept {
    publish_visual_event_noexcept(events_, event_type{std::move(event)});
  }

  /// Defers change delivery and subsequent settings reconciliation until worker notification.
  [[nodiscard]] detail::VisualRuntimeOwner::Notification ChangedNotification(
      ExploreSnapshot snapshot) {
    return [this, snapshot = std::move(snapshot)]() mutable noexcept {
      Publish(ExploreChanged{std::move(snapshot)});
      ExecutionSettingsChanged();
    };
  }

  /// Prevents new exclusive admissions until asynchronous unload completes.
  std::atomic_bool closing_{false};
  /// Distinguishes startup failures from errors after successful runtime activation.
  bool runtime_initialized_ = false;
  /// Preserves the admitted source path for settings-driven reconstruction.
  std::string committed_source_;
  /// Determines which partition name to use during export.
  contracts::ExploreDatasetSource committed_split_ = contracts::ExploreDatasetSource::Custom;
  /// Shares the currently committed dataset and order with export admission.
  explore::CompiledExploreSelection committed_selection_;
  /// Provides optional CPU affinity and NUMA policy for export workers.
  std::optional<common::system::ExecutionPolicyRequest> export_placement_;
  /// Signals cancellable export activity until the worker releases publication custody.
  std::stop_source export_stop_{std::nostopstate};
  /// Wakes unload when the export stop source has been retired.
  std::condition_variable export_wake_;
  /// Prevents new exports from starting during worker teardown.
  bool shutting_down_ = false;
  /// Protects final dataset publication against late cancellation requests.
  bool publishing_export_ = false;
  /// Retains active and delivered runs until safe joining outside callbacks.
  std::list<direct::LocalRun> export_workers_;
  /// Records device and loader choices associated with the current runtime.
  std::optional<ExploreSettingsCandidate> runtime_settings_;
  /// Borrows the service providing versioned browsing preferences and persistence.
  SettingsSystem& settings_system_;
  /// Supplies GPU selection and configured atlas size limits.
  VisualDeviceSettings settings_;
  /// Receives browsing updates, export observations and critical failures.
  SystemEventSink<event_type> events_;
  /// Collects optional measurements of tile publication, storage and image identity.
  VisualDiagnosticSink diagnostics_{};
  /// Serializes publication decisions with stop and export state changes.
  std::mutex open_finalization_mutex_;
  /// Protects synchronized browsing state, retained metadata and operation admission.
  mutable std::mutex mutex_;
  /// Combines current demand, publication and export facts for snapshot readers.
  ExploreSnapshot state_;
  /// Tracks the highest committed revision even when reselecting an older cached frame. The counter
  /// persists across load and unload.
  std::uint64_t committed_product_revision_ = 0U;
  /// Advances to the last invalidated product across runtime unloads.
  std::uint64_t withdrawn_through_ = 0U;
  /// Remembers recent vertical movement for directional thumbnail scheduling.
  ExploreScrollDirection scroll_direction_ = ExploreScrollDirection::Forward;
  /// Retains the newest replaceable rendering proposal while existing pixels remain available.
  std::shared_ptr<DesiredRequest> desired_;
  /// Issues unique tickets for distinguishing superseded rendering proposals.
  std::uint64_t desired_work_sequence_ = 0U;
  /// Holds admitted exclusive work behind display demand or output pressure.
  std::optional<PendingDiscrete> pending_discrete_;
  /// Preserves a writable image slot during discrete execution.
  mmltk::frameworks::gpu::SystemImageRuntime::OutputCandidate reserved_output_;
  /// Orders replaceable demand mutations against persistence and exclusive admission.
  std::mutex desired_admission_mutex_;
  /// Shares the current visual document with exact detail readers.
  std::shared_ptr<const VisualDocument> document_;
  /// Caches the settings version accepted by the current browsing state.
  ExploreSettingsCandidate installed_settings_{};
  /// Supplies installed transformation parameters for subsequent image plans.
  mmltk::backend::models::rfdetr::GpuAugmentationConfig augmentation_config_{};
  /// Allocates render generation identities starting at one.
  std::uint64_t next_generation_ = 1U;
  /// Preserves the overlay used to classify native semantic pixel changes.
  ExploreOverlay semantic_overlay_{};
  /// Identifies current native drawing semantics independently of presentation preferences.
  std::uint64_t semantic_identity_ = 0U;
  /// Issues fresh semantic identifiers without recycling failed candidate identities.
  std::uint64_t next_semantic_identity_ = 1U;
  /// Shares demand invalidation with readers independently of controller lifetime.
  const std::shared_ptr<ExploreDemand> latest_generation_ = std::make_shared<ExploreDemand>(0U);
  /// Identifies the progressive gallery eligible to consume completion wakeups.
  std::uint64_t active_gallery_generation_ = 0U;
  /// Tracks the runtime algorithm already configured for gallery notifications.
  ExploreAlgorithm* configured_algorithm_ = nullptr;
  /// Generates nonzero ordering seeds for newly requested permutations.
  std::uint64_t next_shuffle_seed_ = 1U;
  /// Disconnects asynchronous completion callbacks safely during teardown.
  std::shared_ptr<GalleryWakeGate> gallery_wake_;
  /// Retains gallery pixels and readiness while viewing a detail image.
  RetainedProduct retained_gallery_;
  /// Retains selected image pixels and metadata for exact detail reads.
  RetainedProduct retained_detail_;

  /// Returns only withdrawal evidence when retained metadata no longer matches the current frame.
  [[nodiscard]] VisualSourceObservation ObservationLocked(
      const RetainedProduct& retained) const noexcept {
    if (!state_.ready || !retained.metadata || retained.frame != state_.frame)
      return {.withdrawn_through = withdrawn_through_};
    return {.frame = retained.frame,
            .snapshot_revision = retained.observation_revision,
            .withdrawn_through = withdrawn_through_};
  }

  /// Identifies the runtime supplying both cached products without owning it.
  const mmltk::frameworks::gpu::SystemImageRuntime* retained_runtime_ = nullptr;
  /// Records the grid column count for the reusable atlas dimensions.
  std::uint32_t atlas_columns_ = 0U;
  /// Measures the cached square thumbnail side in pixels.
  std::uint32_t atlas_side_ = 0U;
  /// Preserves the highest allocated row requirement for compatible grid geometry.
  std::uint32_t atlas_rows_ = 0U;
  /// Owns serial GPU execution, continuation delivery and runtime retirement.
  detail::VisualRuntimeOwner worker_;
};

ExploreSystem::ExploreSystem(SettingsSystem& settings_system, const VisualDeviceSettings settings,
                             const std::size_t nproc, VisualRuntimeFactory factory,
                             SystemEventSink<event_type> events,
                             const VisualDiagnosticSink diagnostics)
    : impl_(std::make_unique<Impl>(settings_system, settings, nproc, std::move(factory),
                                   std::move(events), diagnostics)) {
}

ExploreSystem::~ExploreSystem() = default;

ExploreSnapshot ExploreSystem::Open(ExploreOpen request) {
  return impl_->Open(std::move(request));
}

void ExploreSystem::UpdateViewport(const ExploreViewportUpdate request) {
  impl_->UpdateViewport(request);
}

std::uint64_t ExploreSystem::LastInteractionGeneration() const {
  return impl_->LastInteractionGeneration();
}

ExploreSnapshot ExploreSystem::UpdateFilter(ExploreFilterUpdate request) {
  return impl_->UpdateFilter(std::move(request));
}

ExploreSnapshot ExploreSystem::UpdateOverlay(const ExploreOverlay request) {
  return impl_->UpdateOverlay(request);
}

ExploreSnapshot ExploreSystem::Reroll() {
  return impl_->Reroll();
}

ExploreSnapshot ExploreSystem::UpdateAugmentation(const ExploreAugmentationUpdate request) {
  return impl_->UpdateAugmentation(request);
}

ExploreSnapshot ExploreSystem::RerollAugmentation() {
  return impl_->RerollAugmentation();
}

ExploreSnapshot ExploreSystem::UpdateDetail(const ExploreDetailUpdate request) {
  return impl_->UpdateDetail(request);
}

ExploreSnapshot ExploreSystem::Select(const ExploreSelect request) {
  return impl_->Select(request);
}

ExploreSnapshot ExploreSystem::Navigate(const ExploreNavigate request) {
  return impl_->Navigate(request);
}

ExploreSnapshot ExploreSystem::CloseDetail() {
  // CLEANUP-IGNORE: Explore facade forwarding preserves its domain-specific CloseDetail endpoint.
  return impl_->CloseDetail();
}

ExploreExportState ExploreSystem::StartExport() {
  return impl_->StartExport();
}

VisualSourceObservation ExploreSystem::ObserveSource() const {
  return impl_->ObserveSource();
}

bool ExploreSystem::VisitImageMetadata(
    const VisualSourceObservation& observation,
    std::function_ref<bool(const ExploreImageMetadata&)> visit) const {
  const auto metadata = impl_->ImageMetadata(observation);
  return metadata && visit(*metadata);
}

ExploreExportState ExploreSystem::CancelExport() {
  return impl_->CancelExport();
}

ExploreSnapshot ExploreSystem::Stop() noexcept {
  // CLEANUP-IGNORE: Explore facade forwarding preserves its typed cancellation snapshot.
  return impl_->Stop();
}

void ExploreSystem::ExecutionSettingsChanged() noexcept {
  impl_->ExecutionSettingsChanged();
}

void ExploreSystem::Shutdown() noexcept {
  impl_->Shutdown();
}

ExploreSnapshot ExploreSystem::snapshot() const {
  return impl_->snapshot();
}

// CLEANUP-IGNORE: Explore forwards its sealed source API to its own owner and the existing shared renderer.
std::optional<ExploreImageMetadata> ExploreSystem::ImageSnapshot(const VisualFrame& frame) const {
  return impl_->ImageSnapshot(frame);
}

mmltk::frameworks::gpu::BorrowedImageProductReadView ExploreSystem::BorrowFrame() const {
  return impl_->BorrowFrame();
}

detail::VisualRuntimeOwner& ExploreSystem::WorkspaceOwner() const noexcept {
  return impl_->worker_;
}
template class VisualWorkspaceProducer<ExploreSystem>;

VisualDocumentRead ExploreSystem::BorrowDocument(const VisualFrame& frame) const {
  return impl_->BorrowDocument(frame);
}
}  // namespace mmltk::controller

namespace mmltk::controller {
void ExploreSystem::Input(WorkspaceMouse mouse) {
  std::scoped_lock lock(impl_->mutex_);
  impl_->input_.Accept(std::move(mouse), visual_source::kind,
                       impl_->worker_.stopped() ? "Explore input is unavailable" : nullptr);
}

void ExploreSystem::SetInputPeer(std::uint64_t epoch) {
  std::scoped_lock lock(impl_->mutex_);
  impl_->input_.SetPeer(epoch);
}
}  // namespace mmltk::controller

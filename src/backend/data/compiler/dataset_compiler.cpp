#include "dataset_compiler.h"
#include <spdlog/spdlog.h>
#include "compiled/compiled_migration.h"
#include "detail/compiled_publication.h"
#include "detail/tensor_compilation.h"
#include "common/io/file_digest.h"
#include "common/io/staging_directory.h"
#include "common/math/checked_arithmetic.h"
#include <optional>
#include "compiled/compiled_block_target.h"
#include <algorithm>
#include "compiled/compiled_object_manifest.h"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include "compiled_file.h"
#include "common/io/file_memory.h"
#include "common/system/cpu_affinity.h"
// CLEANUP-IGNORE: This dataset compiler unit imports the exact storage and system owners it consumes.
import mmltk.common.logging.mmltk_logging;
import mmltk.common.logging.profile_utils;
#include "detail/dataset_compiler_internal.h"
#include "storage/staged_artifact.h"
#include "storage/storage_reservation.h"
#include "storage/compiled_slot_storage.h"
#include "storage/file_work_queue.h"
#include "execution/detail/compile_execution.h"
#include "execution/detail/compile_progress_delivery.h"
#include "execution/detail/compile_workspace.h"

namespace mmltk::backend::data {
/// Hold output file descriptors across compiler writes and verification.
using mmltk::common::io::FileHandle;
/// Resolve the eligible processor set when no explicit domain is supplied.
using mmltk::common::system::allowed_cpu_set;
/// Select which progress updates require delivery and which can be coalesced.
using DeliveryMode = detail::CompileProgressDeliveryMode;

ProgressEstimate estimate_progress(const std::uint64_t completed, const std::uint64_t total,
                                   const std::uint64_t elapsed_seconds) noexcept {
  if (elapsed_seconds == 0U || completed == 0U) {
    return {};
  }
  const std::uint64_t throughput = completed / elapsed_seconds;
  if (completed >= total) {
    return {.remaining_seconds = 0U, .throughput_per_second = throughput};
  }
  const __uint128_t remaining =
      static_cast<__uint128_t>(total - completed) * elapsed_seconds / completed;
  return {.remaining_seconds = remaining > std::numeric_limits<std::uint64_t>::max()
                                   ? std::numeric_limits<std::uint64_t>::max()
                                   : static_cast<std::uint64_t>(remaining),
          .throughput_per_second = throughput};
}

CompileTelemetry::CompileTelemetry() noexcept : started_at_rep_(now_().time_since_epoch().count()) {
}

CompileTelemetry::CompileTelemetry(size_t num_images, CompileProgressObserver observer, Now now)
    : num_images_(num_images),
      observer_(observer),
      now_(now),
      started_at_rep_(now_().time_since_epoch().count()) {
  if (!observer_.report)
    return;
  /// Bind the progress delivery queue to compiler snapshots.
  using Delivery = detail::CompileProgressDelivery<CompileProgress>;
  const bool diagnostic = mmltk::common::logging::enabled(spdlog::level::trace);
  delivery_ = std::make_unique<Delivery>(
      publication_mutex_, [this] { return snapshot(); },
      [this](const CompileProgress& value) { observer_(value); }, Delivery::Failure{},
      diagnostic ? Delivery::Diagnostic{[](const detail::CompileProgressDeliveryCounts& counts) {
        mmltk::common::logging::trace([&](spdlog::logger& log) {
          log.trace(
              "compiler.progress.delivery produced={} materialized={} coalesced={} delivered={} "
              "pending={} high_water={}",
              counts.produced, counts.materialized, counts.coalesced, counts.delivered,
              counts.pending, counts.high_water);
        });
      }}
                 : Delivery::Diagnostic{});
}

CompileTelemetry::~CompileTelemetry() {
  delivery_.reset();
}

void CompileTelemetry::flush() {
  if (delivery_)
    delivery_->flush();
}

CompileProgress CompileTelemetry::snapshot() const noexcept {
  return snapshot(phase_.load(std::memory_order_relaxed));
}

CompileProgress CompileTelemetry::snapshot(DatasetCompilePhase phase) const noexcept {
  const size_t num_images = num_images_.load(std::memory_order_relaxed);
  const size_t label_done = std::min(labels_.done.load(std::memory_order_relaxed), num_images);
  const size_t pixel_done = std::min(pixels_.done.load(std::memory_order_relaxed), num_images);
  const size_t label_active = labels_.active_workers.load(std::memory_order_relaxed);
  const size_t pixel_active = pixels_.active_workers.load(std::memory_order_relaxed);
  if (phase == DatasetCompilePhase::Labels || phase == DatasetCompilePhase::Pixels)
    phase = label_done < num_images ? DatasetCompilePhase::Labels : DatasetCompilePhase::Pixels;
  const auto verified = verified_.load(std::memory_order_relaxed);
  const bool joint = verification_total_.load(std::memory_order_relaxed) != 0;
  const size_t total = directory_steps(num_images, joint);
  const Clock::duration::rep started_at_rep = started_at_rep_.load(std::memory_order_relaxed);
  const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                           now_().time_since_epoch() - Clock::duration{started_at_rep})
                           .count();
  const std::uint64_t elapsed_seconds = elapsed > 0 ? static_cast<std::uint64_t>(elapsed) : 0U;
  const auto images = [num_images](size_t done, bool active, DatasetCompileActivity activity) {
    const bool complete = done == num_images;
    return DatasetCompileTrack{.completed = done,
                               .total = num_images,
                               .total_known = true,
                               .active = active && !complete,
                               .complete = complete,
                               .activity = complete ? DatasetCompileActivity::Complete : activity,
                               .unit = DatasetCompileUnit::Images};
  };
  const auto progress = [&](const size_t done) {
    const ProgressEstimate estimate = estimate_progress(done, total, elapsed_seconds);
    return CompileProgress{
      .done = done,
      .total = total,
      .elapsed_seconds = elapsed_seconds,
      .remaining_seconds = estimate.remaining_seconds,
      .throughput_per_second = estimate.throughput_per_second,
      .phase = phase,
      .tracks = {.acquisition = {.total_known = true,
                                 .complete = true,
                                 .activity = DatasetCompileActivity::Unnecessary,
                                 .unit = DatasetCompileUnit::Bytes},
                 .labels = images(label_done, phase != DatasetCompilePhase::Planning,
                                  DatasetCompileActivity::Preparing),
                 .pixels =
                     images(pixel_done, pixel_active != 0 || phase == DatasetCompilePhase::Pixels,
                            DatasetCompileActivity::Compiling)},
      .active_workers = label_active + pixel_active,
      .dropped_instances = dropped_instances_.load(std::memory_order_relaxed)};
  };
  if (phase == DatasetCompilePhase::Planning) {
    return progress(label_done);
  }
  if (phase == DatasetCompilePhase::Syncing || phase == DatasetCompilePhase::Publishing) {
    CompileProgress complete =
        progress(total - (joint && phase == DatasetCompilePhase::Syncing ? 1U : 0U));
    complete.active_workers = 0U;
    return complete;
  }
  return progress(label_done + pixel_done + verified);
}

void CompileTelemetry::reset(const size_t num_images, size_t prepared, bool tensor) noexcept {
  verified_ = 0;
  verification_total_ = tensor ? num_images : 0;
  labels_.done.store(prepared, std::memory_order_relaxed);
  labels_.active_workers.store(0U, std::memory_order_relaxed);
  pixels_.done.store(0U, std::memory_order_relaxed);
  pixels_.active_workers.store(0U, std::memory_order_relaxed);
  dropped_instances_.store(0U, std::memory_order_relaxed);
  num_images_.store(num_images, std::memory_order_relaxed);
  const Clock::duration::rep started_at_rep = now_().time_since_epoch().count();
  started_at_rep_.store(started_at_rep, std::memory_order_relaxed);
  publish_semantic(DatasetCompilePhase::Planning);
}

void CompileTelemetry::set_dropped_instances(const std::uint64_t count) noexcept {
  dropped_instances_.store(count, std::memory_order_relaxed);
  publish_counter();
}

void CompileTelemetry::publish_semantic(const DatasetCompilePhase phase) noexcept {
  const std::lock_guard lock(publication_mutex_);
  phase_.store(phase, std::memory_order_relaxed);
  if (delivery_)
    delivery_->changed(DeliveryMode::Lifecycle);
}

void CompileTelemetry::publish_counter(bool boundary) noexcept {
  if (!delivery_)
    return;
  const std::lock_guard lock(publication_mutex_);
  delivery_->changed(boundary ? DeliveryMode::Boundary : DeliveryMode::Dirty);
}

/// Share publication ownership and input evidence across the admitted split plan.
struct detail::DirectoryPublication final {
  /// Lock the output and retain the initial source, splits and admitted destinations.
  DirectoryPublication(const DatasetCompilePlan& plan, tensor::Destinations targets)
      : owner(std::in_place, plan.config.output_dir),
        ledger(owner->output()),
        destinations(std::move(targets)),
        source(
            std::filesystem::weakly_canonical(std::filesystem::absolute(plan.config.source_dir))),
        splits(plan.splits),
        sealed(plan.config.layout.format == CompileFormat::Tensor13 ? splits.size() : 0),
        sources(sealed.size()),
        started(sealed.size()) {}

  /// Revalidate the plan and storage, rejecting repeated tensor split admission or a settled
  /// publication.
  void start(const DatasetCompilePlan& plan, std::size_t ordinal,
             const std::filesystem::path& output) {
    const std::lock_guard guard(mutex);
    if (!owner || (!started.empty() && started.at(ordinal)))
      throw std::logic_error("directory tensor publication has already settled");
    if (destinations.options() != plan.config.layout || owner->output() != output ||
        splits != plan.splits ||
        source !=
            std::filesystem::weakly_canonical(std::filesystem::absolute(plan.config.source_dir)))
      throw std::logic_error(
          started.empty() ? "directory layout, splits or paths changed after admission"
                          : "directory tensor layout, splits or paths changed after admission");
    destinations.check();
    if (plan.config.layout.format == CompileFormat::Legacy12) {
      owner->check();
      return;
    }
    owner->prepare_directory();
    started[ordinal] = true;
  }

  /// Keep the publication lock until the output transaction settles.
  std::optional<PublicationLock> owner;
  /// Account for storage reservations against the selected output.
  StorageReservationPool ledger;
  /// Own the checked member targets shared by all splits.
  tensor::Destinations destinations;
  /// Preserve the canonical input location for admission comparisons.
  const std::filesystem::path source;
  /// Remember the initial split order and declared populations.
  const std::vector<DatasetCompileSplitPlan> splits;
  /// Serialize publication state changes shared across split calls.
  std::mutex mutex;
  /// Retain each completed tensor journal until the generation is ready.
  std::vector<StagedArtifact> sealed;
  /// Keep ordered pixel sources beside the corresponding sealed journal.
  std::vector<TensorPixelSources> sources;
  /// Prevent a second writer from starting the same tensor partition.
  std::vector<bool> started;
};

DatasetCompilePlan DatasetCompiler::prepare(
    CompilerConfig config, const std::vector<std::string>& splits,
    const mmltk::common::concurrency::CancellationObservation cancellation,
    CompiledPublicationDirectory* staging) {
  mmltk::backend::imaging::resample::RgbImageResizer::require_method(config.resize_method);
  mmltk::common::logging::ScopedProfile profile{"compiler.prepare"};
  if (splits.empty()) {
    throw std::runtime_error("dataset compile plan requires at least one split");
  }
  if (const auto valid = validate_compiler_config(config); !valid) {
    throw std::runtime_error(std::string(compiler_config_validation_message(valid.error())));
  }
  if (config.worker_cpus.empty()) {
    config.worker_cpus = allowed_cpu_set();
  }
  if (config.worker_cpus.empty()) {
    throw std::runtime_error("dataset compilation requires at least one allowed CPU");
  }
  detail::protect_compilation_paths(config.source_dir, config.output_dir);
  if (config.layout.format == CompileFormat::Legacy12 &&
      std::filesystem::exists(std::filesystem::path(config.output_dir) / tensor::coordinator_name))
    throw std::runtime_error("legacy compilation cannot replace a tensor split");
  compiler_internal::DatasetScan scan =
      compiler_internal::scan_dataset(config, splits, cancellation);
  DatasetCompilePlan plan;
  plan.config = std::move(config);
  plan.class_catalog = std::move(scan.class_catalog);
  plan.source_category_base = scan.source_category_base;
  plan.splits = std::move(scan.splits);
  auto targets = staging ? staging->take_destinations(plan.config.output_dir, plan.config.layout)
                         : tensor::Destinations(plan.config.layout);
  if (plan.config.layout.format == CompileFormat::Tensor13) {
    std::uint64_t images{};
    for (const auto& split : plan.splits) {
      (void)tensor::split_id(split.split);
      images = common::math::checked_add(images, split.image_count, "tensor image count overflow");
    }
    const auto stride = sizeof(float) * 3ULL * plan.config.target_width * plan.config.target_height;
    detail::protect_destinations(targets, plan.config.output_dir);
    detail::protect_destinations(targets, plan.config.source_dir);
    const auto catalog = encode_compiled_catalog(plan.class_catalog);
    const auto semantics = tensor::encode_semantics(plan.class_catalog);
    const auto minimum = tensor::Manifest::minimum_bytes(targets, catalog.size(), semantics.size(),
                                                         plan.splits.size(), images, stride);
    if (minimum > plan.config.layout.byte_budget)
      throw detail::InsufficientStorage(
          "tensor indexes, pixels and controls exceed the object budget");
  }
  if (staging || plan.config.layout.format == CompileFormat::Tensor13) {
    plan.publication = std::make_shared<detail::DirectoryPublication>(plan, std::move(targets));
    if (staging && !common::io::same_staged_node(plan.publication->owner->directory(),
                                                 staging->check_staging(), "."))
      throw std::runtime_error("private Directory publication changed during admission");
  }
  return plan;
}

std::optional<common::io::FileSnapshot> DatasetCompiler::compile(
    const DatasetCompilePlan& plan, const size_t split_index, CompileTelemetry* const telemetry,
    const mmltk::common::concurrency::CancellationObservation cancellation) {
  mmltk::common::logging::ScopedProfile profile{"compiler.total"};
  if (split_index >= plan.splits.size()) {
    throw std::runtime_error("dataset compile split index is out of range");
  }
  CompilerConfig effective_config = plan.config;
  effective_config.split = plan.splits[split_index].split;
  if (const auto valid = validate_compiler_config(effective_config); !valid) {
    throw std::runtime_error(std::string(compiler_config_validation_message(valid.error())));
  }
  compiler_internal::check_compilation_cancelled(cancellation);
  const std::filesystem::path split_dir =
      std::filesystem::path(effective_config.source_dir) / effective_config.split;
  const auto out_dir = detail::publication_path(effective_config.output_dir);
  std::optional<detail::PublicationLock> legacy;
  if (plan.publication)
    plan.publication->start(plan, split_index, out_dir);
  else {
    if (effective_config.layout.format != CompileFormat::Legacy12)
      throw std::logic_error("directory tensor destinations were not admitted");
    legacy.emplace(out_dir);
    legacy->prepare_directory();
  }
  const bool joint = effective_config.layout.format == CompileFormat::Tensor13;
  const uint32_t width = effective_config.target_width;
  const uint32_t height = effective_config.target_height;
  const uint32_t channels = 3;
  const size_t image_stride = static_cast<size_t>(channels) * height * width * sizeof(float);
  const int configured_workers = compiler_internal::resolve_num_workers(
      effective_config.num_workers, std::span<const int>(effective_config.worker_cpus));
  const auto worker_cpus = std::span<const int>(effective_config.worker_cpus)
                               .first(static_cast<std::size_t>(configured_workers));
  mmltk::common::logging::profile_set_value("compiler.num_workers",
                                            static_cast<std::size_t>(configured_workers));
  const auto& class_catalog = plan.class_catalog;
  const auto catalog_bytes = encode_compiled_catalog(class_catalog);
  if (class_catalog.empty() || plan.source_category_base > 1U)
    throw std::runtime_error("invalid generic compile catalog");
  const uint32_t num_images = plan.splits[split_index].image_count;
  mmltk::common::logging::profile_set_value("compiler.num_images", num_images);
  mmltk::common::logging::profile_set_value("compiler.image_stride_bytes", image_stride);
  if (telemetry != nullptr) {
    std::size_t total = num_images, prepared = 0;
    if (joint) {
      total = 0;
      const std::lock_guard guard(plan.publication->mutex);
      for (std::size_t i = 0; i < plan.splits.size(); ++i) {
        total += plan.splits[i].image_count;
        if (!plan.publication->sealed.at(i).path().empty())
          prepared += plan.splits[i].image_count;
      }
    }
    if (!prepared || telemetry->verification_total_.load() != total ||
        telemetry->labels_.done.load() != prepared) {
      telemetry->reset(total, prepared, joint);
      telemetry->publish_semantic(DatasetCompilePhase::Labels);
      telemetry->publish_semantic(DatasetCompilePhase::Pixels);
    }
  }
  compiler_internal::ProgressCounter label_progress{
    telemetry, compiler_internal::ProgressCounter::Stage::kLabels};
  compiler_internal::ProgressCounter pixel_progress{
    telemetry, compiler_internal::ProgressCounter::Stage::kPixels};
  mmltk::common::logging::debug([&](spdlog::logger& log) {
    log.debug("[compile] {}: {} images, {} shared workers, target {}x{}, stride={} bytes/img",
              effective_config.split, num_images, configured_workers, width, height, image_stride);
  });
  FileLayout layout;
  {
    mmltk::common::logging::ScopedProfile layout_profile{"compiler.compute_file_layout"};
    layout = compute_file_layout(num_images, image_stride, catalog_bytes.size());
  }
  mmltk::common::logging::debug([&](spdlog::logger& log) {
    log.debug("[compile] Pixel layout: pixel_offset={} ({:.1f} MB aligned), pixels={:.2f} GB",
              layout.data_offset, static_cast<double>(layout.data_offset) / (1024.0 * 1024.0),
              static_cast<double>((static_cast<std::size_t>(num_images) * image_stride)) /
                  (1024.0 * 1024.0 * 1024.0));
  });
  const std::filesystem::path out_path = out_dir / (effective_config.split + ".bin");
  const auto scratch =
      joint ? plan.publication->destinations.journal(split_index, out_path,
                                                     plan.publication->owner->directory())
            : tensor::Destinations::Journal{
                out_path, plan.publication ? plan.publication->owner->directory() : -1};
  detail::StorageReservationPool destination(
      scratch.path, {}, plan.publication ? &plan.publication->ledger : nullptr);
  auto staged =
      detail::StagedArtifact::create(destination, scratch.path, 0, "directory compiled staging",
                                     ".tmp.XXXXXX", 0644, scratch.directory);
  detail::CompiledSlotStorage storage(staged, layout,
                                      joint ? &plan.publication->sources.at(split_index) : nullptr);
  constexpr std::array classes{detail::CompileWorkClass::Extraction,
                               detail::CompileWorkClass::Annotations,
                               detail::CompileWorkClass::Pixels, detail::CompileWorkClass::Output};
  const auto label_window =
      compiler_internal::DirectoryLabels::resources(
          2048, compiler_internal::directory_line_window,
          detail::CompiledLabelWorkspace::initial_capacity, class_catalog.has_keypoints())
          .bytes;
  detail::CompileExecutionLimits limits;
  limits.workspace_plan =
      std::make_shared<detail::CompileWorkspacePlan>(detail::compile_workspace_plan(
          static_cast<std::size_t>(configured_workers),
          {width, height, effective_config.resize_mode, effective_config.perceptual_downscale,
           effective_config.resize_method},
          classes, {label_window, label_window}, 0, compiler_internal::directory_encoded_window));
  detail::CompileExecutionObserver observer;
  if (effective_config.observation && effective_config.observation->execution)
    observer = {effective_config.observation->execution_demand,
                [&](std::string_view event, const detail::CompileExecutionSnapshot& snapshot) {
                  effective_config.observation->execution(effective_config.observation->context,
                                                          event, snapshot);
                }};
  detail::CompileExecution execution(
      static_cast<std::size_t>(configured_workers), worker_cpus, limits, cancellation,
      std::move(observer),
      std::make_exception_ptr(std::runtime_error("dataset compilation cancelled")));
  auto output = execution.open_class(detail::CompileWorkClass::Output);
  detail::FileWorkQueue files(
      execution, std::max<std::size_t>(2, static_cast<std::size_t>(configured_workers) * 2),
      std::min<std::size_t>(2, execution.workers()));
  auto label_blocks = compiler_internal::compile_directory_images(
      split_dir, num_images, effective_config, class_catalog, plan.source_category_base, storage,
      execution, files, telemetry ? &label_progress : nullptr,
      telemetry ? &pixel_progress : nullptr, cancellation);
  if (telemetry)
    telemetry->set_dropped_instances(label_blocks.dropped_instances);
  compiler_internal::check_compilation_cancelled(cancellation);
  files.join();
  storage.quiesce();
  layout = storage.layout();
  if (telemetry && !joint)
    telemetry->publish_semantic(DatasetCompilePhase::Finalizing);
  files
      .submit({.work =
                   [&] {
                     mmltk::common::logging::debug([&](spdlog::logger& log) {
                       log.debug(
                           "[compile] Layout: total={:.2f} GB",
                           static_cast<double>(layout.total_size) / (1024.0 * 1024.0 * 1024.0));
                     });
                     const FileHeader header = make_file_header(
                         FileHeaderInputs{
                           num_images,
                           width,
                           height,
                           channels,
                           label_blocks.max_instances_per_image,
                           image_stride,
                           effective_config.resize_mode,
                         },
                         class_catalog.names(), layout);
                     compiler_internal::check_compilation_cancelled(cancellation);
                     storage.seal(
                         header, catalog_bytes, label_blocks.index, cancellation,
                         [&] {
                           compiler_internal::check_compilation_cancelled(cancellation);
                           if (telemetry && !joint)
                             telemetry->publish_semantic(DatasetCompilePhase::Syncing);
                         },
                         [&] { compiler_internal::check_compilation_cancelled(cancellation); });
                   }})
      .wait();
  compiler_internal::check_compilation_cancelled(cancellation);
  std::optional<common::io::FileSnapshot> produced;
  if (joint) {
    auto& publication = *plan.publication;
    std::optional<tensor::Destinations> targets;
    std::vector<detail::StagedArtifact> sealed;
    {
      const std::lock_guard lock(publication.mutex);
      if (publication.sealed.size() != plan.splits.size() ||
          !publication.sealed[split_index].path().empty())
        throw std::logic_error("split already sealed");
      publication.sealed[split_index] = std::move(staged);
      if (std::ranges::any_of(publication.sealed,
                              [](const auto& artifact) { return artifact.path().empty(); }))
        return {};
      sealed = std::move(publication.sealed);
      targets.emplace(std::move(publication.destinations));
    }
    std::vector<detail::SealedTensorSplit> inputs;
    inputs.reserve(sealed.size());
    for (std::size_t i = 0; i < sealed.size(); ++i)
      inputs.push_back({publication.splits[i].split, sealed[i], publication.sources[i]});
    detail::TensorWorkers workers{execution, files};
    const auto* hooks = effective_config.observation;
    if (hooks && hooks->pixel)
      workers.observe = [&](auto slot, const auto&, const auto& observation) {
        hooks->pixel(hooks->context, slot, observation);
      };
    if (hooks && hooks->task)
      workers.task = [&](auto slot, bool done) {
        hooks->task(hooks->context, detail::CompileTaskKind::Pixels, slot, done);
      };
    if (telemetry) {
      workers.completed = [&] {
        pixel_progress.add_completed(1);
      };
      workers.progress.verified = [&](std::uint64_t done, std::uint64_t slots) {
        if (!slots)
          return;
        telemetry->verified_ = done * telemetry->verification_total_.load() / slots;
        telemetry->publish_counter(done == slots);
      };
    }
    const auto before_commit = [&] {
      detail::protect_compilation_paths(effective_config.source_dir, out_dir);
      if (telemetry) {
        telemetry->publish_semantic(DatasetCompilePhase::Finalizing);
        telemetry->publish_semantic(DatasetCompilePhase::Syncing);
        telemetry->flush();
      }
    };
    produced = detail::compile_tensor(inputs,
                                      {*publication.owner, *targets, publication.ledger, workers,
                                       before_commit, [](const TensorPublication&) {}},
                                      cancellation)
                   .coordinator;
    if (telemetry) {
      telemetry->publish_semantic(DatasetCompilePhase::Publishing);
      telemetry->flush();
    }
    sealed.clear();
    const std::lock_guard lock(publication.mutex);
    publication.owner.reset();
  } else {
    if (telemetry) {
      telemetry->publish_semantic(DatasetCompilePhase::Publishing);
      telemetry->flush();
    }
    compiler_internal::check_compilation_cancelled(cancellation);
    detail::protect_compilation_paths(effective_config.source_dir, out_dir);
    if (std::filesystem::exists(out_dir / tensor::coordinator_name) ||
        std::filesystem::is_symlink(out_path))
      throw std::runtime_error("legacy compilation cannot replace a tensor or linked split");
    (plan.publication ? *plan.publication->owner : *legacy).check();
    staged.publish(out_path, cancellation, detail::StagedArtifact::Publication::DurableReplace,
                   !plan.publication);
  }
  mmltk::common::logging::debug([&](spdlog::logger& log) {
    log.debug("[compile] Written {} ({:.2f} GB)", out_path.string(),
              static_cast<double>(layout.total_size) / (1024.0 * 1024.0 * 1024.0));
  });
  return produced;
}
}  // namespace mmltk::backend::data

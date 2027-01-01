#include "backend/data/compiled/compiled_object_manifest.h"
#include "backend/data/compiled/compiled_migration.h"
#include "artifact_store.h"
#include <curl/curl.h>
#include "frameworks/process/subprocess_utils.h"
#include "common/io/file_memory.h"
#include "common/io/poll.h"
#include "pch_json.h"
#include "pch_linux.h"
#include "common/io/file_digest.h"
#include "pch_std.h"
#include "backend/data/benchmark/benchmark_dataset_compiler.h"
#include "backend/data/compiled/compiled_file_utils.h"
#include "backend/data/compiled/compiled_format.h"
#include "backend/data/compiler/dataset_compiler.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "backend/models/rfdetr/contract/class_layout.h"
#include "backend/models/rfdetr/contract/encoder_pretraining.h"
#include "common/io/path_publication.h"
#include "common/io/staging_directory.h"
#include "common/system/cpu_affinity.h"
#include "common/system/runtime_paths.h"
#include "controller/contracts/settings/gui_settings_mutation.h"

namespace mmltk::controller::services {
/// Controller-facing types used to bound progress and inspection results.
namespace contracts = mmltk::controller::contracts;

std::expected<ArtifactCompileRequest, ArtifactCompileMaterializationError>
materialize_artifact_compile(
    const mmltk::controller::contracts::GuiSettingsState& settings) noexcept {
  const auto refusal = [](const std::string_view detail) {
    return std::unexpected{ArtifactCompileMaterializationError{
      .detail = mmltk::controller::contracts::bounded_artifact_detail(detail)}};
  };
  if (!mmltk::controller::contracts::gui_settings_valid(settings))
    return refusal("invalid settings");
  const auto& train = settings.workflows.train;
  ArtifactCompileRequest request{
    .source = train.dataset_source_dir,
    .output = train.compiled_dataset_dir,
    .preset = train.request.preset_name,
    .resolution = static_cast<std::uint32_t>(train.request.resolution),
    .overwrite = train.overwrite_compiled_dataset,
    .benchmark_selection = train.benchmark_selection,
    .perceptual_downscale = train.compile_perceptual_downscale,
    .resize_mode = train.compile_resize_mode,
    .resize_method = train.compile_resize_method,
    .layout = train.compile_output.format == mmltk::backend::data::CompileFormat::Tensor13
                  ? train.compile_output
                  : mmltk::backend::data::CompileOutputOptions{}};
  if (request.layout.format == backend::data::CompileFormat::Tensor13) {
    try {
      const auto* root = std::getenv("MMLTK_COMPILE_HOST_ROOT");
      for (auto& destination : request.layout.destinations) {
        const std::filesystem::path path(destination);
        if (path.empty() || path.lexically_normal() != path)
          return refusal("invalid tensor destination");
        if (request.layout.backend == backend::data::CompileBackend::RawRegion) {
          if (path.parent_path() != "/dev" ||
              !path.filename().string().starts_with("mmltk-nvme-") ||
              path.filename() == "mmltk-nvme-admit")
            return refusal("select an enrolled raw endpoint");
        } else if (root && std::string_view(root) == "/host") {
          if (destination == "/dev" || destination.starts_with("/dev/") ||
              destination == "/host/dev" || destination.starts_with("/host/dev/"))
            return refusal("tensor file destinations require a directory outside /dev");
          if (!path.is_absolute())
            destination = std::filesystem::absolute(path).string();
          else if (!destination.starts_with("/host/"))
            destination = "/host" + destination;
        }
      }
    } catch (...) {
      return refusal("cannot resolve tensor destination");
    }
  }
  request.kind = train.compile_benchmark_dataset_override ? ArtifactCompileKind::Benchmark
                                                          : ArtifactCompileKind::Directory;
  if (!request.valid())
    return refusal("invalid dataset compile settings");
  return request;
}

namespace {
/// Clamp native item counts to the unsigned 64-bit progress representation.
[[nodiscard]] std::uint64_t bounded_u64_count(const std::size_t value) noexcept {
  return static_cast<std::uint64_t>(
      std::min(value, static_cast<std::size_t>(std::numeric_limits<std::uint64_t>::max())));
}

/// Copy only the activity bytes permitted by the progress contract.
[[nodiscard]] std::string bounded_progress_text(const std::string_view value) {
  return std::string{value.substr(0U, contracts::kArtifactProgressTextCapacity)};
}
}  // namespace

contracts::ArtifactProgress project_artifact_progress(
    const mmltk::backend::data::CompileProgress& value) {
  return {.phase = value.phase,
          .activity = std::string{mmltk::backend::data::dataset_compile_phase_label(value.phase)},
          .completed = bounded_u64_count(value.done),
          .total = bounded_u64_count(value.total),
          .elapsed_seconds = value.elapsed_seconds,
          .remaining_seconds = value.remaining_seconds,
          .throughput_per_second = value.throughput_per_second,
          .dropped_instances = value.dropped_instances,
          .tracks = value.tracks};
}

contracts::ArtifactProgress project_artifact_progress(
    const mmltk::backend::data::BenchmarkCompileProgress& value) {
  std::string activity = value.activity;
  for (const auto& source : value.sources) {
    if (value.current_source == source.source) {
      const auto source_name = mmltk::backend::data::benchmark_source_label(source.source);
      activity =
          std::string{source_name} + " · " + (source.activity.empty() ? activity : source.activity);
      break;
    }
  }
  const mmltk::backend::data::ProgressEstimate estimate = mmltk::backend::data::estimate_progress(
      value.completed, value.total, value.activity_elapsed_seconds);
  return {.phase = value.phase,
          .activity = bounded_progress_text(activity),
          .completed = value.completed,
          .total = value.total,
          .elapsed_seconds = value.activity_elapsed_seconds,
          .remaining_seconds = estimate.remaining_seconds,
          .throughput_per_second = estimate.throughput_per_second,
          .projected_output_bytes = value.projected_output_bytes,
          .dropped_instances = value.dropped_instances,
          .quarantined_images = value.quarantined_images,
          .tracks = value.tracks,
          .sources = value.sources};
}

namespace {
/// Routes physical compilation to the backend selected by the artifact store.
class RuntimeArtifactCompilerOperations final : public ArtifactCompilerOperations {
private:
  /// Prepare benchmark output in staging while adapting cancellation, progress and trace callbacks.
  std::optional<common::io::FileSnapshot> compile_benchmark(
      const ArtifactCompileRequest& request, backend::data::CompiledPublicationDirectory& staging,
      const mmltk::common::concurrency::CancellationObservation cancellation,
      const ArtifactProgressObserver progress,
      const ArtifactBenchmarkTraceObserver trace) const override {
    mmltk::backend::data::BenchmarkCompilerConfig configuration;
    configuration.selection = request.benchmark_selection;
    configuration.output_dir = staging.path();
    configuration.publication_dir = staging.output();
    configuration.resolution = request.resolution;
    backend::data::apply_compile_options(configuration, request);
    configuration.overwrite = true;
    configuration.cancel_requested = cancellation;
    if (progress.report != nullptr) {
      configuration.progress =
          [progress](const mmltk::backend::data::BenchmarkCompileProgress& update) {
            progress(project_artifact_progress(update));
          };
    }
    if (trace.report != nullptr) {
      configuration.trace = {trace.selection, [trace](const std::string_view event,
                                                      const std::string_view json_fields) noexcept {
                               trace(event, json_fields);
                             }};
    }
    return mmltk::backend::data::compile_benchmark_dataset(std::move(configuration), &staging);
  }

  /// Compile selected splits into staging and flush per-split telemetry before releasing its
  /// borrowed observer.
  std::optional<common::io::FileSnapshot> compile_directory(
      const ArtifactCompileRequest& request, backend::data::CompiledPublicationDirectory& staging,
      const mmltk::common::concurrency::CancellationObservation cancellation,
      const ArtifactProgressObserver progress) const override {
    const auto& source = request.source;
    std::array<std::string, contracts::kArtifactSplitCapacity> split_names{};
    std::size_t split_count = 0U;
    if (cancellation.requested())
      return {};
    for (const auto& entry : std::filesystem::directory_iterator(source)) {
      if (cancellation.requested())
        return {};
      if (!entry.is_directory())
        continue;
      if (cancellation.requested())
        return {};
      if (split_count == split_names.size())
        throw std::runtime_error(
            "artifact source split count is outside the fixed protocol capacity");
      split_names[split_count++] = entry.path().filename().string();
    }
    if (cancellation.requested())
      return {};
    if (split_count == 0U)
      throw std::runtime_error(
          "artifact source split count is outside the fixed protocol capacity");
    const std::span populated_splits{split_names.data(), split_count};
    std::ranges::sort(populated_splits);
    if (cancellation.requested())
      return {};
    std::vector<std::string> splits;
    splits.reserve(split_count);
    splits.insert(splits.end(), populated_splits.begin(), populated_splits.end());
    mmltk::backend::data::CompilerConfig configuration;
    configuration.source_dir = source.string();
    configuration.output_dir = staging.path().string();
    backend::data::apply_compile_options(configuration, request);
    configuration.target_width = request.resolution;
    configuration.target_height = request.resolution;
    configuration.worker_cpus = mmltk::common::system::allowed_cpu_set();
    auto plan = mmltk::backend::data::DatasetCompiler::prepare(std::move(configuration), splits,
                                                               cancellation, &staging);
    std::optional<common::io::FileSnapshot> produced;
    for (std::size_t split = 0; split != plan.splits.size(); ++split) {
      if (progress.report == nullptr) {
        produced =
            mmltk::backend::data::DatasetCompiler::compile(plan, split, nullptr, cancellation);
        continue;
      }
      mmltk::backend::data::CompileTelemetry telemetry{
        plan.splits[split].image_count,
        {.context = const_cast<ArtifactProgressObserver*>(&progress),
         .report = [](void* context, const mmltk::backend::data::CompileProgress& update) noexcept {
           (*static_cast<const ArtifactProgressObserver*>(context))(
               project_artifact_progress(update));
         }}};
      produced =
          mmltk::backend::data::DatasetCompiler::compile(plan, split, &telemetry, cancellation);
      telemetry.flush();  // Retire this split's observer before its captures and terminal state.
      if (cancellation.requested())
        return {};
    }
    return produced;
  }
};

/// Process-lifetime implementation used when compiler operations are not injected.
const RuntimeArtifactCompilerOperations kRuntimeArtifactCompilerOperations;

/// Return incompatible status with empty splits and a bounded explanation.
[[nodiscard]] mmltk::controller::contracts::ArtifactInspection rejected_inspection(
    const std::string_view detail) {
  return {.compatible = false,
          .splits = {},
          .detail = mmltk::controller::contracts::bounded_artifact_detail(detail)};
}

/// Check nonempty preset and optional paths against reflected byte limits and return the first
/// problem.
[[nodiscard]] std::optional<std::string_view> invalid_artifact_input(
    const std::string_view preset, const std::filesystem::path* const source = nullptr,
    const std::filesystem::path* const output = nullptr) {
  if (preset.empty() || preset.size() > contracts::kArtifactPresetCapacity)
    return "artifact preset exceeds reflected capacity";
  if (source != nullptr &&
      (source->empty() || source->native().size() > contracts::kArtifactPathCapacity)) {
    return "artifact source path exceeds reflected capacity";
  }
  if (output != nullptr &&
      (output->empty() || output->native().size() > contracts::kArtifactPathCapacity)) {
    return "artifact output path exceeds reflected capacity";
  }
  return std::nullopt;
}

/// Reject missing geometry, empty catalogs or paths outside the inspection budget.
[[nodiscard]] std::optional<std::string_view> invalid_inspected_split(
    const mmltk::backend::data::CompiledDatasetInfo& info) {
  const std::string path = info.path.string();
  if (path.empty() || path.size() > contracts::kArtifactPathCapacity)
    return "compiled artifact path exceeds the reflected protocol capacity";
  if (info.image_count == 0U || info.width == 0U || info.height == 0U || info.channels == 0U) {
    return "compiled artifact has invalid image geometry";
  }
  if (!info.class_catalog || info.class_catalog->empty())
    return "compiled artifact class catalog is empty";
  return std::nullopt;
}

/// Check selected splits against the preset, square RGB geometry and matching class catalogs,
/// optionally retaining the inspected tensor object.
[[nodiscard]] mmltk::controller::contracts::ArtifactInspection inspect_artifact(
    const std::array<std::filesystem::path, contracts::kArtifactSplitCapacity>& paths,
    const std::string_view preset, const std::uint32_t resolution,
    const mmltk::common::concurrency::CancellationObservation cancellation,
    backend::data::CompiledSources& sources,
    std::shared_ptr<const backend::data::tensor::Object>* retained = nullptr) {
  mmltk::controller::contracts::ArtifactInspection result;
  if (const auto invalid = invalid_artifact_input(preset)) {
    return rejected_inspection(*invalid);
  }
  for (const auto& path : paths) {
    if (path.empty())
      continue;
    if (const auto invalid = invalid_artifact_input(preset, &path)) {
      return rejected_inspection(*invalid);
    }
  }
  const auto* catalog = mmltk::backend::models::rfdetr::find_preset_catalog_entry(preset);
  if (catalog == nullptr)
    return rejected_inspection("unknown RF-DETR preset");
  std::shared_ptr<const mmltk::backend::data::catalog::ClassCatalog> classes;
  for (const auto& path : paths) {
    if (path.empty())
      continue;
    if (cancellation.requested())
      return rejected_inspection("artifact inspection cancelled");
    try {
      const auto selection = sources.select(path, cancellation);
      const auto info = selection.inspect();
      if (retained && selection.object())
        *retained = selection.object();
      if (const auto invalid = invalid_inspected_split(info)) {
        return rejected_inspection(*invalid);
      }
      if (info.width != info.height || info.channels != 3U ||
          (resolution != 0U && info.width != resolution)) {
        const auto expected = resolution == 0U
                                  ? std::string{"square RGB (3 channels)"}
                                  : std::to_string(resolution) + "x" + std::to_string(resolution) +
                                        " RGB (3 channels)";
        return rejected_inspection(
            "Compiled dataset is " + std::to_string(info.width) + "x" +
            std::to_string(info.height) + " with " + std::to_string(info.channels) + " channels; " +
            std::string{preset} + " requires " + expected +
            ". Select matching model/dataset settings or recompile for that resolution. File: " +
            path.string());
      }
      if (classes && classes != info.class_catalog && !classes->ordered_equal(*info.class_catalog))
        return rejected_inspection("compiled artifact class catalogs differ");
      classes = info.class_catalog;
      if (result.splits.size() >= contracts::kArtifactSplitCapacity) {
        return rejected_inspection("compiled artifact split count exceeds fixed capacity");
      }
      auto& split = result.splits.emplace_back(mmltk::controller::contracts::ArtifactSplitFact{
        .path = info.path.string(),
        .image_count = static_cast<std::uint32_t>(info.image_count),
        .width = info.width,
        .height = info.height,
        .channels = info.channels,
        .max_instances_per_image = info.max_instances_per_image,
        .has_keypoints = info.class_catalog->has_keypoints(),
        .class_names = {}});
      for (const std::string& name : info.class_names())
        split.class_names.push_back({.value = name});
    } catch (const std::exception& error) {
      return rejected_inspection(error.what());
    }
  }
  if (result.splits.empty())
    return rejected_inspection("compiled artifact inspection requires at least one path");
  try {
    sources.require_unchanged();
  } catch (const std::exception& error) {
    return rejected_inspection(error.what());
  }
  result.compatible = true;
  return result;
}

/// Require a bounded HTTPS prefix and reject whitespace or control bytes.
[[nodiscard]] bool valid_weight_url(const std::string_view value) noexcept {
  constexpr std::string_view kHttps = "https://";
  if (!value.starts_with(kHttps) || value.size() <= kHttps.size() ||
      value.size() > contracts::kArtifactPathCapacity)
    return false;
  return std::ranges::all_of(
      value, [](const unsigned char byte) { return !std::iscntrl(byte) && !std::isspace(byte); });
}

/// Require exactly 32 or 64 hexadecimal digits according to the catalog algorithm.
[[nodiscard]] bool valid_weight_digest(const ArtifactWeightAsset& asset) noexcept {
  const std::size_t size = asset.digest_kind == ArtifactWeightDigest::Md5      ? 32U
                           : asset.digest_kind == ArtifactWeightDigest::Sha256 ? 64U
                                                                               : 0U;
  return size != 0U && asset.digest.size() == size &&
         std::ranges::all_of(asset.digest,
                             [](const unsigned char byte) { return std::isxdigit(byte); });
}

/// Accept only a bounded single filename without separators, embedded nulls or traversal
/// components.
[[nodiscard]] bool valid_weight_filename(const std::string_view text) {
  const std::filesystem::path path(text);
  return !text.empty() && text.size() <= contracts::kArtifactPathCapacity && !path.is_absolute() &&
         !path.has_parent_path() && text != "." && text != ".." && !text.contains('/') &&
         !text.contains('\\') && !text.contains('\0');
}

/// Check detector or encoder metadata and return a contained cache destination, or empty.
[[nodiscard]] std::optional<std::filesystem::path> validated_weight_destination(
    const ArtifactWeightAsset& asset, const std::filesystem::path& cache_root) {
  if (!valid_weight_filename(asset.filename) || !valid_weight_url(asset.url) ||
      !valid_weight_digest(asset))
    return std::nullopt;
  std::filesystem::path root = cache_root.lexically_normal();
  if (asset.encoder) {
    if (!mmltk::frameworks::reflection::enum_contains(*asset.encoder) ||
        asset.digest_kind != ArtifactWeightDigest::Sha256 || asset.file_bytes == 0U ||
        !valid_weight_filename(asset.cache_identity))
      return std::nullopt;
    root /= "encoders";
    root /= asset.cache_identity;
  } else if (asset.digest_kind != ArtifactWeightDigest::Md5 || asset.file_bytes != 0U ||
             !asset.cache_identity.empty())
    return std::nullopt;
  const std::filesystem::path destination = (root / asset.filename).lexically_normal();
  if (destination.parent_path() != root)
    return std::nullopt;
  return destination;
}

/// Cancellation explanation shared by weight lookup, verification and transfer.
constexpr char kWeightAcquisitionCancelled[] = "canonical weight acquisition cancelled";

/// Synchronous libcurl state retained for the entire download.
struct WeightTransfer {
  /// Owned stream writing bytes into a private staging file.
  std::ofstream output;
  /// Borrowed token checked by curl callbacks.
  const ArtifactCancellationToken* cancellation = nullptr;
  /// Optional receiver of byte counts during download.
  ArtifactWeightProgressObserver progress{};
  /// Bytes transferred at the preceding progress notification.
  std::uint64_t reported_completed = 0U;
  /// Expected bytes at the preceding notification.
  std::uint64_t reported_total = 0U;
  /// Whether the preceding notification had a known total.
  bool reported_known = false;
  /// Distinguishes initial reporting from repeated progress values.
  bool reported = false;
  /// Records interruption observed inside the transfer callbacks.
  bool cancelled = false;

  /// Remember and return the token’s current cancellation state.
  bool stop_requested() noexcept {
    cancelled = cancellation->cancelled();
    return cancelled;
  }
};

/// Resolves built-in detector and encoder catalogs and transfers their assets with libcurl.
class RuntimeArtifactWeightOperations final : public ArtifactWeightOperations {
public:
  /// Look up a detector by preset and return empty when absent.
  std::optional<ArtifactWeightAsset> find(const std::string_view preset) const override {
    const auto* entry = mmltk::backend::models::rfdetr::find_preset_catalog_entry(preset);
    if (entry == nullptr)
      return std::nullopt;
    return ArtifactWeightAsset{.filename = std::string(entry->canonical_weight_filename),
                               .url = std::string(entry->canonical_weight_url),
                               .digest = std::string(entry->canonical_weight_md5)};
  }

  /// Resolve the immutable encoder source identity, size and digest by backbone.
  std::optional<ArtifactWeightAsset> find(
      const mmltk::backend::models::rfdetr::BackboneKind encoder) const override {
    const auto* asset = mmltk::backend::models::rfdetr::find_encoder_pretraining_asset(encoder);
    if (asset == nullptr)
      return std::nullopt;
    std::string identity(asset->source_repository);
    std::ranges::replace(identity, '/', '-');
    identity += '-';
    identity += asset->source_revision;
    return ArtifactWeightAsset{.filename = std::string(asset->filename),
                               .url = std::string(asset->download_url),
                               .digest_kind = ArtifactWeightDigest::Sha256,
                               .digest = std::string(asset->sha256),
                               .file_bytes = asset->file_bytes,
                               .cache_identity = std::move(identity),
                               .encoder = encoder};
  }

  /// Write a cancellable download to the supplied staging file and propagate transfer errors.
  void download(const std::string_view url, const std::filesystem::path& output,
                const ArtifactCancellationToken& cancellation,
                ArtifactWeightProgressObserver) const override;
};

/// Write one curl chunk or return zero to abort on cancellation or output failure.
size_t write_weight(void* data, size_t size, size_t count, void* opaque) {
  auto& transfer = *static_cast<WeightTransfer*>(opaque);
  if (transfer.stop_requested())
    return 0U;
  const std::size_t bytes = size * count;
  transfer.output.write(static_cast<const char*>(data), static_cast<std::streamsize>(bytes));
  return transfer.output ? bytes : 0U;
}

/// Abort on cancellation and report changed totals, completion or progress of at least 256 KiB
/// since the last report.
int weight_progress(void* opaque, const curl_off_t total, const curl_off_t completed, curl_off_t,
                    curl_off_t) {
  constexpr std::uint64_t kProgressReportStride = 256U * 1024U;
  auto& transfer = *static_cast<WeightTransfer*>(opaque);
  if (transfer.stop_requested())
    return 1;
  if (transfer.progress.report != nullptr) {
    const bool known = total > 0;
    const auto done = completed > 0 ? static_cast<std::uint64_t>(completed) : 0U;
    const auto expected = known ? static_cast<std::uint64_t>(total) : 0U;
    if (transfer.reported && transfer.reported_total == expected &&
        transfer.reported_known == known) {
      if (transfer.reported_completed == done)
        return 0;
      const bool completed_transfer = known && done == expected;
      const bool advanced_enough = done < transfer.reported_completed ||
                                   done - transfer.reported_completed >= kProgressReportStride;
      if (!completed_transfer && !advanced_enough)
        return 0;
    }
    transfer.reported = true;
    transfer.reported_completed = done;
    transfer.reported_total = expected;
    transfer.reported_known = known;
    transfer.progress({.stage = contracts::ModelProgressStage::Downloading,
                       .activity = "Downloading model weights",
                       .completed = done,
                       .total = expected,
                       .total_known = known});
  }
  return 0;
}

void RuntimeArtifactWeightOperations::download(
    const std::string_view url, const std::filesystem::path& output,
    const ArtifactCancellationToken& cancellation,
    const ArtifactWeightProgressObserver progress) const {
  WeightTransfer transfer{.output = std::ofstream(output, std::ios::binary | std::ios::trunc),
                          .cancellation = &cancellation,
                          .progress = progress};
  if (!transfer.output)
    throw std::runtime_error("cannot create staged canonical model weights");
  CURL* curl = curl_easy_init();
  if (!curl)
    throw std::runtime_error("cannot initialize canonical weight download");
  const auto curl_cleanup =
      std::unique_ptr<CURL, decltype(&curl_easy_cleanup)>{curl, curl_easy_cleanup};
  const std::string owned_url(url);
  curl_easy_setopt(curl, CURLOPT_URL, owned_url.c_str());
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &write_weight);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &transfer);
  curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
  curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, &weight_progress);
  curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &transfer);
  curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  const CURLcode result = curl_easy_perform(curl);
  transfer.output.close();
  if (result != CURLE_OK) {
    if (transfer.cancelled)
      throw ArtifactPreparationCancelled(kWeightAcquisitionCancelled);
    throw std::runtime_error(std::string("canonical weight download failed: ") +
                             curl_easy_strerror(result));
  }
}

/// Compare the catalog digest and any required encoder size, throwing cancellation on interrupted
/// verification.
bool weight_integrity_matches(const std::filesystem::path& path, const ArtifactWeightAsset& asset,
                              const ArtifactCancellationToken& cancellation) {
  const bool md5 = asset.digest_kind == ArtifactWeightDigest::Md5;
  if (!md5 && mmltk::common::io::FileSnapshot::Read(path).bytes != asset.file_bytes)
    return false;
  const auto digests =
      mmltk::common::io::try_file_digests(path, md5, [&] { return cancellation.cancelled(); });
  if (!digests)
    throw ArtifactPreparationCancelled(kWeightAcquisitionCancelled);
  if (!md5 && digests->snapshot.bytes != asset.file_bytes)
    return false;
  const auto actual = md5 ? digests->md5 : mmltk::common::io::sha256_hex(digests->sha256);
  return actual == asset.digest;
}

/// Throw the dedicated cancellation exception before further acquisition work.
void require_weight_acquisition_active(const ArtifactCancellationToken& cancellation) {
  if (cancellation.cancelled())
    throw ArtifactPreparationCancelled(kWeightAcquisitionCancelled);
}
}  // namespace

bool ArtifactCompileRequest::valid() const noexcept {
  const auto* compile_source = kind == ArtifactCompileKind::Directory ? &source : nullptr;
  return mmltk::backend::data::valid_compile_output(layout) &&
         !invalid_artifact_input(preset, compile_source, &output).has_value() && resolution != 0U &&
         mmltk::frameworks::reflection::enum_contains(resize_mode) &&
         mmltk::frameworks::reflection::enum_contains(resize_method) &&
         (kind == ArtifactCompileKind::Directory ||
          mmltk::backend::data::valid_benchmark_selection(benchmark_selection));
}

namespace {
/// Serialize callers for one destination while allowing unrelated paths to progress independently.
/// Wait on the current owner's release descriptor or the caller's cancellation.
class ArtifactDestinationClaim final {
  /// Signal pair identifying completion of one winning path claim.
  using Completion = std::pair<ArtifactCancellationSource, ArtifactCancellationToken>;

  /// Process-wide set of pending destinations and their completion signals.
  struct Active {
    /// Protects path registration without covering blocking waits.
    std::mutex mutex;
    /// Maps normalized destinations to the exact current winner.
    std::map<std::filesystem::path, std::shared_ptr<Completion>> paths;
  };

  /// Borrow the process-lifetime claim registry.
  static Active& active() {
    static Active claims;
    return claims;
  }

  /// Absolute lexically normalized key occupied by this claimant.
  std::filesystem::path path_;
  /// Shared wake retained by callers waiting on this owner.
  std::shared_ptr<Completion> completion_;

public:
  /// Wait for the current claimant or caller cancellation, throwing on interruption or a failed
  /// wait.
  ArtifactDestinationClaim(const std::filesystem::path& path,
                           const ArtifactCancellationToken& cancellation)
      : path_(std::filesystem::absolute(path).lexically_normal()) {
    auto& claims = active();
    for (;;) {
      if (cancellation.cancelled())
        throw ArtifactPreparationCancelled("Artifact preparation cancelled");
      std::shared_ptr<Completion> winner;
      {
        std::scoped_lock lock(claims.mutex);
        const auto found = claims.paths.find(path_);
        if (found == claims.paths.end()) {
          completion_ = std::make_shared<Completion>(ArtifactCancellationSource::Mint());
          claims.paths.emplace(path_, completion_);
          return;
        }
        winner = found->second;
      }
      std::array<pollfd, 2> signals{
        {{winner->second.descriptor(), POLLIN, 0}, {cancellation.descriptor(), POLLIN, 0}}};
      if (common::io::poll_descriptors(signals) < 0)
        throw std::system_error(errno, std::generic_category(), "wait for artifact preparation");
    }
  }

  /// Prevent two claimants from releasing one reservation.
  ArtifactDestinationClaim(const ArtifactDestinationClaim&) = delete;

  /// Remove the reservation and signal waiters on this exact claim.
  ~ArtifactDestinationClaim() {
    auto& claims = active();
    {
      std::scoped_lock lock(claims.mutex);
      claims.paths.erase(path_);
    }
    static_cast<void>(completion_->first.RequestCancel());
  }
};
/// File snapshots, locks and digest helpers for engine publication.
namespace io = common::io;
/// Model format and class descriptor conventions used by the engine cache.
namespace rf = backend::models::rfdetr;

/// Acquire a cancellable file lock or throw with the affected path.
void acquire_artifact_lock(int fd, int mode, const ArtifactCancellationToken& cancellation,
                           std::string_view name, const char* cancelled_message) {
  try {
    frameworks::process::acquire_file_lock(fd, mode, cancellation.descriptor(), name);
  } catch (const frameworks::process::CapturedChildAborted& error) {
    if (error.reason() != frameworks::process::CapturedChildAbortReason::Cancelled)
      throw;
    throw ArtifactPreparationCancelled(cancelled_message);
  }
}

/// Cancellation explanation used during engine staging and verification.
constexpr char kEnginePreparationCancelled[] = "Engine preparation cancelled";

/// Snapshot of the engine bundle used to detect concurrent replacement.
struct EngineCacheFiles final {
  /// Regular model file identity when present.
  std::optional<io::FileSnapshot> artifact;
  /// Regular class descriptor identity when present.
  std::optional<io::FileSnapshot> companion;
  /// Regular integrity record identity when present.
  std::optional<io::FileSnapshot> manifest;
  /// A companion exists but cannot serve as a regular descriptor.
  bool invalid_companion = false;
  /// Compare every observed bundle identity and companion validity.
  bool operator==(const EngineCacheFiles&) const = default;

  /// Inspect the artifact, companion and integrity file without reading model contents.
  static EngineCacheFiles Read(const std::filesystem::path& path) {
    const auto companion = rf::class_companion_path(path);
    EngineCacheFiles files{io::FileSnapshot::ReadIfRegular(path),
                           io::FileSnapshot::ReadIfRegular(companion),
                           io::FileSnapshot::ReadIfRegular(path.parent_path() / "integrity")};
    files.invalid_companion = !files.companion && std::filesystem::exists(companion);
    return files;
  }
};

/// Digest a regular bundle and reject cancellation or identities changed during inspection.
PreparedEngine digest_engine(const std::filesystem::path& path, const EngineCacheFiles& files,
                             std::stop_token stop) {
  if (!files.artifact || files.invalid_companion)
    throw std::runtime_error("Engine preparation did not publish a regular artifact bundle");
  auto file = io::try_file_digests(path, false, [&] { return stop.stop_requested(); });
  if (!file)
    throw ArtifactPreparationCancelled(kEnginePreparationCancelled);
  if (file->snapshot != *files.artifact)
    throw std::runtime_error("Prepared engine changed during verification");
  PreparedEngine result{.path = path, .file = std::move(*file)};
  if (files.companion) {
    result.companion =
        io::DigestedFileContents::Read(rf::class_companion_path(path), rf::kClassLayoutByteBudget);
    if (result.companion->file.snapshot != *files.companion)
      throw std::runtime_error("Prepared engine companion changed during verification");
  }
  return result;
}

/// Join model and companion SHA-256 values, using a dash for an absent descriptor.
std::string integrity_record(const PreparedEngine& engine) {
  return io::sha256_hex(engine.file.sha256) + "/" +
         (engine.companion ? io::sha256_hex(engine.companion->file.sha256) : "-");
}

/// Compare the bounded first manifest line with the observed bundle digests.
bool engine_integrity_matches(const std::filesystem::path& path, const PreparedEngine& engine) {
  std::ifstream manifest(path.parent_path() / "integrity");
  // The first line contains at most two hex digests and a separator.
  std::array<char, io::Sha256Digest{}.size() * 4 + 3> recorded{};
  if (!manifest.getline(recorded.data(), recorded.size()))
    return false;
  const auto length = static_cast<std::size_t>(manifest.gcount()) - (manifest.eof() ? 0U : 1U);
  return integrity_record(engine) == std::string_view(recorded.data(), length);
}

/// Return empty for missing files, an oversized class descriptor or mismatched integrity records,
/// throwing if verified identities change during hashing.
std::optional<PreparedEngine> verified_engine(const std::filesystem::path& path,
                                              const EngineCacheFiles& files, std::stop_token stop) {
  if (!files.artifact || !files.manifest || files.invalid_companion ||
      (files.companion && files.companion->bytes > rf::kClassLayoutByteBudget))
    return {};
  auto result = digest_engine(path, files, stop);
  if (!engine_integrity_matches(path, result))
    return {};
  return result;
}

/// Acquire shared verification or exclusive publication access, allowing readers to proceed when
/// the lock file is absent.
io::ScopedFd lock_engine_commit(const std::filesystem::path& directory, bool publish,
                                const ArtifactCancellationToken& cancellation) {
  const auto path = directory.string() + ".lock";
  const int flags = publish ? O_CREAT | O_RDWR : O_RDONLY;
  io::ScopedFd lock(::open(path.c_str(), flags | O_CLOEXEC, 0644));
  if (lock.get() < 0) {
    // The lock inode is permanent. An absent lock after verifying a legacy hit
    // proves that no publisher has yet entered its rename/rollback window.
    if (!publish && errno == ENOENT)
      return lock;
    throw io::errno_error("open engine cache commit lock", path);
  }
  acquire_artifact_lock(lock.get(), publish ? LOCK_EX : LOCK_SH, cancellation, path,
                        kEnginePreparationCancelled);
  return lock;
}
}  // namespace

PreparedEngine ArtifactStore::prepared_engine(
    std::string_view configuration, rf::InferenceArtifactKind kind, std::stop_token stop,
    std::function_ref<void(const std::filesystem::path&)> build,
    std::function_ref<void()> verify_source) const {
  /// Select the cache directory and filename for ONNX or TensorRT.
  using Kind = rf::InferenceArtifactKind;
  if (kind != Kind::Onnx && kind != Kind::TensorRt)
    throw std::invalid_argument("Prepared engine format is invalid");
  const auto root =
      cache_root_.parent_path() / "engines" / (kind == Kind::Onnx ? "onnx" : "tensorrt");
  const auto name = kind == Kind::Onnx ? "model.onnx" : "model.engine";
  const auto directory = root / io::sha256_text_hex(configuration);
  const auto artifact = directory / name;
  const auto check = [&] {
    if (stop.stop_requested())
      throw ArtifactPreparationCancelled(kEnginePreparationCancelled);
  };
  common::concurrency::ScopedEventCancellation<ArtifactCancellationSource> cancellation(stop);
  ArtifactDestinationClaim claim(directory, cancellation.token());
  std::optional<io::StagingDirectory> staging;
  std::optional<PreparedEngine> candidate;
  for (;;) {
    check();
    // A pathname exchange followed by rollback can restore every original file
    // snapshot. Retain the directory so long verification never mixes generations.
    io::ScopedFd generation(::open(directory.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC));
    if (generation.get() < 0 && errno != ENOENT && errno != ENOTDIR)
      throw io::errno_error("open engine cache generation", directory.string());
    const auto observed_path = generation.get() < 0 ? artifact
                                                    : std::filesystem::path("/proc/self/fd") /
                                                          std::to_string(generation.get()) / name;
    const auto observed =
        generation.get() < 0 ? EngineCacheFiles{} : EngineCacheFiles::Read(observed_path);
    std::optional<PreparedEngine> winner;
    try {
      winner = verified_engine(observed_path, observed, stop);
    } catch (const ArtifactPreparationCancelled&) {
      throw;
    } catch (...) {
      if (EngineCacheFiles::Read(artifact) == observed)
        throw;
      continue;
    }
    if (!winner && !candidate) {
      staging.emplace(directory, ".", ".prepare-XXXXXX", "stage prepared RF-DETR engine");
      const auto staged = staging->path() / name;
      build(staged);
      check();
      candidate = digest_engine(staged, EngineCacheFiles::Read(staged), stop);
      std::ofstream manifest(staging->path() / "integrity");
      manifest.exceptions(std::ios::badbit | std::ios::failbit);
      manifest << integrity_record(*candidate) << '\n';
      manifest.close();
      candidate->path = artifact;
    }
    check();
    const auto lock = lock_engine_commit(directory, !winner, cancellation.token());
    check();
    // Reuse the out-of-lock verdict only while every verified name still matches.
    // A different generation must be verified outside this lock before any repair.
    if (EngineCacheFiles::Read(artifact) != observed)
      continue;
    verify_source();
    if (winner) {
      // This bounded read belongs to the settled named bundle. Hashing remains
      // outside the lock; the legacy first-line grammar is shared with verification.
      if (!engine_integrity_matches(artifact, *winner))
        continue;
      winner->path = artifact;
      return std::move(*winner);
    }
    // StagingDirectory retires any exchanged generation after the lock is released.
    if (!staging->unchanged())
      throw std::runtime_error("engine staging directory changed");
    if (io::commit_staged_path_atomically(staging->path(), directory, true))
      staging->retire_exchange(std::move(generation));
    else
      staging->published();
    return std::move(*candidate);
  }
}

ArtifactStore::ArtifactStore()
    : ArtifactStore(mmltk::common::system::runtime_paths::repository_root() / ".cache" / "mmltk" /
                    "weights") {
}

ArtifactStore::ArtifactStore(std::filesystem::path cache_root)
    : ArtifactStore(std::move(cache_root), []() -> const ArtifactWeightOperations& {
        static const RuntimeArtifactWeightOperations operations;
        return operations;
      }()) {
}

ArtifactStore::ArtifactStore(std::filesystem::path cache_root,
                             const ArtifactWeightOperations& operations)
    : ArtifactStore(std::move(cache_root), operations, kRuntimeArtifactCompilerOperations) {
}

ArtifactStore::ArtifactStore(std::filesystem::path cache_root,
                             const ArtifactWeightOperations& operations,
                             const ArtifactCompilerOperations& compiler_operations)
    : cache_root_(std::move(cache_root)),
      weight_operations_(&operations),
      compiler_operations_(&compiler_operations) {
}

mmltk::controller::contracts::ArtifactInspection ArtifactStore::inspect(
    const std::array<std::filesystem::path, contracts::kArtifactSplitCapacity>& paths,
    const std::string_view preset, const std::uint32_t resolution,
    const ArtifactCancellationToken& cancellation) const {
  backend::data::CompiledSources sources;
  return inspect_artifact(paths, preset, resolution,
                          mmltk::common::concurrency::CancellationObservation::Borrow(cancellation),
                          sources);
}

ArtifactCompileResult ArtifactStore::compile(const ArtifactCompileRequest& request,
                                             const ArtifactCancellationToken& cancellation,
                                             const ArtifactProgressObserver progress,
                                             const ArtifactDiagnosticObserver diagnostics) const {
  const auto cancellation_observation =
      mmltk::common::concurrency::CancellationObservation::Borrow(cancellation);
  if (!request.valid())
    return {.output = {},
            .cancelled = false,
            .inspection = rejected_inspection("invalid artifact compile request")};
  if (cancellation_observation.requested())
    return {.output = {}, .cancelled = true, .inspection = {}};
  std::optional<mmltk::backend::data::CompiledPublicationDirectory> staging;
  std::string_view operation;
  const auto diagnose_failure = [&](const std::string_view error) noexcept {
    if (diagnostics.benchmark.report == nullptr)
      return;
    try {
      const auto fields = nlohmann::json{
        {"operation", operation},
        {"staged_path", staging ? staging->path().string() : std::string{}},
        {"final_path", request.output.string()},
        {"error", error}}.dump();
      diagnostics.benchmark("artifact.compile.failed", fields);
    } catch (...) {
      // Diagnostics cannot replace the original failure or decide publication.
    }
  };
  const auto failed = [&](const std::string_view error, const bool cancelled = false) {
    diagnose_failure(error);
    return ArtifactCompileResult{
      .output = {}, .cancelled = cancelled, .inspection = rejected_inspection(error)};
  };
  if (diagnostics.benchmark.report != nullptr)
    operation = "compilation";
  try {
    if (request.kind == ArtifactCompileKind::Directory &&
        !std::filesystem::is_directory(request.source))
      return failed("artifact source directory is unavailable");
    const bool tensor = request.layout.format == mmltk::backend::data::CompileFormat::Tensor13;
    staging.emplace(
        request.output, request.layout,
        request.kind == ArtifactCompileKind::Directory ? request.source : std::filesystem::path{},
        request.overwrite);
    std::optional<common::io::FileSnapshot> produced;
    switch (request.kind) {
      case ArtifactCompileKind::Directory:
        produced = compiler_operations_->compile_directory(request, *staging,
                                                           cancellation_observation, progress);
        break;
      case ArtifactCompileKind::Benchmark: {
        const ArtifactBenchmarkTraceObserver trace = diagnostics.benchmark;
        produced = compiler_operations_->compile_benchmark(
            request, *staging, cancellation_observation, progress, trace);
        break;
      }
    }
    if (cancellation_observation.requested())
      return {.output = {}, .cancelled = true, .inspection = {}};
    if (diagnostics.benchmark.report != nullptr)
      operation = "staged_inspection";
    std::array<std::filesystem::path, contracts::kArtifactSplitCapacity> paths{};
    std::size_t path_count = 0U;
    backend::data::CompiledSources sources;
    for (const auto& path :
         sources.enumerate(staging->path(), cancellation_observation, paths.size())) {
      if (cancellation_observation.requested())
        return {.output = {}, .cancelled = true, .inspection = {}};
      paths[path_count++] = path;
    }
    if (cancellation_observation.requested())
      return {.output = {}, .cancelled = true, .inspection = {}};
    if (path_count == 0U)
      return failed("compiled artifact split count is outside fixed capacity");
    if (cancellation_observation.requested())
      return {.output = {}, .cancelled = true, .inspection = {}};
    std::shared_ptr<const mmltk::backend::data::tensor::Object> inspected;
    mmltk::controller::contracts::ArtifactInspection inspection = inspect_artifact(
        paths, request.preset, request.resolution, cancellation_observation, sources, &inspected);
    if (!inspection.compatible) {
      diagnose_failure(inspection.detail);
      return {.output = {},
              .cancelled = cancellation_observation.requested(),
              .inspection = std::move(inspection)};
    }
    // This is the publication linearization point: cancellation may stop
    // preparation and verification up to this check, while a completed
    // atomic publish owns the successful output.
    if (cancellation_observation.requested())
      return {.output = {}, .cancelled = true, .inspection = {}};
    if (diagnostics.benchmark.report != nullptr)
      operation = "final_publication";
    if (tensor && !inspected)
      return failed("missing inspected tensor generation");
    staging->seal(std::move(inspected), produced);
    (void)staging->publish(request.overwrite, cancellation_observation);
    for (auto& split : inspection.splits) {
      split.path = (request.output / std::filesystem::path{split.path}.filename()).string();
    }
    return {.output = request.output, .cancelled = false, .inspection = std::move(inspection)};
  } catch (const std::exception& error) {
    return failed(error.what(), cancellation_observation.requested());
  }
}

std::filesystem::path ArtifactStore::canonical_weight_path(const std::string_view preset) const {
  auto pair = ArtifactCancellationSource::Mint();
  return canonical_weight_path(preset, pair.second);
}

std::filesystem::path ArtifactStore::canonical_weight_path(
    const std::string_view preset, const ArtifactCancellationToken& cancellation,
    const ArtifactWeightProgressObserver progress) const {
  require_weight_acquisition_active(cancellation);
  if (const auto invalid = invalid_artifact_input(preset))
    throw std::invalid_argument(std::string(*invalid));
  const auto asset = weight_operations_->find(preset);
  require_weight_acquisition_active(cancellation);
  if (!asset)
    throw std::invalid_argument("unknown RF-DETR preset");
  if (asset->encoder)
    throw std::invalid_argument("detector selection returned a base encoder asset");
  return acquire_weight(*asset, cancellation, progress);
}

std::filesystem::path ArtifactStore::canonical_encoder_weight_path(
    const mmltk::backend::models::rfdetr::BackboneKind encoder,
    const ArtifactCancellationToken& cancellation,
    const ArtifactWeightProgressObserver progress) const {
  require_weight_acquisition_active(cancellation);
  if (!mmltk::frameworks::reflection::enum_contains(encoder))
    throw std::invalid_argument("unknown base encoder kind");
  const auto asset = weight_operations_->find(encoder);
  require_weight_acquisition_active(cancellation);
  if (!asset || asset->encoder != encoder)
    throw std::invalid_argument(
        "base encoder selection did not resolve the requested encoder asset");
  return acquire_weight(*asset, cancellation, progress);
}

std::filesystem::path ArtifactStore::acquire_weight(
    const ArtifactWeightAsset& asset, const ArtifactCancellationToken& cancellation,
    const ArtifactWeightProgressObserver progress) const {
  const auto require_not_cancelled = [&cancellation] {
    require_weight_acquisition_active(cancellation);
  };
  const auto destination = validated_weight_destination(asset, cache_root_);
  if (!destination)
    throw std::invalid_argument("invalid canonical model weight metadata");
  require_not_cancelled();
  if (progress.report != nullptr)
    progress({.stage = contracts::ModelProgressStage::InspectingCache,
              .activity = "Inspecting model cache"});
  ArtifactDestinationClaim claim(*destination, cancellation);
  while (std::filesystem::is_regular_file(*destination)) {
    require_not_cancelled();
    auto prior = common::io::FileHandle::open_readonly(destination->string());
    const auto observed = common::io::FileSnapshot::Read(prior.get());
    if (progress.report != nullptr)
      progress({.stage = contracts::ModelProgressStage::Verifying,
                .activity = "Verifying cached model weights"});
    if (weight_integrity_matches(*destination, asset, cancellation)) {
      require_not_cancelled();
      return *destination;
    }
    require_not_cancelled();
    // Other processes may also repair this file. Lock the observed inode only
    // while unlinking it, and leave a replacement from another repairer intact.
    acquire_artifact_lock(prior.get(), LOCK_EX, cancellation,
                          "lock damaged weights: " + destination->native(),
                          kWeightAcquisitionCancelled);
    if (std::filesystem::is_regular_file(*destination) &&
        common::io::FileSnapshot::Read(*destination) == observed) {
      require_not_cancelled();
      std::filesystem::remove(*destination);
    }
  }
  require_not_cancelled();
  mmltk::common::io::StagingDirectory staging{*destination, ".", ".weights.XXXXXX",
                                              "failed to stage canonical model weights"};
  const auto staged = staging.path() / asset.filename;
  require_not_cancelled();
  weight_operations_->download(asset.url, staged, cancellation, progress);
  require_not_cancelled();
  if (progress.report != nullptr)
    progress({.stage = contracts::ModelProgressStage::Verifying,
              .activity = "Verifying downloaded model weights"});
  if (!weight_integrity_matches(staged, asset, cancellation))
    throw std::runtime_error("canonical model weight size or checksum mismatch");
  require_not_cancelled();
  try {
    mmltk::common::io::publish_staged_path_atomically(staged, *destination, false);
  } catch (...) {
    if (!std::filesystem::is_regular_file(*destination) ||
        !weight_integrity_matches(*destination, asset, cancellation))
      throw;
  }
  require_not_cancelled();
  return *destination;
}
}  // namespace mmltk::controller::services

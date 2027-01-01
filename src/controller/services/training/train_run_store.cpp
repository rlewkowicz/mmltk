#include "training_identity.h"
#include "train_run_store.h"
#include "pch_std.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "backend/models/rfdetr/contract/training_artifacts.h"
#include "backend/models/rfdetr/contract/training_document_limits.h"
#include "run_output.h"
#include "frameworks/serialization/reflected_json.h"

namespace mmltk::controller::services {
/// RF-DETR run, checkpoint and metrics definitions used for history validation.
namespace r = mmltk::backend::models::rfdetr;
/// Reflected serialization utilities for decoding bounded training facts.
namespace serial = mmltk::frameworks::serialization;

namespace {
/// Limit each metrics record to 512 KiB before the terminating newline.
constexpr std::size_t line_bytes = r::kTrainingRecordLimits.max_bytes;
/// Admit complete newline-delimited records totaling at most 1 MiB per page.
constexpr std::size_t page_bytes = 2U * line_bytes;

/// Decode a bounded training document and reject changes to its file identity during the read.
template <class Value>
Value ReadFacts(const std::filesystem::path& path) {
  const auto read = [&](std::size_t limit, auto decode) {
    std::string text;
    const auto identity = mmltk::common::io::FileSnapshot::ReadContents(path, text, limit);
    auto value = decode(text);
    identity.RequireUnchanged(path);
    return value;
  };
  if constexpr (std::is_same_v<Value, r::TrainingRun>)
    return read(r::kTrainingManifestLimits.max_bytes, r::decode_training_run_json);
  else if constexpr (std::is_same_v<Value, r::TrainingSessionManifest>)
    return read(r::kTrainingManifestLimits.max_bytes, r::decode_training_session_json);
  else if constexpr (std::is_same_v<Value, r::TrainingProgressDocument>) {
    return read(r::kTrainingProgressDocumentLimits.max_bytes, [](std::string_view text) {
      auto result = r::decode_training_progress_document_json(text);
      if (!result)
        throw std::runtime_error("incomplete training results");
      return std::move(*result);
    });
  } else if constexpr (std::is_same_v<Value, r::TrainingSelection>) {
    return read(r::kTrainingSelectionObserverLimits.max_bytes, [](std::string_view text) {
      return serial::decode_reflected_json<Value>(text, r::kTrainingSelectionObserverLimits);
    });
  } else
    static_assert(false, "unsupported training document");
}

/// Require a matching prefix followed by a hyphen and decimal run number.
bool numbered_run(std::string_view name, std::string_view prefix) {
  if (!name.starts_with(prefix))
    return false;
  name.remove_prefix(prefix.size());
  return name.size() > 1 && name.front() == '-' &&
         name.find_first_not_of("0123456789", 1) == name.npos;
}

/// Recognize a canonical profile-specific output beneath the selected training root.
bool profile_output(const std::filesystem::path& root, std::string_view profile,
                    const std::filesystem::path& directory) {
  std::error_code error;
  const auto base = std::filesystem::weakly_canonical(root, error);
  if (error)
    return false;
  const auto output = std::filesystem::weakly_canonical(directory, error);
  if (error)
    return false;
  return (output.parent_path() == base && numbered_run(output.filename().native(), profile)) ||
         (output.parent_path() == base / profile &&
          numbered_run(output.filename().native(), "run"));
}

/// Require current metrics history and consistent run identifiers, format and evaluated weights.
r::TrainingRun ReadRun(const std::filesystem::path& directory) {
  if (!std::filesystem::is_regular_file(directory / r::kTrainingMetricsFile))
    throw std::runtime_error("output directory has no supported current metrics.jsonl history");
  const auto run = ReadFacts<r::TrainingRun>(directory / r::kTrainingRunFile);
  if (run.format_version != r::kTrainingRunFormat || run.run_id.empty() || run.attempt_id.empty() ||
      run.evaluated_weights !=
          (run.configuration.use_ema ? r::EvaluatedWeights::Ema : r::EvaluatedWeights::Ordinary))
    throw std::runtime_error("unsupported or inconsistent training run format");
  return run;
}
}  // namespace

r::TrainingOpenedRun TrainRunStore::Open(const std::filesystem::path& directory) {
  if (generation_ == std::numeric_limits<std::uint64_t>::max())
    throw std::runtime_error("training history generation exhausted");
  auto canonical = std::filesystem::canonical(directory);
  if (!std::filesystem::is_directory(canonical))
    throw std::invalid_argument("training output is not a directory");
  ++generation_;
  run_.reset();
  metrics_ = {};
  directory_ = canonical;
  const auto session_path = canonical / r::kTrainingSessionFile;
  const bool has_session = std::filesystem::is_regular_file(session_path);
  const auto metrics_path = canonical / r::kTrainingMetricsFile;
  if (!std::filesystem::exists(canonical / r::kTrainingRunFile) &&
      !std::filesystem::exists(metrics_path))
    return {generation_, directory_, std::nullopt, std::nullopt,
            has_session ? std::optional{session_path} : std::nullopt};
  auto run = ReadRun(canonical);
  std::optional<r::TrainingSelection> selected;
  if (const auto path = canonical / r::kTrainingSelectionFile; std::filesystem::exists(path)) {
    selected = ReadFacts<r::TrainingSelection>(path);
    r::validate_training_selection(*selected);
    if (selected->artifact.session_id != run.run_id)
      throw std::runtime_error("selected output belongs to another training session");
  }
  std::optional<r::TrainingDeployment> deployment;
  if ((selected || run.configuration.deployment) &&
      std::filesystem::exists(canonical / r::kTrainingResultsFile)) {
    const auto results =
        ReadFacts<r::TrainingProgressDocument>(canonical / r::kTrainingResultsFile);
    if (same_training_attempt(results.record, run.run_id, run.attempt_id) &&
        (results.sources.deployment || (run.configuration.deployment && selected))) {
      r::validate_training_progress_document(results, run.sources,
                                             run.configuration.requested_deployment_precision());
      if (results.sources.selected != selected)
        throw std::runtime_error("training results differ from selected output");
      deployment = results.sources.deployment;
    }
  }
  if (run.sources != r::training_source_catalog(run.configuration))
    throw std::runtime_error(
        "training history source catalog differs from its admitted configuration");
  const auto identity = mmltk::common::io::FileSnapshot::Read(metrics_path);
  std::ifstream stream(metrics_path, std::ios::binary);
  if (!stream)
    throw std::runtime_error("cannot open current training history");
  const auto after = mmltk::common::io::FileSnapshot::Read(metrics_path);
  if (identity.device != after.device || identity.inode != after.inode)
    throw std::runtime_error("history changed while opening");
  metrics_identity_ = after;
  directory_ = std::move(canonical);
  run_ = run;
  metrics_ = std::move(stream);
  line_.clear();
  line_.reserve(line_bytes);
  // Selecting claimed training history always requests continuation inspection;
  // a missing session must report unavailable Resume instead of starting afresh.
  return {generation_,         directory_,   std::move(run),
          std::move(selected), session_path, std::move(deployment)};
}

r::TrainingHistoryPage TrainRunStore::Read(const r::TrainingHistoryQuery& query) {
  if (!run_ || query.generation != generation_)
    throw std::runtime_error("training history query refers to a stale directory");
  if (!query.count || query.count > r::kTrainingHistoryPageSize)
    throw std::invalid_argument("invalid training history page size");
  const auto identity = mmltk::common::io::FileSnapshot::Read(directory_ / r::kTrainingMetricsFile);
  if (identity.device != metrics_identity_.device || identity.inode != metrics_identity_.inode ||
      identity.bytes < metrics_identity_.bytes)
    throw std::runtime_error("opened history was replaced or truncated");
  metrics_identity_ = identity;
  const auto size = identity.bytes;
  if (query.cursor > size ||
      query.cursor > static_cast<std::uint64_t>(std::numeric_limits<std::streamoff>::max()))
    throw std::invalid_argument("training history cursor is outside the stream");
  metrics_.clear();
  if (query.cursor) {
    metrics_.seekg(static_cast<std::streamoff>(query.cursor - 1));
    if (metrics_.get() != '\n')
      throw std::invalid_argument("training history cursor is not a record boundary");
  } else
    metrics_.seekg(0);
  r::TrainingHistoryPage page;
  page.generation = generation_;
  page.next_cursor = query.cursor;
  page.records.reserve(query.count);
  std::size_t consumed = 0;
  while (page.records.size() < query.count && consumed < page_bytes) {
    line_.clear();
    bool complete = false;
    char byte{};
    while (metrics_.get(byte)) {
      ++consumed;
      if (byte == '\n') {
        complete = true;
        break;
      }
      if (line_.size() == line_bytes)
        throw std::runtime_error("training history record exceeds byte limit");
      line_.push_back(byte);
    }
    if (!complete)
      break;  // A partial append is retried from its initial byte.
    if (consumed > page_bytes)
      break;
    auto record = r::decode_training_record_json(line_);
    if (record.format_version != r::kTrainingRunFormat || record.run_id != run_->run_id ||
        record.attempt_id.empty())
      throw std::runtime_error("training history record belongs to an incompatible run");
    page.next_cursor += line_.size() + 1;
    page.records.push_back(std::move(record));
  }
  page.more = page.next_cursor < size && ((!page.records.empty() && consumed >= page_bytes) ||
                                          page.records.size() == query.count);
  return page;
}

std::optional<TrainRunStore::ProfileSession> TrainRunStore::LatestProfile(
    const std::filesystem::path& root, const r::LearningProfileDefinition& profile,
    const std::filesystem::path& remembered) {
  /// Filesystem operations used to inspect eligible profile session directories.
  namespace fs = std::filesystem;
  if (!r::valid_learning_profile_key(profile.key))
    throw std::invalid_argument("invalid profile key");
  if (!remembered.empty() && (remembered.filename() != r::kTrainingSessionFile ||
                              !profile_output(root, profile.key, remembered.parent_path())))
    return std::nullopt;
  std::vector<std::pair<fs::file_time_type, fs::path>> candidates;
  const auto collect = [&](const fs::path& parent, std::string_view prefix) {
    std::error_code error;
    for (fs::directory_iterator it(parent, error), end; !error && it != end; it.increment(error)) {
      std::error_code status;
      const auto& path = it->path();
      if (!numbered_run(path.filename().native(), prefix) ||
          !fs::is_directory(it->symlink_status(status)))
        continue;
      const auto checkpoint = path / r::kTrainingSessionFile;
      if (!fs::is_regular_file(fs::symlink_status(checkpoint, status)))
        continue;
      const auto published = fs::last_write_time(checkpoint, status);
      if (!status)
        candidates.emplace_back(published, checkpoint);
    }
  };
  collect(root, profile.key);
  collect(root / profile.key, "run");
  std::ranges::sort(candidates, std::greater{});
  const auto present = [](const fs::path& path) {
    return fs::is_regular_file(path) && fs::file_size(path) > 0;
  };
  for (const auto& candidate : candidates) {
    try {
      const auto checkpoint = fs::canonical(candidate.second);
      const auto output = checkpoint.parent_path();
      if (!profile_output(root, profile.key, output))
        continue;
      const auto run = ReadRun(output);
      if (!std::ranges::equal(run.class_layout.foreground.names, profile.classes, {},
                              &backend::data::catalog::ClassName::value))
        continue;
      auto session = ReadFacts<r::TrainingSessionManifest>(checkpoint);
      if (!owns_checkpoint_attempt(run, session) ||
          session.request.preset_name != profile.preset_name ||
          session.request.resolution != static_cast<int>(profile.preset().resolution))
        continue;
      const auto generation = output / r::kTrainingGenerationsDirectory / session.generation;
      if (!present(generation / r::kTrainingGenerationManifestFile) ||
          !present(generation / r::kTrainingPlanFile) ||
          !std::ranges::all_of(session.models,
                               [&](const auto& model) { return present(output / model.path); }))
        continue;
      // Full tensor admission and identity checks stay on the training worker.
      return ProfileSession{checkpoint, std::move(session.request)};
    } catch (const std::exception&) {
      // A partial publication must not obscure an older usable checkpoint.
    }
  }
  return std::nullopt;
}

std::filesystem::path TrainRunStore::ResolveOutput(
    const std::filesystem::path& selected, const std::optional<r::TrainingCheckpoint>& resume,
    const bool automatic, const std::string_view profile) {
  if (selected.empty())
    throw std::invalid_argument("training output directory is empty");
  const auto parent = std::filesystem::absolute(selected).lexically_normal();
  const bool profiled = automatic && !profile.empty();
  if (profiled && !r::valid_learning_profile_key(profile))
    throw std::invalid_argument("invalid profile key");
  const bool continuing =
      profiled && resume && profile_output(parent, profile, resume->path.parent_path());
  const auto root =
      continuing ? std::filesystem::weakly_canonical(resume->path.parent_path()) : parent;
  if ((!automatic || continuing) && resume && std::filesystem::exists(root / r::kTrainingRunFile) &&
      std::filesystem::exists(root / r::kTrainingMetricsFile)) {
    std::optional<r::TrainingRun> run;
    try {
      run = ReadRun(root);
    } catch (const std::exception&) {
    }
    if (run && (std::filesystem::weakly_canonical(resume->path.parent_path()) ==
                    std::filesystem::weakly_canonical(root) &&
                resume->resumable && owns_checkpoint_attempt(*run, *resume) &&
                resume->evaluated_weights == run->evaluated_weights &&
                resume->class_layout == run->class_layout))
      return root;
  }
  return reserve_run_output(parent, !automatic && !resume, profiled ? profile : "run");
}
}  // namespace mmltk::controller::services

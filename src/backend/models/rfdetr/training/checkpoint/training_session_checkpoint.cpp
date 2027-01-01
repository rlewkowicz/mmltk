#include "frameworks/process/subprocess_utils.h"
#include "detail/training_session_checkpoint.h"
#include "detail/training_document.h"
#include "detail/training_identity_v1.h"
#include "optimization/training_ops_private.h"
#include "detail/checkpoint_private.h"
#include "backend/models/rfdetr/core/artifact_publication.h"
#include "backend/models/rfdetr/core/class_layout.h"
#include "backend/models/rfdetr/contract/training_artifacts.h"
#include "backend/models/rfdetr/contract/training_metrics.h"
#include "backend/models/rfdetr/contract/execution_plan.h"
#include "common/io/file_digest.h"
#include "common/io/file_memory.h"
#include "frameworks/serialization/reflected_cbor.h"
#include "pch_std.h"
#include "frameworks/serialization/reflected_json.h"
#include "pch_linux.h"

namespace mmltk::backend::models::rfdetr {
std::string training_dataset_identity(const mmltk::backend::data::FileHeader& header,
                                      const mmltk::common::io::FileSnapshot& file,
                                      std::string_view configuration,
                                      std::span<const std::byte> source_metadata) {
  /// Uses shared SHA-256 support to combine source metadata, modification facts and model
  /// configuration.
  namespace io = mmltk::common::io;
  static_assert(std::has_unique_object_representations_v<mmltk::backend::data::FileHeader>);
  io::Sha256Hasher identity;
  if (source_metadata.empty())
    identity.Update({reinterpret_cast<const std::uint8_t*>(&header), sizeof(header)});
  else
    identity.Update(
        {reinterpret_cast<const std::uint8_t*>(source_metadata.data()), source_metadata.size()});
  // Exclude inode/device and ctime so moving or copying an immutable dataset
  // with its modification time preserved retains the same session identity.
  const std::array<std::uint64_t, 3> generation{
    file.bytes, static_cast<std::uint64_t>(file.modified_seconds),
    static_cast<std::uint64_t>(file.modified_nanoseconds)};
  identity.Update({reinterpret_cast<const std::uint8_t*>(generation.data()), sizeof(generation)});
  identity.Update(
      {reinterpret_cast<const std::uint8_t*>(configuration.data()), configuration.size()});
  return io::sha256_hex(identity.Finish());
}

std::string training_configuration_identity(const NativeRfDetrConfig& config,
                                            const ModelClassLayout& layout, std::uint32_t schema) {
  if (schema == 2)
    return encode_checkpoint_configuration(config) + encode_class_layout(layout);
  if (schema != 1 || config.has_keypoints() || config.backbone.kind != BackboneKind::DinoV2Small ||
      layout.foreground.keypoints || layout.class_name_evidence.keypoints)
    throw std::invalid_argument(
        "baseline session identity cannot represent the requested model/schema");
  /// Selects the frozen version-one projection for configurations representable by that schema.
  namespace historical = detail::training_identity_v1;
  /// Encodes the projected version-one class layout under its original limits.
  namespace serial = mmltk::frameworks::serialization;
  if (mmltk::frameworks::reflection::validate_reflected_fields(config.training_supervision))
    throw std::runtime_error("record violates reflected persistence constraints");
  // Keep current input admission, but serialize only the frozen historical
  // values. Neither current member additions nor JSON key removal define v1.
  const ResolvedClassLayout validated(layout);
  const auto old_config = historical::project<historical::Configuration>(config);
  const auto old_layout = historical::project<historical::ModelClassLayout>(layout);
  std::ostringstream signature;
  signature << std::hexfloat;
  mmltk::frameworks::reflection::visit_materialized_members<historical::Configuration>(
      [&]<class Field>(const auto& fact) {
        const auto& value = old_config.*Field::pointer;
        if constexpr (std::same_as<typename Field::member_type,
                                   historical::TrainingSupervisionConfig>) {
          std::array<std::byte, historical::kSupervisionLimits.max_bytes> scratch{};
          signature
              << serial::reflected_json(value, scratch, historical::kSupervisionLimits).dump();
        } else
          signature << fact.member_name << '=' << value << ';';
      });
  serial::wire::ByteBuffer bytes;
  if (!serial::encode(old_layout, bytes, historical::kClassLayoutLimits))
    throw std::invalid_argument("cannot encode RF-DETR class record");
  signature << serial::json_from_cbor({bytes, {}}, historical::kClassLayoutLimits).dump();
  return signature.str();
}

namespace {
/// Uses file snapshots and descriptor-relative I/O to keep generation operations anchored.
namespace io = mmltk::common::io;
/// Encodes and decodes immutable training plans through reflected wire records.
namespace serial = mmltk::frameworks::serialization;
/// Lock name coordinating public pointer changes with session readers.
constexpr std::string_view kSessionLockFile = ".session.lock";
/// Per-generation lock name protecting files still in use by admitted readers.
constexpr std::string_view kGenerationLeaseFile = ".lease";
/// Constrains immutable plan bytes to the reflected maximum and nesting to 32 levels.
constexpr serial::wire::Limits kPlanLimits{
  .max_bytes = serial::reflected_maximum_cbor_bytes<TrainingPlanState>(),
  .max_items = std::numeric_limits<std::uint64_t>::max(),
  .max_depth = 32};

/// Opens and acquires a scoped file lock, translating a cancelled wait into publication
/// cancellation.
io::ScopedFd lock(const std::filesystem::path& path, int operation, std::stop_token stop = {}) {
  io::ScopedFd file(::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600));
  if (file.get() < 0)
    throw std::runtime_error("training generation lease is unavailable");
  try {
    frameworks::process::acquire_file_lock(file.get(), operation, stop,
                                           "training generation lease is unavailable");
  } catch (const frameworks::process::CapturedChildAborted& error) {
    if (error.reason() == frameworks::process::CapturedChildAbortReason::Cancelled)
      throw ArtifactPublicationCancelled{};
    throw;
  }
  return file;
}

/// Stops admission with a publication cancellation error when requested.
void cancel(std::stop_token stop) {
  if (stop.stop_requested())
    throw ArtifactPublicationCancelled{};
}

/// Checks a model's shard, attempt, plan, precision, optimizer, EMA age and request against its
/// generation.
detail::TrainingContinuation admit_model(const DecodedNativeModelState& model,
                                         const std::filesystem::path& file,
                                         const TrainingSessionManifest& manifest,
                                         const TrainingPlanState& plan, std::size_t index,
                                         const TrainingBatchPartition& partition,
                                         std::optional<TrainingBatchGrant>& grant,
                                         std::stop_token stop = {}) {
  const auto& entry = manifest.models[index];
  if (index >= plan.shards.size() || entry.model_id != plan.shards[index].model_id ||
      !model.admitted_archive())
    throw std::runtime_error("missing or mixed training generation");
  auto continuation = detail::read_training_continuation(*model.admitted_archive());
  if (!continuation || continuation->values.training_attempt_id != manifest.attempt_id ||
      continuation->values.data.model_id != entry.model_id ||
      continuation->values.data.plan_hash != plan.plan_hash ||
      continuation->values.data.epoch != manifest.epoch)
    throw std::runtime_error("session continuation identity differs");
  const auto& values = continuation->values;
  if (static_cast<std::uint64_t>(values.grad_scaler_growth_tracker) >
          values.schedule.consumed_attempts ||
      values.grad_scaler_growth_tracker >= GradScaler::kGrowthInterval ||
      (manifest.precision != ComputePrecision::Float16 &&
       (values.grad_scaler_scale != GradScaler::kInitialScale ||
        values.grad_scaler_growth_tracker != 0)))
    throw std::runtime_error(
        "session gradient scaler state differs from admitted precision or age");
  if (manifest.request.use_ema &&
      static_cast<std::uint64_t>(values.ema_completed_updates) != values.schedule.consumed_attempts)
    throw std::runtime_error("session EMA age differs from model attempt count");
  auto expected = manifest.request;
  if (expected.lane_configuration.mode != TrainLaneMode::SharedGradients) {
    const auto recipe = std::ranges::find(expected.lane_configuration.models, entry.model_id,
                                          &TrainModelSettings::model_id);
    if (recipe == expected.lane_configuration.models.end())
      throw std::runtime_error("session model lacks an admitted recipe");
    expected.recipe = recipe->recipe;
  }
  detail::require_active_training_continuation(*continuation, expected, partition);
  if (grant && *grant != values.batch_grant)
    throw std::runtime_error("session models disagree on training memory grant");
  if (!grant)
    grant = values.batch_grant;
  (void)detail::inspect_training_model_checkpoint(model, file, stop, &*continuation);
  return std::move(*continuation);
}

/// Accumulates consistency checks and file proofs across models of one generation.
class GenerationAdmission final {
public:
  /// Requires a nonempty model set matching the number of shards in a hashed plan.
  GenerationAdmission(const TrainingSessionManifest& manifest, const TrainingPlanState& plan)
      : manifest_(manifest), plan_(plan), partition_(manifest.request) {
    if (!plan.plan_hash || plan.shards.size() != manifest.models.size() || manifest.models.empty())
      throw std::runtime_error("invalid session data plan");
    evidence.reserve(manifest.models.size());
  }

  /// Reopens one model, verifies any supplied checksum and records common semantics and exact file
  /// evidence.
  [[nodiscard]] std::pair<DecodedNativeModelState, detail::TrainingContinuation> admit(
      const std::filesystem::path& path, std::size_t index,
      std::optional<std::string_view> checksum, std::stop_token stop = {}) {
    cancel(stop);
    auto model = decode_native_model_state(path, stop);
    if (checksum && *checksum != io::sha256_hex(model.class_artifact->file()->sha256))
      throw std::runtime_error("missing or mixed training generation");
    auto continuation = admit_model(model, path, manifest_, plan_, index, partition_, grant_, stop);
    if (!semantics_)
      semantics_ = model.metadata;
    else if (!same_native_model_semantics(model.metadata, *semantics_))
      throw std::runtime_error("session model semantics differ");
    evidence.push_back(model.class_artifact);
    return {std::move(model), std::move(continuation)};
  }

  /// Borrows the shared model metadata established by the first admitted member.
  [[nodiscard]] const NativeCheckpointMetadata& semantics() const { return semantics_.value(); }

  /// Retained file proofs for rechecking members after their tensors are released.
  std::vector<std::shared_ptr<const ClassArtifactAdmission>> evidence;

private:
  /// Borrowed publication metadata identifying every model and its expected continuation.
  const TrainingSessionManifest& manifest_;
  /// Borrowed immutable shard layout used to check member identities.
  const TrainingPlanState& plan_;
  /// Resolved physical batch distribution for the session request.
  TrainingBatchPartition partition_;
  /// First admitted memory grant against which remaining members are compared.
  std::optional<TrainingBatchGrant> grant_;
  /// First admitted model's topology and class metadata for cross-member validation.
  std::optional<NativeCheckpointMetadata> semantics_;
};

/// Validates referenced best weights and their shared identities, reusing matching retained or
/// supplied admissions.
std::vector<std::shared_ptr<const TrainingArtifactAdmission>> admit_best_candidates(
    const TrainingSessionManifest& manifest, const NativeCheckpointMetadata& semantics,
    std::span<const std::shared_ptr<const TrainingArtifactAdmission>> retained = {},
    std::span<const std::shared_ptr<const TrainingArtifactAdmission>> supplied = {},
    std::stop_token stop = {}) {
  if (manifest.models.size() > kMaximumTrainingModels || supplied.size() > kMaximumTrainingModels)
    throw std::invalid_argument("session candidate capacity exceeded");
  std::vector<std::shared_ptr<const TrainingArtifactAdmission>> result(manifest.models.size());
  std::unordered_map<std::filesystem::path, std::size_t> first_model;
  for (std::size_t index = 0; index < manifest.models.size(); ++index) {
    cancel(stop);
    const auto& model = manifest.models[index];
    if (!model.best)
      continue;
    const auto& best = *model.best;
    if (best.weights !=
        (manifest.request.use_ema ? EvaluatedWeights::Ema : EvaluatedWeights::Ordinary))
      throw std::runtime_error("session candidate weight kind differs");
    const auto path = io::resolved_file_entry(best.path);
    const auto [found, inserted] = first_model.emplace(path, index);
    auto& admission = result[index];
    if (!inserted) {
      const auto first = found->second;
      const auto& original = *manifest.models[first].best;
      auto identified = best;
      identified.model_id = original.model_id;
      identified.attempt = original.attempt;
      identified.path = original.path;
      if (identified != original)
        throw std::runtime_error("shared session candidate identities differ");
      admission = result[first];
    } else {
      const auto matches_path = [&](const auto& proof) {
        return proof && io::resolved_file_entry(proof->evidence()->artifact_path()) == path;
      };
      const auto previous = std::ranges::find_if(retained, matches_path);
      if (previous != retained.end())
        admission = *previous;
      else if (const auto provided = std::ranges::find_if(supplied, matches_path);
               provided != supplied.end())
        admission = *provided;
      else {
        auto fresh = std::make_shared<TrainingArtifactAdmission>(best, stop);
        fresh->release_decoded_state();
        admission = std::move(fresh);
      }
      if (!same_native_model_semantics(admission->metadata(), semantics))
        throw std::runtime_error("session candidate semantics differ");
    }
    admission->require_matches(best, stop);
  }
  return result;
}

/// Rechecks every recorded best candidate against its retained proof before publication or reuse.
void require_best_candidates(
    const TrainingSessionManifest& manifest,
    std::span<const std::shared_ptr<const TrainingArtifactAdmission>> proofs,
    std::stop_token stop = {}) {
  for (std::size_t index = 0; index < manifest.models.size(); ++index) {
    if (const auto& best = manifest.models[index].best)
      proofs[index]->require_matches(*best, stop);
  }
}
}  // namespace

bool is_training_session_manifest(const std::filesystem::path& path) {
  return path.extension() == ".json";
}

/// Keeps reader capacity, generation access and file identities alive independently of decoded
/// state.
struct TrainingSessionAdmission::Lease final {
  /// Captures the public pointer and claims one of sixteen reader slots without waiting, throwing
  /// on exhaustion.
  explicit Lease(const std::filesystem::path& path)
      : selected(path), snapshot(io::FileSnapshot::Read(path)) {
    const auto directory = std::filesystem::canonical(path).parent_path();
    for (unsigned slot = 0; slot < 16; ++slot) {
      io::ScopedFd candidate(
          ::open((directory / (".session.reader-" + std::to_string(slot))).c_str(),
                 O_RDWR | O_CREAT | O_CLOEXEC, 0600));
      if (candidate.get() < 0)
        throw std::runtime_error("training session reader lease is unavailable");
      if (::flock(candidate.get(), LOCK_EX | LOCK_NB) == 0) {
        reader = std::move(candidate);
        break;
      }
      if (errno != EWOULDBLOCK && errno != EAGAIN)
        throw std::runtime_error("training session reader lease failed");
    }
    if (reader.get() < 0)
      throw std::runtime_error("training session reader capacity exhausted");
  }

  /// Original manifest path rechecked for replacement during admission.
  std::filesystem::path selected;
  /// File identity of the selected public manifest at admission.
  io::FileSnapshot snapshot;
  /// Exclusive reader slot retained for the lifetime of this admission.
  io::ScopedFd reader;
  /// Shared generation lock preventing retirement while readers remain.
  io::ScopedFd descriptor;
  /// Immutable plan paths and file snapshots to verify before reuse.
  std::vector<std::pair<std::filesystem::path, io::FileSnapshot>> files;
  /// Model and class companion evidence retained after archive release.
  std::vector<std::shared_ptr<const ClassArtifactAdmission>> evidence;
  /// Per-model best artifact proofs retained independently of current model tensors.
  std::vector<std::shared_ptr<const TrainingArtifactAdmission>> candidates;
};

TrainingSessionAdmission::TrainingSessionAdmission(const std::filesystem::path& path,
                                                   std::stop_token stop)
    : lease_(std::make_unique<Lease>(path)) {
  cancel(stop);
  const auto root = std::filesystem::canonical(path).parent_path();
  const auto admission = lock(root / kSessionLockFile, LOCK_SH, stop);
  manifest_ = read_training_manifest(path);
  const auto generation = root / kTrainingGenerationsDirectory / manifest_.generation;
  lease_->descriptor = lock(generation / kGenerationLeaseFile, LOCK_SH, stop);
  const auto plan_path = generation / kTrainingPlanFile;
  lease_->files.emplace_back(plan_path, io::FileSnapshot::Read(plan_path));
  if (io::sha256_hex(io::sha256_file(plan_path)) != manifest_.plan_sha256)
    throw std::runtime_error("session data plan checksum differs");
  const auto plan_file = io::MappedFile::open_readonly(plan_path.string());
  if (plan_file.size() > kPlanLimits.max_bytes)
    throw std::runtime_error("session data plan exceeds schema");
  auto decoded = serial::decode<TrainingPlanState>(
      {std::span(reinterpret_cast<const std::byte*>(plan_file.data()), plan_file.size()), {}},
      kPlanLimits);
  if (!decoded)
    throw std::runtime_error("invalid session data plan");
  plan_ = std::make_shared<const TrainingPlanState>(std::move(*decoded));
  GenerationAdmission members(manifest_, *plan_);
  models_.reserve(manifest_.models.size());
  continuations_.reserve(manifest_.models.size());
  for (std::size_t index = 0; index < manifest_.models.size(); ++index) {
    const auto& entry = manifest_.models[index];
    auto [model, continuation] = members.admit(root / entry.path, index, entry.sha256, stop);
    models_.push_back(std::move(model));
    continuations_.push_back(std::move(continuation));
  }
  lease_->evidence = std::move(members.evidence);
  lease_->candidates = admit_best_candidates(manifest_, members.semantics(), {}, {}, stop);
  require_unchanged(stop);
}

TrainingSessionAdmission::~TrainingSessionAdmission() = default;
TrainingSessionAdmission::TrainingSessionAdmission(TrainingSessionAdmission&&) noexcept = default;

TrainingSessionAdmission& TrainingSessionAdmission::operator=(
    TrainingSessionAdmission&& other) noexcept {
  if (this == &other)
    return *this;
  release_decoded_state();
  lease_ = std::move(other.lease_);
  manifest_ = std::move(other.manifest_);
  plan_ = std::move(other.plan_);
  models_ = std::move(other.models_);
  continuations_ = std::move(other.continuations_);
  return *this;
}

void TrainingSessionAdmission::require_unchanged(std::stop_token stop) const {
  lease_->snapshot.RequireUnchanged(lease_->selected);
  for (const auto& [path, snapshot] : lease_->files)
    snapshot.RequireUnchanged(path);
  for (const auto& evidence : lease_->evidence)
    evidence->RequireUnchanged(stop);
  require_best_candidates(manifest_, lease_->candidates, stop);
}

void TrainingSessionAdmission::release_decoded_state() {
  models_.clear();
  continuations_.clear();
  plan_.reset();
}

const TrainingPlanState& TrainingSessionAdmission::plan() const {
  if (!plan_)
    throw std::logic_error("session decoded plan has been released");
  return *plan_;
}

std::shared_ptr<const TrainingArtifactAdmission> TrainingSessionAdmission::best_admission(
    std::size_t index) const {
  return lease_->candidates.at(index);
}

TrainingSessionCheckpoint::TrainingSessionCheckpoint(std::filesystem::path directory)
    : path_(std::filesystem::absolute(directory) / kTrainingSessionFile) {
  const auto selected = path_.parent_path();
  std::filesystem::create_directories(selected);
  directory_fd_.reset(::open(selected.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC));
  if (directory_fd_.get() < 0)
    throw io::errno_error("open training session directory", selected.string());
  directory_ = std::filesystem::path("/proc/self/fd") / std::to_string(directory_fd_.get()) / ".";
  require_selected_directory();
  std::filesystem::create_directories(directory_ / kTrainingGenerationsDirectory);
}

void TrainingSessionCheckpoint::require_selected_directory() const {
  if (!std::filesystem::equivalent(path_.parent_path(), directory_))
    throw std::runtime_error("selected training session directory changed: " +
                             path_.parent_path().string());
}

void TrainingSessionCheckpoint::publish(
    TrainingSessionManifest& value, const TrainingPlanState& plan,
    std::function_ref<void(const std::filesystem::path&, std::size_t)> serialize,
    std::span<const std::shared_ptr<const TrainingArtifactAdmission>> candidates,
    std::function_ref<void(TrainingPublicationStep)> observe) {
  if (value.models.empty() || value.models.size() > kMaximumTrainingModels)
    throw std::invalid_argument("invalid session model count");
  require_selected_directory();
  const auto writer = lock(directory_ / ".session.writer", LOCK_EX | LOCK_NB);
  const auto manifest_path = directory_ / kTrainingSessionFile;
  TrainingSessionManifest next = value;
  TrainingSessionManifest current;
  if (std::filesystem::exists(manifest_path)) {
    current = read_training_manifest(manifest_path);
    next.previous_generation = current.generation;
  }
  {
    const auto pointer_lock = lock(directory_ / kSessionLockFile, LOCK_EX);
    retire(current);
  }
  next.generation = training_artifact_identity();
  const auto staging = directory_ / kTrainingGenerationsDirectory / next.generation;
  if (!std::filesystem::create_directory(staging))
    throw std::runtime_error("training generation identity already exists");
  bool committed = false;
  try {
    auto staged_lease = lock(staging / kGenerationLeaseFile, LOCK_EX);
    observe(TrainingPublicationStep::Created);
    serial::wire::ByteBuffer bytes;
    if (!serial::encode(plan, bytes, kPlanLimits))
      throw std::runtime_error("invalid immutable training plan");
    const auto plan_path = staging / kTrainingPlanFile;
    const auto plan_file = stage_artifact_bytes(plan_path.string(), bytes);
    const auto plan_identity = io::FileSnapshot::Read(plan_path);
    next.plan_sha256 = io::sha256_hex(io::sha256_file(plan_path));
    observe(TrainingPublicationStep::PlanWritten);
    GenerationAdmission members(next, plan);
    for (std::size_t index = 0; index < next.models.size(); ++index) {
      auto& model = next.models[index];
      model.path = training_generation_model_path(next.generation, model.model_id);
      const auto path = directory_ / model.path;
      serialize(path, index);
      observe(TrainingPublicationStep::ModelWritten);
      auto [decoded, continuation] = members.admit(path, index, std::nullopt);
      model.sha256 = io::sha256_hex(decoded.class_artifact->file()->sha256);
      io::FileHandle::open_readonly(path.string()).sync_data();
      decoded.class_artifact->RequireUnchanged();
      observe(TrainingPublicationStep::ModelValidated);
    }
    observe(TrainingPublicationStep::Serialized);
    validate_training_session_manifest(next);
    auto admitted_candidates =
        admit_best_candidates(next, members.semantics(), candidates_, candidates);
    observe(TrainingPublicationStep::Validated);
    const auto generation_manifest = staging / kTrainingGenerationManifestFile;
    write_training_manifest(generation_manifest, next);
    io::sync_parent_directory(generation_manifest);
    io::sync_parent_directory(staging);
    observe(TrainingPublicationStep::Synced);
    const auto pointer_lock = lock(directory_ / kSessionLockFile, LOCK_EX);
    plan_identity.RequireUnchanged(plan_path);
    for (const auto& evidence : members.evidence)
      evidence->RequireUnchanged();
    require_best_candidates(next, admitted_candidates);
    require_selected_directory();
    write_training_manifest(manifest_path, next);
    committed = true;
    candidates_ = std::move(admitted_candidates);
    value = next;
    observe(TrainingPublicationStep::Published);
    staged_lease.reset();
    retire(next);
    observe(TrainingPublicationStep::Retained);
  } catch (...) {
    if (!committed) {
      std::error_code ignored;
      std::filesystem::remove_all(staging, ignored);
    } else {
      try {
        const auto pointer_lock = lock(directory_ / kSessionLockFile, LOCK_EX);
        retire(next);
      } catch (...) {
      }
    }
    throw;
  }
  require_selected_directory();
}

void TrainingSessionCheckpoint::retire(const TrainingSessionManifest& current) {
  for (const auto& entry :
       std::filesystem::directory_iterator(directory_ / kTrainingGenerationsDirectory)) {
    if (!entry.is_directory() || entry.path().filename() == current.generation ||
        entry.path().filename() == current.previous_generation)
      continue;
    io::ScopedFd lease(
        ::open((entry.path() / kGenerationLeaseFile).c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600));
    if (lease.get() < 0 || ::flock(lease.get(), LOCK_EX | LOCK_NB) != 0)
      continue;
    std::filesystem::remove_all(entry.path());
  }
}
}  // namespace mmltk::backend::models::rfdetr

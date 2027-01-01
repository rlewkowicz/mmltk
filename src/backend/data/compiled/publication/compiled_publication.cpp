#include "detail/compiled_publication.h"
#include "compiled/compiled_migration.h"
#include "compiled/compiled_file_utils.h"
#include "compiled/compiled_object_manifest.h"
#include "common/io/file_digest.h"
#include "common/io/file_memory.h"
#include "common/io/path_publication.h"
#include "common/io/staging_directory.h"
#include "pch_std.h"
#include "pch_linux.h"

namespace mmltk::backend::data {
namespace {
/// Use tensor generation records for staging, exchange and recovery.
using namespace tensor;
/// Keep publication descriptors open with scoped ownership.
using common::io::FileHandle;
/// Compare recovery records and staged names against observed file identities.
using common::io::FileSnapshot;
/// Address pending, archived and published files through filesystem paths.
namespace fs = std::filesystem;
/// Observe cancellation at interruptible publication boundaries.
using Cancellation = common::concurrency::CancellationObservation;
/// Prefix the intent or staging name of an unfinished attempt.
constexpr std::string_view pending_prefix = ".tensor-pending-";
/// Prefix the archived name of a displaced generation.
constexpr std::string_view previous_prefix = ".tensor-previous-";
/// Name a final coordinator before exchange or the displaced coordinator afterward.
constexpr std::string_view final_prefix = ".tensor-final-";
/// Prefix receipts paired with a direct publication attempt.
constexpr std::string_view receipt_prefix = ".tensor-receipt-";
/// Prefix proof records linking successive direct publications.
constexpr std::string_view transition_prefix = ".tensor-transition-";
/// Locate the proof of an outer directory exchange inside its tree.
constexpr std::string_view exchange_name = ".tensor-exchange";

/// Append the attempt token to a recovery record prefix.
std::string record_name(std::string_view prefix, std::string_view token) {
  return std::string(prefix).append(token);
}

/// Identify a direct publication by the UUID of its first successor member.
std::string attempt_token(const Manifest& manifest) {
  return uuid_text(manifest.members.front().shard);
}

/// Derive all direct publication paths from the same successor identity.
struct DirectNames {
  /// Borrow the attempt identifier shared across recovery edges.
  std::string_view token;

  /// Name the pre-publication record of intended member locations.
  [[nodiscard]] std::string intent() const { return record_name(pending_prefix, token); }

  /// Name the durable receipt associated with this attempt.
  [[nodiscard]] std::string receipt() const { return record_name(receipt_prefix, token); }

  /// Name the staged coordinator or its displaced predecessor during exchange.
  [[nodiscard]] std::string pending() const { return record_name(final_prefix, token); }

  /// Name the retained predecessor after the exchange completes.
  [[nodiscard]] std::string archive() const { return record_name(previous_prefix, token); }

  /// Name the record proving which generation this attempt displaced.
  [[nodiscard]] std::string proof() const { return record_name(transition_prefix, token); }
};

/// Bind outer staging and archive names to a single destination basename.
struct OuterNames final {
  /// Reserve the six characters filled by private directory creation.
  static constexpr std::string_view pattern = "XXXXXX";
  /// Prefix a private attempt directory for this output.
  std::string pending;
  /// Prefix the retained predecessor directory for this output.
  std::string previous;

  /// Derive both recovery prefixes from the destination filename.
  explicit OuterNames(const fs::path& output) {
    const auto name = "." + output.filename().native();
    pending = record_name(name, pending_prefix);
    previous = record_name(name, previous_prefix);
  }

  /// Return the matching archive name only for a valid pending basename.
  [[nodiscard]] std::optional<std::string> archive(std::string_view name) const {
    if (!name.starts_with(pending) || name.size() != pending.size() + pattern.size() ||
        name.contains('/'))
      return {};
    return record_name(previous, name.substr(pending.size()));
  }
};

/// Synchronize every directory from the canonical staging path through the filesystem root.
void sync_ancestry(fs::path path) {
  for (path = fs::canonical(path);; path = path.parent_path()) {
    FileHandle directory(::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (directory.get() < 0 || ::fsync(directory.get()))
      throw common::io::errno_error("sync publication ancestry", path.string());
    if (path == path.root_path())
      break;
  }
}

/// Identify an actual directory by device and inode, refusing symlinks.
std::string tree_node(const fs::path& path) {
  struct stat node{};
  if (::lstat(path.c_str(), &node) || !S_ISDIR(node.st_mode))
    throw std::runtime_error("invalid publication tree");
  return std::format("{} {}", node.st_dev, node.st_ino);
}

/// Bind a coordinator checksum and file identity to its containing directory.
std::string generation_id(const fs::path& tree, const FileSnapshot& file,
                          const Manifest& manifest) {
  return std::format("{} {} {} {}", tree_node(tree), file.device, file.inode,
                     common::io::sha256_hex(manifest.control.checksum));
}

/// Identify a tensor tree or hash the legacy split inventory without reading image payloads.
std::string tree_id(const fs::path& path, const Object* object) {
  if (object)
    return generation_id(path, object->snapshot(), object->manifest());
  // An exchanged legacy tree has no coordinator. Bind its actual split
  // inventory without traversing symlinks or hashing the image payload.
  std::map<fs::path, FileSnapshot> splits;
  for (const auto& item : fs::directory_iterator(path))
    if (item.path().extension() == ".bin") {
      if (!fs::is_regular_file(item.symlink_status()))
        throw std::runtime_error("invalid legacy exchange member");
      splits.emplace(item.path().filename(), FileSnapshot::Read(item.path()));
    }
  std::string inventory;
  for (const auto& [name, file] : splits)
    inventory +=
        std::format("{}:{} {} {} {} {} {} {} {}\n", name.native().size(), name.native(),
                    file.device, file.inode, file.bytes, file.modified_seconds,
                    file.modified_nanoseconds, file.changed_seconds, file.changed_nanoseconds);
  return tree_node(path) + " legacy " + common::io::sha256_text_hex(inventory);
}

/// Read one bounded regular recovery file with a unique link and stable identity.
FileSnapshot read_recovery_file(const fs::path& path, std::string& bytes, std::size_t limit) {
  FileHandle file(::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW));
  struct stat st{};
  if (file.get() < 0 || ::fstat(file.get(), &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1)
    throw std::runtime_error("aliased or missing recovery entry");
  const auto snapshot = FileSnapshot::Read(file.get(), path);
  if (!snapshot.bytes || snapshot.bytes > limit)
    throw std::runtime_error("invalid recovery record length");
  bytes.resize(snapshot.bytes);
  snapshot.ReadContents(file, path, bytes);
  return snapshot;
}

/// Describe a recoverable transition from one verified tree or coordinator to another.
struct Exchange {
  /// Identify the pending basename or direct attempt token anchoring the exchange.
  std::string name;
  /// Record the expected identity of the displaced generation.
  std::string previous;
  /// Record the identity of the intended successor.
  std::string next;

  /// Find a unique matching predecessor at the staging or archive name, optionally rejecting
  /// competing entries. A direct UUID reserves both names. Other temporary directories qualify only
  /// when their trees match.
  template <class Entries, class Identity>
  auto displaced(Entries& entries, const fs::path& pending, const fs::path& archive,
                 Identity identity, bool exclusive) const {
    auto found = entries.end();
    for (const auto* path : {&pending, &archive}) {
      const auto candidate = entries.find(*path);
      if (candidate == entries.end())
        continue;
      if (candidate->second.*identity != previous) {
        if (exclusive)
          return entries.end();
        continue;
      }
      if (found != entries.end())
        return entries.end();
      found = candidate;
    }
    return found;
  }

  /// Serialize both identities with the proof file's device and inode and append an integrity
  /// checksum.
  std::string encode(const FileSnapshot& file) const {
    const auto body =
        std::format("{}\n{}\n{}\n{} {}\n", name, previous, next, file.device, file.inode);
    return body + common::io::sha256_text_hex(body);
  }

  /// Create a unique read-only exchange record, synchronize it and return its file identity.
  FileSnapshot persist(int directory, const fs::path& path) const {
    FileHandle file(::openat(directory, path.filename().c_str(),
                             O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0444));
    if (file.get() < 0)
      throw common::io::errno_error("create exchange identity", path.string());
    const auto bytes = encode(FileSnapshot::Read(file.get(), path));
    if (bytes.size() > PAGE_SIZE || name.contains('\n'))
      throw std::runtime_error("invalid exchange identity");
    file.pwrite_all(bytes.data(), bytes.size(), 0);
    if (::fsync(file.get()))
      throw common::io::errno_error("sync exchange identity", path.string());
    if (::fsync(directory))
      throw common::io::errno_error("sync exchange directory", path.string());
    return FileSnapshot::Read(file.get(), path);
  }

  /// Check the bounded exchange record against its own file identity and checksum.
  static Exchange read(const fs::path& path) {
    std::string bytes;
    const auto file = read_recovery_file(path, bytes, PAGE_SIZE);
    std::string_view remaining = bytes;
    const auto field = [&] {
      const auto end = remaining.find('\n');
      if (end == std::string_view::npos || !end)
        throw std::runtime_error("truncated exchange identity");
      std::string value(remaining.substr(0, end));
      remaining.remove_prefix(end + 1);
      return value;
    };
    Exchange result{field(), field(), field()};
    if (bytes != result.encode(file))
      throw std::runtime_error("changed exchange identity");
    return result;
  }
};

/// Open an indexed tensor generation when a coordinator exists, otherwise return empty.
std::shared_ptr<const Object> pin_tree(const fs::path& path) {
  if (!fs::exists(path / coordinator_name))
    return {};
  const auto live = LiveManifest::open(path);
  return Object::index(live, live->path(live->manifest().splits.front().split));
}

/// Resolve an absolute normalized destination and reject empty paths and filesystem roots.
fs::path normalized_output(const fs::path& input) {
  if (input.empty())
    throw std::invalid_argument("empty publication destination");
  auto result = fs::absolute(input).lexically_normal();
  if (result.filename().empty())
    result = result.parent_path();
  if (result == result.root_path())
    throw std::invalid_argument("unsafe compiled destination");
  return result;
}
}  // namespace

bool tensor::split_alias(const fs::path& alias, bool allow_absent) {
  const auto status = fs::symlink_status(alias);
  return !fs::exists(status)
             ? allow_absent
             : fs::is_symlink(status) && fs::read_symlink(alias) == coordinator_name;
}

fs::path detail::publication_path(const fs::path& input) {
  auto result = normalized_output(input);
  if (fs::is_symlink(result))
    throw std::invalid_argument("unsafe compiled destination");
  return result;
}

void detail::protect_compilation_paths(const fs::path& left, const fs::path& right) {
  const auto x = fs::absolute(left), y = fs::absolute(right);
  const auto a = fs::weakly_canonical(x), b = fs::weakly_canonical(y);
  const auto lexical = [](const fs::path& root, const fs::path& item) {
    return std::ranges::mismatch(root, item).in1 == root.end();
  };
  const auto l = x.lexically_normal(), r = y.lexically_normal();
  const auto contains = [](const fs::path& root, fs::path item) {
    while (true) {
      if (item == root || (fs::exists(item) && fs::exists(root) && fs::equivalent(root, item)))
        return true;
      if (item == item.root_path())
        return false;
      item = item.parent_path();
    }
  };
  if (lexical(l, r) || lexical(r, l) || contains(a, b) || contains(b, a))
    throw std::invalid_argument("compiled source, cache, output and shard paths must be disjoint");
}

detail::PublicationLock::PublicationLock(const fs::path& output, bool cache_preflight)
    : output_(normalized_output(output)),
      name_(output_.parent_path() / ("." + output_.filename().string() + ".publication.lock"),
            common::io::FilePublicationLock::Links::SingleEntry),
      aliased_(fs::is_symlink(output_) || (output_ != output && fs::is_symlink(output))) {
  if (aliased_ && !cache_preflight)
    throw std::invalid_argument("unsafe compiled destination");
  lock_ = name_.Open(true);
  if (::flock(lock_.get(), LOCK_EX | LOCK_NB))
    throw common::io::errno_error("lock compiled destination", name_.path().string());
  // Legacy benchmark admission reports cache conflicts against both names.
  // Lock only the sibling name in this case. Never follow the link or grant
  // a compiler the destinations, even if the alias disappears during preflight.
  if (aliased_)
    return;
  if (fs::exists(output_))
    pin_directory();
  coordinator_ = FileSnapshot::ReadIfRegular(output_ / coordinator_name);
}

void detail::PublicationLock::pin_directory() {
  if (directory_.get() < 0)
    directory_ =
        FileHandle(::open(output_.c_str(), O_DIRECTORY | O_NOFOLLOW | O_RDONLY | O_CLOEXEC));
  if (directory_.get() < 0)
    throw common::io::errno_error("pin compiled directory", output_.string());
}

bool detail::PublicationLock::owns(const fs::path& name) const noexcept {
  return common::io::same_staged_node(directory_.get(), AT_FDCWD, name.c_str());
}

void detail::PublicationLock::retire_empty() {
  check();
  if (!present())
    return;
  if (coordinator_ || !fs::is_empty(output_) || !owns(output_) || ::rmdir(output_.c_str()))
    throw std::runtime_error("benchmark output directory is no longer empty or has changed");
  directory_ = {};
  check();
}

void detail::PublicationLock::check() const {
  if (aliased_)
    throw std::invalid_argument("unsafe compiled destination");
  name_.RequireUnchanged();
  if (!present() && (fs::exists(output_) || fs::is_symlink(output_)))
    throw std::runtime_error("publication destination already exists: " + output_.string());
  if ((present() && !owns(output_)) ||
      FileSnapshot::ReadIfRegular(output_ / coordinator_name) != coordinator_)
    throw std::runtime_error("compiled destination changed during publication");
}

void detail::protect_destinations(const Destinations& destinations, const fs::path& path) {
  for (const auto& target : destinations.targets())
    protect_compilation_paths(target.path, path);
}

void detail::PublicationLock::prepare_directory() {
  check();
  fs::create_directories(output_);
  pin_directory();
  check();
}

namespace {
/// Guard source separation and overwrite policy before admitting storage destinations.
Destinations admit_output(const fs::path& output, const CompileOutputOptions& options,
                          const fs::path& source, bool overwrite) {
  if (!source.empty())
    detail::protect_compilation_paths(source, output);
  if (!overwrite && fs::exists(output))
    throw std::runtime_error("artifact output already exists");
  return Destinations(options);
}

/// Validate the normalized output against its source and reserved storage targets.
fs::path checked_output(const fs::path& output, const Destinations& targets,
                        const fs::path& source) {
  auto path = normalized_output(output);
  targets.check();
  detail::protect_destinations(targets, path);
  if (!source.empty()) {
    detail::protect_compilation_paths(source, path);
    detail::protect_destinations(targets, source);
  }
  return path;
}

/// Index file identities by local name for publication checks.
using Entries = std::map<fs::path, FileSnapshot>;

/// Snapshot regular files and symbolic links at the top of an existing tree.
Entries entries(const fs::path& root) {
  Entries result;
  if (fs::exists(root))
    for (const auto& item : fs::directory_iterator(root)) {
      const auto name = item.path().filename();
      if (auto link = FileSnapshot::ReadSymbolicLink(item.path()))
        result.emplace(name, *link);
      else if (item.is_regular_file())
        result.emplace(name, FileSnapshot::Read(item.path()));
    }
  return result;
}
}  // namespace

/// Hold the publication lock and evidence needed to seal and exchange a private tree.
struct CompiledPublicationDirectory::State final {
  /// Serialize writers and pin the public destination for this transaction.
  detail::PublicationLock lock;
  /// Retain the input path for repeated overlap checks.
  fs::path source;
  /// Own admitted targets until they transfer to the writer.
  std::optional<Destinations> destinations;
  /// Keep storage evidence available after the writer takes the destinations.
  std::shared_ptr<const Destinations::Admission> admission;
  /// Preserve cross-volume recovery records when tensor generations are involved.
  bool preserve;
  /// Own the private sibling directory before the exchange.
  common::io::StagingDirectory staging;
  /// Pin the original staging node for descriptor-relative checks.
  FileHandle directory;
  /// Snapshot existing output entries before any replacement.
  Entries before;
  /// Retain the finished staging inventory for comparison before committing.
  Entries after;
  /// Pin the previous tensor object when replacing an existing generation.
  std::shared_ptr<const Object> prior;
  /// Keep the inspected successor alive through final revalidation.
  std::shared_ptr<const Object> next;
  /// Prevent publication before the finished tree has been bound to its evidence.
  bool sealed{};

  /// Lock the protected output, create private staging and reject a legacy replacement of a tensor
  /// tree.
  State(const fs::path& output, Destinations targets, std::string_view prefix,
        std::string_view suffix, const char* error, const fs::path& input)
      : lock(checked_output(output, targets, input),
             input.empty() && targets.options().format == CompileFormat::Legacy12),
        source(input),
        destinations(std::move(targets)),
        admission(destinations->admission()),
        preserve(admission->options.format == CompileFormat::Tensor13 ||
                 (lock.present() && fs::exists(lock.output() / coordinator_name))),
        staging(lock.output(), preserve ? "." : prefix,
                preserve ? record_name(pending_prefix, OuterNames::pattern) : std::string(suffix),
                error),
        directory(::open(staging.path().c_str(), O_DIRECTORY | O_NOFOLLOW | O_RDONLY | O_CLOEXEC)) {
    if (directory.get() < 0)
      throw common::io::errno_error("open compiled staging directory", staging.path().string());
    if (destinations->options().format == CompileFormat::Legacy12 && preserve)
      throw std::runtime_error("cannot overwrite a tensor generation with legacy splits");
    if (lock.present())
      before = entries(lock.output());
    if (preserve) {
      prior = pin_tree(lock.output());
      sync_ancestry(staging.path());
    }
  }

  /// Revalidate source separation and the sealed tensor generation before exchange.
  void check_generation() const {
    if (!source.empty())
      detail::protect_compilation_paths(source, lock.output());
    if (!next)
      return;
    next->require_unchanged();
    const auto& manifest = next->manifest();
    const auto& control = manifest.control;
    const auto& options = admission->options;
    if (control.backend != options.backend || control.shards != options.shards ||
        manifest.members.size() != admission->targets.size() ||
        control.object_bytes > options.byte_budget)
      throw std::runtime_error("tensor generation exceeds or differs from admitted layout");
    for (std::size_t i = 0; i < manifest.members.size(); ++i) {
      const auto& target = admission->targets[i];
      const auto& member = manifest.members[i];
      target.check_identity();
      target.check_member(member);
      if (manifest.paths.at(i).native() != member_path(target, member.shard).native())
        throw std::runtime_error("tensor member path differs from admitted destination");
      detail::protect_compilation_paths(target.path, lock.output());
      detail::protect_compilation_paths(target.path, staging.path());
      if (!source.empty())
        detail::protect_compilation_paths(target.path, source);
    }
  }

  /// Retain nonempty or unreadable tensor staging because named members may exist on other volumes.
  ~State() noexcept {
    if (!preserve)
      return;
    std::error_code error;
    // A failed attempt may already name immutable members on other volumes.
    if (!fs::is_empty(staging.path(), error) || error)
      staging.published();
  }
};

CompiledPublicationDirectory::CompiledPublicationDirectory(const fs::path& output,
                                                           const CompileOutputOptions& options,
                                                           const fs::path& source, bool overwrite)
    : CompiledPublicationDirectory(output, admit_output(output, options, source, overwrite), "",
                                   ".tmp.XXXXXX", "failed to stage compiled artifact", source) {
}

CompiledPublicationDirectory::CompiledPublicationDirectory(
    const fs::path& output, Destinations targets, std::string_view prefix, std::string_view suffix,
    const char* error, const fs::path& source)
    : state_(std::make_unique<State>(output, std::move(targets), prefix, suffix, error, source)) {
}

CompiledPublicationDirectory::~CompiledPublicationDirectory() noexcept = default;

const fs::path& CompiledPublicationDirectory::path() const noexcept {
  return state_->staging.path();
}

const fs::path& CompiledPublicationDirectory::output() const noexcept {
  return state_->lock.output();
}

int CompiledPublicationDirectory::check_staging() const {
  if (state_->sealed || !state_->staging.unchanged() ||
      !common::io::same_staged_node(state_->directory.get(), AT_FDCWD, path().c_str()))
    throw std::runtime_error("invalid staged tree identity");
  return state_->directory.get();
}

Destinations CompiledPublicationDirectory::take_destinations(const fs::path& staging,
                                                             const CompileOutputOptions& options) {
  auto& s = *state_;
  s.lock.check();
  if (!s.destinations || options != s.destinations->options() || s.sealed ||
      detail::publication_path(staging) != path() || !s.staging.unchanged() ||
      !fs::is_empty(path()))
    throw std::runtime_error("invalid private compiled staging directory or layout");
  detail::protect_compilation_paths(path(), output());
  detail::protect_destinations(*s.destinations, path());
  s.destinations->check();
  auto admitted = std::move(*s.destinations);
  s.destinations.reset();
  return admitted;
}

void CompiledPublicationDirectory::seal(std::shared_ptr<const Object> inspected,
                                        std::optional<FileSnapshot> produced) {
  auto& s = *state_;
  check_staging();
  s.lock.check();
  if (s.preserve) {
    s.next = inspected ? std::move(inspected) : pin_tree(path());
    if (!s.next || !produced || s.next->snapshot() != *produced)
      throw std::runtime_error("missing or changed staged generation");
    for (const auto& split : s.next->manifest().splits)
      (void)s.next->view(path() / (split_name(split.split) + ".bin"));
  } else if (produced || inspected)
    throw std::runtime_error("unexpected staged tensor generation");
  s.check_generation();
  if (s.preserve && s.lock.present() && !fs::is_empty(output())) {
    s.lock.check();
    const Exchange record{path().filename().string(), tree_id(output(), s.prior.get()),
                          tree_id(path(), s.next.get())};
    (void)record.persist(check_staging(), path() / exchange_name);
  }
  s.after = entries(path());
  s.sealed = true;
}

std::optional<common::io::PathPublicationResult> CompiledPublicationDirectory::publish(
    bool overwrite, Cancellation stop) {
  auto& s = *state_;
  if (!s.sealed)
    throw std::logic_error("publication requires the inspected tree");
  const auto archive = s.preserve
                           ? output().parent_path() /
                                 OuterNames(output()).archive(path().filename().native()).value()
                           : fs::path{};
  if (s.prior)
    s.prior->require_unchanged();
  s.check_generation();
  s.lock.check();
  if (!s.staging.unchanged() || entries(path()) != s.after || entries(output()) != s.before)
    throw std::runtime_error("compiled publication tree changed");
  throw_if_compiled_validation_cancelled(0, stop);
  if (!overwrite || (s.preserve && s.lock.present() && fs::is_empty(output())))
    s.lock.retire_empty();
  throw_if_compiled_validation_cancelled(0, stop);
  s.lock.check();
  if (!s.staging.unchanged())
    throw std::runtime_error("compiled publication tree changed");
  s.check_generation();
  const bool replaced =
      common::io::commit_staged_path_atomically(path(), output(), overwrite && s.lock.present());
  s.staging.published();
  if (!s.preserve) {
    common::io::PathPublicationResult result{.replaced = replaced};
    if (replaced && s.lock.owns(path()))
      (void)common::io::remove_tree_no_follow(path(), result.cleanup_error);
    return result;
  }
  if (replaced && s.lock.owns(path())) {
    if (!::renameat2(AT_FDCWD, path().c_str(), AT_FDCWD, archive.c_str(), RENAME_NOREPLACE)) {
      try {
        common::io::sync_parent_directory(archive);
      } catch (...) { /* The committed exchange remains durable. */
      }
    }
  }
  return std::nullopt;
}

detail::DirectPublication::DirectPublication(PublicationLock& owner) : owner_(owner) {
  owner.prepare_directory();
  sync_ancestry(owner.output());
  root_ = fs::canonical(owner.output());
  directory_ = FileHandle(::open(root_.c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW));
  if (directory_.get() < 0 || ::flock(directory_.get(), LOCK_EX | LOCK_NB))
    throw common::io::errno_error("lock tensor coordinator", root_.string());
  check();
}

void detail::DirectPublication::check() const {
  owner_.check();
  if (!common::io::same_staged_node(directory_.get(), AT_FDCWD, root_.c_str()) ||
      !owner_.owns(root_))
    throw std::runtime_error("tensor coordinator directory changed");
}

int detail::DirectPublication::write_intent(Manifest& manifest, Cancellation stop) {
  token_ = attempt_token(manifest);
  const DirectNames names{token_};
  intent_ = root_ / names.intent();
  pending_ = root_ / names.pending();
  transition_ = root_ / names.proof();
  check();
  journal_ = FileHandle(::openat(directory_.get(), intent_.filename().c_str(),
                                 O_RDWR | O_CLOEXEC | O_CREAT | O_EXCL | O_NOFOLLOW, 0600));
  if (journal_.get() < 0)
    throw common::io::errno_error("reserve tensor intent");
  const auto intent = manifest.encode();
  (void)Manifest::decode_bytes(intent, stop, true);
  journal_.pwrite_all(intent.data(), intent.size(), 0, nullptr, stop);
  if (::fsync(journal_.get()) || ::fsync(directory_.get()))
    throw common::io::errno_error("sync tensor generation intent");
  journal_snapshot_ = FileSnapshot::Read(journal_.get(), intent_);
  return journal_.get();
}

void detail::DirectPublication::stage(Manifest& manifest, const Object* prior, Cancellation stop,
                                      std::function_ref<void(std::size_t)> check_source) {
  const auto encoded = manifest.encode();
  if (encoded.size() != journal_snapshot_.bytes || attempt_token(manifest) != token_)
    throw std::logic_error("tensor manifest footprint changed");
  check();
  staging_ = FileHandle(::openat(directory_.get(), pending_.filename().c_str(),
                                 O_RDWR | O_CLOEXEC | O_CREAT | O_EXCL | O_NOFOLLOW, 0600));
  if (staging_.get() < 0)
    throw common::io::errno_error("reserve tensor coordinator");
  staging_.pwrite_all(encoded.data(), encoded.size(), 0, nullptr, stop);
  if (::fchmod(staging_.get(), 0444) || ::fsync(staging_.get()))
    throw common::io::errno_error("sync tensor coordinator");
  final_snapshot_ = FileSnapshot::Read(staging_.get(), pending_);
  Bytes persisted(encoded.size());
  staging_.pread_all(persisted.data(), persisted.size(), 0, nullptr, stop);
  if (persisted != encoded ||
      Manifest::decode_bytes(persisted, stop).locations != manifest.locations)
    throw std::runtime_error("tensor coordinator readback changed");
  // Only a successor reachable from the live name can authenticate this edge.
  if (prior) {
    const Exchange edge{token_, tree_id(root_, prior),
                        generation_id(root_, final_snapshot_, manifest)};
    check();
    proof_ = edge.persist(directory_.get(), transition_);
  }
  for (std::size_t i = 0; i < manifest.splits.size(); ++i) {
    check_source(i);
    check();
    const auto alias = root_ / (split_name(manifest.splits[i].split) + ".bin");
    if (!fs::is_symlink(alias) &&
        ::symlinkat(coordinator_name.data(), directory_.get(), alias.filename().c_str()))
      throw common::io::errno_error("create tensor split alias", alias.string());
    links_.emplace(alias, FileSnapshot::ReadSymbolicLink(alias).value());
    if (!split_alias(alias, false))
      throw std::runtime_error("tensor split alias changed before publication");
  }
  const auto& c = manifest.control;
  for (std::size_t i = 0; i < manifest.members.size(); ++i)
    (void)BlockTarget::open(manifest.paths[i], c.backend, c.object, c.generation,
                            manifest.members[i]);
  if (::fsync(directory_.get()))
    throw common::io::errno_error("sync tensor split paths");
}

FileSnapshot detail::DirectPublication::commit(Cancellation stop) {
  check();
  if (proof_) {
    if (!fs::is_regular_file(fs::symlink_status(transition_)))
      throw std::runtime_error("replaced exchange record");
    proof_->RequireUnchanged(transition_);
  }
  final_snapshot_.RequireUnchanged(staging_.get(), pending_);
  journal_snapshot_.RequireUnchanged(journal_.get(), intent_);
  for (const auto& [alias, link] : links_)
    if (FileSnapshot::ReadSymbolicLink(alias) != link)
      throw std::runtime_error("replaced tensor split");
  throw_if_compiled_validation_cancelled(0, stop);
  check();
  const auto locator = root_ / coordinator_name;
  const DirectNames names{token_};
  const auto archive = names.archive(), receipt = names.receipt();
  const auto pending = pending_.filename(), intent = intent_.filename();
  const bool exchanged = common::io::commit_staged_path_atomically(
      pending, locator.filename(), proof_.has_value(), directory_.get());
  // A displaced coordinator or intent at its original name remains recoverable.
  if (exchanged && !::renameat2(directory_.get(), pending.c_str(), directory_.get(),
                                archive.c_str(), RENAME_NOREPLACE))
    (void)::fsync(directory_.get());
  if (!::renameat2(directory_.get(), intent.c_str(), directory_.get(), receipt.c_str(),
                   RENAME_NOREPLACE))
    (void)::fsync(directory_.get());
  return FileSnapshot::Read(staging_.get(), locator);
}

namespace {
/// Represent a decoded coordinator or intent during recovery traversal.
struct RecoveryEntry {
  /// Bind the decoded attempt to its observed physical record.
  std::string identity;
  /// Associate the record with the successor's recovery names.
  std::string token;
  /// Keep decoded bindings for checking generation relationships.
  Manifest attempt;
  /// Mark records proven reachable from a published coordinator.
  bool reached{};
};

/// Collect coordinator and directory evidence for one recovery tree.
struct RecoveryTree {
  /// Identify the inspected directory independently of its current name.
  std::string node;
  /// Record the identity of the live generation or verified legacy tree.
  std::string top;
  /// Retain a proven link to a displaced outer directory when present.
  std::optional<Exchange> exchange;
  /// Collect classified generation records and damage reports for this tree.
  std::vector<GenerationInspection> reports;
  /// Mark a tree identified through its legacy split inventory.
  bool legacy{};
  /// Track whether the outer recovery chain has visited this directory.
  bool reached{};

  /// Record an invalid or ambiguous recovery path without modifying storage.
  void damaged(const fs::path& path) { reports.push_back({path, GenerationState::Damaged}); }

  /// Trace predecessors from the live coordinator and classify unmatched intents and invalid
  /// evidence.
  void inspect(const fs::path& root) {
    node = tree_node(root);
    std::map<fs::path, RecoveryEntry> finals, intents;
    const auto read = [&](const fs::path& path, bool intent) {
      GenerationInspection item{path, GenerationState::Damaged};
      try {
        const bool live = path.filename() == coordinator_name;
        std::shared_ptr<const LiveManifest> coordinator;
        FileSnapshot snapshot;
        Manifest archived;
        if (live) {
          coordinator = LiveManifest::open(root);
          snapshot = coordinator->snapshot();
        } else {
          std::string bytes;
          snapshot = read_recovery_file(path, bytes, COMPILED_METADATA_CAPACITY);
          archived = Manifest::decode_bytes(
              {reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()}, {}, intent);
        }
        const auto& manifest = live ? coordinator->manifest() : archived;
        item.generation = manifest.control.generation;
        item.members = manifest.paths;
        if (live) {
          (void)Object::index(coordinator, coordinator->path(manifest.splits.front().split));
        } else if (!intent) {
          for (unsigned i = 0; i < manifest.members.size(); ++i) {
            const auto member = BlockTarget::open(manifest.paths[i], manifest.control.backend,
                                                  manifest.control.object,
                                                  manifest.control.generation, manifest.members[i]);
            (void)ShardIndex::read(member, manifest.control, manifest.catalog, {});
          }
        }
        const auto token = attempt_token(manifest);
        const DirectNames names{token};
        if (intent && path.filename() != names.intent() && path.filename() != names.receipt())
          throw std::runtime_error("misnamed generation intent");
        snapshot.RequireUnchanged(path);
        Manifest facts;
        facts.control = manifest.control;
        facts.paths = std::move(item.members);
        facts.members = manifest.members;
        (intent ? intents : finals)
            .emplace(path,
                     RecoveryEntry{generation_id(root, snapshot, facts), token, std::move(facts)});
      } catch (const Manifest::BindingError& error) {
        reports.push_back({path, GenerationState::Damaged, error.paths, error.generation});
      } catch (const std::exception&) {
        reports.push_back(std::move(item));
      }
    };
    const auto locator = root / coordinator_name;
    for (const auto& file : fs::directory_iterator(root)) {
      const auto name = file.path().filename().string();
      if (name == coordinator_name || name.starts_with(final_prefix) ||
          name.starts_with(previous_prefix))
        read(file.path(), false);
      else if (name.starts_with(pending_prefix) || name.starts_with(receipt_prefix))
        read(file.path(), true);
    }
    std::set<std::string> chain;
    auto current = finals.find(locator);
    if (current != finals.end())
      top = current->second.identity;
    else if (!fs::exists(fs::symlink_status(locator))) {
      // The first direct commit can stop after creating its split links.
      // Those dangling names need no legacy identity and never hide the intent.
      const bool interrupted = std::ranges::any_of(finals, [&](const auto& candidate) {
        return candidate.first.filename() == DirectNames{candidate.second.token}.pending();
      });
      try {
        top = tree_id(root, nullptr);
        legacy = true;
      } catch (const std::exception&) {
        if (!interrupted)
          damaged(root);
      }
    }
    while (current != finals.end()) {
      auto& next = current->second;
      if (!chain.insert(next.identity).second) {
        damaged(current->first);
        break;
      }
      next.reached = true;
      const DirectNames names{next.token};
      const auto proof = root / names.proof();
      if (next.attempt.control.generation == 1)
        break;
      try {
        const auto edge = Exchange::read(proof);
        const auto prior = edge.displaced(finals, root / names.pending(), root / names.archive(),
                                          &RecoveryEntry::identity, true);
        if (prior == finals.end())
          throw std::runtime_error("ambiguous displaced coordinator");
        const auto& old = prior->second;
        if (edge.name != next.token || edge.next != next.identity ||
            old.attempt.control.object != next.attempt.control.object ||
            old.attempt.control.generation != next.attempt.control.generation - 1)
          throw std::runtime_error("invalid direct coordinator predecessor");
        current = prior;
      } catch (const std::exception&) {
        damaged(proof);
        break;
      }
    }
    const auto record = root / exchange_name;
    if (fs::exists(fs::symlink_status(record))) {
      try {
        auto edge = Exchange::read(record);
        if (!chain.contains(edge.next))
          throw std::runtime_error("unproven outer exchange anchor");
        exchange = std::move(edge);
      } catch (const std::exception&) {
        damaged(record);
      }
    }
    for (const auto& [path, entry] : finals) {
      const auto& manifest = entry.attempt;
      auto state = entry.reached ? GenerationState::Previous : GenerationState::Pending;
      const DirectNames names{entry.token};
      if (!entry.reached && path.filename() != names.pending())
        state = GenerationState::Damaged;
      reports.push_back({path, state, manifest.paths, manifest.control.generation});
      // An intent can explain an already named attempt, never prove a commit.
      for (const auto& name : {names.intent(), names.receipt()}) {
        const auto found = intents.find(root / name);
        if (found != intents.end() && found->second.attempt.same_attempt(manifest))
          intents.erase(found);
      }
    }
    for (const auto& [path, entry] : intents)
      reports.push_back(
          {path, GenerationState::Pending, entry.attempt.paths, entry.attempt.control.generation});
    if (node != tree_node(root))
      throw std::runtime_error("replaced recovery tree");
  }
};
}  // namespace

std::vector<GenerationInspection> inspect_tensor_generations(const fs::path& requested) {
  const auto output = detail::publication_path(requested);
  const auto parent = output.parent_path();
  const OuterNames names(output);
  std::map<fs::path, RecoveryTree> trees;
  const auto inspect = [&](const fs::path& path) {
    auto& tree = trees[path];
    try {
      tree.inspect(path);
    } catch (const std::exception&) {
      tree.top.clear();
      tree.exchange.reset();
      tree.damaged(path);
    }
  };
  if (fs::exists(output))
    inspect(output);
  if (fs::is_directory(parent))
    for (const auto& file : fs::directory_iterator(parent)) {
      const auto name = file.path().filename().string();
      if (name.starts_with(names.previous) || name.starts_with(names.pending))
        inspect(file.path());
    }
  std::set<std::string> visited;
  auto active = trees.find(output);
  while (active != trees.end() && !active->second.top.empty()) {
    auto& tree = active->second;
    if (!visited.insert(tree.node).second) {
      tree.damaged(active->first);
      break;
    }
    tree.reached = true;
    if (!tree.exchange)
      break;
    const auto& edge = *tree.exchange;
    auto displaced = trees.end();
    if (const auto previous = names.archive(edge.name))
      displaced =
          edge.displaced(trees, parent / edge.name, parent / *previous, &RecoveryTree::top, false);
    if (displaced == trees.end()) {
      tree.damaged(active->first / exchange_name);
      break;
    }
    active = displaced;
  }
  std::vector<GenerationInspection> reports;
  for (auto& [root, tree] : trees) {
    const bool live = root == output;
    const auto unreachable = root.filename().string().starts_with(names.previous)
                                 ? GenerationState::Damaged
                                 : GenerationState::Pending;
    if (tree.legacy && !live && tree.reached)
      reports.push_back({root, GenerationState::Previous});
    else if (!live && tree.reports.empty())
      tree.damaged(root);
    for (auto& report : tree.reports) {
      if (report.state == GenerationState::Previous) {
        if (!tree.reached)
          report.state = unreachable;
        else if (live && report.path == root / coordinator_name)
          report.state = GenerationState::Published;
      }
      reports.push_back(std::move(report));
    }
  }
  return reports;
}

std::vector<fs::path> pending_tensor_generations(const fs::path& output) {
  std::vector<fs::path> paths;
  for (const auto& item : inspect_tensor_generations(output))
    if (item.state == GenerationState::Pending || item.state == GenerationState::Damaged)
      paths.push_back(item.path);
  return paths;
}
}  // namespace mmltk::backend::data

#include "staged_artifact.h"
#include "common/io/path_publication.h"
#include "common/io/random_fill.h"
#include "common/math/checked_arithmetic.h"
#include "pch_linux.h"
#include "common/io/staging_directory.h"
#include "pch_std.h"
#include <linux/falloc.h>

namespace mmltk::backend::data::detail {
/// Shared file, staging identity and publication helpers.
namespace common_io = mmltk::common::io;

namespace {
/// Accounting granularity for pages known to have physical backing.
constexpr std::size_t page_size = 4096;

/// Rounds an offset down to the enclosing page boundary.
std::size_t page_begin(std::size_t offset) {
  return offset / page_size * page_size;
}

/// Rounds an exclusive end up to the next boundary with overflow detection.
std::size_t page_limit(std::size_t end) {
  return page_begin(common::math::checked_add(end, page_size - 1, "staged page extent overflow"));
}

/// Rejects missing names, embedded nulls, dot components and overly deep relative cache paths.
void check_directory_name(const std::filesystem::path& path) {
  if (!path.has_filename() || path.native().contains('\0') ||
      std::ranges::any_of(path, [](const auto& part) { return part == "." || part == ".."; }) ||
      (path.is_relative() && path.parent_path().has_parent_path()))
    throw std::invalid_argument("invalid directory-relative artifact path");
}
}  // namespace

int StagedArtifact::parent() const noexcept {
  if (bucket_.get() >= 0)
    return bucket_.get();
  return directory_ < 0 ? AT_FDCWD : directory_;
}

StagedArtifact StagedArtifact::create(StorageReservationPool& destination,
                                      const std::filesystem::path& path, std::uint64_t promised,
                                      std::string_view description, std::string_view suffix,
                                      mode_t mode, int directory) {
  StagedArtifact result;
  result.mutation_ = std::make_unique<Mutation>();
  result.directory_ = directory;
  if (directory >= 0) {
    check_directory_name(path);
    if (suffix.contains('/') || suffix.contains('\0'))
      throw std::invalid_argument("invalid staged artifact suffix");
    if (path.is_absolute()) {
      if (!common_io::same_staged_node(directory, AT_FDCWD, path.parent_path().c_str()))
        throw std::runtime_error("staged artifact directory changed");
    } else if (path.has_parent_path()) {
      const auto bucket = path.parent_path();
      result.bucket_ = common_io::FileHandle(
          ::openat(directory, bucket.c_str(), O_DIRECTORY | O_NOFOLLOW | O_RDONLY | O_CLOEXEC));
      if (result.bucket_.get() < 0)
        throw common_io::errno_error("cannot open staged artifact bucket", bucket.string());
    }
  }
  result.temporary_ =
      (directory < 0 ? path.string() : path.filename().string()) + std::string(suffix);
  result.allocation_ = destination.reserve(promised, description);
  if (directory < 0)
    result.file_ = common_io::FileHandle::create_unique_output(result.temporary_, 0, mode);
  else {
    if (!result.temporary_.ends_with("XXXXXX"))
      throw std::invalid_argument("directory-relative staging requires a unique suffix");
    constexpr std::string_view alphabet =
        "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
    for (;;) {
      std::array<unsigned char, 6> random{};
      const auto fill = common_io::fill_random(std::as_writable_bytes(std::span{random}));
      if (fill == common_io::RandomFillResult::NoProgress)
        throw std::runtime_error("empty staged filename randomness");
      if (fill == common_io::RandomFillResult::Failed)
        throw common_io::errno_error("cannot obtain staged filename randomness");
      for (std::size_t i = 0; i < random.size(); ++i)
        result.temporary_[result.temporary_.size() - random.size() + i] =
            alphabet[random[i] % alphabet.size()];
      const int descriptor = ::openat(result.parent(), result.temporary_.c_str(),
                                      O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
      if (descriptor >= 0) {
        result.file_ = common_io::FileHandle(descriptor);
        break;
      }
      if (errno != EEXIST)
        throw common_io::errno_error("cannot create directory-relative staged artifact",
                                     result.temporary_);
    }
  }
  // No allocating operation may intervene before cleanup owns the native name.
  result.cleanup_ = true;
  result.node_ = common_io::StagedNode::capture(result.file_.get());
  if (!result.node_.type)
    throw std::runtime_error("cannot identify staged artifact");
  if (directory >= 0 && mode != 0600 && ::fchmod(result.file_.get(), mode) != 0)
    throw common_io::errno_error("cannot set staged artifact mode");
  if (directory >= 0 && path.has_parent_path())
    result.path_ = path.parent_path() / result.temporary_;
  else
    result.path_ = result.temporary_;
  return result;
}

StagedArtifact::StagedArtifact(StagedArtifact&& other) noexcept
    : mutation_(std::move(other.mutation_)),
      allocation_(std::move(other.allocation_)),
      path_(std::move(other.path_)),
      temporary_(std::move(other.temporary_)),
      node_(other.node_),
      mapping_(std::move(other.mapping_)),
      sealed_(other.sealed_),
      cleanup_(std::exchange(other.cleanup_, false)),
      directory_(other.directory_),
      bucket_(std::move(other.bucket_)),
      file_(std::move(other.file_)) {
}

StagedArtifact& StagedArtifact::operator=(StagedArtifact&& other) noexcept {
  if (this != &other) {
    discard();
    mutation_ = std::move(other.mutation_);
    allocation_ = std::move(other.allocation_);
    path_ = std::move(other.path_);
    temporary_ = std::move(other.temporary_);
    node_ = other.node_;
    mapping_ = std::move(other.mapping_);
    sealed_ = other.sealed_;
    cleanup_ = std::exchange(other.cleanup_, false);
    directory_ = other.directory_;
    bucket_ = std::move(other.bucket_);
    file_ = std::move(other.file_);
  }
  return *this;
}

StagedArtifact::~StagedArtifact() {
  discard();
}

bool StagedArtifact::unchanged() const noexcept {
  return (file_.get() >= 0 || mapping_.mapped_bytes()) &&
         node_.matches(parent(), temporary_.c_str());
}

void StagedArtifact::discard() noexcept {
  if (cleanup_ && unchanged())
    (void)::unlinkat(parent(), temporary_.c_str(), 0);
  release_backing(false);
}

void StagedArtifact::release_backing(bool keep_mapping) noexcept {
  cleanup_ = false;
  file_ = {};
  bucket_ = {};
  if (!keep_mapping)
    mapping_.unmap();
  allocation_.release();
}

void StagedArtifact::forget_allocation_locked() {
  allocation_.withdraw_allocation();
  mutation_->occupied.clear();
}

std::uint64_t StagedArtifact::reconcile_locked() {
  // The existing promise remains charged while fstat runs. Its settlement joins
  // the filesystem transaction only after the physical observation completes.
  const auto allocated = StorageReservationPool::allocated_bytes(file_.get());
  allocation_.reconcile_allocated(allocated);
  return allocated;
}

void StagedArtifact::preallocate(std::size_t bytes) {
  const std::lock_guard lock(mutation_->mutex);
  allocation_.grow(bytes, "staged allocation");
  forget_allocation_locked();
  file_.preallocate(bytes);
  (void)reconcile_locked();
}

void StagedArtifact::resize(std::size_t bytes, std::string_view description) {
  const std::lock_guard lock(mutation_->mutex);
  (void)reconcile_locked();
  allocation_.resize(bytes, description);
  forget_allocation_locked();
  file_.resize_sparse(bytes);
  if (bytes)
    file_.preallocate(bytes);
  (void)reconcile_locked();
}

namespace {
/// Allocates map nodes before physical mutation so interval splits can transfer storage without
/// allocating.
std::map<std::size_t, std::size_t> prepare_range_nodes(std::size_t count) {
  std::map<std::size_t, std::size_t> nodes;
  for (std::size_t i = 0; i < count; ++i)
    nodes.emplace(i, 0);
  return nodes;
}
}  // namespace

void StagedArtifact::forget_range(std::size_t begin, std::size_t end,
                                  std::map<std::size_t, std::size_t>& prepared) {
  if (begin >= end)
    return;
  auto& ranges = mutation_->occupied;
  auto it = ranges.lower_bound(begin);
  if (it != ranges.begin() && std::prev(it)->second > begin)
    --it;
  while (it != ranges.end() && it->first < end) {
    const auto first = it->first, last = it->second;
    if (first < begin) {
      it->second = begin;
      ++it;
      if (last > end) {
        auto node = prepared.extract(prepared.begin());
        node.key() = end;
        node.mapped() = last;
        ranges.insert(std::move(node));
        break;
      }
    } else if (last > end) {
      auto node = ranges.extract(it);
      node.key() = end;
      ranges.insert(std::move(node));
      break;
    } else
      it = ranges.erase(it);
  }
}

void StagedArtifact::occupy_range(std::size_t begin, std::size_t end,
                                  std::map<std::size_t, std::size_t>& prepared) {
  auto& ranges = mutation_->occupied;
  auto it = ranges.lower_bound(begin);
  if (it != ranges.begin() && std::prev(it)->second >= begin)
    --it;
  while (it != ranges.end() && it->first <= end) {
    begin = std::min(begin, it->first);
    end = std::max(end, it->second);
    it = ranges.erase(it);
  }
  auto node = prepared.extract(prepared.begin());
  node.key() = begin;
  node.mapped() = end;
  ranges.insert(std::move(node));
}

void StagedArtifact::resize_sparse(std::size_t bytes, std::uint64_t* syscalls,
                                   common::concurrency::CancellationObservation cancellation) {
  const auto occupied_end = page_limit(bytes);
  std::map<std::size_t, std::size_t> unused;
  const std::lock_guard lock(mutation_->mutex);
  // Withdraw credited backing before truncate can remove it. No map allocation
  // can fail after the physical operation, including when length only grows.
  allocation_.withdraw_allocation();
  file_.resize_sparse(bytes, syscalls, cancellation);
  forget_range(occupied_end, std::numeric_limits<std::size_t>::max(), unused);
  allocation_.resize(reconcile_locked(), "sparse staged allocation");
}

void StagedArtifact::allocate_range(std::size_t offset, std::size_t bytes) {
  const common_io::FileHandle::Range range{offset, bytes};
  allocate_ranges({&range, 1});
}

void StagedArtifact::allocate_ranges(std::span<const common_io::FileHandle::Range> input,
                                     common::concurrency::CancellationObservation cancellation,
                                     std::uint64_t* syscalls) {
  /// Checked arithmetic for summing uncovered allocation extents.
  using namespace common::math;
  auto normalized = common_io::FileHandle::normalize_ranges(
      input, common_io::FileHandle::RangeCoverage::CoverPages);
  if (normalized.empty())
    return;
  const std::lock_guard lock(mutation_->mutex);
  const auto& occupied = mutation_->occupied;
  std::size_t uncovered = 0, used = 0;
  for (const auto& range : normalized) {
    const auto begin = range.offset, end = range.end();
    auto missing = range.bytes;
    auto it = occupied.lower_bound(begin);
    if (it != occupied.begin() && std::prev(it)->second > begin)
      --it;
    for (; it != occupied.end() && it->first < end; ++it)
      missing -= std::min(end, it->second) - std::max(begin, it->first);
    if (!missing)
      continue;
    uncovered = checked_add(uncovered, missing, "staged uncovered extent overflow");
    normalized[used++] = range;
  }
  normalized.resize(used);
  if (normalized.empty())
    return;
  auto prepared = prepare_range_nodes(normalized.size());
  if (cancellation.requested())
    throw std::runtime_error("staged allocation cancelled");
  const auto allocated = StorageReservationPool::allocated_bytes(file_.get());
  // Exactly one growth admission covers the batch. Rejection has not changed
  // the file or its positive occupied-range knowledge. Unknown pages, including
  // raw writes and legacy full preallocation, are never assumed to be holes.
  allocation_.reserve_growth(allocated, static_cast<std::uint64_t>(uncovered),
                             "occupied staged extent");
  // On partial failure retain the complete promise and prior known backing;
  // successful kernel work can only add backing. Retirement/reconcile settles it.
  file_.allocate_ranges(normalized, cancellation, syscalls);
  for (const auto& range : normalized)
    occupy_range(range.offset, range.end(), prepared);
  allocation_.resize(reconcile_locked(), "occupied staged allocation");
}

bool StagedArtifact::reclaim_range(std::size_t offset, std::size_t bytes) {
  const common_io::FileHandle::Range range{offset, bytes};
  return reclaim_ranges({&range, 1});
}

bool StagedArtifact::reclaim_ranges(std::span<const common_io::FileHandle::Range> input,
                                    common::concurrency::CancellationObservation cancellation,
                                    std::uint64_t* syscalls) {
  const auto normalized = common_io::FileHandle::normalize_ranges(input);
  if (normalized.empty())
    return true;
  auto prepared = prepare_range_nodes(normalized.size());
  const std::lock_guard lock(mutation_->mutex);
  if (cancellation.requested())
    throw std::runtime_error("staged reclamation cancelled");
  allocation_.withdraw_allocation();
  // Keep positive knowledge for an unsupported first punch. On an error,
  // invalidate the whole requested window conservatively (the failing syscall
  // may itself have partially changed backing) without allocating any nodes.
  const auto forget = [&](std::span<const common_io::FileHandle::Range> ranges) {
    // Only a fully punched page loses its backing. Allocation uses the
    // enclosing page range supplied by FileHandle::RangeCoverage::CoverPages.
    for (const auto& range : ranges)
      forget_range(page_limit(range.offset), page_begin(range.end()), prepared);
  };
  std::size_t completed = 0;
  bool reclaimed;
  try {
    reclaimed = file_.punch_holes(normalized, cancellation, syscalls, &completed);
  } catch (...) {
    forget(normalized);
    throw;
  }
  forget(std::span(normalized).first(completed));
  allocation_.resize(reconcile_locked(), "reclaimed staged allocation");
  return reclaimed;
}

void StagedArtifact::reconcile() {
  const std::lock_guard lock(mutation_->mutex);
  (void)reconcile_locked();
}

void* StagedArtifact::map(std::size_t bytes, int protection, int flags) {
  if (file_.get() < 0 || mapping_.mapped_bytes() || !bytes)
    throw std::logic_error("invalid staged mapping");
  reconcile();
  if (!unchanged())
    throw std::runtime_error("staged artifact changed before mapping");
  auto* address = ::mmap(nullptr, bytes, protection, flags, file_.get(), 0);
  if (address == MAP_FAILED)
    throw common_io::errno_error("pin staged artifact", path_.string());
  mapping_.adopt(address, bytes);
  file_ = {};
  return address;
}

void StagedArtifact::close() {
  if (file_.get() < 0)
    return;
  sealed_ = common_io::FileSnapshot::Read(file_.get(), path_);
  // An inaccessible one-page VMA pins only the file object. No payload is
  // faulted in and construction descriptors retire even for sealed products.
  (void)map(1, PROT_NONE, MAP_PRIVATE);
}

common_io::FileSnapshot StagedArtifact::sealed_snapshot() const {
  if (!sealed_ || !unchanged())
    throw std::runtime_error("sealed artifact lost its original name");
  sealed_->RequireUnchanged(path_);
  return *sealed_;
}

void StagedArtifact::publish(const std::filesystem::path& destination,
                             mmltk::common::concurrency::CancellationObservation cancellation,
                             Publication publication, bool overwrite) {
  // Publication retires this backing immediately. Keep its remaining promise
  // until rename succeeds instead of inspecting an allocation about to retire.
  if (!unchanged())
    throw std::runtime_error("staged artifact changed before publication");
  if (sealed_)
    sealed_->RequireUnchanged(path_);
  if (cancellation.requested())
    throw std::runtime_error("dataset compilation cancelled");
  if (directory_ >= 0) {
    check_directory_name(destination);
    const auto base = destination.parent_path();
    if (base != path_.parent_path() ||
        (!base.empty() && !common_io::same_staged_node(parent(), directory_, base.c_str())))
      throw std::runtime_error("staged artifact directory changed");
    const auto name = destination.filename();
    if (publication == Publication::DurableReplace && !overwrite) {
      (void)common_io::commit_staged_path_atomically(temporary_, name, false, parent());
    } else {
      if (publication == Publication::DurableReplace || !overwrite)
        throw std::logic_error("unsupported directory-relative replacement");
      if (::renameat(parent(), temporary_.c_str(), parent(), name.c_str()) != 0)
        throw common_io::errno_error("cannot publish directory-relative staged artifact",
                                     destination.string());
      if (publication == Publication::RenameAndSync && ::fsync(parent()))
        throw common_io::errno_error("fsync parent directory failed", base.string());
    }
  } else if (publication == Publication::DurableReplace)
    common_io::publish_staged_path_atomically(path_, destination, overwrite);
  else {
    std::filesystem::rename(path_, destination);
    if (publication == Publication::RenameAndSync)
      common_io::sync_parent_directory(destination);
  }
  release_backing(!sealed_);
}
}  // namespace mmltk::backend::data::detail

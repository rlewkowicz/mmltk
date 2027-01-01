#include "compiled/compiled_block_target.h"
#include "pch_std.h"
#include "frameworks/gpu/memory/dma_capability.h"
#include "pch_linux.h"
#include <linux/magic.h>
#include <sys/ioctl.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include "common/math/checked_arithmetic.h"
#include "nvme/nvme_vram_uapi.h"
#include "common/system/dma_storage.h"
#include "storage/storage_reservation.h"

namespace mmltk::backend::data::tensor {
namespace {
/// Represent admitted member locations as filesystem paths.
namespace fs = std::filesystem;
/// Attach the failing system operation and available path to an error.
using common::io::errno_error;
/// Retain descriptor ownership across member admission and validation.
using common::io::FileHandle;
/// Check open file identity against publication evidence.
using common::io::FileSnapshot;

/// Require a verified filesystem UUID for native storage and permit a filesystem ID only for
/// portable storage.
Uuid volume(int descriptor, bool native = false) {
  if (const auto id = common::system::filesystem_uuid(descriptor))
    return *id;
  // Non-DMA development filesystems can hold an explicitly selected portable
  // single-file object. Never promote an fsid to a qualified DMA UUID.
  if (native)
    throw std::runtime_error("tensor DMA requires a verified filesystem UUID");
  struct statfs status{};
  if (::fstatfs(descriptor, &status))
    throw errno_error("tensor filesystem identity");
  Uuid id{};
  std::memcpy(id.data(), &status.f_fsid, sizeof(status.f_fsid));
  return id;
}

/// Open a nonblocking descriptor without following the final symlink or leaking it through exec.
FileHandle checked_open(const fs::path& path, int flags) {
  FileHandle file(::open(path.c_str(), flags | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
  if (file.get() < 0)
    throw errno_error("open tensor member", path.string());
  return file;
}

/// Return usable bytes on a writable volume and optionally report the required alignment.
std::uint64_t file_capacity(const Destination& target, std::uint32_t* alignment = nullptr) {
  struct statvfs space{};
  if (::fstatvfs(target.directory.get(), &space) || (space.f_flag & ST_RDONLY))
    throw errno_error("unavailable tensor destination", target.path.string());
  if (alignment)
    *alignment = common::math::checked_cast<std::uint32_t>(
        std::max<std::size_t>(PAGE_SIZE, space.f_bsize), "tensor block size");
  return Destination::usable(common::math::checked_multiply<std::uint64_t>(
      space.f_bavail, space.f_frsize, "tensor volume capacity overflow"));
}

/// Propagate a failed partition-relative operation with its system error.
void raw_ioctl(int fd, unsigned long op, void* request) {
  if (::ioctl(fd, op, request))
    throw errno_error("partition-relative tensor operation");
}

/// Validate a dedicated partition endpoint and optionally return its device number.
nvme_vram_info raw_info(int fd, const fs::path& path, std::uint64_t* device = nullptr) {
  struct stat st{};
  if (::fstat(fd, &st) || !S_ISCHR(st.st_mode) || path.parent_path() != "/dev" ||
      !path.filename().native().starts_with("mmltk-nvme-"))
    throw std::invalid_argument(
        "raw tensor target requires explicit dedicated partition authority");
  if (device)
    *device = st.st_rdev;
  nvme_vram_info info{};
  raw_ioctl(fd, NVME_VRAM_INFO, &info);
  if (info.target.abi != NVME_VRAM_ABI || info.target.partition != -1 || !info.target.base ||
      !info.target.serial[0] ||
      ::strnlen(info.target.partuuid, sizeof(info.target.partuuid)) != 36 ||
      path.filename() != std::string("mmltk-nvme-") + info.target.partuuid || !info.target.nsid ||
      !info.dma_mask || info.target.domain > UINT16_MAX || info.target.bus > UINT8_MAX ||
      info.target.devfn > UINT8_MAX || info.target.initialize || info.target.reserved ||
      !info.sequence || std::ranges::all_of(info.target.enrollment, [](auto b) { return !b; }) ||
      info.next < 2 * PAGE_SIZE || info.next > info.target.bytes || (info.next % PAGE_SIZE))
    throw std::runtime_error("raw target identity, authority or capacity mismatch");
  return info;
}

/// Derive the stable storage identity from the enrolled target description.
Uuid raw_identity(const nvme_vram_info& info) {
  const auto digest = common::io::sha256_bytes(
      {reinterpret_cast<const std::uint8_t*>(&info.target), sizeof(info.target)});
  Uuid uuid{};
  std::copy_n(digest.begin(), uuid.size(), uuid.begin());
  return uuid;
}

/// Reject a raw endpoint whose current enrollment differs from the admitted member.
nvme_vram_info enrolled_raw_info(const BlockTarget& block) {
  const auto info = raw_info(block.descriptor(), block.path());
  if (raw_identity(info) != block.identity().filesystem)
    throw std::runtime_error("replaced raw endpoint");
  return info;
}

/// Transfer bounded partition chunks, checking cancellation between requests and using immutable
/// spans for writes.
template <class T>
void transfer(int fd, std::uint64_t offset, std::span<T> bytes,
              common::concurrency::CancellationObservation stop) {
  constexpr auto operation = std::is_const_v<T> ? NVME_VRAM_WRITE : NVME_VRAM_METADATA;
  while (!bytes.empty()) {
    if (stop.requested())
      throw std::runtime_error("tensor operation cancelled");
    const auto size = std::min<std::size_t>(bytes.size(), NVME_VRAM_MAX);
    nvme_vram_control request{offset, reinterpret_cast<std::uintptr_t>(bytes.data()),
                              static_cast<std::uint32_t>(size), 0};
    raw_ioctl(fd, operation, &request);
    offset += size;
    bytes = bytes.subspan(size);
  }
}
}  // namespace

Destinations::Destinations(const CompileOutputOptions& options)
    : admission_(std::make_shared<Admission>(options)) {
  if (!valid_compile_output(options))
    throw std::invalid_argument("invalid tensor layout or shard count");
  if (options.format == CompileFormat::Legacy12)
    return;
  const bool defaults = options.destinations.empty();
  const auto profile =
      defaults ? common::system::projected_dma_storage() : common::system::DmaStorage{};
  if (defaults && options.shards > profile.volumes.size())
    throw std::runtime_error("Requested tensor shards exceed verified volume count");
  admission_->targets.reserve(options.shards);
  for (std::uint32_t i = 0; i < options.shards; ++i) {
    Destination target;
    target.backend = options.backend;
    target.path = defaults ? profile.volumes[i].directory : options.destinations[i];
    if (!target.path.is_absolute() || target.path != fs::canonical(target.path))
      throw std::runtime_error("missing or aliased tensor destination " + target.path.string());
    if (target.backend == CompileBackend::RawRegion) {
      if (target.path.parent_path() != "/dev" ||
          !target.path.filename().native().starts_with("mmltk-nvme-"))
        throw std::invalid_argument("no dedicated raw target authority");
      (void)frameworks::gpu::live_dma_producer(frameworks::gpu::DmaRoute::RawRegion);
      target.directory = checked_open(target.path, O_RDWR);
      const auto info = raw_info(target.directory.get(), target.path, &target.device);
      target.filesystem = raw_identity(info);
      if (info.target.bytes - info.next < 3 * PAGE_SIZE)
        throw detail::InsufficientStorage("raw append space exhausted");
      target.base = info.next + 2 * PAGE_SIZE;
      target.available = Destination::usable(info.target.bytes - target.base);
      target.alignment = PAGE_SIZE;
    } else {
      target.directory = checked_open(target.path, O_DIRECTORY | O_RDONLY);
      target.filesystem = volume(target.directory.get(), defaults || options.shards > 1);
      struct stat st{};
      if (::fstat(target.directory.get(), &st))
        throw errno_error("unavailable tensor destination", target.path.string());
      target.device = st.st_dev;
      target.available = file_capacity(target, &target.alignment);
      if (!std::has_single_bit(target.alignment) || target.alignment > 65536)
        throw std::runtime_error("unsupported tensor block alignment");
      if (defaults && (profile.volumes[i].device != target.device ||
                       profile.volumes[i].uuid != uuid_text(target.filesystem)))
        throw std::runtime_error("tensor destination mount differs from the admitted profile");
    }
    for (const auto& previous : admission_->targets)
      if (previous.filesystem == target.filesystem ||
          (previous.device && previous.device == target.device))
        throw std::runtime_error("duplicate tensor volume");
    if (!target.available)
      throw std::runtime_error("insufficient tensor working space");
    target.node = common::io::StagedNode::capture(target.directory.get());
    if (!target.node.type)
      throw std::runtime_error("cannot pin tensor destination identity");
    admission_->targets.push_back(std::move(target));
  }
}

void Destinations::check() const {
  if (!admission_ ||
      admission_->targets.size() !=
          (admission_->options.format == CompileFormat::Tensor13 ? admission_->options.shards : 0U))
    throw std::logic_error("tensor destinations no longer owned");
  for (const auto& target : admission_->targets)
    target.check();
}

Destinations::Journal Destinations::journal(std::size_t ordinal, const fs::path& output,
                                            int staging) const {
  if (admission_->options.format == CompileFormat::Legacy12)
    return {{}, staging};
  const auto& target = admission_->targets.at(ordinal % admission_->options.shards);
  target.check();
  if (target.backend == CompileBackend::RawRegion)
    return {output, staging};
  return {target.path / output.filename(), target.directory.get()};
}

std::uint64_t Destinations::require_population(std::uint64_t images, std::uint64_t stride) const {
  check();
  const auto minimum = [&](std::size_t alignment) {
    return common::math::checked_add(compiled_align_up(stride, alignment), alignment,
                                     "tensor pixel footprint overflow");
  };
  if (!stride || stride > kTensorObjectBudget ||
      images > admission_->options.byte_budget / minimum(PAGE_SIZE))
    throw detail::InsufficientStorage(
        "tensor pixels and numeric identities exceed the output budget");
  const auto bytes = images * minimum(PAGE_SIZE);
  for (const auto& target : admission_->targets) {
    const auto available =
        target.backend == CompileBackend::File ? file_capacity(target) : target.available;
    images -= std::min(images, available / minimum(target.alignment));
  }
  if (images)
    throw detail::InsufficientStorage(
        "insufficient space for tensor pixels and numeric identities");
  return bytes;
}

void Destination::check_member(const Member& member) const {
  if (member.filesystem != filesystem || member.base != base || member.alignment != alignment ||
      (backend == CompileBackend::File && member.file.inode && member.file.device != device))
    throw std::runtime_error("tensor member differs from admitted destination");
}

void Destination::check_identity() const {
  struct stat named{};
  if (!node.matches(AT_FDCWD, path.c_str()) || fs::canonical(path) != path ||
      ::lstat(path.c_str(), &named) ||
      (backend == CompileBackend::RawRegion ? named.st_rdev : named.st_dev) != device ||
      (backend == CompileBackend::File && volume(directory.get()) != filesystem))
    throw std::runtime_error("tensor destination mount or identity changed");
}

void Destination::check() const {
  check_identity();
  if (backend == CompileBackend::RawRegion) {
    const auto info = raw_info(directory.get(), path);
    if (raw_identity(info) != filesystem || info.next != base - 2 * PAGE_SIZE ||
        info.target.bytes < base || usable(info.target.bytes - base) != available)
      throw std::runtime_error("raw tensor append identity or capacity changed");
  }
}

fs::path member_path(const Destination& destination, const Uuid& shard) {
  if (destination.backend == CompileBackend::RawRegion)
    return destination.path;
  return destination.path / ("tensor-" + uuid_text(shard) + ".mmt");
}

BlockTarget::BlockTarget(fs::path path, CompileBackend backend, const Uuid& object,
                         std::uint64_t generation, const Member& member)
    : path_(std::move(path)),
      backend_(backend),
      object_(object),
      generation_(generation),
      member_(member) {
  if (member_.bytes > kTensorObjectBudget || !member_.bytes || !generation_ || object == Uuid{} ||
      member.shard == Uuid{} || member_.alignment < PAGE_SIZE || member_.alignment > 65536 ||
      !std::has_single_bit(member_.alignment) || member_.bytes % member_.alignment ||
      !path_.is_absolute() || path_.native().find('\0') != std::string::npos ||
      path_.native().size() != member.path_bytes)
    throw std::runtime_error("invalid tensor member identity");
  if (raw()) {
    if (path_.parent_path() != "/dev" || !path_.filename().native().starts_with("mmltk-nvme-") ||
        !member.base || member.base % PAGE_SIZE)
      throw std::runtime_error("unscoped raw tensor target");
  } else if (path_.filename() != "tensor-" + uuid_text(member_.shard) + ".mmt" || member.base)
    throw std::runtime_error("invalid tensor member name");
}

BlockTarget::RawController BlockTarget::raw_controller() const {
  const auto info = enrolled_raw_info(*this);
  const auto& target = info.target;
  return {std::format("{:04x}:{:02x}:{:02x}.{}", target.domain, target.bus, target.devfn >> 3,
                      target.devfn & 7),
          target.nsid};
}

void BlockTarget::raw_generation(unsigned long operation) const {
  (void)enrolled_raw_info(*this);
  nvme_vram_generation generation{.offset = member_.base,
                                  .bytes = member_.bytes,
                                  .generation = generation_,
                                  .object = {},
                                  .shard = {},
                                  .digest = {}};
  std::ranges::copy(object_, generation.object);
  std::ranges::copy(member_.shard, generation.shard);
  std::ranges::copy(member_.header, generation.digest);
  raw_ioctl(descriptor(), operation, &generation);
}

BlockTarget Destinations::begin(std::size_t index, const Uuid& object, std::uint64_t generation,
                                const Member& member) {
  auto& target = admission_->targets.at(index);
  target.check();
  target.check_member(member);
  if (target.backend == CompileBackend::File) {
    if (member.bytes > file_capacity(target))
      throw detail::InsufficientStorage("insufficient tensor shard and working space");
  } else if (member.bytes > target.available)
    throw detail::InsufficientStorage("insufficient raw append space");
  BlockTarget opened(member_path(target, member.shard), target.backend, object, generation, member);
  if (opened.raw()) {
    opened.file_ = std::move(target.directory);
    opened.raw_generation(NVME_VRAM_BEGIN);
  } else {
    opened.file_ = FileHandle(::openat(target.directory.get(), opened.path_.filename().c_str(),
                                       O_RDWR | O_EXCL | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600));
    if (opened.descriptor() < 0)
      throw errno_error("create immutable tensor shard", opened.path_.string());
    opened.file_.allocate_range(0, member.bytes);
  }
  return opened;
}

BlockTarget BlockTarget::open(const fs::path& path, CompileBackend backend, const Uuid& object,
                              std::uint64_t generation, const Member& member) {
  BlockTarget opened(path, backend, object, generation, member);
  if (fs::canonical(path) != path)
    throw std::runtime_error("aliased tensor target");
  opened.file_ = checked_open(path, O_RDONLY);
  if (opened.raw()) {
    (void)frameworks::gpu::live_dma_producer(frameworks::gpu::DmaRoute::RawRegion);
    opened.raw_generation(NVME_VRAM_PIN);
  }
  opened.require_unchanged();
  return opened;
}

void BlockTarget::read(std::uint64_t offset, std::span<std::uint8_t> bytes,
                       common::concurrency::CancellationObservation stop) const {
  // CLEANUP-IGNORE: Read and write use different const-qualified transfer overloads and different file operations; only their boundary checks match.
  (void)extent_end(offset, bytes.size(), member_.bytes);
  if (raw())
    transfer(descriptor(), offset, bytes, stop);
  else
    file_.pread_all(bytes.data(), bytes.size(), offset, nullptr, stop);
}

void BlockTarget::write(std::uint64_t offset, std::span<const std::uint8_t> bytes,
                        common::concurrency::CancellationObservation stop) {
  (void)extent_end(offset, bytes.size(), member_.bytes);
  if (raw())
    transfer(descriptor(), offset, bytes, stop);
  else
    file_.pwrite_all(bytes.data(), bytes.size(), offset, nullptr, stop);
}

void BlockTarget::flush() {
  if (raw())
    raw_ioctl(descriptor(), NVME_VRAM_FLUSH, nullptr);
  else if (::fsync(descriptor()))
    throw errno_error("sync tensor shard", path_.string());
}

void BlockTarget::commit(const Destination& destination, Member& member) {
  member_.header = member.header;
  if (raw())
    raw_generation(NVME_VRAM_COMMIT);
  else {
    if (::fchmod(descriptor(), 0444) || ::fsync(descriptor()) ||
        ::fsync(destination.directory.get()))
      throw errno_error("commit tensor member", path_.string());
    member_.file = member.file = FileSnapshot::Read(descriptor(), path_);
  }
  require_unchanged();
}

void BlockTarget::require_unchanged() const {
  if (raw()) {
    const auto info = raw_info(descriptor(), path_);
    struct stat endpoint{}, named{};
    if (::fstat(descriptor(), &endpoint) || ::lstat(path_.c_str(), &named) ||
        endpoint.st_dev != named.st_dev || endpoint.st_ino != named.st_ino ||
        endpoint.st_rdev != named.st_rdev || raw_identity(info) != member_.filesystem ||
        extent_end(member_.base, member_.bytes, info.next) > info.target.bytes)
      throw std::runtime_error("changed raw tensor generation");
  } else {
    member_.file.RequireUnchanged(descriptor(), path_);
    struct stat st{};
    if (::fstat(descriptor(), &st) || st.st_nlink != 1 || member_.file.bytes != member_.bytes ||
        volume(descriptor()) != member_.filesystem)
      throw std::runtime_error("aliased or replaced tensor shard");
  }
}

FileHandle BlockTarget::open_direct() const {
  require_unchanged();
  auto file = checked_open(path_, O_RDONLY | (raw() ? 0 : O_DIRECT));
  if (raw()) {
    BlockTarget registration(path_, backend_, object_, generation_, member_);
    registration.file_ = std::move(file);
    registration.raw_generation(NVME_VRAM_PIN);
    registration.require_unchanged();
    return std::move(registration.file_);
  }
  struct statfs filesystem{};
  struct statx info{};
  if (::fstatfs(file.get(), &filesystem) ||
      (filesystem.f_type != EXT4_SUPER_MAGIC && filesystem.f_type != XFS_SUPER_MAGIC) ||
      ::statx(file.get(), "", AT_EMPTY_PATH, STATX_DIOALIGN, &info) ||
      !(info.stx_mask & STATX_DIOALIGN) || !info.stx_dio_mem_align || !info.stx_dio_offset_align ||
      member_.alignment % info.stx_dio_mem_align || member_.alignment % info.stx_dio_offset_align ||
      volume(file.get(), true) != member_.filesystem)
    throw std::runtime_error(
        "unsupported tensor direct-I/O filesystem, offset or memory alignment");
  member_.file.RequireUnchanged(file.get(), path_);
  return file;
}

common::io::MappedByteRegion BlockTarget::map_cpu() const {
  if (raw())
    throw std::runtime_error("raw tensor inputs require a direct GPU reader");
  common::io::MappedByteRegion mapping;
  mapping.map_private_readonly(descriptor(), member_.bytes, "map tensor CPU view", path_.native());
  return mapping;
}
}  // namespace mmltk::backend::data::tensor

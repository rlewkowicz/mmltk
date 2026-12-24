#pragma once
#include <cstddef>
#include <cstdint>
#include "src/common/io/file_digest.h"
#include "src/frameworks/reflection/reflected_declarations.h"
#include <filesystem>
#include <memory>
#include "src/common/io/staging_directory.h"
#include <span>
#include <string>
#include <vector>
#include "src/backend/data/compiler/compile_output_options.h"
#include "src/backend/data/compiled/compiled_tensor_format.h"
#include "src/common/io/file_memory.h"
#include "src/common/system/dma_storage.h"
#include "src/common/types/cancellation_observation.h"
namespace mmltk::backend::data::tensor {
struct Member final {
 Uuid shard{};
 Digest header{};
 std::uint64_t bytes{}, base{};
 common::io::FileSnapshot file{};
 Uuid filesystem{};
 std::uint32_t path_bytes{}, alignment{};
};
MMLTK_REFLECT_FIELDS(Member)
static_assert(width<Member>() == 144);
struct Destination final {
 std::filesystem::path path;
 Uuid filesystem{};
 std::uint64_t available{}, device{}, base{};
 std::uint32_t alignment{};
 CompileBackend backend{};
 common::io::FileHandle directory;
 common::io::StagedNode node;
 void check_identity() const;
 void check_member(const Member&) const;
 void check() const;
 static constexpr std::uint64_t working_margin = common::system::DmaStorage::working_margin;
 [[nodiscard]] static constexpr std::uint64_t usable(std::uint64_t bytes) noexcept { return bytes > working_margin ? bytes - working_margin : 0; }
};
class BlockTarget;
// Only admission opens these destinations. Writers can inspect their facts,
// but only begin() can transfer an enrolled raw descriptor to a member.
class Destinations final {
public:
 struct Admission final {
  CompileOutputOptions options;
  std::vector<Destination> targets;
 };
 explicit Destinations(const CompileOutputOptions&);
 Destinations(Destinations&&) noexcept = default;
 Destinations(const Destinations&) = delete;
 [[nodiscard]] std::shared_ptr<const Admission> admission() const noexcept { return admission_; }
 [[nodiscard]] const CompileOutputOptions& options() const noexcept { return admission_->options; }
 [[nodiscard]] std::span<const Destination> targets() const noexcept { return admission_->targets; }
 struct Journal final {
  std::filesystem::path path;
  int directory = -1;
 };
 [[nodiscard]] Journal journal(std::size_t ordinal, const std::filesystem::path& output, int staging) const;
 void check() const;
 [[nodiscard]] std::uint64_t require_population(std::uint64_t images, std::uint64_t stride) const;
 [[nodiscard]] BlockTarget begin(std::size_t, const Uuid& object, std::uint64_t generation, const Member&);

private:
 std::shared_ptr<Admission> admission_;
};
[[nodiscard]] std::filesystem::path member_path(const Destination&, const Uuid&);
class BlockTarget final {
public:
 struct RawController final {
  std::string pci;
  std::uint32_t nsid{};
 };
 [[nodiscard]] RawController raw_controller() const;
 static BlockTarget open(const std::filesystem::path&, CompileBackend, const Uuid&, std::uint64_t generation, const Member&);
 BlockTarget(BlockTarget&&) noexcept = default;
 BlockTarget& operator=(BlockTarget&&) noexcept = default;
 [[nodiscard]] const Member& identity() const noexcept { return member_; }
 [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
 [[nodiscard]] bool raw() const noexcept { return backend_ == CompileBackend::RawRegion; }
 [[nodiscard]] int descriptor() const noexcept { return file_.get(); }
 void read(std::uint64_t offset, std::span<std::uint8_t>, common::concurrency::CancellationObservation = {}) const;
 void write(std::uint64_t offset, std::span<const std::uint8_t>, common::concurrency::CancellationObservation);
 void flush();
 void commit(const Destination&, Member&);
 void require_unchanged() const;
 [[nodiscard]] common::io::FileHandle open_direct() const;
 [[nodiscard]] common::io::MappedByteRegion map_cpu() const;

private:
 friend class Destinations;
 BlockTarget(std::filesystem::path, CompileBackend, const Uuid&, std::uint64_t, const Member&);
 void raw_generation(unsigned long operation) const;
 std::filesystem::path path_;
 CompileBackend backend_;
 Uuid object_;
 std::uint64_t generation_;
 Member member_;
 common::io::FileHandle file_;
};
}  // namespace mmltk::backend::data::tensor

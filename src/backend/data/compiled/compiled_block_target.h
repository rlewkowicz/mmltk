#pragma once
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>
#include "src/backend/data/compiler/compile_output_options.h"
#include "src/backend/data/compiled/compiled_tensor_format.h"
#include "src/common/io/file_memory.h"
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
struct Destination final {
 std::filesystem::path path;
 Uuid filesystem{};
 std::uint64_t available{}, device{}, base{};
 std::uint32_t alignment{};
 CompileBackend backend{};
 common::io::FileHandle directory;
 void check() const;
};
[[nodiscard]] std::vector<Destination> admit_destinations(const CompileOutputOptions&, std::uint64_t images = 0, std::uint64_t stride = 0);
[[nodiscard]] std::filesystem::path member_path(const Destination&, const Uuid&);
class BlockTarget final {
public:
 [[nodiscard]] std::string raw_controller() const;
 static BlockTarget create(Destination&, const Uuid& object, std::uint64_t generation, Member&);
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

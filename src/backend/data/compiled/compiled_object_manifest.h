#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include "src/backend/data/catalog/class_catalog.h"
#include "src/backend/data/compiler/compile_output_options.h"
#include "src/common/io/file_digest.h"
#include "src/common/io/file_memory.h"
#include "src/common/types/cancellation_observation.h"
#include "src/frameworks/reflection/reflected_declarations.h"
#include <filesystem>
#include <memory>
#include <span>
#include <vector>
#include "src/backend/data/compiled/compiled_block_target.h"
#include "src/backend/data/compiled/compiled_tensor_format.h"
namespace mmltk::backend::data::tensor {
inline constexpr std::string_view coordinator_name = "dataset.mmltk";
inline constexpr std::array<std::uint8_t, 8> coordinator_magic{'M','M','L','T','K','C','1','3'};
struct Coordinator final {
 std::array<std::uint8_t,8> tag = coordinator_magic;
 std::uint32_t version = kTensorVersion;
 CompileBackend backend{};
 std::uint8_t resize{};
 std::uint16_t split_count{};
 Uuid object{};
 std::uint64_t generation{}, bytes{}, object_bytes{}, sample_count{};
 std::uint32_t shards{}, width{}, height{}, catalog_bytes{};
 Digest catalog_sha256{}, checksum{};
};
struct Membership final {
 Split split{};
 std::uint16_t reserved{};
 std::uint32_t slots{}, images{}, max_instances{}, max_labels{};
 std::uint64_t first{};
};
struct SourceRecord final {
 Source source{};
 std::array<std::uint8_t,40> name{};
};
MMLTK_REFLECT_FIELDS(Coordinator)
MMLTK_REFLECT_FIELDS(Membership)
MMLTK_REFLECT_FIELDS(SourceRecord)
static_assert(width<Coordinator>() == 144 && width<Membership>() == 28 && width<SourceRecord>() == 64);
enum class Payload : std::uint8_t { Image, Numeric, Semantics };
struct Extent final {
 std::uint32_t shard{};
 std::uint64_t offset{}, useful{}, padded{};
 Digest digest{};
 bool operator==(const Extent&) const = default;
};
struct Selection final {
 Locator location;
 Sample sample;
 NumericIdentity numeric;
 Extent image, targets, semantics;
};
struct ShardIndex final {
 Header header;
 std::array<Section, Header{}.directory_count> sections{};
 std::vector<SourceRecord> sources;
 std::vector<Sample> samples;
 std::vector<Target> targets;
 std::vector<Digest> checksums;
 [[nodiscard]] const Section& section(Kind kind) const { return sections.at(section_index(kind)); }
 [[nodiscard]] Selection select(const Locator&, const Coordinator&) const;
 [[nodiscard]] static std::size_t fixed_bytes(std::size_t catalog_bytes, std::size_t semantic_bytes, std::size_t alignment);
 [[nodiscard]] static std::size_t table_bytes(std::size_t rows, std::size_t alignment, bool integrity);
 [[nodiscard]] std::size_t row_growth(std::size_t image_bytes, std::size_t numeric_bytes) const;
 // Derive every address from counts and sizes, independent of placement.
 void layout(std::size_t catalog_bytes, std::size_t semantic_bytes, std::uint64_t image_bytes);
 [[nodiscard]] Bytes encode(std::span<const std::uint8_t> catalog);
 [[nodiscard]] static ShardIndex read(const BlockTarget&, const Coordinator&, std::span<const std::uint8_t> catalog, common::concurrency::CancellationObservation);
};
struct Manifest final {
 Coordinator control;
 std::vector<Membership> splits;
 std::vector<Member> members;
 std::vector<std::filesystem::path> paths;
 std::vector<Locator> locations;
 Bytes catalog;
 [[nodiscard]] static std::size_t coordinator_bytes(std::size_t catalog_bytes, std::size_t split_count, std::size_t slots, std::span<const std::filesystem::path>);
 [[nodiscard]] static std::uint64_t member_charge(std::uint64_t bytes, CompileBackend);
 [[nodiscard]] static std::uint64_t minimum_bytes(const Destinations&, std::size_t catalog_bytes, std::size_t semantic_bytes, std::size_t splits, std::size_t images, std::size_t stride);
 void plan();
 [[nodiscard]] Bytes encode();
 [[nodiscard]] static Manifest decode_bytes(std::span<const std::uint8_t>, common::concurrency::CancellationObservation = {}, bool intent=false);
 [[nodiscard]] bool same_attempt(const Manifest&) const noexcept;
 void verify_rows(std::span<const ShardIndex>, common::concurrency::CancellationObservation) const;
 [[nodiscard]] const Membership& membership(Split) const;
};
[[nodiscard]] bool is_coordinator(std::span<const std::uint8_t> prefix) noexcept;
[[nodiscard]] std::vector<std::filesystem::path> compiled_split_paths(const std::filesystem::path& root, common::concurrency::CancellationObservation = {}, std::size_t limit = 3);
struct Shard final {
 BlockTarget file;
 ShardIndex index;
 // Demand-paged views are used only by explicit CPU or legacy operations.
 common::io::MappedByteRegion mapping;
};
class Object final {
public:
 [[nodiscard]] static std::shared_ptr<const Object> open(const std::filesystem::path&, common::concurrency::CancellationObservation = {});
 [[nodiscard]] const Manifest& manifest() const noexcept { return generation_->manifest; }
 [[nodiscard]] const Shard& shard(std::uint32_t index) const { return generation_->shards.at(index); }
 [[nodiscard]] const Membership& membership() const { return manifest().membership(split_); }
 [[nodiscard]] Split split() const noexcept { return split_; }
 [[nodiscard]] std::span<const std::byte> identity() const noexcept { return std::as_bytes(std::span(identity_)); }
 [[nodiscard]] const common::io::FileSnapshot& snapshot() const noexcept { return generation_->snapshot; }
 [[nodiscard]] std::shared_ptr<const Object> view(const std::filesystem::path&) const;
 [[nodiscard]] bool matches(const std::filesystem::path&) const;
 [[nodiscard]] Selection select(std::uint64_t stable_id) const;
 [[nodiscard]] ImageEntry entry(std::uint32_t slot) const;
 [[nodiscard]] FileHeader header(const catalog::ClassCatalog&) const;
 [[nodiscard]] std::span<const std::uint8_t> cpu_bytes(std::uint32_t shard, std::uint64_t offset, std::size_t count) const;
 void require_unchanged() const;
private:
 [[nodiscard]] ImageEntry entry(std::uint32_t slot, const Membership&) const;
 std::filesystem::path path_;
 struct Generation {
  common::io::FileHandle coordinator;
  common::io::FileSnapshot snapshot{};
  Manifest manifest;
  std::vector<common::io::FileSnapshot> links;
  std::vector<Shard> shards;
 };
 std::shared_ptr<const Generation> generation_;
 Split split_{};
 Bytes identity_;
};
}  // namespace mmltk::backend::data::tensor

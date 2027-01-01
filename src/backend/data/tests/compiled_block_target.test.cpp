#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_message.hpp>
#include <array>
#include <filesystem>
#include <limits>
#include <type_traits>
#include "compiled/compiled_block_target.h"
#include "compiled/compiled_object_manifest.h"
#include "test_support/filesystem_test_utils.hpp"

namespace mmltk::backend::data::tensor {
TEST_CASE("Tensor fields have stable LE addresses and checked region-relative arithmetic",
          "[dma_format]") {
  Header header{.generation = 0x1020304050607080ULL};
  std::array<std::uint8_t, 256> encoded{};
  project(encoded, header);
  REQUIRE(encoded[8] == 13);
  REQUIRE(encoded[16] == 4);
  REQUIRE(encoded[56] == 0x80);
  REQUIRE(encoded[63] == 0x10);
  REQUIRE(encoded[84] == 80);
  REQUIRE(encoded[104] == 128);
  REQUIRE(decode<Header>(encoded).generation == header.generation);
  REQUIRE_THROWS(decode<Header>(std::span(encoded).first(255)));
  constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
  REQUIRE(extent_end(maximum - 1, 1, maximum) == maximum);
  REQUIRE_THROWS(extent_end(maximum - 1, 2, maximum));
  REQUIRE_THROWS(extent_end(17, 0, 16));
}

TEST_CASE("Tensor placement charges each aligned table, including the separate empty shard digest",
          "[dma_format]") {
  for (std::size_t alignment : {4096U, 8192U, 65536U}) {
    CAPTURE(alignment);
    ShardIndex index;
    index.header.alignment = static_cast<std::uint32_t>(alignment);
    const auto fixed = ShardIndex::fixed_bytes(33, alignment + 1, alignment);
    REQUIRE(fixed == 5 * alignment);
    index.layout(33, alignment + 1, alignment + 4);
    REQUIRE(index.header.object_bytes == 6 * alignment);
    REQUIRE(index.checksums.size() == 1);
    REQUIRE(index.row_growth(0, 0) == 4 * alignment);
    REQUIRE(index.row_growth(alignment + 4, 40) == 7 * alignment);
    std::uint64_t planned = fixed;
    for (std::size_t i = 0; i <= alignment / 128; ++i) {
      planned += i ? index.row_growth(0, 0) : index.row_growth(alignment + 4, 40);
      index.samples.emplace_back().status = i ? 0 : 1;
      index.sources.emplace_back();
      index.targets.emplace_back();
    }
    index.layout(33, alignment + 1, alignment + 4);
    CHECK(index.header.object_bytes == planned);
    const auto rows = alignment / 128 + 1;
    CHECK(ShardIndex::table_bytes(rows, alignment, false) == 4 * alignment);
    CHECK(ShardIndex::table_bytes(rows, alignment, true) == 5 * alignment);
    CHECK(index.section(Kind::Sources).offset == 3 * alignment);
    CHECK(index.section(Kind::Samples).offset == 4 * alignment);
    CHECK(index.section(Kind::TargetIndex).offset == 6 * alignment);
    CHECK(index.section(Kind::Integrity).offset == 7 * alignment);
    REQUIRE(index.checksums.size() == 2 * rows + 1);
    const auto& last = index.samples.back();
    CHECK(last.source_string_offset == 3 * alignment + (rows - 1) * 64 + 24);
    CHECK(last.target_index_offset == 6 * alignment + (rows - 1) * 32);
    CHECK(last.integrity_index == 2 * (rows - 1));
    CHECK(ShardIndex::table_bytes(0, alignment, false) == 0);
    CHECK_THROWS(ShardIndex::table_bytes(std::numeric_limits<std::size_t>::max(), alignment, true));
    CHECK(index.section(Kind::Samples).padded_bytes == 2 * alignment);
    CHECK(index.section(Kind::Integrity).padded_bytes == alignment);
    CHECK(index.section(Kind::Images).padded_bytes == 2 * alignment);
    CHECK(index.section(Kind::Targets).padded_bytes == alignment);
    CHECK(Manifest::member_charge(planned, CompileBackend::RawRegion) == planned + 4 * 4096);
  }
}

TEST_CASE("Only independent verified volumes can hold tensor shards", "[dma_format]") {
  namespace fs = std::filesystem;
  mmltk::testsupport::ScopedTempDir root("tensor-volume");
  const auto target = root / "valid", alias = root / "alias";
  fs::create_directory(target);
  fs::create_directory_symlink(target, alias);
  CompileOutputOptions layout{
    .format = CompileFormat::Tensor13, .shards = 1, .destinations = {target.string()}};
  static_assert(std::is_move_constructible_v<Destinations> &&
                !std::is_copy_constructible_v<Destinations>);
  const Destinations admitted(layout);
  REQUIRE(admitted.targets().size() == 1);
  CHECK(admitted.options() == layout);
  CHECK(admitted.journal(2, root / "val.bin", -1).path == target / "val.bin");
  REQUIRE_THROWS(admitted.require_population(2, layout.byte_budget / 2));
  layout.destinations = {alias.string()};
  REQUIRE_THROWS(Destinations{layout});
  layout.destinations = {(root / "missing").string()};
  REQUIRE_THROWS(Destinations{layout});
  layout.shards = 2;
  layout.destinations = {target.string(), target.string()};
  REQUIRE_FALSE(valid_compile_output(layout));
  layout.destinations[1] = root.path().string();
  REQUIRE_THROWS(Destinations{layout});
  fs::rename(target, root / "displaced");
  fs::create_directory(target);
  REQUIRE_THROWS(admitted.check());
  REQUIRE_THROWS(admitted.journal(0, root / "train.bin", -1));
  layout.shards = kMaxTensorShards + 1;
  REQUIRE_FALSE(valid_compile_output(layout));
}

TEST_CASE("Raw compilation refuses mounted disk paths, ordinary files and implicit targets",
          "[dma_raw][dma_format]") {
  mmltk::testsupport::ScopedTempDir root("tensor-raw-denied");
  CompileOutputOptions layout{
    .format = CompileFormat::Tensor13, .backend = CompileBackend::RawRegion, .shards = 1};
  REQUIRE_FALSE(valid_compile_output(layout));
  for (const auto& path :
       {root.path().string(), std::string("/dev/null"), std::string("/dev/nvme0n1")}) {
    layout.destinations = {path};
    REQUIRE_THROWS(Destinations{layout});
  }
  REQUIRE(std::filesystem::is_empty(root.path()));
}
}  // namespace mmltk::backend::data::tensor

#include "nvme/nvme_vram_records.h"
#include "common/io/file_digest.h"

TEST_CASE("Raw append history requires enrolled media, redundant heads and immutable intervals",
          "[dma_raw][dma_fault]") {
  static_assert(sizeof(vr_record) == NVME_VRAM_BLOCK);
  constexpr std::uint64_t capacity = 16 * NVME_VRAM_BLOCK;
  const auto hash = [](const vr_record& r) {
    return mmltk::common::io::sha256_bytes(
        {reinterpret_cast<const std::uint8_t*>(&r), offsetof(vr_record, checksum)});
  };
  const auto seal = [&](vr_record& r) {
    std::ranges::copy(hash(r), r.checksum);
  };
  const std::uint8_t media[32]{1};
  const auto check = [&](const vr_record& r) -> const vr_record* {
    return vr_valid(&r, media, capacity, hash(r).data()) ? &r : nullptr;
  };
  vr_record empty{};
  CHECK_FALSE(vr_select(check(empty), check(empty)));
  vr_record initial{.magic = VR_MAGIC,
                    .sequence = 1,
                    .next = VR_FIRST,
                    .role = VR_INITIAL,
                    .media = {1},
                    .member = {},
                    .zero = {},
                    .checksum = {}};
  seal(initial);
  REQUIRE(check(initial));
  auto reservation = initial;
  reservation.role = VR_RESERVED;
  reservation.sequence = 2;
  reservation.member = {.offset = 2 * VR_FIRST,
                        .bytes = VR_FIRST,
                        .generation = 1,
                        .object = {1},
                        .shard = {2},
                        .digest = {}};
  reservation.next = 3 * VR_FIRST;
  seal(reservation);
  REQUIRE(vr_select(check(initial), check(reservation)) == &reservation);
  auto committed = reservation;
  committed.role = VR_COMMITTED;
  committed.sequence++;
  committed.member.digest[0] = 1;
  seal(committed);
  REQUIRE(vr_select(check(reservation), check(committed)) == &committed);
  auto torn = committed;
  torn.checksum[0] ^= 1;
  CHECK(vr_select(check(torn), check(committed)) == &committed);
  CHECK(vr_select(check(committed), check(torn)) == &committed);
  auto descriptor = committed;
  descriptor.role = VR_DESCRIPTOR;
  seal(descriptor);
  REQUIRE(check(descriptor));
  CHECK_FALSE(vr_select(check(descriptor), nullptr));
  REQUIRE(vr_description(&reservation, check(descriptor)));
  CHECK_FALSE(vr_description(&reservation, check(empty)));
  CHECK(vr_repair_first(&committed, &committed) == 1);
  CHECK(vr_repair_first(&committed, &torn) == 0);
  CHECK(vr_select(check(committed), check(torn)) == &committed);
  descriptor.media[0]++;
  seal(descriptor);
  CHECK_FALSE(check(descriptor));
  auto later = reservation;
  later.sequence = 4;
  later.member.generation++;
  later.member.offset = reservation.next + VR_FIRST;
  later.next = later.member.offset + later.member.bytes;
  seal(later);
  REQUIRE(check(later));
  CHECK(vr_follows(&reservation, &later));
  CHECK(vr_follows(&committed, &later));
  CHECK_FALSE(vr_follows(&later, &committed));
  CHECK_FALSE(vr_extent(&later.member, later.next - 1));
  REQUIRE(vr_interval(&reservation, VR_FIRST, 2, committed.next));
  REQUIRE(vr_interval(&later, committed.next, 4, later.next));
  REQUIRE(vr_tail(&committed, check(later), false, true, true) == VR_CHARGE);
  CHECK(vr_tail(&committed, check(later), false, false, true) == VR_READ_ONLY);
  CHECK(vr_tail(&committed, check(later), false, true, false) == VR_READ_ONLY);
  CHECK(vr_tail(&committed, check(torn), false, true, true) == VR_READ_ONLY);
  CHECK(vr_tail(nullptr, nullptr, true, true, true) == VR_READ_ONLY);
  CHECK(vr_tail(&later, nullptr, true, false, false) == VR_CLEAN);
  auto abandoned = later;
  abandoned.sequence += 2;
  abandoned.member.offset = later.next + VR_FIRST;
  abandoned.next = abandoned.member.offset + abandoned.member.bytes;
  seal(abandoned);
  REQUIRE(abandoned.next == capacity - 2 * NVME_VRAM_BLOCK);
  REQUIRE(vr_tail(&later, check(abandoned), false, true, true) == VR_CHARGE);
  CHECK(vr_tail(&committed, check(abandoned), false, true, true) == VR_READ_ONLY);
  CHECK_FALSE(vr_select(check(abandoned), check(committed)));
  abandoned.member.bytes = ~0ULL;
  CHECK_FALSE(vr_extent(&abandoned.member, capacity));
  later.member.offset -= NVME_VRAM_BLOCK;
  CHECK_FALSE(vr_follows(&committed, &later));
}

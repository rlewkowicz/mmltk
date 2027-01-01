#include <thread>
#include <optional>
#include <cstddef>
#include <cerrno>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <linux/seccomp.h>
#include <linux/filter.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <array>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <stop_token>
#include <cmath>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>
#include "compiled/compiled_image_geometry.h"
#include "compiled/compiled_file_utils.h"
#include "compiled/compiled_dataset.h"
#include "detail/compiled_publication.h"
#include "common/io/path_publication.h"
#include "compiled/compiled_migration.h"
#include "compiled/compiled_projection.h"
#include "compiled/compiled_object_manifest.h"
#include "test_fixture.h"
#include "common/io/file_digest.h"
#include "common/io/file_memory.h"
#include "test_support/filesystem_test_utils.hpp"

namespace mmltk::backend::data {
namespace {
namespace fs = std::filesystem;
constexpr char dma_tags[] = "[dma_format]";

ImageAnnotations first_projected_person(const CompiledDataset& split) {
  const auto row = split.annotations(0);
  REQUIRE(row.labels.size() == 1);
  CHECK(row.labels.front().class_id == 0);
  return row;
}

struct CopyFixture {
  mmltk::testsupport::ScopedTempDir root{"compiled-copy"};
  testsupport::FixtureSpec spec{.root_dir = (root / "source").string()};
  fs::path source = testsupport::compiled_bin_path(spec);
  fs::path output = root / "compiled", train = output / "train.bin", volume = root / "volume";
  CompileOutputOptions layout{
    .format = CompileFormat::Tensor13, .shards = 1, .destinations = {volume.string()}};

  explicit CopyFixture(bool keypoints = false) {
    fs::create_directory(volume);
    testsupport::create_compiled_fixture(spec, keypoints);
  }

  TensorPublication publish(common::concurrency::CancellationObservation stop = {},
                            const MigrationProgress& progress = {}) const {
    const std::array inputs{CompiledSplitSource{"train", source}};
    return migrate_compiled_dataset(inputs, output, layout, stop, progress);
  }

  TensorPublication publish_pair() const {
    const auto val = root / "other.bin";
    fs::copy_file(source, val);
    const std::array inputs{CompiledSplitSource{"train", source}, CompiledSplitSource{"val", val}};
    return migrate_compiled_dataset(inputs, output, layout);
  }
};

struct StagedCopy {
  CompiledPublicationDirectory outer;
  const std::array<CompiledSplitSource, 1> inputs;
  const TensorPublication product;
  const std::shared_ptr<const tensor::Object> object;

  explicit StagedCopy(const CopyFixture& fixture)
      : outer(fixture.output, fixture.layout, fixture.source, true),
        inputs{CompiledSplitSource{"train", fixture.source}},
        product(migrate_compiled_dataset(inputs, outer.path(), fixture.layout)),
        object(tensor::Object::open(outer.path() / "train.bin")) {}
};

void check_retained_image(const tensor::Object& object, const auto& held) {
  CHECK(object.select(0).image == held.image);
  CHECK(common::io::sha256_bytes(object.cpu_bytes(held.image.shard, held.image.offset,
                                                  held.image.padded)) == held.image.digest);
}

auto inspect_published_generation(const fs::path& path) {
  auto reports = inspect_tensor_generations(path);
  REQUIRE(std::ranges::count(reports, GenerationState::Published, &GenerationInspection::state) ==
          1);
  return reports;
}

std::string denied_publication(const CopyFixture& fixture, unsigned operation, unsigned reason) {
  std::string failure;
  std::jthread constrained([&] {
    sock_filter instructions[]{BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
                               BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, operation, 0, 1),
                               BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | reason),
                               BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)};
    sock_fprog program{4, instructions};
    if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) ||
        ::prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program))
      return;
    try {
      (void)fixture.publish();
    } catch (const std::exception& error) {
      failure = error.what();
    }
  });
  constrained.join();
  return failure;
}

void compare(const CompiledDataset& before, const CompiledDataset& after) {
  REQUIRE(before.header().version == FORMAT_VERSION);
  REQUIRE(after.header().version == kTensorVersion);
  REQUIRE(before.class_catalog()->ordered_equal(*after.class_catalog()));
  REQUIRE(before.slot_count() == after.slot_count());
  REQUIRE(before.eligible_count() == after.eligible_count());
  REQUIRE(before.label_count() == after.label_count());
  REQUIRE(before.run_count() == after.run_count());
  const auto stride = before.header().image_stride;
  for (std::uint32_t slot = 0; slot < before.slot_count(); ++slot) {
    CAPTURE(slot);
    const auto& entry = before.image_entries()[slot];
    REQUIRE(entry.eligible() == after.eligible(slot));
    if (!entry.eligible()) {
      REQUIRE_THROWS(after.object()->select(slot));
      continue;
    }
    const auto draw = after.object()->select(slot);
    REQUIRE(draw.location.sample_id == slot);
    REQUIRE(draw.numeric.source.image_id == std::uint64_t(entry.source_image_id));
    REQUIRE(draw.numeric.source.annotation == entry.source);
    REQUIRE(draw.sample.original_width == std::uint32_t(entry.original_width));
    REQUIRE(draw.sample.original_height == std::uint32_t(entry.original_height));
    REQUIRE(draw.image.useful == stride);
    REQUIRE(draw.image.padded % PAGE_SIZE == 0);
    REQUIRE(std::memcmp(before.image_pixels(slot), after.image_pixels(slot), stride) == 0);
    REQUIRE(std::ranges::equal(before.label_payload(slot), after.label_payload(slot)));
    for (const auto& extent : {draw.image, draw.targets, draw.semantics}) {
      const auto bytes = after.object()->cpu_bytes(extent.shard, extent.offset, extent.padded);
      REQUIRE(common::io::sha256_bytes(bytes) == extent.digest);
      REQUIRE(std::ranges::all_of(bytes.subspan(extent.useful), [](auto b) { return !b; }));
    }
  }
  REQUIRE_THROWS(after.object()->select(before.slot_count()));
  const std::array reads{CompiledImageRead{1, 2 * stride}, CompiledImageRead{0, 0},
                         CompiledImageRead{1, stride}};
  std::vector<std::byte> destination(3 * stride);
  REQUIRE(after.read_images(reads, destination, std::atomic<bool>{false}));
  for (const auto& read : reads)
    REQUIRE(std::memcmp(destination.data() + read.destination_offset,
                        before.image_pixels(read.index), stride) == 0);
}

TEST_CASE(
    "Projected splits own filtered annotations and read resized RGB from the bound Tensor13 "
    "generation",
    "[data][dma_format]") {
  const mmltk::testsupport::ScopedTempDir root{"compiled-projection"};
  const auto source = testsupport::projection_source(root.path());
  const auto original = CompiledDataset::open(source / "train.bin");
  const auto member = original.object()->manifest().paths.front();
  const auto digest = common::io::sha256_file(member);
  const auto output = root / "subset";
  const auto scope = root / "scope";
  constexpr std::string_view names[]{"person", "scope"};
  constexpr std::string_view scope_names[]{"scope", "reserved"};
  std::atomic<bool> cancelled{true};
  const auto cancellation = common::concurrency::CancellationObservation::Atomic(cancelled);
  REQUIRE_THROWS(project_compiled_dataset(source, output, 128, names, cancellation));
  REQUIRE_FALSE(fs::exists(output));
  const auto reports = project_compiled_dataset(source, output, 128, names);
  REQUIRE_THROWS(project_compiled_dataset(source, output, 32, names));
  (void)project_compiled_dataset(source, scope, 32, scope_names);
  const auto replacement = testsupport::projection_source(root / "other");
  const auto alias = root / "alias";
  fs::create_directory_symlink(source, alias);
  CompiledSources sources;
  REQUIRE(sources.enumerate(alias).size() == 2);
  REQUIRE_THROWS(sources.select(output / "train.bin", cancellation));
  const auto train = CompiledDataset::open(sources.select(output / "train.bin"));
  const auto other = sources.select(replacement / "train.bin");
  const auto direct_val = sources.select(alias / "val.bin");
  const auto smaller = CompiledDataset::open(sources.select(scope / "train.bin"));
  REQUIRE_THROWS(sources.select(scope / "val.bin", cancellation));
  const auto direct_train = sources.select(source / "train.bin");
  const auto val = CompiledDataset::open(sources.select(output / "val.bin"));
  REQUIRE_NOTHROW(sources.require_unchanged());
  REQUIRE(direct_train.object());
  REQUIRE(direct_val.object());
  REQUIRE(other.object());
  CHECK(direct_train.object()->live() != other.object()->live());
  for (const auto* projected : {&train, &smaller, &val}) {
    const auto& pixels = projected->pixel_object();
    REQUIRE(pixels);
    CHECK_FALSE(projected->object());
    CHECK(&pixels->manifest() == &direct_train.object()->manifest());
    CHECK(&pixels->shard(0) == &direct_train.object()->shard(0));
    CHECK(std::ranges::equal(pixels->identity(),
                             (projected == &val ? direct_val : direct_train).object()->identity()));
    CHECK(projected->class_catalog() != pixels->class_catalog());
  }
  CHECK_FALSE(std::ranges::equal(train.pixel_object()->identity(), val.pixel_object()->identity()));
  CHECK_FALSE(std::ranges::equal(train.source_metadata_bytes(), smaller.source_metadata_bytes()));
  CHECK_FALSE(std::ranges::equal(train.source_metadata_bytes(), val.source_metadata_bytes()));
  CHECK_FALSE(std::ranges::equal(train.source_metadata_bytes(), original.source_metadata_bytes()));
  CHECK(std::ranges::equal(smaller.class_names(), scope_names));
  CHECK(smaller.image_entry(0).pixel_offset == 1);
  const auto selected = first_projected_person(smaller);
  CHECK(selected.labels.front().bbox_x1 == 2.F);
  CHECK_FALSE(selected.labels.front().has_mask());
  CHECK(original.annotations(1).labels.size() == 3);
  for (const auto* split : {&train, &val}) {
    const auto& summary = reports[split == &val ? 1 : 0];
    CHECK(summary.images == 2);
    CHECK(summary.masks == 3);
    CHECK(summary.runs == split->run_count());
    CHECK(summary.bytes == fs::file_size(split->path()));
    CHECK(summary.bytes < split->header().image_stride);
    REQUIRE(split->projected());
    CHECK(split->header().version == kProjectionVersion);
    CHECK(split->slot_count() == 2);
    CHECK(split->label_count() == 3);
    CHECK(split->header().max_instances_per_image == 2);
    CHECK(std::ranges::equal(split->class_names(), names));
    CHECK(split->image_entry(0).source_image_id == 19);
    CHECK(split->image_entry(0).pixel_offset == 1);
    CHECK(split->image_entry(1).pixel_offset == 7);
    const auto row = split->annotations(0);
    REQUIRE(row.labels.size() == 2);
    CHECK(row.labels[0].class_id == 0);
    CHECK(row.labels[0].bbox_x1 == 20.F);
    CHECK(row.labels[0].bbox_y2 == 60.F);
    const auto runs = row.instance_rle(row.labels[0]);
    REQUIRE(runs.size() == 40);
    CHECK(runs.front().start == 20 * 128 + 20);
    CHECK(runs.front().length == 40);
    const auto& empty = row.labels[1];
    CHECK(empty.class_id == 0);
    CHECK(empty.has_mask());
    CHECK(row.instance_rle(empty).empty());
    CHECK(empty.is_crowd());
    CHECK(empty.raw_ignore());
    CHECK(empty.annotation_id == 45);
    CHECK(empty.source_ordinal == original.annotations(1).labels[2].source_ordinal);
    CHECK(empty.original_area == 10.25);
    CHECK(empty.bbox_x1 == 5.F);
    CHECK(empty.bbox_y2 == 52.F);
  }
  REQUIRE_THROWS(train.image_pixels(0));
  std::vector<float> scratch;
  const auto small = smaller.cpu_pixels(0, scratch);
  REQUIRE(small.size() == 32 * 32 * 3);
  const auto* input = original.image_pixels(1);
  const auto average = (input[0] + input[1] + input[64] + input[65]) * .25F;
  CHECK(std::abs(small.front() - average) < 1e-6F);
  std::stop_source stop;
  stop.request_stop();
  CHECK(train.cpu_pixels(0, scratch, stop.get_token()).empty());
  const auto stride = train.header().image_stride;
  const std::array reads{CompiledImageRead{1, 2 * stride}, CompiledImageRead{0, stride},
                         CompiledImageRead{0, 0}};
  std::vector<std::byte> batch(3 * stride);
  CHECK_FALSE(train.read_images(reads, batch, cancelled));
  cancelled = false;
  REQUIRE(train.read_images(reads, batch, cancelled, true));
  for (const auto& read : reads) {
    const auto pixels = train.cpu_pixels(read.index, scratch);
    REQUIRE(pixels.size_bytes() == stride);
    CHECK(std::memcmp(pixels.data(), batch.data() + read.destination_offset, stride) == 0);
    const auto* reference = original.image_pixels(read.index ? 7 : 1);
    CHECK(pixels.front() == reference[0]);
    CHECK(std::abs(pixels[1] - (reference[0] * .75F + reference[1] * .25F)) < 1e-6F);
    CHECK(pixels.back() == reference[64 * 64 * 3 - 1]);
  }
  // Byte boundaries can split a channel, row, or single float.
  std::vector<std::byte> chunks(batch.size());
  auto cursor = train.used_ranges(reads);
  while (auto range = cursor.next(8191))
    train.gather_range(*range, CompiledDataset::ImageDestination::memory(chunks));
  CHECK(chunks == batch);
  CHECK(common::io::sha256_file(member) == digest);
  REQUIRE_NOTHROW(original.object()->require_unchanged());
  CompiledSources inspection;
  REQUIRE(inspection.select(output / "train.bin").inspect().image_count == reports.front().images);
  REQUIRE_NOTHROW(inspection.require_unchanged());
  fs::rename(source, root / "retained");
  fs::rename(replacement, source);
  REQUIRE_THROWS(inspection.require_unchanged());
  REQUIRE_THROWS(inspection.select(source / "val.bin"));
  REQUIRE_THROWS(inspection.select(scope / "train.bin"));
  REQUIRE_THROWS(sources.require_unchanged());
  REQUIRE_THROWS(CompiledDataset::open(output / "train.bin"));
  REQUIRE_THROWS(inspect_compiled_dataset(output / "val.bin"));
  // Already admitted reads retain their original mapped generation.
  CHECK(train.cpu_pixels(0, scratch).front() == original.image_pixels(1)[0]);
  CHECK(std::abs(smaller.cpu_pixels(0, scratch).front() - average) < 1e-6F);
  CHECK(val.annotations(0).labels.front().bbox_x1 == 20.F);
}

TEST_CASE("Projected metadata requires one exact Tensor13 split binding", "[data][dma_format]") {
  const CopyFixture fixture;
  (void)fixture.publish_pair();
  const auto output = fixture.root / "subset";
  constexpr std::string_view names[]{"person"};
  (void)project_compiled_dataset(fixture.output, output, 64, names);
  const auto train = CompiledDataset::open(output / "train.bin");
  const auto& header = train.header();
  const auto layout = validate_compiled_file_sections(header, train.file().size());
  const auto metadata = train.source_metadata_bytes();
  REQUIRE(layout.version == kProjectionVersion);
  REQUIRE(layout.binding_offset == sizeof(FileHeader) + header.catalog_bytes);
  REQUIRE(metadata.size() == layout.binding_offset + sizeof(ProjectionBinding));
  CHECK(header.data_offset == compiled_align_up(metadata.size(), PAGE_SIZE));
  const auto catalog = metadata.subspan(sizeof(FileHeader), header.catalog_bytes);
  ProjectionBinding binding;
  std::memcpy(&binding, metadata.data() + layout.binding_offset, sizeof(binding));
  const auto path = fixture.root / "staged.bin";
  const auto file = common::io::FileHandle::create_output(path.string(), layout.total_size);
  REQUIRE_THROWS(write_compiled_header(file, header, catalog));
  write_compiled_header(file, header, catalog, &binding);
  REQUIRE_THROWS(verify_compiled_metadata(file, header, catalog));
  REQUIRE_NOTHROW(verify_compiled_metadata(file, header, catalog, &binding));
  CompiledSources sources;
  REQUIRE(sources.select(path).inspect().image_count == header.num_images);
  const auto reject = [&](const ProjectionBinding& changed) {
    file.pwrite_all(&changed, sizeof(changed), layout.binding_offset);
    CHECK_THROWS(verify_compiled_metadata(file, header, catalog, &binding));
    CHECK_THROWS(sources.select(path));
    CHECK_THROWS(CompiledFile{path});
    CHECK_FALSE(
        CompiledFile::is_tensor_split(path, common::io::FileHandle::open_nonblocking(path)));
  };
  reject({});
  auto changed = binding;
  changed.source_digest.back() ^= 1;
  reject(changed);
  changed = binding;
  changed.source_path[changed.source_path.size() - 2] = 'x';
  reject(changed);
  changed = {};
  const auto self = fs::absolute(path).string();
  REQUIRE(self.size() < changed.source_path.size());
  std::ranges::copy(self, changed.source_path.begin());
  reject(changed);
}

TEST_CASE("Projection requires both source splits and retains selected joint meaning",
          "[data][dma_format]") {
  const CopyFixture fixture(true);
  const auto output = fixture.root / "subset";
  constexpr std::string_view names[]{"marker", "reserved"};
  (void)fixture.publish();
  REQUIRE_THROWS(project_compiled_dataset(fixture.output, output, 130, names));
  CHECK_FALSE(fs::exists(output));
  (void)fixture.publish_pair();
  const auto reports = project_compiled_dataset(fixture.output, output, 130, names);
  REQUIRE(reports.front().images > 0);
  const auto subset = CompiledDataset::open(output / "train.bin");
  const auto row = first_projected_person(subset);
  CHECK(subset.class_catalog()->keypoints(1).names.empty());
  CHECK(subset.class_catalog()->keypoints(0).names.size() == 2);
  const auto points = row.instance_joints(0);
  REQUIRE(points.size() == 2);
  CHECK(points[0].x == 8.F);
  CHECK(points[1].y == 14.F);
}

TEST_CASE("Tensor copy preserves ordered samples, variable masks, joints and backgrounds",
          dma_tags) {
  CopyFixture fixture(GENERATE(false, true));
  const auto before = CompiledDataset::open(fixture.source);
  const auto digest = common::io::sha256_file(fixture.source);
  std::uint64_t updates{}, copies{};
  const auto report = fixture.publish({}, {.copied =
                                               [&](auto done, auto total) {
                                                 REQUIRE(total == before.slot_count());
                                                 REQUIRE(done == copies++);
                                                 REQUIRE(updates <= 1);
                                               },
                                           .verified =
                                               [&](auto done, auto total) {
                                                 if (done)
                                                   REQUIRE(copies == total + 1);
                                                 REQUIRE(done == updates++);
                                                 REQUIRE(total == before.slot_count());
                                               }});
  REQUIRE(updates == report.slots + 1);
  REQUIRE(report.images == before.eligible_count());
  REQUIRE(report.generation == 1);
  const auto coordinator = fixture.output / "dataset.mmltk";
  const auto bytes = fs::file_size(coordinator);
  const auto file = common::io::FileHandle::open_readonly(coordinator.string());
  const auto read = [&]<class T>(std::size_t offset, T& value) {
    file.pread_all(&value, sizeof(value), offset);
  };
  std::uint64_t length{}, charge{}, slots{}, member_length{};
  std::uint32_t catalog{}, path_size{};
  read(40, length);
  read(48, charge);
  read(56, slots);
  read(76, catalog);
  const auto member = 144U + catalog + 28U;
  read(member + 48, member_length);
  read(member + 136, path_size);
  REQUIRE(slots == report.slots);
  REQUIRE(length == bytes);
  REQUIRE(bytes == member + 144U + path_size + slots * 24U);
  REQUIRE(charge == report.bytes);
  REQUIRE(charge == member_length + ((bytes + 4095) / 4096) * 4096);
  const auto object = tensor::Object::open(fixture.train);
  REQUIRE(member_length == fs::file_size(object->manifest().paths.front()));
  REQUIRE(fs::read_symlink(fixture.train) == "dataset.mmltk");
  REQUIRE(fs::status(coordinator).permissions() == static_cast<fs::perms>(0444));
  const auto selected = object->select(0);
  const auto& original = object->shard(selected.location.shard).index;
  for (const auto field :
       {&tensor::Sample::source_string_offset, &tensor::Sample::target_index_offset}) {
    auto changed = original;
    ++(changed.samples.at(selected.location.row).*field);
    CHECK_THROWS(changed.select(selected.location, object->manifest().control));
  }
  auto changed = original;
  ++changed.samples.at(selected.location.row).integrity_index;
  CHECK_THROWS(changed.select(selected.location, object->manifest().control));
  REQUIRE(report.coordinator == common::io::FileSnapshot::Read(file.get(), coordinator));
  REQUIRE(common::io::sha256_file(fixture.source) == digest);
  REQUIRE(read_compiled_header(fixture.train.string()).version == kTensorVersion);
  REQUIRE(inspect_compiled_dataset(fixture.train).image_count == report.images);
  compare(before, CompiledDataset::open(fixture.train));
}

TEST_CASE("Tensor migration keeps inactive slots distinct from eligible empty targets", dma_tags) {
  CopyFixture fixture;
  auto header = read_compiled_header(fixture.source.string());
  REQUIRE(header.num_images > 3);
  auto source = std::fstream(fixture.source, std::ios::in | std::ios::out | std::ios::binary);
  --header.num_images;
  const ImageEntry empty{};
  source.seekp(0).write(reinterpret_cast<const char*>(&header), sizeof(header));
  source.seekp(header.index_offset + sizeof(empty) * 3)
      .write(reinterpret_cast<const char*>(&empty), sizeof(empty));
  source.close();
  REQUIRE(source.good());
  const auto stats = fixture.publish();
  REQUIRE(stats.images + 1 == stats.slots);
  const auto after = CompiledDataset::open(fixture.train);
  REQUIRE_FALSE(after.eligible(3));
  CHECK_FALSE(after.object()->entry(3).eligible());
  CHECK_THROWS(after.object()->select(3));
  CHECK(inspect_compiled_dataset(fixture.train).image_count == stats.images);
  compare(CompiledDataset::open(fixture.source), after);
}

TEST_CASE("Legacy inspection and mapping retain the selected descriptor and error categories",
          dma_tags) {
  CopyFixture fixture;
  using common::io::FileHandle;
  using common::io::MappedFile;
  const auto absent = fixture.root / "missing.bin";
  const auto missing = CompiledDataset::open_source(absent, 10);
  REQUIRE_FALSE(missing);
  CHECK(missing.error() == std::errc::no_such_file_or_directory);
  CHECK_FALSE(read_compiled_image_geometry(absent));
  CHECK_FALSE(read_compiled_image_geometry(fixture.source / "missing"));
  const auto directory = CompiledDataset::open_source(fixture.root.path(), 10);
  REQUIRE_FALSE(directory);
  CHECK(directory.error() == std::errc::no_such_device);
  CHECK_THROWS(read_compiled_image_geometry(fixture.root.path()));
  CHECK_THROWS(inspect_compiled_dataset(absent));
  const auto empty = fixture.root / "empty";
  std::ofstream(empty).close();
  auto mapping = MappedFile::try_map_readonly(FileHandle::open_nonblocking(empty));
  REQUIRE(mapping);
  CHECK(mapping->size() == 0);
  CHECK(mapping->matches_file(empty));
  CHECK_THROWS_WITH(CompiledDataset::open(empty), "compiled dataset is smaller than its header");
  const auto invalid = MappedFile::try_map_readonly(FileHandle{});
  REQUIRE_FALSE(invalid);
  CHECK(invalid.error() == std::errc::bad_file_descriptor);
  auto file = FileHandle::open_nonblocking(fixture.source);
  const int descriptor = file.get();
  CompiledFile selected(fixture.source, std::move(file));
  REQUIRE_FALSE(selected.object());
  const auto facts = selected.inspect();
  CHECK(selected.file().get() == descriptor);
  const auto alias = fixture.root / "alias.bin";
  fs::rename(fixture.source, alias);
  fs::copy_file(alias, fixture.source);
  REQUIRE_THROWS(selected.require_unchanged());
  auto reader =
      CompiledDataset::open(std::move(selected), CompiledDataset::AccessPattern::Sequential);
  REQUIRE(reader.file().get() == descriptor);
  REQUIRE(reader.header().num_images == facts.image_count);
  REQUIRE_NOTHROW(reader.require_matching_path(alias));
  CHECK_THROWS(reader.require_matching_path(fixture.source));
  fs::create_hard_link(alias, absent);
  CHECK_NOTHROW(reader.require_matching_path(absent));
}

TEST_CASE(
    "Compiled metadata admission is bounded independently of pixels and resident legacy indexes",
    dma_tags) {
  CopyFixture fixture;
  const auto path = fixture.root / "sparse.bin";
  constexpr std::uint32_t slots = 100000;
  const auto layout = compute_file_layout(slots, 3 * sizeof(float));
  const std::array<std::string, 1> names{"class"};
  const auto header = make_file_header({1, 1, 1, 3, 0, layout.image_stride}, names, layout);
  const auto sparse = testsupport::create_compiled_fixture_file(path, header);
  const ProjectionBinding unexpected;
  CHECK_THROWS(write_compiled_header(sparse, header, {}, &unexpected));
  CHECK_THROWS(verify_compiled_metadata(sparse, header, {}, &unexpected));
  const auto before = mmltk::testsupport::thread_rchar();
  CHECK(+read_compiled_header(path.string()).num_slots == slots);
  CHECK(inspect_compiled_dataset(path).image_count == 1);
  REQUIRE(read_compiled_image_geometry(path)->identity ==
          common::io::FileSnapshot::Read(sparse.get()));
  CHECK(mmltk::testsupport::thread_rchar() - before <= 3 * sizeof(FileHeader) + PAGE_SIZE);
  const auto product = fixture.publish();
  const auto live = tensor::LiveManifest::open(fixture.output);
  const auto selected = tensor::Object::index(live, fixture.train);
  REQUIRE(selected->live() == live);
  REQUIRE(&selected->manifest() == &live->manifest());
  REQUIRE(selected->class_catalog() == live->class_catalog());
  REQUIRE(product.coordinator == selected->snapshot());
  const auto& shard = selected->shard(0);
  const auto metadata = shard.index.section(tensor::Kind::Images).offset;
  CHECK_THROWS(tensor::ShardIndex::read(shard.file, live->manifest().control,
                                        live->manifest().catalog, {}, metadata - 1));
  fs::rename(shard.file.path(), fixture.volume / "retained");
  CompiledSources sources;
  REQUIRE(sources.enumerate(fixture.output) == std::vector<fs::path>{fixture.train});
  REQUIRE(CompiledFile::is_tensor_split(fixture.train,
                                        common::io::FileHandle::open_nonblocking(fixture.train)));
  CHECK_THROWS(sources.select(fixture.train));
}

TEST_CASE(
    "Interleaved split admission binds each root and rejects coordinator and alias substitution",
    dma_tags) {
  static_assert(!std::is_default_constructible_v<tensor::Object>);
  CopyFixture first, second;
  first.publish_pair();
  second.publish();
  const auto val = first.output / "val.bin";
  CompiledSources sources;
  REQUIRE((sources.enumerate(first.output) == std::vector<fs::path>{first.train, val}));
  REQUIRE_THROWS(sources.enumerate(first.output, {}, 1));
  const auto train = sources.select(first.train);
  const auto other = sources.select(second.train);
  REQUIRE(train.object()->live() != other.object()->live());
  const auto validation = sources.select(val);
  REQUIRE(train.object()->live() == validation.object()->live());
  REQUIRE(&train.object()->shard(0) == &validation.object()->shard(0));
  REQUIRE(train.inspect().class_catalog == validation.inspect().class_catalog);
  tensor::Bytes expected;
  tensor::append(expected, train.object()->manifest().control.checksum);
  tensor::append(expected, tensor::Split::Train);
  REQUIRE(std::ranges::equal(train.object()->identity(), std::as_bytes(std::span(expected))));
  REQUIRE_FALSE(std::ranges::equal(train.object()->identity(), validation.object()->identity()));
  const auto held = train.object()->select(0);
  const auto coordinator = first.output / tensor::coordinator_name;
  const auto replacement = first.root / "replacement";
  SECTION("same contents and a new coordinator inode") {
    fs::copy_file(coordinator, replacement);
    fs::rename(replacement, coordinator);
  }
  SECTION("a later full generation") {
    first.publish();
  }
  SECTION("the first root redirected to the second") {
    fs::rename(first.output, replacement);
    fs::create_directory_symlink(second.output, first.output);
    CHECK_THROWS(sources.select(first.train));
  }
  SECTION("another split link with the same target") {
    fs::create_symlink(tensor::coordinator_name, replacement);
    fs::rename(replacement, first.train);
  }
  SECTION("a legacy file substituted for the requested split") {
    fs::copy_file(first.source, replacement);
    fs::rename(replacement, val);
  }
  REQUIRE_THROWS(sources.select(val));
  REQUIRE_THROWS(sources.require_unchanged());
  REQUIRE_THROWS(train.object()->view(val));
  REQUIRE_NOTHROW(other.require_unchanged());
  check_retained_image(*train.object(), held);
}

TEST_CASE("Secondary tensor directory names stay bound after temporary selections retire",
          dma_tags) {
  const bool admit_second = GENERATE(false, true);
  CopyFixture first, second;
  first.publish_pair();
  const auto replacement = second.publish();
  const auto current = first.root / "current";
  const auto next = first.root / "next";
  fs::create_directory_symlink(first.output, current);
  const auto train = current / "train.bin";
  const auto val = current / "val.bin";
  CompiledSources sources;
  REQUIRE((sources.enumerate(first.output) ==
           std::vector<fs::path>{first.train, first.output / "val.bin"}));
  SECTION("metadata enumeration alone") {
    REQUIRE((sources.enumerate(current) == std::vector<fs::path>{train, val}));
  }
  SECTION("promotion through the secondary name") {
    REQUIRE(sources.select(val).path() == val);
  }
  SECTION("temporary view of an indexed generation") {
    const auto direct = sources.select(first.train);
    const auto view = sources.select(val);
    REQUIRE(view.path() == val);
    REQUIRE(&view.object()->manifest() == &direct.object()->manifest());
    REQUIRE(view.object()->class_catalog() == direct.object()->class_catalog());
    REQUIRE(&view.object()->shard(0) == &direct.object()->shard(0));
  }
  const auto original = sources.select(first.train);
  const auto held = original.object()->select(0);
  if (admit_second)
    REQUIRE(sources.select(second.train).snapshot() == replacement.coordinator);
  REQUIRE_NOTHROW(sources.require_unchanged());
  fs::create_directory_symlink(second.output, next);
  fs::rename(next, current);
  CHECK_THROWS(sources.require_unchanged());
  CHECK_THROWS(sources.enumerate(current));
  CHECK_THROWS(sources.select(train));
  CompiledSources fresh;
  REQUIRE(fresh.select(train).snapshot() == replacement.coordinator);
  check_retained_image(*original.object(), held);
}

TEST_CASE("Split admission preserves cancellation, caller limits and effect-only observation",
          dma_tags) {
  CopyFixture fixture;
  const auto product = fixture.publish();
  std::atomic<bool> cancelled{true};
  const auto stop = common::concurrency::CancellationObservation::Atomic(cancelled);
  CompiledSources sources;
  REQUIRE_THROWS(sources.enumerate(fixture.output, stop));
  cancelled = false;
  REQUIRE(sources.enumerate(fixture.output, stop).size() == 1);
  cancelled = true;
  REQUIRE_THROWS(sources.select(fixture.train, stop));
  cancelled = false;
  auto selected = sources.select(fixture.train, stop);
  REQUIRE_THROWS(CompiledDataset::open_source(fixture.train, product.images - 1));
  CompiledDatasetOpenOptions options{.cancellation = stop, .progress = [&](auto done, auto) {
                                       if (done)
                                         cancelled = true;
                                     }};
  CHECK_THROWS(
      CompiledDataset::open(std::move(selected), CompiledDataset::AccessPattern::Normal, options));
  CHECK(cancelled.load());
  cancelled = false;
  options.progress = [](auto, auto) {
    throw std::runtime_error("unavailable observer");
  };
  const auto opened = CompiledDataset::open(sources.select(fixture.train, stop),
                                            CompiledDataset::AccessPattern::Normal, options);
  REQUIRE(opened.eligible_count() == product.images);
  REQUIRE(opened.object()->snapshot() == product.coordinator);
}

TEST_CASE("Recovery identifies the damaged live generation after split removal", dma_tags) {
  CopyFixture fixture;
  const auto published = fixture.publish();
  const auto live = tensor::LiveManifest::open(fixture.output);
  fs::remove(fixture.train);
  CHECK_THROWS(tensor::Object::index(live, fixture.train));
  const auto reports = inspect_tensor_generations(fixture.output);
  const auto item = std::ranges::find(reports, fixture.output / tensor::coordinator_name,
                                      &GenerationInspection::path);
  REQUIRE(item != reports.end());
  CHECK(item->state == GenerationState::Damaged);
  CHECK(item->generation == published.generation);
  CHECK(item->members == live->manifest().paths);
}

TEST_CASE(
    "Tensor publication retains complete split sets, prior readers and interrupted generations",
    dma_tags) {
  CopyFixture fixture;
  const auto first = fixture.publish_pair();
  const auto held = CompiledDataset::open(fixture.train);
  const auto held_digest = held.object()->select(1).image.digest;
  const auto old = held.object()->manifest().paths.front();
  REQUIRE_FALSE(held.object()->matches(fixture.output / "val.bin"));
  const auto validation =
      CompiledDataset::open(CompiledFile(held.object()->view(fixture.output / "val.bin")),
                            CompiledDataset::AccessPattern::Sequential);
  REQUIRE(&validation.object()->manifest() == &held.object()->manifest());
  REQUIRE(validation.class_catalog() == held.class_catalog());
  REQUIRE_FALSE(
      std::ranges::equal(validation.source_metadata_bytes(), held.source_metadata_bytes()));
  REQUIRE(first.images == 2 * held.eligible_count());
  std::atomic<bool> stop{};
  REQUIRE_THROWS(fixture.publish(common::concurrency::CancellationObservation::Atomic(stop),
                                 {.verified = [&](auto done, auto) { stop = done == 1; }}));
  REQUIRE(pending_tensor_generations(fixture.output).size() == 1);
  REQUIRE(tensor::Object::open(fixture.train)->manifest().control.generation == 1);
  REQUIRE(fixture.publish().generation == 2);
  REQUIRE(fixture.publish().generation == 3);
  REQUIRE(CompiledSources{}.enumerate(fixture.output).size() == 2);
  REQUIRE(tensor::Object::open(fixture.output / "val.bin")->select(1).image.digest == held_digest);
  REQUIRE(fs::is_regular_file(old));
  REQUIRE(std::memcmp(held.image_pixels(1), CompiledDataset::open(fixture.train).image_pixels(1),
                      held.header().image_stride) == 0);
  REQUIRE_THROWS(held.object()->require_unchanged());
  REQUIRE(pending_tensor_generations(fixture.output).size() == 1);
}

TEST_CASE("Outer publication retains the admitted tree until exchange", dma_tags) {
  CopyFixture fixture;
  fs::create_directory(fixture.output);
  const auto format = GENERATE(CompileFormat::Legacy12, CompileFormat::Tensor13);
  CompiledPublicationDirectory outer(
      fixture.output / "",
      format == CompileFormat::Tensor13 ? fixture.layout : CompileOutputOptions{}, fixture.source,
      true);
  REQUIRE_THROWS(detail::PublicationLock{fixture.output});
  const auto train = outer.path() / "train.bin";
  if (format == CompileFormat::Tensor13) {
    const std::array inputs{CompiledSplitSource{"train", fixture.source}};
    const auto product = migrate_compiled_dataset(inputs, outer.path(), fixture.layout);
    outer.seal(tensor::Object::open(train), product.coordinator);
  } else {
    fs::copy_file(fixture.source, train);
    outer.seal();
  }
  SECTION("intentional empty retirement and no-replace") {
    (void)outer.publish(false);
    REQUIRE(fs::is_regular_file(fixture.train));
    return;
  }
  SECTION("late occupant") {
    std::ofstream(fixture.output / "mine") << "existing";
  }
  SECTION("replaced tree") {
    fs::rename(outer.path(), outer.path().string() + "-saved");
    fs::create_directory(outer.path());
  }
  SECTION("missing split") {
    fs::remove(train);
  }
  SECTION("substitution after inspection") {
    fs::remove(train);
    if (format == CompileFormat::Tensor13)
      fs::create_symlink(tensor::coordinator_name, train);
    else
      fs::copy_file(fixture.source, train);
  }
  SECTION("cancel before commit") {
    std::atomic<bool> stop{true};
    REQUIRE_THROWS(
        outer.publish(false, common::concurrency::CancellationObservation::Atomic(stop)));
    REQUIRE(fs::is_directory(fixture.output));
    return;
  }
  REQUIRE_THROWS(outer.publish(false));
  REQUIRE_FALSE(fs::exists(fixture.train));
}

TEST_CASE("Only the staged producer can identify the generation for outer exchange", dma_tags) {
  CopyFixture fixture;
  CompiledPublicationDirectory outer(fixture.output, fixture.layout, fixture.source, true);
  auto changed = fixture.layout;
  --changed.byte_budget;
  REQUIRE_THROWS(outer.take_destinations(outer.path(), changed));
  REQUIRE_THROWS(outer.take_destinations(fixture.output, fixture.layout));
  const auto targets = outer.take_destinations(outer.path(), fixture.layout);
  REQUIRE(targets.options() == fixture.layout);
  REQUIRE_THROWS(outer.take_destinations(outer.path(), fixture.layout));
  const std::array inputs{CompiledSplitSource{"train", fixture.source}};
  const auto first = migrate_compiled_dataset(inputs, outer.path(), fixture.layout);
  const auto next = migrate_compiled_dataset(inputs, outer.path(), fixture.layout);
  const auto inspected = tensor::Object::open(outer.path() / "train.bin");
  REQUIRE_THROWS(outer.seal(inspected));
  REQUIRE_THROWS(outer.seal(inspected, first.coordinator));
  REQUIRE_FALSE(fs::exists(fixture.output));
  outer.seal(inspected, next.coordinator);
  (void)outer.publish(true);
  REQUIRE(tensor::Object::open(fixture.train)->manifest().control.generation == 2);
}

TEST_CASE("Outer publication admits only the original ordered tensor destinations and budget",
          dma_tags) {
  CopyFixture fixture;
  const auto bytes = fixture.publish().bytes;
  const auto original = common::io::sha256_file(fixture.output / tensor::coordinator_name);
  const bool transferred = GENERATE(false, true);
  auto admitted = fixture.layout;
  auto actual = fixture.layout;
  bool replace_volume = false;
  SECTION("other directory on the same volume") {
    actual.destinations = {(fixture.root / "other").string()};
    fs::create_directory(actual.destinations.front());
  }
  SECTION("member below the old output") {
    actual.destinations = {(fixture.output / "nested").string()};
    fs::create_directory(actual.destinations.front());
  }
  SECTION("one byte below the complete charge") {
    admitted.byte_budget = bytes - 1;
  }
  SECTION("same path on a substituted directory") {
    replace_volume = true;
  }
  CompiledPublicationDirectory outer(fixture.output, admitted, fixture.source, true);
  if (transferred)
    (void)outer.take_destinations(outer.path(), admitted);
  if (replace_volume) {
    fs::rename(fixture.volume, fixture.root / "original");
    fs::create_directory(fixture.volume);
  }
  const std::array inputs{CompiledSplitSource{"train", fixture.source}};
  const auto product = migrate_compiled_dataset(inputs, outer.path(), actual);
  const auto inspected = tensor::Object::open(outer.path() / "train.bin");
  REQUIRE_THROWS(outer.seal(inspected, product.coordinator));
  CHECK_FALSE(fs::exists(outer.path() / ".tensor-exchange"));
  CHECK_THROWS(outer.publish(true));
  CHECK(common::io::sha256_file(fixture.output / tensor::coordinator_name) == original);
  CHECK(fs::is_regular_file(inspected->manifest().paths.front()));
}

TEST_CASE("Exchanging a sealed tree rechecks the physical member directory", dma_tags) {
  CopyFixture fixture;
  StagedCopy stage(fixture);
  stage.outer.seal(stage.object, stage.product.coordinator);
  const auto moved = fixture.root / "original";
  const auto& member = stage.object->manifest().paths.front();
  fs::rename(fixture.volume, moved);
  fs::create_directory(fixture.volume);
  fs::rename(moved / member.filename(), member);
  REQUIRE_THROWS(stage.outer.publish(true));
  REQUIRE_FALSE(fs::exists(fixture.output));
}

TEST_CASE("Direct copy keeps interrupted intent in its original directory",
          "[dma_format][dma_fault]") {
  CopyFixture fixture;
  const auto displaced = fixture.root / "displaced";
  const auto sentinel = fixture.output / "mine";
  REQUIRE_THROWS(fixture.publish({}, {.copied = [&](auto done, auto) {
                                   if (done)
                                     return;
                                   fs::rename(fixture.output, displaced);
                                   fs::create_directory(fixture.output);
                                   std::ofstream(sentinel) << "foreign";
                                 }}));
  REQUIRE(fs::is_regular_file(sentinel));
  CHECK(mmltk::testsupport::read_text_file(sentinel) == "foreign");
  CHECK(std::ranges::distance(fs::directory_iterator(fixture.output)) == 1);
  const auto retained = inspect_tensor_generations(displaced);
  REQUIRE(retained.size() == 1);
  REQUIRE(retained.front().state == GenerationState::Pending);
  REQUIRE(retained.front().path.filename().native().starts_with(".tensor-pending-"));
  REQUIRE(fs::is_empty(fixture.volume));
}

TEST_CASE("An exchanged outer tree survives interruption before optional archival", dma_tags) {
  CopyFixture fixture;
  const auto legacy = GENERATE(false, true);
  if (legacy) {
    fs::create_directory(fixture.output);
    fs::copy_file(fixture.source, fixture.train);
  } else
    (void)fixture.publish();
  StagedCopy stage(fixture);
  stage.outer.seal(stage.object, stage.product.coordinator);
  REQUIRE(common::io::commit_staged_path_atomically(stage.outer.path(), fixture.output, true));
  const auto reports = inspect_published_generation(fixture.output);
  REQUIRE(std::ranges::count(reports, GenerationState::Previous, &GenerationInspection::state) ==
          1);
  REQUIRE(pending_tensor_generations(fixture.output).empty());
}

TEST_CASE("Direct and whole-tree recovery follows only exchanged predecessors", dma_tags) {
  CopyFixture fixture;
  const auto legacy = GENERATE(false, true);
  std::vector<fs::path> predecessors;
  const auto remember = [&] {
    predecessors.push_back(tensor::Object::open(fixture.train)->manifest().paths.front());
  };
  std::optional<CompiledDataset> held;
  if (!legacy) {
    (void)fixture.publish();
    remember();
    held.emplace(CompiledDataset::open(fixture.train));
    (void)fixture.publish();
    remember();
  }
  // Interrupt after immutable member and final coordinator creation, before
  // exchange. A later retry can have the same generation and different UUIDs.
  REQUIRE(denied_publication(fixture, SYS_renameat2, EIO).contains(std::strerror(EIO)));
  const auto interrupted = inspect_tensor_generations(fixture.output);
  const auto failed =
      std::ranges::find(interrupted, GenerationState::Pending, &GenerationInspection::state);
  REQUIRE(failed != interrupted.end());
  REQUIRE(failed->members.size() == 1);
  const auto abandoned = failed->members.front();
  REQUIRE(fs::is_regular_file(abandoned));
  if (legacy) {
    if (fs::is_symlink(fixture.train))
      fs::remove(fixture.train);
    fs::copy_file(fixture.source, fixture.train);
  } else {
    for (unsigned i = 0; i < 2; ++i) {
      (void)fixture.publish();
      remember();
    }
  }
  {
    StagedCopy stage(fixture);
    stage.outer.seal(stage.object, stage.product.coordinator);
    (void)stage.outer.publish(true);
  }
  for (unsigned i = 0; i < 2; ++i) {
    remember();
    (void)fixture.publish();
  }
  const auto live = tensor::Object::open(fixture.train);
  const auto token = tensor::uuid_text(live->manifest().members.front().shard);
  const auto archive = fixture.output / (".tensor-previous-" + token);
  const auto proof = fixture.output / (".tensor-transition-" + token);
  bool damaged = false;
  SECTION("archived coordinator") {
  }
  SECTION("two predecessor names are ambiguous even with equal bytes") {
    fs::copy_file(archive, fixture.output / (".tensor-final-" + token));
    damaged = true;
  }
  SECTION("interruption before direct archival") {
    fs::rename(archive, fixture.output / (".tensor-final-" + token));
  }
  SECTION("symlink does not stand in for a direct proof") {
    const auto saved = fixture.root / "old-proof";
    fs::rename(proof, saved);
    fs::create_symlink(saved, proof);
    damaged = true;
  }
  SECTION("substituted proof cannot confer prior publication") {
    const auto copy = fixture.root / "proof-copy";
    fs::copy_file(proof, copy);
    fs::rename(copy, proof);
    damaged = true;
  }
  const auto reports = inspect_tensor_generations(fixture.output);
  const auto count = [&](GenerationState state) {
    return std::ranges::count(reports, state, &GenerationInspection::state);
  };
  REQUIRE(count(GenerationState::Published) == 1);
  const auto state_of = [&](const fs::path& member) {
    const auto item = std::ranges::find_if(reports, [&](const auto& report) {
      return report.members.size() == 1 && report.members.front() == member;
    });
    REQUIRE(item != reports.end());
    return item->state;
  };
  CHECK(state_of(live->manifest().paths.front()) == GenerationState::Published);
  CHECK(state_of(abandoned) == GenerationState::Pending);
  CHECK(fs::is_regular_file(abandoned));
  if (damaged) {
    CHECK(count(GenerationState::Damaged) > 0);
    CHECK(count(GenerationState::Previous) == 0);
  } else {
    CHECK(count(GenerationState::Damaged) == 0);
    CHECK(count(GenerationState::Pending) == 1);
    CHECK(count(GenerationState::Previous) ==
          static_cast<std::ptrdiff_t>(predecessors.size() + legacy));
    for (const auto& member : predecessors)
      CHECK(state_of(member) == GenerationState::Previous);
  }
  if (held)
    compare(CompiledDataset::open(fixture.source), *held);
}

TEST_CASE("Unexchanged outer roots retain inner attempts without proving a publication", dma_tags) {
  CopyFixture fixture;
  (void)fixture.publish();
  const auto live = tensor::Object::open(fixture.train);
  fs::path staged;
  {
    StagedCopy stage(fixture);
    staged = stage.object->manifest().paths.front();
    std::atomic<bool> stop{};
    REQUIRE_THROWS(
        migrate_compiled_dataset(stage.inputs, stage.outer.path(), fixture.layout,
                                 common::concurrency::CancellationObservation::Atomic(stop),
                                 {.copied = [&](auto done, auto) { stop = done == 1; }}));
    stage.outer.seal(stage.object, stage.product.coordinator);
    REQUIRE_THROWS(
        stage.outer.publish(true, common::concurrency::CancellationObservation::Atomic(stop)));
  }
  const auto reports = inspect_published_generation(fixture.output);
  REQUIRE(std::ranges::count(reports, GenerationState::Previous, &GenerationInspection::state) ==
          0);
  REQUIRE(std::ranges::count(reports, GenerationState::Pending, &GenerationInspection::state) == 2);
  REQUIRE(std::ranges::any_of(reports, [&](const auto& report) {
    return report.state == GenerationState::Pending && report.members.size() == 1 &&
           report.members.front() == staged;
  }));
  REQUIRE(fs::is_regular_file(staged));
  live->require_unchanged();
}

TEST_CASE("Recovery distinguishes stable raw endpoints by immutable attempt", dma_tags) {
  CopyFixture fixture;
  (void)fixture.publish();
  auto prior = tensor::Object::open(fixture.train)->manifest();
  prior.control.backend = CompileBackend::RawRegion;
  prior.paths.front() = "/dev/mmltk-nvme-conditional";
  auto pending = prior;
  REQUIRE(prior.same_attempt(pending));
  SECTION("generation") {
    ++pending.control.generation;
  }
  SECTION("extent") {
    pending.members.front().base += 4096;
  }
  SECTION("member") {
    pending.members.front().shard[0] ^= 1;
  }
  SECTION("object") {
    pending.control.object[0] ^= 1;
  }
  REQUIRE_FALSE(prior.same_attempt(pending));
}

TEST_CASE("Migration validates the complete footprint and input before replacing a publication",
          dma_tags) {
  CopyFixture fixture;
  const auto first = fixture.publish();
  const auto coordinator = fixture.output / tensor::coordinator_name;
  const auto digest = common::io::sha256_file(coordinator);
  SECTION("capacity includes metadata and padding") {
    fixture.layout.byte_budget = first.bytes - 1;
    REQUIRE_THROWS(fixture.publish());
    REQUIRE(pending_tensor_generations(fixture.output).empty());
  }
  SECTION("another publisher owns the same final name") {
    detail::PublicationLock held(fixture.output);
    REQUIRE_THROWS(fixture.publish());
  }
  SECTION("independent recovery reports a torn intent without replacing the live generation") {
    std::ofstream(fixture.output / ".tensor-pending-torn") << "partial";
    const auto reports = inspect_tensor_generations(fixture.output);
    REQUIRE(std::ranges::count(reports, GenerationState::Published, &GenerationInspection::state) ==
            1);
    REQUIRE(std::ranges::count(reports, GenerationState::Damaged, &GenerationInspection::state) ==
            1);
  }
  SECTION("duplicate split alias") {
    const std::array inputs{CompiledSplitSource{"train", fixture.source},
                            CompiledSplitSource{"test", fixture.source}};
    REQUIRE_THROWS(migrate_compiled_dataset(inputs, fixture.output, fixture.layout));
  }
  SECTION("truncated after admission") {
    REQUIRE_THROWS(fixture.publish({}, {.copied = [&](auto done, auto) {
                                     if (!done)
                                       fs::resize_file(fixture.source, 0);
                                   }}));
    CHECK(pending_tensor_generations(fixture.output).size() == 1);
  }
  SECTION("same-size source substitute after admission") {
    const auto other = fixture.root / "replacement";
    fs::copy_file(fixture.source, other);
    REQUIRE_THROWS(fixture.publish({}, {.copied = [&](auto done, auto) {
                                     if (!done)
                                       fs::rename(other, fixture.source);
                                   }}));
    CHECK(pending_tensor_generations(fixture.output).size() == 1);
  }
  SECTION("cancellation during either physical pass") {
    const bool copying = GENERATE(false, true);
    std::atomic<bool> stop{};
    MigrationProgress observer;
    (copying ? observer.copied : observer.verified) = [&](auto done, auto) {
      if (done == 1)
        stop = true;
    };
    REQUIRE_THROWS(
        fixture.publish(common::concurrency::CancellationObservation::Atomic(stop), observer));
    CHECK(stop.load());
    CHECK(pending_tensor_generations(fixture.output).size() == 1);
  }
  SECTION("short extent") {
    fs::resize_file(fixture.source, fs::file_size(fixture.source) - 1);
    REQUIRE_THROWS(fixture.publish());
  }
  SECTION("nonfinite source pixel") {
    const auto position = CompiledDataset::open(fixture.source).pixel_offset(0);
    auto stream = std::fstream(fixture.source, std::ios::in | std::ios::out | std::ios::binary);
    const auto invalid = std::numeric_limits<float>::infinity();
    stream.seekp(position).write(reinterpret_cast<const char*>(&invalid), sizeof(invalid));
    stream.close();
    REQUIRE(stream.good());
    REQUIRE_THROWS(fixture.publish());
  }
  SECTION("storage error during copy") {
    const auto failure = denied_publication(fixture, SYS_fallocate, ENOSPC);
    REQUIRE(failure.contains(std::strerror(ENOSPC)));
    REQUIRE(pending_tensor_generations(fixture.output).size() == 1);
  }
  REQUIRE(common::io::sha256_file(coordinator) == digest);
  REQUIRE(tensor::Object::open(fixture.train)->manifest().control.generation == first.generation);
}

TEST_CASE("Direct publication refuses hidden legacy siblings and overlapping roles", dma_tags) {
  CopyFixture fixture;
  fs::create_directory(fixture.output);
  const auto sibling = fixture.output / "val.bin";
  SECTION("regular legacy sibling") {
    fs::copy_file(fixture.source, sibling);
  }
  SECTION("redirected split") {
    fs::create_symlink("../dataset.mmltk", sibling);
  }
  SECTION("an equivalent path is not the exact local coordinator name") {
    fs::create_symlink("./dataset.mmltk", sibling);
  }
  REQUIRE_THROWS(fixture.publish());
  CHECK(fs::exists(fs::symlink_status(sibling)));
  CHECK_FALSE(fs::exists(fixture.output / tensor::coordinator_name));
  REQUIRE(fs::is_empty(fixture.volume));
  REQUIRE_THROWS(detail::protect_compilation_paths(fixture.source, fixture.source.parent_path()));
  REQUIRE_THROWS(detail::protect_compilation_paths(fixture.output, fixture.output / "nested"));
}

TEST_CASE("Coordinator and every named member have immutable independent identities", dma_tags) {
  CopyFixture fixture;
  fixture.publish();
  const auto object = tensor::Object::open(fixture.train);
  const auto path = object->manifest().paths.front();
  const auto other = fixture.volume / "other";
  SECTION("hardlink") {
    fs::create_hard_link(path, other);
  }
  SECTION("short tail") {
    fs::permissions(path, fs::perms::owner_write, fs::perm_options::add);
    fs::resize_file(path, fs::file_size(path) - 1);
  }
  SECTION("replacement with identical bytes") {
    fs::rename(path, other);
    fs::copy_file(other, path);
  }
  SECTION("missing shard") {
    fs::rename(path, other);
  }
  SECTION("substituted coordinator") {
    const auto file = fixture.output / tensor::coordinator_name;
    fs::permissions(file, fs::perms::owner_write, fs::perm_options::add);
    std::fstream(file, std::ios::in | std::ios::out | std::ios::binary)
        .seekp(24)
        .put('x')
        .put('y')
        .put('z');
  }
  REQUIRE_THROWS(object->require_unchanged());
  REQUIRE_THROWS(tensor::Object::open(fixture.train));
}
}  // namespace
}  // namespace mmltk::backend::data

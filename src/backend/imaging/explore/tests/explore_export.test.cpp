#include "backend/imaging/explore/compiled_explore_export.h"
#include "explore_dataset_fixture.h"
#include "backend/data/compiled/compiled_dataset.h"
#include "backend/data/compiled/compiled_migration.h"
#include <array>
#include <cstdlib>
#include <string>
#include <string_view>
#include "backend/data/compiler/dataset_compiler.h"
#include "test_support/filesystem_test_utils.hpp"
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <fstream>
#include <nlohmann/json.hpp>

namespace mmltk::backend::imaging::explore {
namespace {
namespace fs = std::filesystem;
using nlohmann::json;

struct ExportFixture final {
  testsupport::ScopedTempDir temp{"explore-export"};
  fs::path path =
      testsupport::compile_explore_fixture(temp.path(), "source", 3,
                                           {.source_width = 8,
                                            .source_height = 4,
                                            .compiled_width = 16,
                                            .compiled_height = 16,
                                            .resize_mode = resample::ImageResizeMode::Letterbox},
                                           {.export_objects = true}, true);
  CompiledExploreSelection selection{
    std::make_shared<data::CompiledDataset>(data::CompiledDataset::open(path)),
    std::make_shared<const std::vector<std::uint32_t>>(
        std::initializer_list<std::uint32_t>{2, 0, 1})};
  ExploreExportOptions options{{false, true, true}, true, false, false};
};

void check_clean_exports(ExportFixture& fixture, const data::CompiledDataset& reference) {
  for (unsigned flags = 1; flags < 8; ++flags) {
    CAPTURE(flags);
    const bool masks = (flags & 2) != 0, joints = (flags & 4) != 0;
    const bool conjunction = masks && joints;
    const auto destination = fixture.temp / std::to_string(flags) / "dataset";
    auto options = fixture.options;
    options.boxes = (flags & 1) != 0;
    options.masks = masks;
    options.skeletons = joints;
    ExploreExportProgress counts;
    REQUIRE(export_compiled_selection(fixture.selection, options, "val", destination, {},
                                      [&](auto progress) { counts = progress; }));
    REQUIRE(counts.processed == 3);
    REQUIRE(counts.written == (conjunction ? 1 : 2));
    const auto manifest = json::parse(std::ifstream(destination / "export.json"));
    CHECK(manifest.at("source_path") == fixture.path.string());
    REQUIRE(manifest.at("images").size() == counts.written);
    CHECK(manifest.at("images")[0].at("compiled_index") == (conjunction ? 0 : 2));
    CHECK(manifest.at("class_mapping")[0].at("compiled_class") == 1);
    const auto metadata = json::parse(std::ifstream(destination / "categories.json"));
    CHECK(metadata.at("splits").at("val").at("total") == counts.written);
    const auto& categories = metadata.at("classes");
    REQUIRE(categories.size() == 2);
    CHECK(categories[0].at("id") == 0);
    CHECK(categories[0].at("name") == "pose");
    CHECK(categories[0].contains("keypoints") == joints);
    data::CompilerConfig config;
    config.source_dir = destination.string();
    config.output_dir = (destination.parent_path() / "compiled").string();
    config.split = "val";
    config.target_width = config.target_height = 16;
    config.num_workers = 1;
    const auto plan = data::DatasetCompiler::prepare(config, {config.split});
    data::DatasetCompiler::compile(plan, 0U);
    const auto restored = data::CompiledDataset::open(fs::path(config.output_dir) / "val.bin");
    REQUIRE(restored.eligible_count() == counts.written);
    const auto& pose = restored.class_catalog()->keypoints(0);
    if (joints)
      CHECK(pose == fixture.selection.dataset->class_catalog()->keypoints(1));
    else
      CHECK(pose.names.empty());
    for (std::uint32_t i = 0; i < counts.written; ++i) {
      const auto slot = manifest.at("images")[i].at("compiled_index").get<unsigned>();
      const auto* clean = reference.image_pixels(slot);
      CHECK(std::equal(clean, clean + 16 * 16 * 3, restored.image_pixels(i)));
      const auto original = fixture.selection.dataset->annotations(slot);
      const auto actual = restored.annotations(i);
      const auto& before_image = fixture.selection.dataset->image_entry(slot);
      CHECK(restored.image_entry(i).has_source_image_id == before_image.has_source_image_id);
      CHECK(restored.image_entry(i).source_image_id == before_image.source_image_id);
      const auto& origins = manifest.at("images")[i].at("objects");
      REQUIRE(actual.labels.size() == origins.size());
      const auto expected = joints ? 1U : (masks && slot == 2 ? 1U : 2U);
      REQUIRE(actual.labels.size() == expected);
      for (std::size_t j = 0; j < origins.size(); ++j) {
        const auto from = origins[j].at("compiled_object").get<unsigned>();
        const auto& a = original.labels[from];
        const auto& b = actual.labels[j];
        CHECK(origins[j].at("source_ordinal") == +a.source_ordinal);
        CHECK(b.class_id + 1 == a.class_id);
        CHECK(b.bbox_x1 == a.bbox_x1);
        CHECK(b.bbox_x2 == a.bbox_x2);
        CHECK(b.bbox_y1 == a.bbox_y1);
        CHECK(b.bbox_y2 == a.bbox_y2);
        CHECK(b.original_area == 4.0 * a.original_area);
        CHECK(b.is_crowd() == a.is_crowd());
        CHECK(b.raw_ignore() == a.raw_ignore());
        CHECK(b.has_annotation_id() == a.has_annotation_id());
        CHECK(b.annotation_id == a.annotation_id);
        CHECK(b.source_category_id == a.source_category_id);
        CHECK(b.has_mask() == masks);
        if (masks) {
          const auto before = original.instance_rle(a), after = actual.instance_rle(b);
          REQUIRE(after.size() == before.size());
          for (std::size_t k = 0; k < after.size(); ++k) {
            CHECK(after[k].start == before[k].start);
            CHECK(after[k].length == before[k].length);
          }
        }
        const auto points = actual.instance_joints(j);
        if (joints) {
          const auto before = original.instance_joints(from);
          REQUIRE(points.size() == before.size());
          for (std::size_t k = 0; k < points.size(); ++k) {
            CHECK(points[k].x == before[k].x);
            CHECK(points[k].y == before[k].y);
            CHECK(points[k].visibility == before[k].visibility);
          }
        } else
          CHECK(points.empty());
      }
    }
  }
}

void check_tensor_exports(data::CompileBackend backend, std::string target = {}) {
  ExportFixture fixture;
  const auto reference = fixture.selection.dataset;
  const auto root = fixture.temp / "dataset";
  if (target.empty()) {
    const auto volume = fixture.temp / "objects";
    REQUIRE(fs::create_directory(volume));
    target = volume.string();
  }
  const std::array sources{data::CompiledSplitSource{"val", fixture.path}};
  const auto publication = data::migrate_compiled_dataset(sources, root,
                                                          {.format = data::CompileFormat::Tensor13,
                                                           .backend = backend,
                                                           .shards = 1,
                                                           .destinations = {target}});
  REQUIRE(publication.images == 3);
  fixture.path = root / "val.bin";
  fixture.selection.dataset =
      std::make_shared<data::CompiledDataset>(data::CompiledDataset::open(fixture.path));
  CHECK(fixture.selection.dataset->raw() == (backend == data::CompileBackend::RawRegion));
  check_clean_exports(fixture, *reference);
}
}  // namespace

TEST_CASE(
    "Explore export selections round trip clean images, dense classes, geometry and annotation "
    "meaning",
    "[explore][dataset_export]") {
  ExportFixture fixture;
  fs::remove(fixture.path);  // An export owns the admitted generation even if replaced on disk.
  check_clean_exports(fixture, *fixture.selection.dataset);
}

TEST_CASE("Explore file-backed tensor exports reproduce clean logical rows",
          "[explore][dataset_export]") {
  check_tensor_exports(data::CompileBackend::File);
}

TEST_CASE("Explore enrolled raw tensor exports reproduce clean logical rows",
          "[explore][dataset_export][dma_raw]") {
  const auto* admitted = std::getenv("MMLTK_DMA_RAW_TARGETS");
  if (!admitted || !*admitted)
    SKIP("raw export remains unverified without an explicitly admitted dedicated partition");
  const auto target = std::string_view(admitted).substr(0, std::string_view(admitted).find(':'));
  REQUIRE_FALSE(target.empty());
  check_tensor_exports(data::CompileBackend::RawRegion, std::string(target));
}

TEST_CASE(
    "Explore export publishes only complete nonempty selections and preserves occupied "
    "destinations",
    "[explore][dataset_export]") {
  ExportFixture fixture;
  auto destination = fixture.temp / "dataset";
  auto& options = fixture.options;
  SECTION("no selected type") {
    options.boxes = false;
    CHECK_THROWS_AS(export_compiled_selection(fixture.selection, options, "test", destination, {}),
                    std::invalid_argument);
  }
  SECTION("no selected class") {
    options.visible_classes.assign(3, false);
    CHECK_THROWS_AS(export_compiled_selection(fixture.selection, options, "test", destination, {}),
                    std::invalid_argument);
  }
  SECTION("no qualifying object") {
    options.visible_classes = {true, false, false};
    options.skeletons = true;
    CHECK_FALSE(export_compiled_selection(fixture.selection, options, "test", destination, {}));
  }
  SECTION("cancel after writing a pair") {
    std::stop_source cancel;
    CHECK_FALSE(export_compiled_selection(fixture.selection, options, "test", destination,
                                          cancel.get_token(), [&](auto value) {
                                            if (value.written)
                                              cancel.request_stop();
                                          }));
  }
  SECTION("cancel immediately before publication") {
    CHECK_FALSE(export_compiled_selection(fixture.selection, options, "test", destination, {}, {},
                                          [] { return false; }));
  }
  SECTION("existing file wins publication race") {
    CHECK_THROWS(export_compiled_selection(fixture.selection, options, "test", destination, {},
                                           [&](auto progress) {
                                             if (progress.processed == 1)
                                               std::ofstream(destination) << "incumbent";
                                           }));
    std::ifstream input(destination);
    std::string text;
    input >> text;
    CHECK(text == "incumbent");
    return;
  }
  CHECK_FALSE(fs::exists(destination));
}

TEST_CASE("Explore export reuses parallel lanes while preserving dense selected order",
          "[explore][dataset_export]") {
  testsupport::ScopedTempDir root{"parallel-dataset-export"};
  const auto path = testsupport::compile_explore_fixture(
      root.path(), "source", 24,
      {.source_width = 8, .source_height = 8, .compiled_width = 16, .compiled_height = 16},
      {.objects = 1}, true);
  auto source = std::make_shared<data::CompiledDataset>(data::CompiledDataset::open(path));
  auto order = std::make_shared<std::vector<std::uint32_t>>();
  for (std::uint32_t index = 24; index != 0; --index)
    order->push_back(index - 1);
  for (const std::size_t workers : {1U, 2U, 4U}) {
    const auto output = root / std::to_string(workers);
    ExploreExportProgress last;
    const bool published = export_compiled_selection(
        {source, order},
        {std::vector<bool>(source->class_names().size(), true), true, false, false}, "train",
        output, {},
        [&](auto progress) {
          CHECK(progress.processed == last.processed + 1U);
          CHECK(progress.written >= last.written);
          last = progress;
        },
        {}, nullptr, workers);
    REQUIRE(published);
    CHECK(last.processed == 24);
    CHECK(last.written == 14);
    const auto images = json::parse(std::ifstream(output / "export.json")).at("images");
    REQUIRE(images.size() == 14);
    for (std::uint32_t index = 0; index < 14; ++index) {
      CHECK(images[index].at("compiled_index") == 23 - index);
      CHECK(images[index].at("exported_index") == index + 1);
    }
  }
  const auto failed = root / "failed";
  CHECK_THROWS(export_compiled_selection(
      {source, order}, {std::vector<bool>(source->class_names().size(), true), true, false, false},
      "train", failed, {},
      [&](auto progress) {
        if (progress.processed != 1)
          return;
        // With two lanes, the third write has not been admitted at this callback.
        for (const auto& entry : fs::directory_iterator(root.path()))
          if (entry.path().filename().string().starts_with(".failed.tmp."))
            fs::create_directory(entry.path() / "train/000003.png");
      },
      {}, nullptr, 2));
  CHECK_FALSE(fs::exists(failed));
  for (const auto& entry : fs::directory_iterator(root.path()))
    CHECK_FALSE(entry.path().filename().string().starts_with(".failed.tmp."));
}
}  // namespace mmltk::backend::imaging::explore

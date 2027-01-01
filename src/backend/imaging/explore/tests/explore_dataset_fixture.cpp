#include "explore_dataset_fixture.h"
#include <cstdint>
#include <fstream>
#include <stdexcept>
#include <iomanip>
#include <sstream>
#include <limits>
#include <vector>
#include "backend/data/compiled/compiled_format.h"
#include "backend/data/compiler/dataset_compiler.h"
#include "backend/data/tests/test_fixture.h"
#include "backend/models/rfdetr/augmentation/tests/copy_paste_fixture.h"

namespace mmltk::testsupport {
std::filesystem::path compile_explore_fixture(const std::filesystem::path& temporary_root,
                                              const std::string_view fixture_name,
                                              const int num_images,
                                              const ExploreFixtureDimensions dimensions,
                                              const ExploreFixtureAnnotations annotations,
                                              const bool pixel_evidence) {
  const backend::data::testsupport::FixtureSpec fixture{
    .root_dir = (temporary_root / fixture_name).string(),
    .split = "train",
    .width = dimensions.source_width,
    .height = dimensions.source_height,
    .num_images = num_images,
    .pixel_evidence = pixel_evidence,
  };
  backend::data::testsupport::create_synthetic_dataset(fixture);
  if (annotations.objects != 0U) {
    if (dimensions.source_width <= 0 || dimensions.source_height <= 0)
      throw std::invalid_argument("Explore fixture masks require a positive image extent");
    const auto height = static_cast<std::size_t>(dimensions.source_height);
    const auto columns =
        annotations.runs_per_object / height + (annotations.runs_per_object % height != 0U);
    if (columns > 1U && columns > static_cast<std::size_t>(dimensions.source_width) / 2U)
      throw std::invalid_argument("Explore fixture mask runs exceed separated pixel capacity");
    for (int image = 11; image <= num_images; ++image) {
      std::ostringstream filename;
      filename << std::setfill('0') << std::setw(6) << image << ".jsonl";
      std::ofstream output{std::filesystem::path{backend::data::testsupport::dataset_dir(fixture)} /
                               fixture.split / filename.str(),
                           std::ios::trunc};
      for (std::size_t object = 0U; object < annotations.objects; ++object) {
        output << "{\"iscrowd\":"
               << ((annotations.crowd_only || (annotations.mixed_crowd && object % 2U == 0U))
                       ? "true"
                       : "false")
               << ",\"class\":\"person\"";
        if (!annotations.derive_boxes_from_masks)
          output << ",\"bbox_xyxy\":[0,0," << dimensions.source_width << ','
                 << dimensions.source_height << ']';
        output << ",\"mask_rle_encoding\":\"row_major_start_length\",\"mask_rle\":\"";
        for (std::size_t run = 0U; run < annotations.runs_per_object; ++run) {
          if (run != 0U)
            output << ' ';
          output << run / columns * static_cast<std::size_t>(dimensions.source_width) +
                        (run % columns) * 2U
                 << ":1";
        }
        output << "\",\"image_size_wh\":[" << dimensions.source_width << ','
               << dimensions.source_height << "]}\n";
      }
      if (!output)
        throw std::runtime_error("Explore dense annotation fixture write failed");
    }
  }
  if (annotations.ring_and_dots) {
    if (num_images != 2 || dimensions.source_width != 8 || dimensions.source_height != 8)
      throw std::invalid_argument("ring fixture requires two 8 by 8 images");
    namespace fixture_support = backend::models::rfdetr::test_support;
    for (int image = 1; image <= 2; ++image) {
      const auto name = image == 1 ? "000001.jsonl" : "000002.jsonl";
      std::ofstream output{std::filesystem::path{backend::data::testsupport::dataset_dir(fixture)} /
                           fixture.split / name};
      const auto write = [&](std::span<const backend::data::RLEPair> runs,
                             std::string_view category) {
        output << "{\"class\":\"" << category << "\","
               << "\"mask_rle_encoding\":\"row_major_start_length\",\"mask_rle\":\"";
        for (std::size_t i = 0; i < runs.size(); ++i) {
          if (i != 0)
            output << ' ';
          output << runs[i].start << ':' << runs[i].length;
        }
        output << "\",\"image_size_wh\":[8,8]}\n";
      };
      if (image == 1)
        for (const auto& run : fixture_support::dot_runs)
          write(std::span{&run, 1U}, "anchor_dot");
      else
        write(fixture_support::ring_runs, "ret");
      if (!output)
        throw std::runtime_error("Explore ring fixture write failed");
    }
  }
  if (annotations.export_objects) {
    if (num_images != 3)
      throw std::invalid_argument("Explore export fixture requires three images");
    const auto root = std::filesystem::path{backend::data::testsupport::dataset_dir(fixture)};
    std::ofstream(root / "categories.json")
        << R"({"classes":[{"id":0,"name":"hidden"},{"id":1,"name":"pose","keypoints":["left","right"],"skeleton":[[0,1]],"horizontal_flip":[1,0],"oks_sigmas":[0.1,0.2]},{"id":2,"name":"plain"}]})";
    const auto dir = root / fixture.split;
    std::ofstream(dir / "000001.jsonl")
        << R"({"class":"hidden","bbox_xyxy":[0,0,1,1]})" << '\n'
        << R"({"class":"pose","bbox_xyxy":[0.25,-0.5,4.75,3],"mask_rle_encoding":"row_major_start_length","mask_rle":"","keypoints":[0,0,0,0,0,0],"area":3.5,"iscrowd":true,"ignore":true,"id":0,"image_id":42,"category_id":91})"
        << '\n'
        << R"({"class":"plain","bbox_xyxy":[2,1,6,3],"mask_rle_encoding":"row_major_start_length","mask_rle":"1:1"})"
        << '\n';
    std::ofstream(dir / "000002.jsonl") << R"({"class":"hidden","bbox_xyxy":[0,0,1,1]})" << '\n';
    std::ofstream(dir / "000003.jsonl")
        << R"({"class":"pose","bbox_xyxy":[0.25,0,4.75,3],"keypoints":[1,2,1,3,1,2]})" << '\n'
        << R"({"class":"plain","bbox_xyxy":[2,1,6,3],"mask_rle_encoding":"row_major_start_length","mask_rle":"1:1"})"
        << '\n';
  }
  if (annotations.independent_masks) {
    if (dimensions.source_width != 8 || dimensions.source_height != 4)
      throw std::invalid_argument("independent mask fixture requires 8 by 4 images");
    std::ofstream output{std::filesystem::path{backend::data::testsupport::dataset_dir(fixture)} /
                         fixture.split / "000001.jsonl"};
    for (unsigned object = 0; object < 3; ++object) {
      output << R"({"class":"person","bbox_xyxy":[4.25,1.25,7.75,3.75],"image_size_wh":[8,4])";
      if (object != 2)
        output << R"(,"mask_rle_encoding":"row_major_start_length","mask_rle":")"
               << (object == 0 ? "0:1" : "") << '"';
      output << "}\n";
    }
    if (!output)
      throw std::runtime_error("Explore independent mask fixture write failed");
  }
  mmltk::backend::data::CompilerConfig config;
  config.source_dir = backend::data::testsupport::dataset_dir(fixture);
  config.output_dir = backend::data::testsupport::compiled_dir(fixture);
  config.split = fixture.split;
  config.resize_mode = dimensions.resize_mode;
  config.target_width = dimensions.compiled_width;
  config.target_height = dimensions.compiled_height;
  config.num_workers = 1U;
  // Explore accepts the full persisted format, including files produced with
  // a larger compiler budget than the current default.
  const mmltk::backend::data::DatasetCompilePlan plan =
      mmltk::backend::data::DatasetCompiler::prepare(config, {config.split});
  mmltk::backend::data::DatasetCompiler::compile(plan, 0U);
  return backend::data::testsupport::compiled_bin_path(fixture);
}

std::filesystem::path compile_explore_sparse_fixture(const std::filesystem::path& temporary_root,
                                                     const std::uint32_t slot_count,
                                                     const ExploreFixtureDimensions dimensions) {
  if (slot_count < 66U || slot_count > static_cast<std::uint32_t>(std::numeric_limits<int>::max()))
    throw std::invalid_argument("Explore sparse fixture requires at least 66 physical slots");
  const auto path = compile_explore_fixture(temporary_root, "sparse-fixture",
                                            static_cast<int>(slot_count), dimensions, {}, true);
  std::fstream file{path, std::ios::binary | std::ios::in | std::ios::out};
  backend::data::FileHeader header{};
  file.read(reinterpret_cast<char*>(&header), sizeof(header));
  if (!file || header.num_slots != slot_count)
    throw std::runtime_error("Explore sparse fixture has an unexpected physical extent");
  std::vector<backend::data::ImageEntry> entries(slot_count);
  file.seekg(static_cast<std::streamoff>(header.index_offset));
  file.read(reinterpret_cast<char*>(entries.data()),
            static_cast<std::streamsize>(entries.size() * sizeof(entries.front())));
  if (!file || entries[0].num_instances != 0U || entries[65].num_instances == 0U)
    throw std::runtime_error("Explore sparse fixture requires background and annotated endpoints");
  for (std::uint32_t slot = 0U; slot != slot_count; ++slot)
    if (slot != 0U && slot != 65U)
      entries[slot] = {};
  header.num_images = 2U;
  // CLEANUP-IGNORE: These fixtures rewrite the common file header before different index/label mutations; failure policy and persisted edits remain local.
  file.seekp(0);
  file.write(reinterpret_cast<const char*>(&header), sizeof(header));
  file.seekp(static_cast<std::streamoff>(header.index_offset));
  file.write(reinterpret_cast<const char*>(entries.data()),
             static_cast<std::streamsize>(entries.size() * sizeof(entries.front())));
  if (!file)
    throw std::runtime_error("Explore sparse fixture metadata write failed");
  return path;
}

std::filesystem::path corrupt_explore_label_index(const std::filesystem::path& source,
                                                  const std::filesystem::path& destination) {
  if (!std::filesystem::copy_file(source, destination,
                                  std::filesystem::copy_options::overwrite_existing))
    throw std::runtime_error("failed to copy Explore corruption fixture");
  std::fstream file{destination, std::ios::binary | std::ios::in | std::ios::out};
  if (!file)
    throw std::runtime_error("failed to open Explore corruption fixture");
  mmltk::backend::data::FileHeader header{};
  file.read(reinterpret_cast<char*>(&header), sizeof(header));
  mmltk::backend::data::ImageEntry entry{};
  file.seekg(static_cast<std::streamoff>(header.index_offset));
  file.read(reinterpret_cast<char*>(&entry), sizeof(entry));
  entry.label_bytes = header.max_label_bytes + 1U;
  file.seekp(static_cast<std::streamoff>(header.index_offset));
  file.write(reinterpret_cast<const char*>(&entry), sizeof(entry));
  if (!file)
    throw std::runtime_error("failed to mutate Explore corruption fixture");
  return destination;
}
}  // namespace mmltk::testsupport

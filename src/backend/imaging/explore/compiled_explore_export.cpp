#include "compiled_explore_export.h"
#include "src/backend/data/compiled/compiled_dataset.h"
#include "src/backend/data/compiler/directory_assets.h"
#include "src/backend/imaging/mask_rle_text.h"
#include "src/backend/imaging/raster/checked_png.h"
#include "src/common/io/json_file.h"
#include "src/common/io/path_publication.h"
#include "src/common/io/staging_directory.h"
#include "src/common/concurrency/worker_pool.h"
#include "src/common/system/cpu_affinity.h"
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <fstream>
#include <limits>
#include <mutex>
#include <optional>
#include <semaphore>
#include <stdexcept>
#include <string>
#include <utility>
namespace mmltk::backend::imaging::explore {
namespace {
using nlohmann::json;
namespace io = mmltk::common::io;
using data::CompiledDataset;
std::ofstream open_output(const std::filesystem::path& path) {
 std::ofstream stream;
 stream.exceptions(std::ios::badbit | std::ios::failbit);
 stream.open(path);
 return stream;
}
json directory_class(const CompiledDataset& source, std::size_t index, std::size_t id, bool skeletons) {
 json category{{"id", id}, {"name", source.class_names()[index]}};
 const auto& schema = source.class_catalog()->keypoints(index);
 if (skeletons && !schema.names.empty()) {
  category["keypoints"] = schema.names;
  category["horizontal_flip"] = schema.horizontal_flip;
  category["oks_sigmas"] = schema.oks_sigmas;
  auto& edges = category["skeleton"] = json::array();
  for (auto edge : schema.skeleton) edges.push_back({edge.first, edge.second});
 }
 return category;
}
void write_clean_image(const CompiledDataset& source, std::uint32_t slot, std::vector<std::uint8_t>& rgb, const std::filesystem::path& path) {
 const auto width = source.header().image_width, height = source.header().image_height;
 raster::validate_png_extent(width, height, 3, 0, path.c_str());
 const auto plane = static_cast<std::size_t>(width) * height;
 const float* pixels = source.image_pixels(slot);
 rgb.resize(plane * 3);
 for (std::size_t i = 0; i < plane; ++i) {
  for (std::size_t channel = 0; channel < 3; ++channel) {
   const auto unit = std::clamp(pixels[channel * plane + i], 0.0F, 1.0F);
   rgb[3 * i + channel] = static_cast<std::uint8_t>(unit * 255.0F + 0.5F);
  }
 }
 raster::write_png_file(path.c_str(), static_cast<int>(width), static_cast<int>(height), 3, rgb.data(), 0);
}
json directory_object(
 const CompiledDataset& source, const data::ImageEntry& image, const data::ImageAnnotations& annotations, std::size_t index, double area_scale, const ExploreExportOptions& options) {
 const auto& label = annotations.labels[index];
 const auto area = label.original_area * area_scale;
 if (!std::isfinite(area)) throw std::overflow_error("Explore annotation area exceeds the output canvas range");
 json object{
  {"class", source.class_names()[label.class_id]}, {"bbox_xyxy", {+label.bbox_x1, +label.bbox_y1, +label.bbox_x2, +label.bbox_y2}}, {"area", area}, {"iscrowd", label.is_crowd()},
  {"ignore", label.raw_ignore()}
 };
 if (image.has_source_image_id) object["image_id"] = +image.source_image_id;
 if (label.has_annotation_id()) object["id"] = +label.annotation_id;
 const auto category = data::source_category_identity(image, label);
 if (category.kind == data::SourceCategoryIdentity::Kind::Numeric) object["category_id"] = category.value;
 if (options.masks) {
  std::string encoded;
  for (auto pair : annotations.instance_rle(label)) append_mask_rle_run(encoded, pair.start, pair.length);
  object["mask_rle_encoding"] = kMaskRleEncoding;
  object["mask_rle"] = std::move(encoded);
 }
 if (options.skeletons) {
  auto& points = object["keypoints"] = json::array();
  for (auto point : annotations.instance_joints(index)) {
   points.push_back(point.x);
   points.push_back(point.y);
   points.push_back(static_cast<unsigned>(point.visibility));
  }
 }
 return object;
}
// Only one lane per worker is in flight. Classification assigns dense output
// identities in selection order; expensive JSON/PNG writes run independently.
// The caller drains completed lanes in order and streams the manifest directly.
class ExportPipeline final {
 struct Lane final {
  std::binary_semaphore ready{0};
  std::uint32_t ordinal = 0;
  std::optional<std::uint32_t> output;
  std::vector<std::size_t> selected;
  std::vector<std::uint8_t> rgb;
  json provenance;
  std::exception_ptr failure;
 };
 struct ForwardStop final {
  std::stop_source& stop;
  void operator()() const noexcept { stop.request_stop(); }
 };
 const CompiledExploreSelection& selection_;
 const ExploreExportOptions& options_;
 const std::filesystem::path& images_;
 const std::size_t count_;
 std::unique_ptr<Lane[]> lanes_;
 std::stop_source stop_;
 std::stop_callback<ForwardStop> cancellation_;
 std::mutex assignment_mutex_;
 std::condition_variable_any assignment_changed_;
 std::uint32_t assigned_ = 0, written_ = 0;
 // Destroy/join workers before any storage they borrow.
 common::concurrency::WorkerPool workers_;
 void Write(Lane& lane) {
  const auto stop = stop_.get_token();
  if (stop.stop_requested()) return;
  const auto& source = *selection_.dataset;
  const auto slot = selection_.order->at(lane.ordinal);
  const auto& image = source.image_entry(slot);
  const auto annotations = source.annotations(slot);
  for (std::size_t index = 0; index < annotations.labels.size(); ++index) {
   if (stop.stop_requested()) return;
   const auto& label = annotations.labels[index];
   if (!options_.visible_classes.at(label.class_id) || (options_.masks && !label.has_mask())) continue;
   if (options_.skeletons) {
    const auto joints = annotations.instance_joints(index);
    if (joints.empty() || joints.size() != source.class_catalog()->keypoints(label.class_id).names.size()) continue;
   }
   lane.selected.push_back(index);
  }
  {
   std::unique_lock lock(assignment_mutex_);
   if (!assignment_changed_.wait(lock, stop, [&] { return assigned_ == lane.ordinal; })) return;
   if (!lane.selected.empty()) lane.output = written_++;
   ++assigned_;
  }
  assignment_changed_.notify_all();
  if (!lane.output || stop.stop_requested()) return;
  const auto geometry = source.geometry(slot);
  const double scale = double(geometry.resized_width) / image.original_width * (double(geometry.resized_height) / image.original_height);
  auto labels = open_output(data::directory::asset_path(images_, *lane.output, data::directory::Asset::Annotation));
  auto origins = json::array();
  for (auto index : lane.selected) {
   if (stop.stop_requested()) return;
   const auto& label = annotations.labels[index];
   labels << directory_object(source, image, annotations, index, scale, options_) << '\n';
   json origin{{"compiled_object", index}, {"source_ordinal", +label.source_ordinal}, {"complete_ordinal", label.has_complete_source_ordinal()}};
   const auto category = data::source_category_identity(image, label);
   if (category.kind == data::SourceCategoryIdentity::Kind::OpenImagesMid) origin["source_category_mid"] = data::decode_open_images_category(category.value);
   origins.push_back(std::move(origin));
  }
  labels.close();
  if (stop.stop_requested()) return;
  write_clean_image(source, slot, lane.rgb, data::directory::asset_path(images_, *lane.output, data::directory::Asset::Image));
  lane.provenance = json{
   {"exported_index", *lane.output + 1U}, {"compiled_index", slot}, {"source", static_cast<unsigned>(image.source)}, {"original_size_wh", {+image.original_width, +image.original_height}},
   {"content_xywh", {geometry.offset_x, geometry.offset_y, geometry.resized_width, geometry.resized_height}}, {"objects", std::move(origins)}
  };
 }
 static void Process(void* context, std::size_t index) noexcept {
  auto& self = *static_cast<ExportPipeline*>(context);
  auto& lane = self.lanes_[index];
  try {
   self.Write(lane);
  } catch (...) {
   lane.failure = std::current_exception();
   self.stop_.request_stop();
  }
  lane.ready.release();
 }

public:
 ExportPipeline(const CompiledExploreSelection& selection, const ExploreExportOptions& options, const std::filesystem::path& images, std::stop_token stop, std::size_t count, std::vector<int> cpus,
  const common::system::ExecutionPlacement* placement)
     : selection_(selection),
       options_(options),
       images_(images),
       count_(count),
       lanes_(std::make_unique<Lane[]>(count)),
       cancellation_(stop, ForwardStop{stop_}),
       workers_(count, std::move(cpus), "dataset-export", count, placement) {}
 ~ExportPipeline() { stop_.request_stop(); }
 void Submit(std::uint32_t ordinal) {
  auto& lane = lanes_[ordinal % count_];
  lane.ordinal = ordinal;
  lane.output.reset();
  lane.selected.clear();
  lane.provenance = nullptr;
  workers_.enqueue_borrowed(this, ordinal % count_, &Process);
 }
 [[nodiscard]] const json& Take(std::uint32_t ordinal) {
  auto& lane = lanes_[ordinal % count_];
  lane.ready.acquire();
  if (lane.failure) std::rethrow_exception(lane.failure);
  return lane.provenance;
 }
 [[nodiscard]] bool cancelled() const noexcept { return stop_.stop_requested(); }
 void Finish() {
  workers_.wait_idle();
  for (std::size_t index = 0; index < count_; ++index)
   if (lanes_[index].failure) std::rethrow_exception(lanes_[index].failure);
 }
};
}  // namespace
bool export_compiled_selection(const CompiledExploreSelection& selection, const ExploreExportOptions& options, std::string_view split, const std::filesystem::path& destination, std::stop_token stop,
 const ExportProgressSink& progress, const std::function<bool()>& begin_publication, const common::system::ExecutionPlacement* placement, std::size_t requested_workers) {
 if (!selection.dataset || !selection.order) throw std::invalid_argument("Explore export has no compiled selection");
 const auto& source = *selection.dataset;
 if ((!options.boxes && !options.masks && !options.skeletons) || options.visible_classes.size() != source.class_names().size() ||
     std::ranges::find(options.visible_classes, true) == options.visible_classes.end())
  throw std::invalid_argument("select visible classes and annotation types for Explore export");
 if (split != "train" && split != "val" && split != "test") throw std::invalid_argument("invalid Explore export split");
 if (stop.stop_requested() || selection.order->empty()) return false;
 io::StagingDirectory staging(destination, ".", ".tmp.XXXXXX", "stage Explore dataset");
 const auto images = staging.path() / split;
 std::filesystem::create_directory(images);
 auto classes = json::array(), mapping = json::array();
 for (std::size_t i = 0; i < options.visible_classes.size(); ++i) {
  if (!options.visible_classes[i]) continue;
  const auto id = classes.size();
  mapping.push_back({{"compiled_class", i}, {"exported_class", id}, {"name", source.class_names()[i]}});
  classes.push_back(directory_class(source, i, id, options.skeletons));
 }
 auto manifest = open_output(staging.path() / "export.json");
 const auto& header = source.header();
 manifest << "{\"source_path\":" << json(source.path().string()) << ",\"compiled_size_wh\":[" << header.image_width << ',' << header.image_height
          << "],\"resize_mode\":" << json(header.resize_mode == resample::ImageResizeMode::Letterbox ? "Letterbox" : "Stretch") << ",\"split\":" << json(split)
          << ",\"annotation_types\":" << json{{"boxes", options.boxes}, {"masks", options.masks}, {"skeletons", options.skeletons}} << ",\"class_mapping\":" << mapping << ",\"images\":[";
 ExploreExportProgress counts;
 {
  auto cpus = placement ? placement->cpus : common::system::allowed_cpu_set();
  const auto requested = requested_workers == 0 ? std::numeric_limits<int>::max() : static_cast<int>(std::min(requested_workers, static_cast<std::size_t>(std::numeric_limits<int>::max())));
  const auto workers = std::min(selection.order->size(), static_cast<std::size_t>(common::system::clamp_worker_count_to_cpus(requested, cpus.size(), requested_workers == 0 ? 2 : 0)));
  ExportPipeline pipeline(selection, options, images, stop, workers, std::move(cpus), placement);
  for (std::uint32_t ordinal = 0; ordinal < workers; ++ordinal) pipeline.Submit(ordinal);
  for (std::uint32_t ordinal = 0; ordinal < selection.order->size(); ++ordinal) {
   const auto& provenance = pipeline.Take(ordinal);
   if (pipeline.cancelled()) break;
   if (!provenance.is_null()) {
    if (counts.written++ != 0) manifest << ',';
    manifest << provenance;
   }
   ++counts.processed;
   if (progress) progress(counts);
   if (pipeline.cancelled()) break;
   if (const auto next = ordinal + workers; next < selection.order->size()) pipeline.Submit(static_cast<std::uint32_t>(next));
  }
  pipeline.Finish();
  if (pipeline.cancelled()) return false;
 }
 manifest << "]}\n";
 manifest.close();
 if (counts.written == 0 || stop.stop_requested()) return false;
 const auto path = staging.path() / "categories.json";
 io::throw_on_json_write_failure(io::write_json_file_atomic(path, {{"classes", std::move(classes)}, {"splits", {{std::string(split), {{"total", counts.written}}}}}}), path, "Explore categories");
 if (stop.stop_requested() || (begin_publication && !begin_publication())) return false;
 (void)io::publish_staged_path_atomically(staging.path(), destination, false);
 staging.published();
 return true;
}
}  // namespace mmltk::backend::imaging::explore

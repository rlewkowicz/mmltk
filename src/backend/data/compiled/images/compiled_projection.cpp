#include "compiled/compiled_projection.h"
#include "detail/projected_images.h"
#include "catalog/class_catalog.h"
#include "compiled/compiled_file_layout.h"
#include "compiled/compiled_file_utils.h"
#include "compiled/compiled_format.h"
#include "compiled/compiled_migration.h"
#include "compiled/compiled_object_manifest.h"
#include "compiled/compiled_tensor_format.h"
#include "compiler/compile_output_options.h"
#include "detail/mask_rle_utils.h"
#include "backend/imaging/resample/image_resize.h"
#include "common/io/file_digest.h"
#include "common/io/file_memory.h"
#include "common/math/checked_arithmetic.h"
#include "pch_std.h"

namespace mmltk::backend::data {
namespace {
/// Build source and projected split paths using filesystem operations.
namespace fs = std::filesystem;
/// Observe cancellation while projecting annotations and writing partitions.
using Cancellation = common::concurrency::CancellationObservation;
/// Keep the new partition file open through synchronization and verification.
using common::io::FileHandle;
/// Reject projected counts that exceed their encoded widths.
using common::math::checked_cast;
/// Check that the source uses the required stretch transform.
using imaging::resample::ImageResizeMode;

/// Bind an absolute file-backed stretch projection to the source split's identity digest.
ProjectionBinding bind_source(const tensor::Object& source) {
  const auto& control = source.manifest().control;
  if (control.backend != CompileBackend::File ||
      control.resize != static_cast<std::uint8_t>(ImageResizeMode::Stretch))
    throw std::invalid_argument("compiled projections require file-backed Stretch Tensor13 images");
  ProjectionBinding binding;
  const auto& path = source.path().native();
  if (!source.path().is_absolute() || path.size() >= binding.source_path.size() ||
      path.contains('\0'))
    throw std::invalid_argument("invalid projection source path");
  std::ranges::copy(path, binding.source_path.begin());
  const auto identity = source.identity();
  binding.source_digest = common::io::sha256_bytes(
      {reinterpret_cast<const std::uint8_t*>(identity.data()), identity.size()});
  return binding;
}

/// Reuse row storage while projecting geometry and categorical masks into the same canvas.
struct ProjectionRow final {
  /// Collect only instances from the selected foreground class.
  std::vector<PackedInstance> labels;
  /// Store the resized masks as packed runs.
  std::vector<RLEPair> runs;
  /// Map each selected instance to its contiguous keypoints.
  std::vector<PackedJointSpan> spans;
  /// Retain projected joint coordinates until the next selection.
  std::vector<PackedKeypoint> joints;
  /// Reuse working memory across mask resampling operations.
  dataset::MaskResizeScratch scratch;

  /// Return borrowed square-canvas annotations preserving source identities, original area and mask
  /// presence until the next selection.
  ImageAnnotations select(const ImageAnnotations& row, std::uint32_t foreground,
                          dataset::MaskDimensions from, std::uint32_t size, Cancellation stop) {
    labels.clear();
    runs.clear();
    spans.clear();
    joints.clear();
    const double dx = static_cast<double>(size) / from.width;
    const double dy = static_cast<double>(size) / from.height;
    for (std::size_t i = 0; i < row.labels.size(); ++i) {
      throw_if_compiled_validation_cancelled(i, stop);
      const auto& original = row.labels[i];
      if (original.class_id != foreground)
        continue;
      auto& label = labels.emplace_back(original);
      label.class_id = 0;
      label.bbox_x1 = static_cast<float>(original.bbox_x1 * dx);
      label.bbox_x2 = static_cast<float>(original.bbox_x2 * dx);
      label.bbox_y1 = static_cast<float>(original.bbox_y1 * dy);
      label.bbox_y2 = static_cast<float>(original.bbox_y2 * dy);
      const auto first = runs.size();
      label.mask_rle_offset = first * sizeof(RLEPair);
      if (original.mask_rle_pairs) {
        dataset::RowMajorMaskProjection projection(
            row.instance_rle(original), from, {size, size}, {size, size}, &scratch, runs,
            first + std::numeric_limits<std::uint16_t>::max());
        while (!projection.step())
          throw_if_compiled_validation_cancelled(0, stop);
      }
      label.mask_rle_pairs = checked_cast<std::uint16_t>(
          runs.size() - first, "projected mask exceeds compiled capacity");
      const auto points = row.instance_joints(i);
      if (!points.empty()) {
        spans.push_back(
            {checked_cast<std::uint32_t>(joints.size(), "projected joint offset overflow"),
             checked_cast<std::uint16_t>(points.size(), "projected joint count overflow")});
        for (auto point : points) {
          point.x = static_cast<float>(point.x * dx);
          point.y = static_cast<float>(point.y * dy);
          joints.push_back(point);
        }
      }
    }
    return {labels, runs, spans, joints};
  }
};

/// Write and verify a source-bound projected partition, rejecting a split with no matching images.
ProjectedSplit write_split(const std::shared_ptr<const tensor::Object>& object,
                           const fs::path& path, const catalog::ClassCatalog& classes,
                           std::uint32_t foreground, std::uint32_t size, Cancellation stop) {
  const auto binding = bind_source(*object);
  const auto source = CompiledDataset::open(
      CompiledFile(object), CompiledDataset::AccessPattern::Sequential, {.cancellation = stop});
  const auto encoded = encode_compiled_catalog(classes);
  const auto stride = std::size_t{size} * size * 3 * sizeof(float);
  auto layout = compute_file_layout(0, stride, encoded.size(), kProjectionVersion);
  auto file = FileHandle::create_output(path.string(), layout.data_offset);
  std::vector<ImageEntry> index;
  index.reserve(source.eligible_count());
  const dataset::MaskDimensions from{source.header().image_width, source.header().image_height};
  FileHeader target{};
  target.image_width = target.image_height = size;
  target.num_classes = static_cast<std::uint32_t>(classes.size());
  ProjectionRow row;
  ProjectedSplit report;
  for (std::uint32_t slot = 0; slot < source.slot_count(); ++slot) {
    throw_if_compiled_validation_cancelled(slot, stop);
    if (!source.eligible(slot))
      continue;
    const auto annotations = row.select(source.annotations(slot), foreground, from, size, stop);
    if (annotations.labels.empty())
      continue;
    auto& entry = index.emplace_back(source.image_entry(slot));
    entry.pixel_offset = slot;
    set_annotation_extent(entry, annotations.labels.size(), annotations.runs.size(),
                          "projected split", annotations.joints.size());
    layout.assign_labels(entry);
    target.max_instances_per_image =
        std::max<std::uint32_t>(target.max_instances_per_image, entry.num_instances);
    (void)admit_compiled_annotations(entry, annotations, target, slot, stop);
    write_compiled_annotations(file, entry, annotations);
    report.instances += entry.num_instances;
    report.runs += entry.num_runs;
    report.masks += std::ranges::count_if(annotations.labels, &PackedInstance::has_mask);
  }
  if (index.empty())
    throw std::runtime_error("no matching images in " + source.path().string());
  report.images = checked_cast<std::uint32_t>(index.size(), "projected split population overflow");
  layout.set_slot_count(report.images);
  report.bytes = layout.total_size;
  file.pwrite_all(index.data(), layout.index_size, layout.index_offset, nullptr, stop);
  const auto header =
      make_file_header({report.images, size, size, 3, target.max_instances_per_image, stride},
                       classes.names(), layout);
  write_compiled_header(file, header, encoded, &binding);
  file.sync_data();
  verify_compiled_metadata(file, header, encoded, &binding);
  object->require_unchanged();
  return report;
}
}  // namespace

std::array<ProjectedSplit, 2> project_compiled_dataset(const fs::path& source,
                                                       const fs::path& output,
                                                       std::uint32_t resolution,
                                                       std::span<const std::string_view> classes,
                                                       Cancellation stop) {
  throw_if_compiled_validation_cancelled(0, stop);
  if (!resolution || resolution > MAX_IMAGE_EXTENT || classes.empty() ||
      classes.size() > MAX_CLASSES)
    throw std::invalid_argument("invalid projected dimensions or class count");
  const auto root = fs::canonical(source);
  const auto train = tensor::Object::open(root / "train.bin", stop);
  const auto val = train->view(root / "val.bin");
  const auto foreground = train->class_catalog()->resolve(classes.front());
  if (!foreground)
    throw std::invalid_argument("compiled source has no class named " +
                                std::string(classes.front()));
  auto catalog_record =
      catalog::ClassCatalog(std::vector<std::string>(classes.begin(), classes.end()),
                            COMPILED_CLASS_NAME_CAPACITY)
          .record();
  const auto& schema = train->class_catalog()->keypoints(*foreground);
  if (!schema.names.empty())
    catalog_record.keypoints.emplace(classes.size()).front() = schema;
  const catalog::ClassCatalog catalog(catalog_record);
  CompiledPublicationDirectory staging(output, CompileOutputOptions{}, root, false);
  std::array<ProjectedSplit, 2> reports;
  std::size_t index = 0;
  for (const auto& split : {train, val}) {
    (void)staging.check_staging();
    reports[index++] = write_split(split, staging.path() / split->path().filename(), catalog,
                                   *foreground, resolution, stop);
  }
  common::io::sync_parent_directory(staging.path() / train->path().filename());
  staging.seal();
  train->require_unchanged();
  (void)staging.publish(false, stop);
  return reports;
}

ProjectedImages::ProjectedImages(std::shared_ptr<const tensor::Object> source,
                                 const ProjectionBinding& binding, const FileHeader& header)
    : source_(std::move(source)) {
  if (!source_)
    throw std::invalid_argument("missing projected image source");
  const auto actual = bind_source(*source_);
  if (actual.source_path != binding.source_path || actual.source_digest != binding.source_digest ||
      source_->membership().images < header.num_images)
    throw std::runtime_error(
        "projected image source differs from the compiled Tensor13 generation");
  const auto& control = source_->manifest().control;
  // Half-pixel bilinear interpolation in planar unit RGB. The two immutable
  // tables are shared by every read worker and every partial batch gather.
  const auto axis = [](std::vector<Tap>& taps, std::uint32_t from, std::uint32_t to) {
    taps.reserve(to);
    for (std::uint32_t i = 0; i < to; ++i) {
      const double coordinate =
          std::clamp((i + 0.5) * from / to - 0.5, 0.0, static_cast<double>(from - 1));
      const auto first = static_cast<std::uint32_t>(coordinate);
      taps.push_back(
          {first, std::min(first + 1, from - 1), static_cast<float>(coordinate - first)});
    }
  };
  axis(x_, control.width, header.image_width);
  axis(y_, control.height, header.image_height);
}

tensor::Extent ProjectedImages::address(const ImageEntry& entry) const {
  const auto selected = source_->select(entry.pixel_offset);
  const auto& original = selected.numeric.source;
  if (selected.sample.original_width != entry.original_width ||
      selected.sample.original_height != entry.original_height ||
      original.annotation != entry.source || original.has_image_id != entry.has_source_image_id ||
      original.image_id != entry.source_image_id || !entry.num_instances ||
      entry.num_instances > original.instances)
    throw std::runtime_error("projected image index differs from its source sample");
  return selected.image;
}

const float* ProjectedImages::pixels(const tensor::Extent& image) const {
  return reinterpret_cast<const float*>(
      source_->cpu_bytes(image.shard, image.offset, image.useful).data());
}

bool ProjectedImages::render(const ImageEntry& entry, std::span<float> output,
                             std::stop_token stop) const {
  return !stop.stop_requested() && resize(pixels(address(entry)), 0, output, stop);
}

bool ProjectedImages::resize(const float* input, std::size_t first, std::span<float> output,
                             std::stop_token stop) const {
  const auto& control = source_->manifest().control;
  const auto width = std::size_t{control.width};
  const auto plane = width * control.height;
  const auto total = x_.size() * y_.size() * 3;
  if (first > total || output.size() > total - first)
    throw std::out_of_range("projected image extent is invalid");
  while (!output.empty()) {
    if (stop.stop_requested())
      return false;
    const auto row = first / x_.size();
    const auto column = first % x_.size();
    const auto count = std::min(x_.size() - column, output.size());
    const auto* channel = input + row / y_.size() * plane;
    const auto& y = y_[row % y_.size()];
    const auto* top = channel + y.first * width;
    const auto* bottom = channel + y.second * width;
    for (std::size_t i = 0; i < count; ++i) {
      const auto& x = x_[column + i];
      const auto a = top[x.first] + (top[x.second] - top[x.first]) * x.fraction;
      const auto b = bottom[x.first] + (bottom[x.second] - bottom[x.first]) * x.fraction;
      output[i] = a + (b - a) * y.fraction;
    }
    first += count;
    output = output.subspan(count);
  }
  return !stop.stop_requested();
}

bool ProjectedImages::gather(const tensor::Extent& image, std::size_t relative,
                             const CompiledDataset::UsedRange& range,
                             CompiledDataset::ImageDestination destination,
                             std::stop_token stop) const {
  const auto stride = x_.size() * y_.size() * 3 * sizeof(float);
  if (relative > stride || range.bytes > stride - relative)
    throw std::out_of_range("projected range crosses image boundary");
  const auto* input = pixels(image);
  if (destination.host && !(relative % sizeof(float)) && !(range.bytes % sizeof(float)) &&
      !(reinterpret_cast<std::uintptr_t>(destination.host + range.destination_offset) %
        alignof(float))) {
    return resize(input, relative / sizeof(float),
                  {reinterpret_cast<float*>(destination.host + range.destination_offset),
                   range.bytes / sizeof(float)},
                  stop);
  }
  // Mapped device writers and arbitrary byte slices borrow bounded scratch.
  std::array<float, 8192> chunk;
  for (std::size_t done = 0; done < range.bytes;) {
    const auto skip = relative % sizeof(float);
    const auto bytes = std::min(sizeof(chunk) - skip, range.bytes - done);
    const auto values = (bytes + skip + sizeof(float) - 1) / sizeof(float);
    if (!resize(input, relative / sizeof(float), std::span(chunk).first(values), stop))
      return false;
    destination.write(destination.context, range.destination_offset + done,
                      std::as_bytes(std::span(chunk)).subspan(skip, bytes));
    done += bytes;
    relative += bytes;
  }
  return true;
}
}  // namespace mmltk::backend::data

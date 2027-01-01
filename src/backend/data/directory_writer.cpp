#include "directory_writer.h"
#include "compiled/compiled_format.h"
#include "compiler/directory_assets.h"
#include "backend/imaging/mask_rle_text.h"
#include "common/io/checked_png.h"
#include "common/io/file_memory.h"
#include "common/io/path_publication.h"
#include "pch_std.h"
#include "pch_linux.h"

namespace mmltk::backend::data::directory {
/// Construct category, instance and provenance records as JSON values.
using nlohmann::json;
/// Use shared file and publication primitives to install a consistent prefix.
namespace io = common::io;
/// Resolve segment and numbered asset paths within the selected directory.
namespace fs = std::filesystem;

namespace {
/// Choose a fresh samples destination after rejecting any ancestor containing a dataset class
/// catalog.
fs::path new_segment_destination(const fs::path& parent) {
  // A chooser can return a previous run, a split, or a not-yet-existing child.
  // A staging sibling inside an existing dataset is itself an additional split.
  for (auto path = fs::weakly_canonical(fs::absolute(parent));; path = path.parent_path()) {
    const auto categories = path / "categories.json";
    if (fs::is_regular_file(categories)) {
      std::ifstream input(categories);
      if (!input)
        throw std::runtime_error("Cannot inspect Directory destination " + categories.string());
      if (fs::file_size(categories) > (16U << 20))
        throw std::invalid_argument("Cannot safely inspect oversized Directory destination " +
                                    path.string());
      bool classes = false;
      const auto value = json::parse(
          input,
          [&](int depth, json::parse_event_t event, json& token) {
            if (depth == 1 && event == json::parse_event_t::key && token == "classes")
              classes = true;
            return depth == 0;
          },
          false);
      if (value.is_object() && classes)
        throw std::invalid_argument("Sample destination belongs to existing Directory dataset " +
                                    path.string());
    }
    if (path == path.root_path())
      break;
  }
  return parent / "samples";
}

/// Reject class names longer than the compiled format's byte capacity.
void validate_name(const std::string& name) {
  if (name.size() > COMPILED_CLASS_NAME_CAPACITY)
    throw std::invalid_argument("Directory class name exceeds " +
                                std::to_string(COMPILED_CLASS_NAME_CAPACITY) + " bytes: " + name);
}

/// Stream text to a file, propagate write and close errors and synchronize its contents.
void write_text(const fs::path& path, auto write) {
  std::ofstream stream;
  stream.exceptions(std::ios::badbit | std::ios::failbit);
  stream.open(path);
  write(stream);
  stream.close();
  io::FileHandle::open_readonly(path.string()).sync_data();
}

/// Serialize the supplied JSON value through the synchronized text writer.
void write_json(const fs::path& path, const json& value) {
  write_text(path, [&](auto& out) { out << value << '\n'; });
}
}  // namespace

void validate_catalog(const catalog::ClassCatalog& catalog) {
  if (catalog.empty())
    throw std::invalid_argument("Directory requires an admitted class catalog");
  for (const auto& name : catalog.names())
    validate_name(name);
}

json category(const catalog::ClassCatalog& catalog, std::size_t source, std::size_t output,
              bool joints) {
  const auto& name = catalog.names()[source];
  validate_name(name);
  json result{{"id", output}, {"name", name}};
  const auto& schema = catalog.keypoints(source);
  if (joints && !schema.names.empty()) {
    result["keypoints"] = schema.names;
    result["horizontal_flip"] = schema.horizontal_flip;
    result["oks_sigmas"] = schema.oks_sigmas;
    auto& edges = result["skeleton"] = json::array();
    for (const auto edge : schema.skeleton)
      edges.push_back({edge.first, edge.second});
  }
  return result;
}

json categories(json classes, std::string_view split, std::uint32_t total) {
  if (!total || classes.empty())
    throw std::invalid_argument("Directory split requires samples and classes");
  return {{"classes", std::move(classes)}, {"splits", {{std::string(split), {{"total", total}}}}}};
}

json object(const Instance& source) {
  if (!std::isfinite(source.area))
    throw std::overflow_error("Directory annotation area exceeds the output canvas range");
  json result{{"class", source.name},
              {"bbox_xyxy", source.box},
              {"area", source.area},
              {"iscrowd", source.crowd},
              {"ignore", source.ignore}};
  if (source.image_id)
    result["image_id"] = *source.image_id;
  if (source.annotation_id)
    result["id"] = *source.annotation_id;
  if (source.category_id)
    result["category_id"] = *source.category_id;
  if (source.mask) {
    std::string encoded;
    for (auto pair : *source.mask)
      imaging::append_mask_rle_run(encoded, pair.start, pair.length);
    result["mask_rle_encoding"] = imaging::kMaskRleEncoding;
    result["mask_rle"] = std::move(encoded);
  }
  if (source.joints) {
    auto& values = result["keypoints"] = json::array();
    for (const auto p : *source.joints) {
      values.push_back(p.x);
      values.push_back(p.y);
      values.push_back(static_cast<unsigned>(p.visibility));
    }
  }
  return result;
}

json object(std::string_view name, const SampleGeometry::Shape& shape,
            std::optional<std::span<const RLEPair>> mask) {
  Instance instance{.name = name, .box = shape.box, .area = shape.area, .mask = mask};
  if (!shape.joints.empty())
    instance.joints = shape.joints;
  return object(instance);
}

DirectoryPublicationUncertain::DirectoryPublicationUncertain(std::string_view reason,
                                                             std::uint32_t begin,
                                                             std::uint32_t end) noexcept
    : first(begin), last(end) {
  std::ranges::copy(reason.substr(0, detail_.size() - 1), detail_.begin());
}

void DirectoryWriter::OwnedDirectory::Open(const fs::path& path) {
  descriptor.reset(::open(path.c_str(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  if (descriptor.get() < 0)
    throw io::errno_error("open owned sample directory", path.string());
  anchor = fs::path("/proc/self/fd") / std::to_string(descriptor.get());
}

bool DirectoryWriter::OwnedDirectory::Matches(const fs::path& path) const {
  struct stat expected{}, actual{};
  if (::fstat(descriptor.get(), &expected) != 0)
    throw io::errno_error("inspect owned sample directory", path.string());
  if (::lstat(path.c_str(), &actual) != 0) {
    if (errno == ENOENT || errno == ENOTDIR)
      return false;
    throw io::errno_error("verify sample directory", path.string());
  }
  return S_ISDIR(actual.st_mode) && actual.st_dev == expected.st_dev &&
         actual.st_ino == expected.st_ino;
}

void DirectoryWriter::VerifyDirectories(const fs::path& path) const {
  if (!dataset_.Matches(path) || !train_.Matches(dataset_.anchor / "train"))
    throw DirectoryOutputStale("Owned Directory root or train split was replaced: " +
                               path.string());
}

void DirectoryWriter::VerifyPrefix(const fs::path& path) const {
  VerifyDirectories(path);
  if (metadata_ &&
      io::FileSnapshot::ReadIfRegular(dataset_.anchor / "categories.json") != metadata_)
    throw DirectoryOutputStale("Published Directory metadata was replaced: " + path.string());
}

DirectoryWriter::DirectoryWriter(const fs::path& parent, const catalog::ClassCatalog& catalog,
                                 const json& segment)
    : staging_(new_segment_destination(parent), ".", "-XXXXXX", "create sample staging"),
      root_(staging_.path().parent_path() / staging_.path().filename().string().substr(1)),
      classes_(json::array()) {
  if (catalog.empty())
    throw std::invalid_argument("Directory requires an admitted class catalog");
  // A previous run may have removed its staging sibling while keeping its published root.
  const auto original = root_;
  for (std::uint64_t collision = 1; fs::exists(fs::symlink_status(root_)); ++collision)
    root_ = original.parent_path() / std::format("{}-{}", original.filename().string(), collision);
  for (std::size_t i = 0; i < catalog.size(); ++i)
    classes_.push_back(category(catalog, i, i, true));
  fs::create_directories(staging_.path() / "dataset" / "train");
  dataset_.Open(staging_.path() / "dataset");
  train_.Open(dataset_.anchor / "train");
  write_json(dataset_.anchor / "segment.json", segment);
}

std::uint32_t DirectoryWriter::published() const {
  std::lock_guard lock(mutex_);
  return published_;
}

bool DirectoryWriter::ConfirmPublication(std::uint32_t first, std::uint32_t last) const {
  std::lock_guard lock(mutex_);
  if (!uncertain_ || uncertain_->first != first || uncertain_->last != last ||
      !uncertain_->installed)
    return false;
  try {
    VerifyDirectories(root_);
    const io::ScopedFd metadata(::openat(dataset_.descriptor.get(), "categories.json",
                                         O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    return metadata.get() >= 0 && io::FileSnapshot::Read(metadata.get()) == uncertain_->installed;
  } catch (const std::exception&) {
    return false;
  }
}

void DirectoryWriter::Write(std::uint32_t ordinal, std::uint32_t width, std::uint32_t height,
                            std::span<const std::uint8_t> rgb, std::span<const json> labels,
                            const json& provenance, std::uint64_t revision,
                            std::function_ref<json()> policy) {
  io::validate_png_extent(width, height, 3, 0, "Directory training sample");
  if (!ordinal || std::size_t(width) * height * 3 != rgb.size())
    throw std::invalid_argument("Invalid Directory sample pixels or ordinal");
  {
    std::lock_guard lock(mutex_);
    if (closed_ || ordinal <= published_ || complete_.contains(ordinal) ||
        !writing_.insert(ordinal).second)
      throw std::logic_error("Directory segment is closed or sample ordinal is occupied");
  }
  const auto& work = staging_.path();
  const auto png = asset_path(work, ordinal - 1, Asset::Image);
  const auto annotations = asset_path(work, ordinal - 1, Asset::Annotation);
  auto sidecar = png;
  sidecar.replace_extension(".provenance.json");
  io::write_png_file(png.c_str(), static_cast<int>(width), static_cast<int>(height), 3, rgb.data(),
                     0);
  io::FileHandle::open_readonly(png.string()).sync_data();
  write_text(annotations, [&](auto& out) {
    for (const auto& label : labels)
      out << label << '\n';
  });
  write_json(sidecar, provenance);
  std::lock_guard lock(mutex_);
  const auto dataset = published_ ? root_ : work / "dataset";
  writing_.erase(ordinal);
  if (closed_)
    throw std::runtime_error("Directory metadata publication is closed");
  try {
    VerifyPrefix(dataset);
  } catch (...) {
    closed_ = true;
    throw;
  }
  const auto filename = std::format("policy-{}.json", revision);
  if (policy_revision_ != revision) {
    const auto facts = policy();
    if (fs::exists(dataset_.anchor / filename)) {
      const auto expected = facts.dump() + '\n';
      const auto file = io::FileHandle::open_readonly((dataset_.anchor / filename).string());
      if (file.size() != expected.size())
        throw std::runtime_error("Existing Directory policy differs from the admitted revision");
      std::array<char, 4096> piece{};
      for (std::size_t offset = 0; offset < expected.size();) {
        const auto bytes = std::min(piece.size(), expected.size() - offset);
        file.pread_all(piece.data(), bytes, offset);
        if (std::string_view(piece.data(), bytes) !=
            std::string_view(expected).substr(offset, bytes))
          throw std::runtime_error("Existing Directory policy differs from the admitted revision");
        offset += bytes;
      }
    } else {
      write_json(work / filename, facts);
      (void)io::publish_staged_path_atomically(work / filename, dataset_.anchor / filename, false);
    }
    policy_revision_ = revision;
  }
  for (const auto& path : {png, annotations, sidecar})
    (void)io::publish_staged_path_atomically(path, train_.anchor / path.filename(), false);
  complete_.insert(ordinal);
  auto total = published_;
  while (total < UINT32_MAX && complete_.contains(total + 1))
    ++total;
  if (total == published_)
    return;
  const auto metadata = work / "categories.json";
  io::FileHandle next;
  try {
    write_json(metadata, categories(classes_, "train", total));
    next = io::FileHandle::open_readonly(metadata.string());
    VerifyPrefix(dataset);
    (void)io::publish_staged_path_atomically(metadata, dataset_.anchor / metadata.filename(),
                                             published_ != 0);
    if (!published_)
      (void)io::publish_staged_path_atomically(dataset, root_, false);
  } catch (...) {
    closed_ = true;
    throw;
  }
  // Only this region follows a successful visible prefix commit.
  std::optional<io::FileSnapshot> installed;
  try {
    installed = io::FileSnapshot::Read(next.get());
    VerifyDirectories(root_);
    if (io::FileSnapshot::ReadIfRegular(dataset_.anchor / "categories.json") != installed)
      throw DirectoryOutputStale("Newly published Directory metadata was replaced: " +
                                 root_.string());
    metadata_ = installed;
  } catch (const std::exception& e) {
    closed_ = true;
    uncertain_.emplace(UncertainPrefix{published_ + 1, total, installed});
    throw DirectoryPublicationUncertain(e.what(), published_ + 1, total);
  }
  complete_.erase(complete_.begin(), complete_.upper_bound(total));
  published_ = total;
}
}  // namespace mmltk::backend::data::directory

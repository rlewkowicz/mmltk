#include "compiled/compiled_object_manifest.h"
#include "pch_std.h"
#include "pch_linux.h"
#include "common/math/checked_arithmetic.h"
#include "compiled/compiled_file_utils.h"

namespace mmltk::backend::data::tensor {
namespace {
/// Resolve coordinator and shard locations through filesystem paths.
namespace fs = std::filesystem;
/// Hash encoded catalog, metadata and integrity table ranges.
using common::io::sha256_bytes;
/// Reject overflow as section and member charges accumulate.
using common::math::checked_add;
/// Check representability before narrowing wire counts or offsets.
using common::math::checked_cast;
/// Reject record counts whose byte products cannot be represented.
using common::math::checked_multiply;
/// Observe stop requests during metadata decoding and row verification.
using Cancellation = common::concurrency::CancellationObservation;

/// Raise a runtime error with the supplied reason on a failed format invariant.
void require(bool condition, const char* error) {
  if (!condition)
    throw std::runtime_error(error);
}

/// Calculate the byte length for a checked record count and stride.
std::size_t size_of(std::size_t count, std::size_t stride) {
  return checked_multiply(count, stride, "tensor record count overflow");
}

/// Encode a vector into an exactly sized destination or report a layout mismatch.
template <class T>
void store(std::span<std::uint8_t> destination, const std::vector<T>& values) {
  if (destination.size() != size_of(values.size(), width<T>()))
    throw std::logic_error("tensor encoding extent mismatch");
  for (const T& value : values) {
    project(destination, value);
    destination = destination.subspan(width<T>());
  }
}

/// Append whole decoded records while honoring cancellation and rejecting a partial tail.
template <class T>
void load(std::span<const std::uint8_t> source, std::vector<T>& values, Cancellation stop = {}) {
  require(source.size() % width<T>() == 0, "misaligned tensor metadata");
  values.reserve(source.size() / width<T>());
  while (!source.empty()) {
    throw_if_compiled_validation_cancelled(values.size(), stop);
    values.push_back(decode<T>(source));
    source = source.subspan(width<T>());
  }
}

/// Consume a bounded metadata region sequentially.
struct Cursor final {
  /// Borrow the unconsumed suffix of the encoded input.
  std::span<const std::uint8_t> bytes;

  /// Advance over a complete byte range or report truncated metadata.
  auto take(std::size_t count) {
    require(count <= bytes.size(), "truncated tensor metadata");
    const auto result = bytes.first(count);
    bytes = bytes.subspan(count);
    return result;
  }

  /// Read one typed record using its encoded width.
  template <class T>
  T record() {
    return decode<T>(take(width<T>()));
  }
};

/// Hash the coordinator with its checksum cleared followed by the complete body.
Digest coordinator_digest(Coordinator header, std::span<const std::uint8_t> body) {
  header.checksum = {};
  std::array<std::uint8_t, width<Coordinator>()> bytes{};
  project(bytes, header);
  common::io::Sha256Hasher hash;
  hash.Update(bytes);
  hash.Update(body);
  return hash.Finish();
}

/// Reject nonzero padding or reserved bytes.
void check_zero(std::span<const std::uint8_t> bytes) {
  require(std::ranges::all_of(bytes, [](auto byte) { return byte == 0; }),
          "tensor reserved or padding bytes changed");
}

/// Expose the coordinator's resize setting at the compiled header field width.
std::uint32_t resize_flag(const Coordinator& control) {
  return static_cast<std::uint32_t>(control.resize);
}

/// Compute the checked byte count for three full floating-point color planes.
std::uint64_t image_stride(const Coordinator& control) {
  return size_of(size_of(control.width, control.height), 3 * sizeof(float));
}
}  // namespace

const Membership& Manifest::membership(Split split) const {
  const auto found = std::ranges::find(splits, split, &Membership::split);
  if (found == splits.end())
    throw std::runtime_error("missing tensor split");
  return *found;
}

std::size_t Manifest::coordinator_bytes(std::size_t catalog_bytes, std::size_t splits,
                                        std::size_t slots, std::span<const fs::path> paths) {
  std::size_t bytes = width<Coordinator>();
  const auto charge = [&](std::size_t amount) {
    bytes = checked_add(bytes, amount, "tensor coordinator footprint overflow");
  };
  charge(catalog_bytes);
  charge(size_of(splits, width<Membership>()));
  charge(size_of(slots, width<Locator>()));
  charge(size_of(paths.size(), width<Member>()));
  for (const auto& path : paths)
    charge(path.native().size());
  return bytes;
}

std::uint64_t Manifest::member_charge(std::uint64_t bytes, CompileBackend backend) {
  return checked_add(bytes, backend == CompileBackend::RawRegion ? 4 * PAGE_SIZE : 0,
                     "tensor member cost overflow");
}

std::uint64_t Manifest::minimum_bytes(const Destinations& targets, std::size_t catalog_bytes,
                                      std::size_t semantic_bytes, std::size_t splits,
                                      std::size_t images, std::size_t stride) {
  auto bytes = targets.require_population(images, stride);
  std::vector<fs::path> paths;
  paths.reserve(targets.targets().size());
  for (const auto& target : targets.targets()) {
    paths.push_back(member_path(target, {}));
    // Even an empty shard stores its semantic digest. Bound the remaining
    // row tables jointly until exact placement and label lengths are known.
    const auto minimum = checked_add(
        ShardIndex::fixed_bytes(catalog_bytes, semantic_bytes, target.alignment),
        ShardIndex::table_bytes(0, target.alignment, true), "tensor empty shard overflow");
    bytes = checked_add(bytes, member_charge(minimum, target.backend),
                        "tensor shard footprint overflow");
  }
  bytes = checked_add(bytes, ShardIndex::table_bytes(images, PAGE_SIZE, false),
                      "tensor table footprint overflow");
  return checked_add(
      bytes, compiled_align_up(coordinator_bytes(catalog_bytes, splits, images, paths), PAGE_SIZE),
      "tensor coordinator overflow");
}

void Manifest::plan() {
  control.split_count = checked_cast<std::uint16_t>(splits.size(), "too many tensor splits");
  control.shards = checked_cast<std::uint32_t>(members.size(), "too many tensor shards");
  control.sample_count = locations.size();
  control.catalog_bytes = checked_cast<std::uint32_t>(catalog.size(), "tensor catalog limit");
  control.catalog_sha256 = sha256_bytes(catalog);
  if (members.size() != paths.size())
    throw std::logic_error("tensor member path count differs");
  control.bytes = coordinator_bytes(catalog.size(), splits.size(), locations.size(), paths);
  control.object_bytes = compiled_align_up(control.bytes, PAGE_SIZE);
  for (std::size_t i = 0; i < members.size(); ++i) {
    members[i].path_bytes =
        checked_cast<std::uint32_t>(paths[i].native().size(), "tensor path length");
    control.object_bytes =
        checked_add(control.object_bytes, member_charge(members[i].bytes, control.backend),
                    "tensor footprint overflow");
  }
}

Bytes Manifest::encode() {
  if (control.split_count != splits.size() || control.shards != members.size() ||
      control.sample_count != locations.size() || control.catalog_bytes != catalog.size() ||
      paths.size() != members.size() || control.bytes > COMPILED_METADATA_CAPACITY)
    throw std::logic_error("tensor manifest changed after planning");
  Bytes bytes;
  bytes.reserve(control.bytes);
  bytes.resize(width<Coordinator>());
  bytes.insert(bytes.end(), catalog.begin(), catalog.end());
  for (const auto& split : splits)
    append(bytes, split);
  std::uint64_t charge = compiled_align_up(control.bytes, PAGE_SIZE);
  for (std::size_t i = 0; i < members.size(); ++i) {
    const auto& path = paths[i].native();
    const auto& member = members[i];
    if (member.path_bytes != path.size())
      throw std::logic_error("tensor path changed after planning");
    append(bytes, member);
    bytes.insert(bytes.end(), path.begin(), path.end());
    charge = checked_add(charge, member_charge(member.bytes, control.backend),
                         "tensor footprint overflow");
  }
  for (const auto& location : locations)
    append(bytes, location);
  if (control.bytes != bytes.size() || control.object_bytes != charge)
    throw std::logic_error("tensor manifest footprint changed");
  control.checksum = coordinator_digest(control, std::span(bytes).subspan(width<Coordinator>()));
  project(bytes, control);
  return bytes;
}

Manifest Manifest::decode_bytes(std::span<const std::uint8_t> bytes, Cancellation stop, bool intent,
                                std::vector<std::uint64_t>* shard_rows) {
  Cursor cursor{bytes};
  Manifest result;
  auto& c = result.control;
  c = cursor.record<Coordinator>();
  require(
      c.tag == coordinator_magic && c.version == kTensorVersion && c.bytes == bytes.size() &&
          c.bytes <= COMPILED_METADATA_CAPACITY && c.object != Uuid{} && c.generation &&
          c.object_bytes <= kTensorObjectBudget && c.shards && c.shards <= kMaxTensorShards &&
          c.split_count && c.split_count <= 3 && c.catalog_bytes &&
          c.catalog_bytes <= COMPILED_CATALOG_LIMIT && c.sample_count &&
          c.sample_count <= UINT32_MAX && frameworks::reflection::enum_contains(c.backend) &&
          c.width && c.width <= MAX_IMAGE_EXTENT && c.height && c.height <= MAX_IMAGE_EXTENT &&
          c.resize <= static_cast<std::uint8_t>(imaging::resample::ImageResizeMode::Letterbox) &&
          c.checksum == coordinator_digest(c, cursor.bytes),
      "invalid or changed tensor coordinator");
  const auto catalog = cursor.take(c.catalog_bytes);
  require(sha256_bytes(catalog) == c.catalog_sha256, "tensor catalog identity mismatch");
  result.catalog.assign(catalog.begin(), catalog.end());
  std::uint64_t first = 0;
  for (std::uint32_t i = 0; i < c.split_count; ++i) {
    const auto s = cursor.record<Membership>();
    require(
        frameworks::reflection::enum_contains(s.split) && !s.reserved && s.first == first &&
            s.images && s.images <= s.slots && s.max_instances <= UINT16_MAX &&
            s.max_labels % sizeof(RLEPair) == 0 &&
            std::ranges::find(result.splits, s.split, &Membership::split) == result.splits.end(),
        "invalid tensor split directory");
    first = extent_end(first, s.slots, c.sample_count);
    result.splits.push_back(s);
  }
  require(first == c.sample_count, "tensor split population mismatch");
  std::uint64_t charge = compiled_align_up(c.bytes, PAGE_SIZE);
  for (std::uint32_t i = 0; i < c.shards; ++i) {
    const auto m = cursor.record<Member>();
    require(m.filesystem != Uuid{} && m.bytes &&
                (intent ? m.file == common::io::FileSnapshot{}
                        : (c.backend == CompileBackend::File && m.file.inode &&
                           m.file.bytes == m.bytes) ||
                              (c.backend == CompileBackend::RawRegion &&
                               m.file == common::io::FileSnapshot{})),
            "invalid tensor storage identity");
    require(m.shard != Uuid{} && (intent ? m.header == Digest{} : m.header != Digest{}) &&
                m.path_bytes && m.path_bytes <= frameworks::reflection::kMaximumPathBytes &&
                std::ranges::none_of(result.members,
                                     [&](const Member& previous) {
                                       return previous.shard == m.shard ||
                                              previous.filesystem == m.filesystem;
                                     }),
            "duplicate or invalid tensor member");
    const auto name = cursor.take(m.path_bytes);
    result.paths.emplace_back(std::string(name.begin(), name.end()));
    result.members.push_back(m);
    charge = extent_end(charge, member_charge(m.bytes, c.backend), c.object_bytes);
  }
  require(
      charge == c.object_bytes && cursor.bytes.size() == size_of(c.sample_count, width<Locator>()),
      "tensor footprint or locator length differs");
  if (!shard_rows) {
    load(cursor.bytes, result.locations, stop);
    return result;
  }
  // Check structural locator order and cardinality during the required decode.
  // Individual sample and extent checks belong to selection and the producer.
  shard_rows->assign(c.shards, 0);
  result.locations.reserve(c.sample_count);
  for (const auto& split : result.splits) {
    std::uint32_t active{};
    for (std::uint32_t slot = 0; slot < split.slots; ++slot) {
      throw_if_compiled_validation_cancelled(slot, stop);
      const auto& loc = result.locations.emplace_back(cursor.record<Locator>());
      if (loc.shard >= c.shards || loc.sample_id != slot || loc.split != split.split ||
          loc.status > 1 || loc.row != (*shard_rows)[loc.shard]++)
        throw Manifest::BindingError("invalid tensor locator", std::move(result));
      active += loc.status;
    }
    if (active != split.images)
      throw Manifest::BindingError("tensor locator cardinality mismatch", std::move(result));
  }
  return result;
}

namespace {
/// Visit reflected row tables in wire order with their encoded counts and strides.
template <class Visit>
void row_tables(std::size_t rows, bool integrity, Visit visit) {
  /// Use the canonical member declarations to derive the table sequence.
  namespace reflection = mmltk::frameworks::reflection;
  constexpr const auto& fields = reflection::field_declarations<ShardIndex>();
  constexpr auto first = reflection::member_index<&ShardIndex::sources>(fields);
  /// Strip qualifiers from the shard field inventory for compile-time visitation.
  using Fields = std::remove_cvref_t<decltype(fields)>;
  static_assert(Fields::size() - first ==
                std::to_underlying(Kind::Images) - std::to_underlying(Kind::Sources));
  Fields::Visit([&]<class Declaration, std::size_t i>() {
    if constexpr (i >= first) {
      constexpr auto kind = static_cast<Kind>(std::to_underlying(Kind::Sources) + i - first);
      /// Derive the serialized record type from the table's vector element.
      using Record = typename Declaration::member_type::value_type;
      static_assert(std::is_same_v<typename Declaration::member_type, std::vector<Record>>);
      static_assert((kind == Kind::Sources && std::is_same_v<Record, SourceRecord>) ||
                    (kind == Kind::Samples && std::is_same_v<Record, Sample>) ||
                    (kind == Kind::TargetIndex && std::is_same_v<Record, Target>) ||
                    (kind == Kind::Integrity && std::is_same_v<Record, Digest>));
      if constexpr (kind == Kind::Integrity) {
        if (!integrity)
          return;
      }
      const auto count = kind == Kind::Integrity
                             ? checked_add(size_of(rows, 2), 1, "tensor integrity count overflow")
                             : rows;
      visit.template operator()<kind, Declaration::pointer>(count, width<Record>());
    }
  });
}

/// Derive canonical metadata positions for one local sample row.
struct RowAddress {
  /// Locate the source name directly after the fixed annotation facts.
  std::uint64_t source;
  /// Locate the row's descriptor in the target table.
  std::uint64_t target;
  /// Select the first of the row's two payload digests.
  std::uint32_t integrity;

  /// Compute all expected row addresses from the section directory and local index.
  RowAddress(const ShardIndex& index, std::size_t row)
      : source(index.section(Kind::Sources).offset + row * width<SourceRecord>() + width<Source>()),
        target(index.section(Kind::TargetIndex).offset + row * width<Target>()),
        integrity(static_cast<std::uint32_t>(row * 2)) {}

  /// Check the sample's bindings and require a bounded nonempty source name.
  [[nodiscard]] bool matches(const Sample& sample, const SourceRecord& record) const {
    return sample.source_string_offset == source && sample.target_index_offset == target &&
           sample.integrity_index == integrity && sample.source_string_bytes &&
           sample.source_string_bytes <= record.name.size();
  }
};

/// Return the first aligned byte position after the section directory.
std::size_t directory_end(std::size_t alignment) {
  return compiled_align_up(
      checked_add(alignment, size_of(Header{}.directory_count, width<Section>()),
                  "tensor directory overflow"),
      alignment);
}
}  // namespace

std::size_t ShardIndex::fixed_bytes(std::size_t catalog_bytes, std::size_t semantic_bytes,
                                    std::size_t alignment) {
  const auto metadata =
      checked_add(directory_end(alignment), compiled_align_up(catalog_bytes, alignment),
                  "tensor catalog extent overflow");
  return checked_add(metadata, compiled_align_up(semantic_bytes, alignment),
                     "tensor semantics extent overflow");
}

std::size_t ShardIndex::table_bytes(std::size_t rows, std::size_t alignment, bool integrity) {
  std::size_t total{};
  row_tables(rows, integrity, [&]<Kind, auto>(std::size_t count, std::size_t pitch) {
    total = checked_add(total, compiled_align_up(size_of(count, pitch), alignment),
                        "tensor row tables overflow");
  });
  return total;
}

std::size_t ShardIndex::row_growth(std::size_t image_bytes, std::size_t numeric_bytes) const {
  const auto rows = samples.size();
  const auto alignment = header.alignment;
  // Charge the semantic digest to the first row only on populated shards.
  const auto previous = rows ? table_bytes(rows, alignment, true) : 0;
  const auto tables =
      table_bytes(checked_add(rows, 1, "tensor row count overflow"), alignment, true);
  const auto payload =
      checked_add(compiled_align_up(image_bytes, alignment),
                  compiled_align_up(numeric_bytes, alignment), "tensor row extent overflow");
  return checked_add(tables - previous, payload, "tensor row footprint overflow");
}

void ShardIndex::layout(std::size_t catalog_bytes, std::size_t semantic_bytes,
                        std::uint64_t stride) {
  const auto alignment = header.alignment;
  const auto count = samples.size();
  require(count <= (UINT32_MAX - 1) / 2, "tensor sample or integrity count overflow");
  header.directory_offset = alignment;
  header.sample_count = count;
  auto cursor = directory_end(alignment);
  const auto add = [&](Kind kind, Type type, std::size_t n, std::size_t pitch, std::size_t useful,
                       std::size_t storage) {
    auto& section = sections.at(section_index(kind));
    section = {kind, type, 0, cursor, compiled_align_up(storage, alignment), useful, n, pitch};
    cursor = extent_end(cursor, section.padded_bytes, kTensorObjectBudget);
  };
  const auto fixed = [&](Kind kind, std::size_t n, std::size_t pitch) {
    const auto bytes = size_of(n, pitch);
    add(kind, Type::Record, n, pitch, bytes, bytes);
  };
  fixed(Kind::Catalog, catalog_bytes, 1);
  row_tables(count, true, [&]<Kind kind, auto member>(std::size_t n, std::size_t pitch) {
    fixed(kind, n, pitch);
    if constexpr (kind == Kind::Integrity)
      (this->*member).resize(n);
    else
      require((this->*member).size() == n, "tensor sample or integrity count overflow");
  });
  require(cursor <= COMPILED_METADATA_CAPACITY, "tensor shard metadata exceeds capacity");
  header.sample_index_offset = section(Kind::Samples).offset;
  const auto active = std::ranges::count(samples, std::uint16_t{1}, &Sample::status);
  const auto padded_stride = compiled_align_up(stride, alignment);
  add(Kind::Images, Type::Float32, active, padded_stride, size_of(active, stride),
      size_of(active, padded_stride));
  auto image = section(Kind::Images).offset;
  const auto first_target = cursor;
  std::size_t target_useful{};
  for (std::size_t i = 0; i < count; ++i) {
    auto& sample = samples[i];
    const RowAddress address(*this, i);
    sample.source_string_offset = address.source;
    sample.integrity_index = address.integrity;
    sample.target_index_offset = address.target;
    if (!sample.status)
      continue;
    sample.image_offset = image;
    sample.image_useful_bytes = stride;
    sample.image_padded_bytes = padded_stride;
    sample.target_index_count = 1;
    image += padded_stride;
    auto& target = targets[i];
    target.offset = cursor;
    target.count = target_bytes(sources[i].source);
    target.padded_bytes = compiled_align_up(target.count, alignment);
    target_useful = checked_add(target_useful, target.count, "tensor target byte overflow");
    cursor = extent_end(cursor, target.padded_bytes, kTensorObjectBudget);
  }
  const auto target_storage = cursor - first_target;
  cursor = first_target;
  add(Kind::Targets, Type::TargetColumns, active, 0, target_useful, target_storage);
  add(Kind::Semantics, Type::KeypointTable, 1, 0, semantic_bytes, semantic_bytes);
  header.object_bytes = cursor;
}

Bytes ShardIndex::encode(std::span<const std::uint8_t> catalog) {
  Bytes bytes(section(Kind::Images).offset);
  const auto region = [&](Kind kind) {
    const auto& s = section(kind);
    return std::span(bytes).subspan(s.offset, s.useful_bytes);
  };
  std::ranges::copy(catalog, region(Kind::Catalog).begin());
  header.catalog_sha256 = sha256_bytes(catalog);
  row_tables(header.sample_count, true,
             [&]<Kind kind, auto member>(std::size_t count, std::size_t) {
               if ((this->*member).size() != count)
                 throw std::logic_error("tensor encoding extent mismatch");
               store(region(kind), this->*member);
             });
  for (auto& s : sections) {
    s.sha256 = s.kind < Kind::Images
                   ? sha256_bytes(std::span(bytes).subspan(s.offset, s.padded_bytes))
                   : section(Kind::Integrity).sha256;
    project(std::span(bytes).subspan(header.directory_offset +
                                     section_index(s.kind) * width<Section>()),
            s);
  }
  header.metadata_sha256 = sha256_bytes(std::span(bytes).subspan(width<Header>()));
  header.header_sha256 = header_digest(header);
  project(bytes, header);
  return bytes;
}

ShardIndex ShardIndex::read(const BlockTarget& target, const Coordinator& c,
                            std::span<const std::uint8_t> catalog, Cancellation stop,
                            std::size_t remaining) {
  const auto& member = target.identity();
  std::array<std::uint8_t, width<Header>()> prefix{};
  target.read(0, prefix, stop);
  ShardIndex index;
  auto& h = index.header;
  h = decode<Header>(prefix);
  require(h.tag == magic && h.version == kTensorVersion && h.header_bytes == width<Header>() &&
              h.endian_tag == Header{}.endian_tag && h.flags == resize_flag(c) &&
              h.object == c.object && h.generation == c.generation && h.shard == member.shard &&
              h.object_bytes == member.bytes && h.catalog_sha256 == c.catalog_sha256 &&
              h.header_sha256 == member.header && header_digest(h) == member.header &&
              h.alignment == member.alignment && h.directory_offset == h.alignment &&
              h.directory_count == index.sections.size() &&
              h.directory_stride == width<Section>() && h.sample_count <= c.sample_count &&
              h.sample_count <= (UINT32_MAX - 1) / 2 && h.sample_stride == width<Sample>(),
          "tensor shard header or generation mismatch");
  check_zero(h.reserved);
  std::array<std::uint8_t, Header{}.directory_count * width<Section>()> directory{};
  target.read(h.directory_offset, directory, stop);
  auto offset = compiled_align_up(h.directory_offset + directory.size(), h.alignment);
  for (std::size_t i = 0; i < index.sections.size(); ++i) {
    auto& s = index.sections[i];
    s = decode<Section>(std::span(directory).subspan(i * width<Section>()));
    require(section_index(s.kind) == i && s.offset == offset && s.padded_bytes % h.alignment == 0 &&
                s.padded_bytes >= s.useful_bytes && !s.flags,
            "misordered or overlapping tensor sections");
    offset = extent_end(s.offset, s.padded_bytes, member.bytes);
    if (s.kind < Kind::Images)
      require(s.type == Type::Record &&
                  s.padded_bytes == compiled_align_up(s.useful_bytes, h.alignment) &&
                  size_of(s.count, s.stride) == s.useful_bytes,
              "tensor index section size mismatch");
    else
      require(s.sha256 == index.section(Kind::Integrity).sha256,
              "tensor checksum table identity mismatch");
  }
  const auto& images = index.section(Kind::Images);
  const auto& labels = index.section(Kind::Targets);
  const auto& semantics = index.section(Kind::Semantics);
  require(offset == member.bytes && h.sample_index_offset == index.section(Kind::Samples).offset &&
              images.offset <= std::min(remaining, COMPILED_METADATA_CAPACITY) &&
              images.type == Type::Float32 && images.count <= h.sample_count &&
              images.stride == compiled_align_up(image_stride(c), h.alignment) &&
              images.useful_bytes == size_of(images.count, image_stride(c)) &&
              images.padded_bytes == size_of(images.count, images.stride) &&
              labels.type == Type::TargetColumns && labels.count == images.count &&
              !labels.stride && semantics.type == Type::KeypointTable && semantics.count == 1 &&
              !semantics.stride && semantics.useful_bytes &&
              semantics.padded_bytes == compiled_align_up(semantics.useful_bytes, h.alignment),
          "invalid tensor section structure");
  Bytes metadata(images.offset);
  target.read(0, metadata, stop);
  require(std::ranges::equal(std::span(metadata).first(prefix.size()), prefix) &&
              std::ranges::equal(std::span(metadata).subspan(h.directory_offset, directory.size()),
                                 directory) &&
              sha256_bytes(std::span(metadata).subspan(prefix.size())) == h.metadata_sha256,
          "tensor metadata checksum mismatch");
  check_zero(std::span(metadata).subspan(prefix.size(), h.directory_offset - prefix.size()));
  const auto start = h.directory_offset + directory.size();
  check_zero(std::span(metadata).subspan(start, index.section(Kind::Catalog).offset - start));
  const auto read = [&](Kind kind, std::size_t count, std::size_t stride) {
    const auto& s = index.section(kind);
    auto values = std::span<const std::uint8_t>(metadata).subspan(s.offset, s.padded_bytes);
    require(s.count == count && s.stride == stride && sha256_bytes(values) == s.sha256,
            "tensor index checksum or dimensions changed");
    check_zero(values.subspan(s.useful_bytes));
    return values.first(s.useful_bytes);
  };
  require(std::ranges::equal(read(Kind::Catalog, catalog.size(), 1), catalog),
          "tensor member catalog differs");
  row_tables(h.sample_count, true,
             [&]<Kind kind, auto member>(std::size_t count, std::size_t pitch) {
               load(read(kind, count, pitch), index.*member, stop);
             });
  target.require_unchanged();
  return index;
}

Selection ShardIndex::select(const Locator& locator, const Coordinator& c) const {
  const auto row = locator.row;
  const auto& sample = samples.at(row);
  const auto& facts = sources.at(row);
  const auto& target = targets.at(row);
  const auto alignment = header.alignment;
  const auto& pixels = section(Kind::Images);
  const auto& labels = section(Kind::Targets);
  const auto& semantics = section(Kind::Semantics);
  require(locator.status == 1 && sample.status == 1 && sample.sample_id == locator.sample_id &&
              sample.split == locator.split && RowAddress(*this, row).matches(sample, facts) &&
              sample.width == c.width && sample.height == c.height && sample.channels == 3 &&
              sample.dtype == Sample{}.dtype && sample.layout == Sample{}.layout &&
              sample.channel_order == Sample{}.channel_order && sample.flags == Sample{}.flags &&
              sample.row_stride == 4ULL * c.width &&
              sample.plane_stride == sample.row_stride * c.height && sample.original_width &&
              sample.original_height && sample.image_useful_bytes == image_stride(c) &&
              sample.image_padded_bytes == pixels.stride && sample.image_offset >= pixels.offset &&
              (sample.image_offset - pixels.offset) % pixels.stride == 0 &&
              sample.target_index_count == 1 && target.kind == 1 && !target.flags &&
              target.offset >= labels.offset && !(target.offset % alignment) &&
              target.count == target_bytes(facts.source) &&
              target.padded_bytes == compiled_align_up(target.count, alignment),
          "invalid selected tensor extent");
  check_zero(sample.reserved);
  check_zero(std::span(facts.name).subspan(sample.source_string_bytes));
  (void)extent_end(sample.image_offset, sample.image_padded_bytes,
                   pixels.offset + pixels.padded_bytes);
  (void)extent_end(target.offset, target.padded_bytes, labels.offset + labels.padded_bytes);
  return {locator,
          sample,
          {facts.source, sample.sample_id, sample.original_width, sample.original_height},
          {locator.shard, sample.image_offset, sample.image_useful_bytes, sample.image_padded_bytes,
           checksums.at(sample.integrity_index)},
          {locator.shard, target.offset, target.count, target.padded_bytes,
           checksums.at(sample.integrity_index + 1)},
          {locator.shard, semantics.offset, semantics.useful_bytes, semantics.padded_bytes,
           checksums.back()}};
}

Manifest::BindingError::BindingError(const char* message, Manifest&& decoded)
    : std::runtime_error(message),
      generation(decoded.control.generation),
      paths(std::move(decoded.paths)) {
}

LiveManifest::LiveManifest(fs::path root, common::io::FileHandle file, Cancellation stop)
    : root_(std::move(root)),
      file_(std::move(file)),
      snapshot_(common::io::FileSnapshot::Read(file_.get(), root_ / coordinator_name)) {
  throw_if_compiled_validation_cancelled(0, stop);
  struct stat status{};
  require(!::fstat(file_.get(), &status) && status.st_nlink == 1 &&
              !fs::is_symlink(root_ / coordinator_name),
          "tensor split must reference its unique local coordinator");
  require(snapshot_.bytes <= COMPILED_METADATA_CAPACITY && snapshot_.bytes >= width<Coordinator>(),
          "tensor coordinator length exceeds bounds");
  {
    Bytes metadata(snapshot_.bytes);
    file_.pread_all(metadata.data(), metadata.size(), 0, nullptr, stop);
    manifest_ = Manifest::decode_bytes(metadata, stop, false, &rows_);
  }
  try {
    links_.reserve(manifest_.splits.size());
    for (const auto& split : manifest_.splits) {
      const auto link = common::io::FileSnapshot::ReadSymbolicLink(path(split.split));
      require(link.has_value(), "missing or unrelated tensor split");
      links_.push_back(*link);
    }
    catalog_ = std::make_shared<const catalog::ClassCatalog>(
        decode_compiled_catalog(std::as_bytes(std::span(manifest_.catalog))));
    require_unchanged();
  } catch (const std::exception& error) {
    throw Manifest::BindingError(error.what(), std::move(manifest_));
  }
  throw_if_compiled_validation_cancelled(0, stop);
}

std::shared_ptr<const LiveManifest> LiveManifest::open(const fs::path& root, Cancellation stop) {
  throw_if_compiled_validation_cancelled(0, stop);
  const auto name = root / coordinator_name;
  common::io::FileHandle file(::open(name.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW));
  if (file.get() < 0)
    throw common::io::errno_error("open tensor coordinator", name.string());
  return std::make_shared<const LiveManifest>(root, std::move(file), stop);
}

fs::path LiveManifest::path(Split id) const {
  return root_ / (split_name(id) + ".bin");
}

void LiveManifest::require_unchanged() const {
  const auto name = root_ / coordinator_name;
  require(!fs::is_symlink(name), "aliased tensor coordinator");
  snapshot_.RequireUnchanged(file_.get(), name);
  for (const auto& split : manifest_.splits)
    require(matches(path(split.split), split.split), "tensor split link replaced");
}

Split LiveManifest::split(const fs::path& name) const {
  const auto id = split_id(name.stem().string());
  require(matches(name, id), "tensor split no longer resolves its local coordinator");
  return id;
}

bool LiveManifest::matches(const fs::path& name, Split id) const {
  const auto& member = manifest_.membership(id);
  const auto ordinal = static_cast<std::size_t>(&member - manifest_.splits.data());
  return name.filename() == path(id).filename() &&
         common::io::FileSnapshot::ReadSymbolicLink(name) == links_.at(ordinal) &&
         fs::read_symlink(name) == coordinator_name &&
         !fs::is_symlink(name.parent_path() / coordinator_name) &&
         common::io::FileSnapshot::ReadIfRegular(name) == snapshot_;
}

Object::Generation::Generation(std::shared_ptr<const LiveManifest> admitted, Cancellation stop)
    : live(std::move(admitted)) {
  const auto& manifest = live->manifest();
  const auto& c = manifest.control;
  auto remaining = COMPILED_METADATA_CAPACITY - live->snapshot().bytes;
  shards.reserve(c.shards);
  for (std::size_t i = 0; i < c.shards; ++i) {
    throw_if_compiled_validation_cancelled(0, stop);
    auto member = BlockTarget::open(manifest.paths[i], c.backend, c.object, c.generation,
                                    manifest.members[i]);
    auto index = ShardIndex::read(member, c, manifest.catalog, stop, remaining);
    require(index.header.sample_count == live->rows(i), "tensor shard population mismatch");
    remaining -= index.section(Kind::Images).offset;
    common::io::MappedByteRegion mapping;
    if (!member.raw())
      mapping = member.map_cpu();
    shards.push_back({std::move(member), std::move(index), std::move(mapping)});
  }
  throw_if_compiled_validation_cancelled(0, stop);
}

Object::Object(std::shared_ptr<const Generation> generation, const fs::path& path, Split split)
    : path_(path), generation_(std::move(generation)), split_(split) {
  project(identity_, manifest().control.checksum);
  project(std::span(identity_).subspan(width<Digest>()), split_);
}

std::shared_ptr<const Object> Object::index(std::shared_ptr<const LiveManifest> live,
                                            const fs::path& path, Cancellation stop) {
  if (!live)
    throw std::invalid_argument("missing tensor coordinator");
  throw_if_compiled_validation_cancelled(0, stop);
  const auto split = live->split(path);
  auto generation = std::make_shared<const Generation>(std::move(live), stop);
  auto result = std::shared_ptr<const Object>(new Object(std::move(generation), path, split));
  result->require_unchanged();
  return result;
}

std::shared_ptr<const Object> Object::open(const fs::path& path, Cancellation stop) {
  auto live = std::make_shared<const LiveManifest>(
      path.parent_path(), common::io::FileHandle::open_nonblocking(path), stop);
  return index(std::move(live), path, stop);
}

bool Manifest::same_attempt(const Manifest& other) const noexcept {
  if (control.backend != other.control.backend || control.object != other.control.object ||
      control.generation != other.control.generation || paths != other.paths ||
      members.size() != other.members.size())
    return false;
  for (std::size_t i = 0; i < members.size(); ++i) {
    const auto& a = members[i];
    const auto& b = other.members[i];
    if (a.shard != b.shard || a.base != b.base || a.bytes != b.bytes ||
        a.filesystem != b.filesystem || a.alignment != b.alignment)
      return false;
    if (a.header != Digest{} && b.header != Digest{} && (a.header != b.header || a.file != b.file))
      return false;
  }
  return true;
}

void Manifest::verify_rows(std::span<const ShardIndex> indexes, Cancellation stop) const {
  const auto& c = control;
  require(indexes.size() == c.shards, "tensor producer shard count mismatch");

  /// Prove consecutive rows and nonoverlapping payloads with one cursor per shard in source order.
  struct Position {
    /// Identify the next expected local row.
    std::uint64_t row{};
    /// Count aligned image bytes consumed so far.
    std::uint64_t images{};
    /// Count aligned numeric bytes consumed so far.
    std::uint64_t targets{};
    /// Count useful numeric bytes separately from their padded storage.
    std::uint64_t useful{};
  };

  std::vector<Position> positions(c.shards);
  for (const auto& split : splits) {
    std::uint32_t active{}, max_labels{}, max_instances{};
    for (std::uint32_t slot = 0; slot < split.slots; ++slot) {
      throw_if_compiled_validation_cancelled(slot, stop);
      const auto& location = locations[split.first + slot];
      require(location.shard < c.shards && location.sample_id == slot &&
                  location.split == split.split && location.status <= 1,
              "invalid tensor split locator");
      auto& position = positions[location.shard];
      const auto& index = indexes[location.shard];
      require(location.row == position.row++ && location.row < index.samples.size(),
              "duplicate or missing tensor row");
      const auto& sample = index.samples[location.row];
      const auto& record = index.sources[location.row];
      const auto& source = record.source;
      require(SourceRecord::valid_identity(source), "invalid tensor source identity");
      if (!location.status) {
        require(RowAddress(index, location.row).matches(sample, record),
                "invalid tensor source identity");
        check_zero(std::span(record.name).subspan(sample.source_string_bytes));
        const auto& target = index.targets[location.row];
        require(sample.status == 0 && sample.sample_id == slot && sample.split == split.split &&
                    !sample.image_offset && !sample.image_padded_bytes &&
                    !sample.image_useful_bytes && !sample.target_index_count && target.kind == 1 &&
                    !target.flags && !target.offset && !target.count && !target.padded_bytes &&
                    !source.instances && !source.runs && !source.joints && !source.label_bytes,
                "inactive tensor row carries payload");
        check_zero(sample.reserved);
        continue;
      }
      const auto selected = index.select(location, c);
      require(sample.original_width && sample.original_height, "tensor active row lacks geometry");
      require(selected.image.offset == index.section(Kind::Images).offset + position.images &&
                  selected.targets.offset == index.section(Kind::Targets).offset + position.targets,
              "overlapping or noncanonical tensor extents");
      position.images += selected.image.padded;
      position.targets += selected.targets.padded;
      position.useful += selected.targets.useful;
      max_labels = std::max(max_labels, source.label_bytes);
      max_instances = std::max(max_instances, static_cast<std::uint32_t>(source.instances));
      ++active;
    }
    require(active == split.images && max_labels == split.max_labels &&
                max_instances == split.max_instances,
            "tensor split counts differ");
  }
  for (std::uint32_t i = 0; i < c.shards; ++i) {
    const auto& index = indexes[i];
    const auto& position = positions[i];
    require(position.row == index.samples.size() &&
                position.images == index.section(Kind::Images).padded_bytes &&
                position.targets == index.section(Kind::Targets).padded_bytes &&
                position.useful == index.section(Kind::Targets).useful_bytes,
            "unreferenced tensor range");
  }
}

std::shared_ptr<const Object> Object::view(const fs::path& path) const {
  require_unchanged();
  return std::shared_ptr<const Object>(new Object(generation_, path, live()->split(path)));
}

bool Object::matches(const fs::path& path) const {
  return live()->matches(path, split_);
}

void Object::require_unchanged() const {
  live()->require_unchanged();
  if (path_ != live()->path(split_))
    (void)live()->split(path_);
  for (const auto& shard : generation_->shards)
    shard.file.require_unchanged();
}

Selection Object::select(std::uint64_t id) const {
  const auto& split = membership();
  if (id >= split.slots)
    throw std::out_of_range("tensor sample outside selected split");
  const auto& location = manifest().locations.at(split.first + id);
  require(location.split == split_ && location.sample_id == id,
          "tensor locator differs from selected sample");
  return shard(location.shard).index.select(location, manifest().control);
}

ImageEntry Object::entry(std::uint32_t slot) const {
  return entry(slot, membership());
}

ImageEntry Object::entry(std::uint32_t slot, const Membership& split) const {
  if (slot >= split.slots)
    throw std::out_of_range("tensor entry outside selected split");
  const auto& location = manifest().locations.at(split.first + slot);
  const auto& index = shard(location.shard).index;
  const auto& sample = index.samples.at(location.row);
  const auto& source = index.sources.at(location.row).source;
  ImageEntry entry{};
  entry.status = static_cast<ImageStatus>(location.status);
  entry.original_width = sample.original_width;
  entry.original_height = sample.original_height;
  entry.has_source_image_id = source.has_image_id;
  entry.source = source.annotation;
  entry.source_image_id = source.image_id;
  if (entry.eligible()) {
    entry.num_instances = source.instances;
    entry.num_runs = source.runs;
    entry.label_bytes = source.label_bytes;
    entry.pixel_offset = sample.image_offset;
    if (source.label_bytes)
      entry.label_offset = checked_add(index.targets.at(location.row).offset,
                                       width<NumericIdentity>(), "tensor label offset overflow");
  }
  return entry;
}

FileHeader Object::header() const {
  const auto& c = manifest().control;
  const auto& split = membership();
  const FileLayout layout{.version = kTensorVersion,
                          .num_slots = split.slots,
                          .image_stride = image_stride(c),
                          .max_label_bytes = split.max_labels,
                          .catalog_bytes = c.catalog_bytes,
                          .index_offset = c.object_bytes,
                          .total_size = c.object_bytes};
  return make_file_header(
      {split.images, c.width, c.height, 3, split.max_instances, layout.image_stride,
       static_cast<imaging::resample::ImageResizeMode>(c.resize)},
      class_catalog()->names(), layout);
}

std::span<const std::uint8_t> Object::cpu_bytes(std::uint32_t number, std::uint64_t offset,
                                                std::size_t count) const {
  const auto& selected = shard(number);
  if (!selected.mapping.address())
    throw std::runtime_error("raw tensors have no host payload view");
  (void)extent_end(offset, count, selected.mapping.mapped_bytes());
  return {static_cast<const std::uint8_t*>(selected.mapping.address()) + offset, count};
}
}  // namespace mmltk::backend::data::tensor

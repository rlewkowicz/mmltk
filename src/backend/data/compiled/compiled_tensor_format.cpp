#include "src/backend/data/compiled/compiled_tensor_format.h"
#include <algorithm>
#include <cerrno>
#include <format>
#include <iterator>
#include <sys/random.h>
#include "src/common/io/file_memory.h"
#include "src/backend/data/compiler/compile_output_options.h"
namespace mmltk::backend::data {
bool valid_compile_output(const CompileOutputOptions& output) noexcept {
 if (frameworks::reflection::validate_reflected_fields(output) || !frameworks::reflection::enum_contains(output.format) || !frameworks::reflection::enum_contains(output.backend)) return false;
 if (output.format == CompileFormat::Legacy12) return output == CompileOutputOptions{};
 if (output.destinations.empty()) return output.shards <= kDefaultTensorShards && output.backend == CompileBackend::File;
 if (output.destinations.size() != output.shards) return false;
 for (auto it = output.destinations.begin(); it != output.destinations.end(); ++it)
  if (it->empty() || it->find('\0') != std::string::npos || std::find(output.destinations.begin(), it, *it) != it) return false;
 return true;
}
namespace tensor {
Uuid new_uuid() {
 Uuid uuid{};
 for (std::size_t offset = 0; offset < uuid.size();) {
  const auto count = ::getrandom(uuid.data() + offset, uuid.size() - offset, 0);
  if (count < 0 && errno == EINTR) continue;
  if (count <= 0) throw common::io::errno_error("tensor UUID generation");
  offset += static_cast<std::size_t>(count);
 }
 uuid[6] = (uuid[6] & 15) | 64;
 uuid[8] = (uuid[8] & 63) | 128;
 return uuid;
}
std::string uuid_text(const Uuid& id) {
 std::string out;
 out.reserve(36);
 for (std::size_t i = 0; i < id.size(); ++i) {
  if (i == 4 || i == 6 || i == 8 || i == 10) out.push_back('-');
  std::format_to(std::back_inserter(out), "{:02x}", id[i]);
 }
 return out;
}
std::string split_name(Split split) {
 if (!frameworks::reflection::enum_contains(split)) throw std::invalid_argument("unknown tensor split");
 auto text = std::string(frameworks::reflection::enum_name(split));
 text.front() = static_cast<char>(text.front() + ('a' - 'A'));
 return text;
}
Split split_id(std::string_view name) {
 for (const auto& member : frameworks::reflection::enum_entries<Split>())
  if (name == split_name(member.value)) return member.value;
 throw std::invalid_argument("tensor split must be train, val or test");
}
Digest header_digest(Header header) {
 header.header_sha256 = {};
 std::array<std::uint8_t, width<Header>()> bytes{};
 project(bytes, header);
 return common::io::sha256_bytes(bytes);
}
std::size_t section_index(Kind kind) {
 if (!frameworks::reflection::enum_contains(kind)) throw std::invalid_argument("unknown tensor section");
 return static_cast<std::size_t>(kind) - 1;
}
std::size_t extent_end(std::uint64_t offset, std::uint64_t bytes, std::uint64_t limit) {
 if (offset > limit || bytes > limit - offset) throw std::out_of_range("tensor extent exceeds its region");
 return offset + bytes;
}
std::uint64_t target_bytes(const Source& source) {
 if (source.label_bytes != annotation_layout(source.instances, source.runs, source.joints).used_bytes) throw std::runtime_error("invalid tensor target extent");
 return width<NumericIdentity>() + source.label_bytes;
}
Bytes encode_semantics(const catalog::ClassCatalog& schema) {
 Bytes result;
 const auto classes = common::math::checked_cast<std::uint32_t>(schema.size(), "too many tensor classes");
 append(result, classes);
 result.resize(semantic_layout.class_offset(classes));
 for (std::uint32_t index = 0; index < classes; ++index) {
  const auto& record = schema.keypoints(index);
  const auto position = [&] { return common::math::checked_cast<std::uint32_t>(result.size(), "tensor joint table overflow"); };
  ClassJoints layout{index, static_cast<std::uint32_t>(record.horizontal_flip.size()), static_cast<std::uint32_t>(record.skeleton.size()), position()};
  for (auto flip : record.horizontal_flip) append(result, flip);
  layout.first_edge = position();
  for (const auto& edge : record.skeleton) append(result, edge);
  result.resize(compiled_align_up(result.size(), semantic_layout.sigma_stride));
  layout.first_sigma = position();
  for (auto sigma : record.oks_sigmas) append(result, sigma);
  project(std::span(result).subspan(semantic_layout.class_offset(index)), layout);
 }
 return result;
}
void encode_targets(const NumericIdentity& sample, const ImageAnnotations& annotations, std::size_t alignment, std::span<std::uint8_t> payload) {
 const auto& source = sample.source;
 if (source.instances != annotations.labels.size() || source.runs != annotations.runs.size() || source.joints != annotations.joints.size())
  throw std::invalid_argument("tensor source and target counts differ");
 const auto layout = annotation_layout(source.instances, source.runs, source.joints);
 if (payload.size() != compiled_align_up(target_bytes(source), alignment)) throw std::logic_error("tensor columns exceed planned extent");
 std::ranges::fill(payload, 0);
 project(payload, sample);
 const auto data = std::span(payload).subspan(width<NumericIdentity>());
 const auto encode = [&]<class T>(std::size_t offset, std::span<const T> values) {
  for (const auto& value : values) {
   project(data.subspan(offset), value);
   offset += width<T>();
  }
 };
 encode(0, annotations.labels);
 encode(layout.run_offset, annotations.runs);
 if (source.joints) {
  project(data.subspan(layout.joint_span_offset - width<PackedJointHeader>()), PackedJointHeader{1, source.joints});
  encode(layout.joint_span_offset, annotations.joint_spans);
  encode(layout.joint_offset, annotations.joints);
 }
}
}  // namespace tensor
}  // namespace mmltk::backend::data

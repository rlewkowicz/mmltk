// RF-DETR calibration source selection. Copyright (c) 2025 Roboflow. Apache-2.0, see NOTICE.
#include "calibration_reader.h"
#include "calibration_image.h"
#include "src/backend/data/compiler/compile_output_options.h"
#include "src/backend/data/loading/compiled_slice.h"
#include "src/backend/data/loading/compiled_slice_integrity.h"
#include "src/backend/data/loading/compiled_source_reader.h"
#include "src/backend/data/loading/compiled_transfer.h"
#include "src/backend/data/loading/data_loading_options.h"
#include "src/common/io/file_digest.h"
#include "src/common/types/cancellation_observation.h"
#include "src/frameworks/gpu/memory/device_dma_pool.h"
#include <cstddef>
#include <cstdint>
#include <cuda_runtime_api.h>
#include <exception>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <stop_token>
#include <string>
#include <vector>
#include "src/backend/ml/cuda/torch_cuda_utils.h"
#include "src/frameworks/gpu/memory/device_dma_session.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include <ATen/ATen.h>
#include "src/backend/models/rfdetr/augmentation/gpu_augment_types.h"
#include "src/backend/data/compiled/compiled_dataset.h"
#include "src/backend/data/compiled/compiled_file_utils.h"
#include "src/backend/data/compiled/compiled_object_manifest.h"
#include "src/common/io/file_memory.h"
#include "src/common/math/checked_arithmetic.h"
#include <fcntl.h>
#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstring>
#include <optional>
#include <limits>
#include <mutex>
#include <condition_variable>
#include <set>
#include <stdfloat>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>
import mmltk.common.logging.mmltk_logging;
namespace mmltk::backend::models::rfdetr::precision {
namespace {
namespace fs = std::filesystem;
using common::io::FileSnapshot;
using common::math::checked_cast;
using common::math::checked_multiply;
std::string lower_extension(const fs::path& path) {
 auto ext = path.extension().string();
 for (auto& c : ext)
  if (c >= 'A' && c <= 'Z') c += ('a' - 'A');
 return ext;
}
std::set<fs::path> directory_members(const DeploymentCalibration& request, std::stop_token stop) {
 std::set<fs::path> members;
 for (const auto& entry : fs::directory_iterator(request.path)) {
  check_calibration_stop(stop);
  const auto& path = entry.path();
  if (path.filename().string().starts_with("._")) continue;
  const auto suffix = lower_extension(path);
  if ((suffix == ".jpg" || suffix == ".jpeg" || suffix == ".webp" || suffix == ".png" || suffix == ".bmp") && entry.is_regular_file()) {
   members.insert(path);
   if (members.size() > static_cast<std::size_t>(request.image_limit)) members.erase(std::prev(members.end()));
  }
 }
 if (members.empty()) throw std::invalid_argument("no calibration images in " + request.path.string());
 return members;
}
FileSnapshot regular_snapshot(const fs::path& path) {
 const auto snapshot = FileSnapshot::ReadIfRegular(path);
 if (!snapshot) throw std::invalid_argument("calibration source is not a regular file: " + path.string());
 return *snapshot;
}
common::io::FileHandle open_snapshot(const fs::path& path, const FileSnapshot& snapshot) {
 auto file = common::io::FileHandle::open_nonblocking(path);
 snapshot.RequireUnchanged(file.get(), path);
 return file;
}
std::size_t product(std::size_t a, std::size_t b) { return checked_multiply(a, b, "calibration dimensions overflow"); }
class NpyHeader {
public:
 explicit NpyHeader(std::string_view text) : text_(text) {}
 bool token(std::string_view value) {
  const auto pos = text_.find_first_not_of(" \t\r\n");
  text_.remove_prefix(std::min(pos, text_.size()));
  if (!text_.starts_with(value)) return false;
  text_.remove_prefix(value.size());
  return true;
 }
 void expect(std::string_view value) {
  if (!token(value)) throw std::invalid_argument("invalid NumPy calibration header");
 }
 std::string_view quoted() {
  token("");
  if (text_.empty() || (text_.front() != '\'' && text_.front() != '"')) throw std::invalid_argument("expected NumPy header string");
  auto quote = text_.front();
  text_.remove_prefix(1);
  const auto n = text_.find(quote);
  if (n == text_.npos) throw std::invalid_argument("unterminated NumPy header string");
  auto result = text_.substr(0, n);
  text_.remove_prefix(n + 1);
  return result;
 }
 std::size_t extent() {
  token("");
  std::size_t value;
  const auto [end, error] = std::from_chars(text_.data(), text_.data() + text_.size(), value);
  if (error != std::errc{} || !value) throw std::invalid_argument("NumPy calibration dimensions must be positive");
  text_.remove_prefix(end - text_.data());
  return value;
 }
 bool finished() {
  token("");
  return text_.empty();
 }

private:
 std::string_view text_;
};
struct Array {
 const common::io::FileHandle& file;
 std::size_t file_size;
 std::vector<std::uint8_t> buffer;
 std::array<std::size_t, 4> shape{};
 std::size_t offset{}, bytes{};
 bool fortran{}, swap{};
 Array(const common::io::FileHandle& source, std::size_t length_bytes) : file(source), file_size(length_bytes) {
  std::array<std::uint8_t, 12> prefix{};
  if (file_size < 10) throw std::invalid_argument("short NumPy calibration file");
  file.pread_all(prefix.data(), std::min(file_size, prefix.size()), 0);
  if (std::memcmp(prefix.data(), "\x93NUMPY", 6) || prefix[6] < 1 || prefix[6] > 3 || prefix[7] != 0) throw std::invalid_argument("invalid NumPy calibration file");
  const unsigned n = prefix[6] == 1 ? 2 : 4;
  if (file_size < 8 + n) throw std::invalid_argument("short NumPy calibration header");
  std::size_t length = 0;
  for (unsigned i = 0; i < n; ++i) length |= std::size_t(prefix[8 + i]) << (8 * i);
  if (length > 10000 || length > file_size - 8 - n) throw std::invalid_argument("invalid NumPy calibration header length");
  offset = 8 + n + length;
  std::string fields(length, '\0');
  file.pread_all(fields.data(), length, 8 + n);
  NpyHeader header(fields);
  header.expect("{");
  std::set<std::string_view> keys;
  while (!header.token("}")) {
   auto key = header.quoted();
   if (!keys.insert(key).second) throw std::invalid_argument("duplicate NumPy header key");
   header.expect(":");
   if (key == "descr") {
    auto dtype = header.quoted();
    if (dtype.size() < 3 || (dtype[0] != '<' && dtype[0] != '>' && dtype[0] != '=') || dtype[1] != 'f') throw std::invalid_argument("NumPy calibration requires floating NCHW data");
    swap = dtype[0] == '>';
    const auto width = dtype.substr(2);
    if (width == "2")
     bytes = 2;
    else if (width == "4")
     bytes = 4;
    else if (width == "8")
     bytes = 8;
    else if (width == "16" && sizeof(long double) == 16)
     bytes = 16;
    else
     throw std::invalid_argument("unsupported NumPy floating dtype");
   } else if (key == "shape") {
    header.expect("(");
    for (std::size_t i = 0; i < 4; ++i) {
     if (i) header.expect(",");
     shape[i] = header.extent();
    }
    header.token(",");
    header.expect(")");
   } else if (key == "fortran_order") {
    fortran = header.token("True");
    if (!fortran) header.expect("False");
   } else
    throw std::invalid_argument("unknown NumPy header field");
   if (!header.token(",")) {
    header.expect("}");
    break;
   }
  }
  if (keys.size() != 3 || !header.finished()) throw std::invalid_argument("incomplete NumPy calibration header");
  auto required = bytes;
  for (auto extent : shape) required = product(required, extent);
  if (required > file_size - offset) throw std::invalid_argument("truncated NumPy calibration array");
 }
 template <class T>
 float value(const std::uint8_t* p) const {
  std::array<std::uint8_t, sizeof(T)> raw;
  std::memcpy(raw.data(), p, sizeof(T));
  if (swap) std::ranges::reverse(raw);
  return static_cast<float>(std::bit_cast<T>(raw));
 }
 float decode(const std::uint8_t* p) const {
  switch (bytes) {
   case 2: return value<std::float16_t>(p);
   case 4: return value<float>(p);
   case 8: return value<double>(p);
   default: return value<long double>(p);
  }
 }
 void read(std::size_t first, std::size_t real, std::span<float> output, std::stop_token stop) {
  static_assert(std::endian::native == std::endian::little);
  const auto row = shape[1] * shape[2] * shape[3];
  if (!fortran && bytes == 4 && !swap) {
   file.pread_all(output.data(), output.size_bytes(), offset + first * row * bytes);
   return;
  }
  constexpr std::size_t window = 64U * 1024;
  if (!fortran) {
   const auto capacity = std::min(window / bytes, output.size());
   buffer.resize(capacity * bytes);
   for (std::size_t begin = 0; begin < output.size();) {
    check_calibration_stop(stop);
    const auto count = std::min(capacity, output.size() - begin);
    file.pread_all(buffer.data(), count * bytes, offset + (first * row + begin) * bytes);
    for (std::size_t i = 0; i < count; ++i) output[begin + i] = decode(buffer.data() + i * bytes);
    begin += count;
   }
   return;
  }
  // A Fortran position contains one contiguous run of the selected samples.
  // Only combine runs when the intervening gap costs at most one useful run.
  const auto run = real * bytes, stride = shape[0] * bytes;
  const auto positions = stride - run <= run && run < window ? std::min(row, 1 + (window - run) / stride) : 1;
  buffer.resize((positions - 1) * stride + run);
  for (std::size_t begin = 0; begin < row;) {
   check_calibration_stop(stop);
   const auto count = std::min(positions, row - begin);
   file.pread_all(buffer.data(), (count - 1) * stride + run, offset + begin * stride + first * bytes);
   for (std::size_t i = 0; i < count; ++i) {
    const auto position = begin + i, c = position % shape[1], yx = position / shape[1];
    const auto destination = (c * shape[2] + yx % shape[2]) * shape[3] + yx / shape[2];
    for (std::size_t n = 0; n < real; ++n) output[n * row + destination] = decode(buffer.data() + i * stride + n * bytes);
   }
   begin += count;
  }
 }
};
}  // namespace
namespace {
struct CalibrationSelection {
 DeploymentCalibration request;
 std::int64_t channels, height, width;
 std::map<fs::path, FileSnapshot> files;
 bool operator==(const CalibrationSelection&) const = default;
};
struct CalibrationProof {
 CalibrationSelection selection;
 std::condition_variable_any changed;
 std::optional<DeploymentArtifactFact> fact;
 bool hashing = false;
 explicit CalibrationProof(CalibrationSelection value) : selection(std::move(value)) {}
};
}  // namespace
struct CalibrationReader::State {
 AdmittedDeploymentInput input;
 std::map<fs::path, FileSnapshot> files;
 std::vector<fs::path> images;
 std::vector<std::uint32_t> slots;
 std::vector<data::CompiledImageRead> reads;
 common::io::FileHandle file;
 std::optional<Array> array;
 std::optional<data::CompiledDataset> compiled;
 std::unique_ptr<data::CompiledSourceReader> reader;
 int reader_device = -1;
 cudaStream_t stream{};
 frameworks::gpu::DeviceDmaPool* pool{};
 const common::io::FileHandle& source_file() const noexcept { return compiled ? compiled->file() : file; }
 std::optional<CalibrationImageDecoder> decoder;
 std::vector<std::uint8_t> encoded;
 std::size_t rows{}, elements{}, batch_elements{}, reported_rows{};
 std::optional<DeploymentArtifactFact> fact;
 std::shared_ptr<const CalibrationProof> proof_generation;
 explicit State(const AdmittedDeploymentInput& selected, std::stop_token stop) : input(selected) {
  check_calibration_stop(stop);
  if (!input.calibration || input.graph_batch <= 0 || input.channels <= 0 || input.height <= 0 || input.width <= 0) throw std::invalid_argument("calibration requires admitted static input");
  auto& request = *input.calibration;
  if (request.image_limit <= 0) throw std::invalid_argument("calibration limit must be positive");
  request.path = fs::absolute(request.path);
  elements = product(input.channels, product(input.height, input.width));
  batch_elements = product(input.graph_batch, elements);
  product(batch_elements, sizeof(float));
  if (request.source == CalibrationSource::ImageDirectory) {
   if (input.channels != 1 && input.channels != 3) throw std::invalid_argument("unsupported calibration image channels");
   static_cast<void>(checked_cast<std::uint32_t>(input.height, "image height overflow"));
   static_cast<void>(checked_cast<std::uint32_t>(input.width, "image width overflow"));
   auto paths = directory_members(request, stop);
   images.assign(paths.begin(), paths.end());
   for (auto& path : images) {
    check_calibration_stop(stop);
    files.emplace(path, regular_snapshot(path));
   }
   rows = images.size();
   decoder.emplace();
  } else {
   const auto snapshot = regular_snapshot(request.path);
   file = open_snapshot(request.path, snapshot);
   files.emplace(request.path, snapshot);
   if (request.source == CalibrationSource::NormalizedArray) {
    if (lower_extension(request.path) != ".npy") throw std::invalid_argument("normalized calibration file must be .npy");
    array.emplace(file, snapshot.bytes);
    if (array->shape[1] != std::size_t(input.channels) || array->shape[2] != std::size_t(input.height) || array->shape[3] != std::size_t(input.width))
     throw std::invalid_argument("NumPy calibration shape or source disagrees with admission");
    rows = array->shape[0];
   } else if (request.source == CalibrationSource::CompiledDataset) {
    struct Observation {
     std::stop_token token;
     // Admission is synchronous here. Translate only an observed stop.
     mutable bool observed{};
     bool cancelled() const noexcept {
      if (token.stop_requested()) observed = true;
      return observed;
     }
    } observation{stop};
    try {
     const auto cancellation = common::concurrency::CancellationObservation::Borrow(observation);
     compiled = data::CompiledDataset::open(data::CompiledFile(request.path, std::move(file), cancellation), data::CompiledDataset::AccessPattern::Random, {.cancellation = cancellation});
    } catch (const std::runtime_error&) {
     if (observation.observed) throw CalibrationCancelled{};
     throw;
    }
    compiled->require_matching_path(request.path);
    if (const auto& object = compiled->object()) {
     const auto& manifest = object->manifest();
     for (std::size_t i = 0; i < manifest.members.size(); ++i)
      if (manifest.control.backend == data::CompileBackend::File) files.emplace(manifest.paths[i], manifest.members[i].file);
    }
    const auto& header = compiled->header();
    if (input.height > std::numeric_limits<int>::max() || input.width > std::numeric_limits<int>::max()) throw std::invalid_argument("compiled calibration exceeds GPU kernel dimensions");
    if (header.channels != 3 || input.channels != 3 || header.image_height != input.height || header.image_width != input.width)
     throw std::invalid_argument("compiled calibration geometry disagrees with model");
    for (std::uint32_t slot = 0; slot < compiled->slot_count(); ++slot) {
     check_calibration_stop(stop);
     if (!compiled->eligible(slot)) continue;
     slots.push_back(slot);
     if (slots.size() == std::size_t(request.image_limit)) break;
    }
    if (header.image_stride != elements * sizeof(float)) throw std::invalid_argument("compiled calibration stride disagrees with model");
    reads.reserve(std::min(slots.size(), std::size_t(input.graph_batch)));
    rows = slots.size();
   } else
    throw std::invalid_argument("unresolved calibration source");
   snapshot.RequireUnchanged(source_file().get(), request.path);
  }
  if (!rows) throw std::invalid_argument("calibration source contains no eligible images");
  if (rows < 32) common::logging::warn([&](auto& log) { log.warn("RF-DETR calibration has {} selected samples in {}", rows, request.path.string()); });
 }
};
CalibrationReader::CalibrationReader(const AdmittedDeploymentInput& input, std::stop_token stop, std::optional<int> device, cudaStream_t stream) : state_(std::make_unique<State>(input, stop)) {
 require_sources_unchanged(stop);
 if (state_->compiled && device) (void)compiled_reader(*device, stream, stop);
}
CalibrationReader::~CalibrationReader() = default;
std::size_t CalibrationReader::size() const noexcept { return state_->rows; }
std::size_t CalibrationReader::batch_elements() const noexcept { return state_->batch_elements; }
const AdmittedDeploymentInput& CalibrationReader::input() const noexcept { return state_->input; }
const std::map<fs::path, FileSnapshot>& CalibrationReader::source_files() const noexcept { return state_->files; }
const data::CompiledDataset* CalibrationReader::compiled_source() const noexcept { return state_->compiled ? &*state_->compiled : nullptr; }
data::CompiledSourceReader& CalibrationReader::compiled_reader(int device, cudaStream_t stream, std::stop_token stop) {
 auto& state = *state_;
 if (!state.compiled) throw std::logic_error("compiled calibration was not selected");
 if (state.reader && state.reader_device != device) throw std::invalid_argument("compiled calibration device changed");
 if (state.reader && state.stream != stream) throw std::invalid_argument("compiled calibration stream changed");
 check_calibration_stop(stop);
 const ml::cuda::TorchCudaDeviceGuard guard(ml::cuda::checked_device_index(device));
 int actual = -1;
 frameworks::gpu::ensure_cuda_ok(cudaStreamGetDevice(stream, &actual), "calibration source stream device");
 if (actual != device) throw std::invalid_argument("compiled calibration stream/device mismatch");
 auto* pool = frameworks::gpu::DeviceDmaSession::Application().Find(device);
 if (!pool || !pool->available() || !pool->current_context()) throw std::runtime_error("calibration device has no matching application source context");
 if (!state.reader) {
  const auto loading = data::data_loading_options(state.input.calibration->source_transfer);
  try {
   state.reader = std::make_unique<data::CompiledSourceReader>(*state.compiled, *pool, loading, data::DiskQueue{}, stop);
  } catch (const data::ReadCancelled&) { throw CalibrationCancelled{}; }
  state.reader_device = device;
  state.stream = stream;
  state.pool = pool;
 }
 state.reader->require_available();
 return *state.reader;
}
std::span<const std::uint32_t> CalibrationReader::compiled_slots() const noexcept { return state_->slots; }
namespace {
void verify_selection(const DeploymentCalibration& request, const std::vector<fs::path>& images, const std::map<fs::path, FileSnapshot>& files, std::stop_token stop) {
 check_calibration_stop(stop);
 if (!images.empty() && !std::ranges::equal(directory_members(request, stop), images)) throw std::runtime_error("calibration directory selection changed");
 for (const auto& [path, snapshot] : files) {
  check_calibration_stop(stop);
  snapshot.RequireUnchanged(path);
 }
}
}  // namespace
void CalibrationReader::require_sources_unchanged(std::stop_token stop) const {
 verify_selection(*state_->input.calibration, state_->images, state_->files, stop);
 if (state_->compiled && state_->compiled->object()) state_->compiled->object()->require_unchanged();
}
std::function<void(std::stop_token)> CalibrationReader::source_verifier() const {
 return [request = *state_->input.calibration, images = state_->images, files = state_->files, proof = state_->proof_generation, object = state_->compiled ? state_->compiled->object() : nullptr](
         std::stop_token stop) {
  static_cast<void>(proof);  // retain the immutable selection digest for later preparation on this source.
  verify_selection(request, images, files, stop);
  if (object) object->require_unchanged();
 };
}
void CalibrationReader::require_live_admission(std::stop_token stop) {
 auto& state = *state_;
 check_calibration_stop(stop);
 if (!state.compiled) return;
 if (state.reader)
  (void)compiled_reader(state.reader_device, state.stream, stop);
 else if (state.input.calibration->source_transfer == data::SourceTransfer::DmaRequired)
  throw std::runtime_error("required DMA calibration needs an explicit execution device");
}
DeploymentArtifactFact CalibrationReader::deployment_fact(std::stop_token stop) {
 auto& state = *state_;
 const auto verify = [&] {
  require_sources_unchanged(stop);
  require_live_admission(stop);
 };
 verify();
 auto* direct = state.reader && state.reader->actual() == data::SourceTransfer::DmaRequired ? state.reader.get() : nullptr;
 if (state.fact) return *state.fact;
 common::io::Sha256Hasher hash;
 data::CalibrationPrefix prefix{};
 const auto update = [&](std::span<const std::uint8_t> bytes) {
  if (!direct) {
   hash.Update(bytes);
   return;
  }
  if (bytes.size() > sizeof(prefix.bytes) - prefix.count) throw std::logic_error("calibration metadata exceeds CUDA argument");
  std::ranges::copy(bytes, prefix.bytes + prefix.count);
  prefix.count += static_cast<unsigned>(bytes.size());
 };
 const auto number = [&](std::uint64_t value) {
  std::array<std::uint8_t, 8> bytes{};
  for (auto& byte : bytes) {
   byte = static_cast<std::uint8_t>(value);
   value >>= 8;
  }
  update(bytes);
 };
 const auto text = [&](std::string_view value) {
  number(value.size());
  update({reinterpret_cast<const std::uint8_t*>(value.data()), value.size()});
 };
 const std::string preprocessing = state.compiled ? "compiled-unit-rgb-imagenet-v1" : state.array ? "normalized-floating-nchw-v1" : "upright-half-pixel-imagenet-v1";
 text(preprocessing);
 number(state.input.width);
 number(state.input.height);
 number(state.input.channels);
 number(state.rows);
 // Retain the most recent immutable selection across independent Export and Live workers.
 // Directory membership has already been checked. New paths or any changed inode bypass reuse.
 static std::mutex proof_mutex;
 static std::vector<std::weak_ptr<CalibrationProof>> active;
 static std::shared_ptr<CalibrationProof> recent;
 CalibrationSelection selection{*state.input.calibration, state.input.channels, state.input.height, state.input.width, state.files};
 std::shared_ptr<CalibrationProof> generation;
 {
  std::unique_lock lock(proof_mutex);
  std::erase_if(active, [](const auto& entry) { return entry.expired(); });
  for (const auto& entry : active) {
   if (auto candidate = entry.lock(); candidate && candidate->selection == selection) {
    generation = std::move(candidate);
    break;
   }
  }
  if (!generation) {
   generation = std::make_shared<CalibrationProof>(std::move(selection));
   active.emplace_back(generation);
  }
  if (!generation->changed.wait(lock, stop, [&] { return !generation->hashing; })) throw CalibrationCancelled{};
  check_calibration_stop(stop);
  state.proof_generation = generation;
  if (generation->fact) {
   lock.unlock();
   verify();
   state.fact = generation->fact;
   return *state.fact;
  }
  generation->hashing = true;
 }
 struct HashClaim {
  CalibrationProof& owner;
  std::mutex& mutex;
  ~HashClaim() {
   {
    std::lock_guard lock(mutex);
    owner.hashing = false;
   }
   owner.changed.notify_all();
  }
 } claim{*generation, proof_mutex};
 verify();
 std::vector<std::uint8_t> buffer;
 const auto hash_span = [&](const auto& file, std::uint64_t offset, std::uint64_t bytes) {
  number(bytes);
  while (bytes) {
   check_calibration_stop(stop);
   const auto count = std::min<std::uint64_t>(bytes, 1U << 20);
   buffer.resize(count);
   if constexpr (requires { file.read(offset, std::span(buffer)); })
    file.read(offset, buffer);
   else
    file.pread_all(buffer.data(), count, offset);
   hash.Update(buffer);
   bytes -= count;
   offset += count;
  }
 };
 common::io::Sha256Digest digest{};
 if (state.compiled) {
  const auto& dataset = *state.compiled;
  number(static_cast<std::uint64_t>(dataset.header().resize_mode));
  const auto append_metadata = [&](std::uint32_t slot) {
   const auto& entry = dataset.image_entry(slot);
   number(slot);
   number(entry.has_source_image_id);
   number(entry.source_image_id);
   number(static_cast<std::uint64_t>(entry.source));
   number(entry.original_width);
   number(entry.original_height);
  };
  if (direct) {
   const auto stream = state.stream;
   const ml::cuda::TorchCudaStreamGuard guard(ml::cuda::getStreamFromExternal(stream, ml::cuda::checked_device_index(state.reader_device)));
   struct HashStorage {
    at::Tensor bytes;
    common::io::Sha256Digest result{};
   };
   frameworks::gpu::TerminalCudaRetirementOwner retirement{1};
   auto lease = frameworks::gpu::ReserveTerminalCudaLease(retirement);
   auto storage = std::make_shared<HashStorage>();
   storage->bytes = at::empty({static_cast<std::int64_t>(sizeof(data::CalibrationHash))}, at::TensorOptions().dtype(at::kByte).device(ml::cuda::cuda_device(state.reader_device)));
   auto* result = reinterpret_cast<data::CalibrationHash*>(storage->bytes.data_ptr());
   try {
    direct->images(state.slots, stream, [&](std::size_t row, const data::CompiledSlice& image) {
     check_calibration_stop(stop);
     append_metadata(state.slots[row]);
     number(image.bytes);
     frameworks::gpu::ensure_cuda_ok(data::append_calibration(result, prefix, image, row == 0, row + 1 == state.slots.size(), stream), "GPU calibration SHA-256");
     prefix.count = 0;
    }, stop);
    frameworks::gpu::ensure_cuda_ok(cudaMemcpyAsync(storage->result.data(), result->digest, digest.size(), cudaMemcpyDeviceToHost, stream), "calibration digest result");
    frameworks::gpu::ensure_cuda_ok(cudaStreamSynchronize(stream), "calibration digest completion");
   } catch (...) {
    const auto failure = std::current_exception();
    const auto status = cudaStreamSynchronize(stream);
    if (status != cudaSuccess) {
     state.pool->Quarantine(status);
     std::move(lease).Install(frameworks::gpu::TerminalCudaCustody::Share(std::move(storage)), status);
    }
    try {
     std::rethrow_exception(failure);
    } catch (const data::ReadCancelled&) {
     frameworks::gpu::ensure_cuda_ok(status, "retire cancelled calibration digest");
     throw CalibrationCancelled{};
    } catch (const CalibrationCancelled&) {
     frameworks::gpu::ensure_cuda_ok(status, "retire cancelled calibration digest");
     throw;
    }
   }
   digest = storage->result;
  } else
   for (auto slot : state.slots) {
    append_metadata(slot);
    if (const auto& object = dataset.object()) {
     const auto image = object->select(slot).image;
     const auto& member = object->shard(image.shard).file;
     member.require_unchanged();
     hash_span(member, image.offset, image.useful);
     member.require_unchanged();
    } else
     hash_span(dataset.file(), dataset.pixel_offset(slot), dataset.header().image_stride);
   }
 } else if (state.array) {
  // Include the header (dtype, order and geometry) and exactly the selected NCHW storage.
  hash_span(state.file, 0, state.array->offset + state.rows * state.elements * state.array->bytes);
 } else {
  for (const auto& path : state.images) {
   const auto& snapshot = state.files.at(path);
   const auto file = open_snapshot(path, snapshot);
   text(path.filename().string());
   hash_span(file, 0, snapshot.bytes);
   snapshot.RequireUnchanged(file.get(), path);
  }
 }
 verify();
 state.fact = DeploymentArtifactFact{1, DeploymentPrecision::MixedInt8Float16, std::string(kDeploymentRecipe), common::io::sha256_hex(direct ? digest : hash.Finish()), preprocessing, state.rows};
 {
  std::lock_guard lock(proof_mutex);
  generation->fact = state.fact;
  recent = generation;
 }
 return *state.fact;
}
std::size_t CalibrationReader::read_batch(std::size_t first, std::span<float> output, std::stop_token stop) {
 auto& s = *state_;
 if (first >= s.rows || output.size() != batch_elements()) throw std::invalid_argument("invalid calibration batch extent");
 const auto count = std::min(std::size_t(s.input.graph_batch), s.rows - first);
 if (!s.decoder) s.files.at(s.input.calibration->path).RequireUnchanged(s.source_file().get(), s.input.calibration->path);
 check_calibration_stop(stop);
 if (s.array) s.array->read(first, count, output.first(count * s.elements), stop);
 if (s.compiled) {
  s.reads.clear();
  for (std::size_t n = 0; n < count; ++n) s.reads.push_back({s.slots[first + n], n * s.elements * sizeof(float)});
  auto gather = s.compiled->used_ranges(s.reads);
  auto bytes = std::as_writable_bytes(output.first(count * s.elements));
  while (auto range = gather.next()) {
   check_calibration_stop(stop);
   if (range->destination_offset > bytes.size() || range->bytes > bytes.size() - range->destination_offset) throw std::out_of_range("compiled calibration gather exceeds batch storage");
   if (const auto& object = s.compiled->object()) {
    const auto& member = object->shard(range->shard).file;
    member.require_unchanged();
    auto destination = bytes.subspan(range->destination_offset, range->bytes);
    member.read(range->source_offset, {reinterpret_cast<std::uint8_t*>(destination.data()), destination.size()}, {});
    member.require_unchanged();
   } else
    s.compiled->file().pread_all(bytes.data() + range->destination_offset, range->bytes, range->source_offset);
  }
 }
 for (std::size_t i = 0; i < count; ++i) {
  check_calibration_stop(stop);
  auto destination = output.subspan(i * s.elements, s.elements);
  const auto ordinal = first + i;
  if (s.decoder) {
   const auto& path = s.images[ordinal];
   const auto& snapshot = s.files.at(path);
   const auto file = open_snapshot(path, snapshot);
   s.encoded.resize(checked_cast<std::size_t>(snapshot.bytes, "calibration image too large"));
   file.pread_all(s.encoded.data(), s.encoded.size(), 0);
   try {
    s.decoder->read(s.encoded, static_cast<int>(s.input.channels), static_cast<std::uint32_t>(s.input.width), static_cast<std::uint32_t>(s.input.height), destination);
   } catch (const std::exception& e) { throw std::runtime_error("calibration image " + path.string() + ": " + e.what()); }
   snapshot.RequireUnchanged(file.get(), path);
  }
  if (!std::ranges::all_of(destination, [](float value) { return std::isfinite(value); }))
   throw std::invalid_argument("nonfinite calibration sample " + std::to_string(ordinal) + " in " + s.input.calibration->path.string());
  if (s.array)
   common::logging::warn([&](auto& log) {
    if (ordinal < s.reported_rows) return;
    s.reported_rows = ordinal + 1;
    constexpr float slack = 1.F / std::ranges::min(kModelRgbStd);
    constexpr auto bounds = [] {
     std::array<float, 2> result{};
     for (int c = 0; c < 3; ++c) {
      result[0] = std::min(result[0], -kModelRgbMean[c] / kModelRgbStd[c]);
      result[1] = std::max(result[1], (1.F - kModelRgbMean[c]) / kModelRgbStd[c]);
     }
     return result;
    }();
    const auto [minimum, maximum] = std::ranges::minmax(destination);
    if (minimum < bounds[0] - slack || maximum > bounds[1] + slack)
     log.warn("RF-DETR normalized calibration sample {} in {} spans [{}, {}]", ordinal, s.input.calibration->path.string(), minimum, maximum);
   });
 }
 if (!s.decoder) s.files.at(s.input.calibration->path).RequireUnchanged(s.source_file().get(), s.input.calibration->path);
 for (auto i = count; i < std::size_t(s.input.graph_batch); ++i) std::copy_n(output.data() + (count - 1) * s.elements, s.elements, output.data() + i * s.elements);
 return count;
}
}  // namespace mmltk::backend::models::rfdetr::precision

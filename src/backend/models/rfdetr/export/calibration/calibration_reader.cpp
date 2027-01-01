// RF-DETR calibration source selection. Copyright (c) 2025 Roboflow. Apache-2.0, see NOTICE.
#include "calibration_reader.h"
#include "calibration_image.h"
#include "backend/data/compiler/compile_output_options.h"
#include "backend/data/loading/compiled_slice.h"
#include "backend/data/loading/compiled_slice_integrity.h"
#include "backend/data/loading/compiled_source_reader.h"
#include "backend/data/loading/compiled_transfer.h"
#include "backend/data/loading/data_loading_options.h"
#include "common/io/file_digest.h"
#include "common/types/cancellation_observation.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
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
#include "backend/ml/cuda/torch_cuda_utils.h"
#include "frameworks/gpu/memory/device_dma_session.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include <ATen/ATen.h>
#include "backend/models/rfdetr/augmentation/gpu_augment_types.h"
#include "backend/data/compiled/compiled_dataset.h"
#include "backend/data/compiled/compiled_file_utils.h"
#include "backend/data/compiled/compiled_object_manifest.h"
#include "common/io/file_memory.h"
#include "common/math/checked_arithmetic.h"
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
/// Filesystem operations used to resolve and verify calibration sources.
namespace fs = std::filesystem;
/// Captures file identity and metadata for change detection.
using common::io::FileSnapshot;
/// Rejects dimensions that do not fit the decoder's integer types.
using common::math::checked_cast;
/// Checks byte and element count products for overflow.
using common::math::checked_multiply;

/// Normalizes file extensions for case-insensitive source selection.
std::string lower_extension(const fs::path& path) {
  auto ext = path.extension().string();
  for (auto& c : ext)
    if (c >= 'A' && c <= 'Z')
      c += ('a' - 'A');
  return ext;
}

/// Takes the first supported regular images in lexical order up to the limit, skipping AppleDouble
/// files and rejecting an empty selection.
std::set<fs::path> directory_members(const DeploymentCalibration& request, std::stop_token stop) {
  std::set<fs::path> members;
  for (const auto& entry : fs::directory_iterator(request.path)) {
    check_calibration_stop(stop);
    const auto& path = entry.path();
    if (path.filename().string().starts_with("._"))
      continue;
    const auto suffix = lower_extension(path);
    if ((suffix == ".jpg" || suffix == ".jpeg" || suffix == ".webp" || suffix == ".png" ||
         suffix == ".bmp") &&
        entry.is_regular_file()) {
      members.insert(path);
      if (members.size() > static_cast<std::size_t>(request.image_limit))
        members.erase(std::prev(members.end()));
    }
  }
  if (members.empty())
    throw std::invalid_argument("no calibration images in " + request.path.string());
  return members;
}

/// Captures metadata for an existing regular source or throws.
FileSnapshot regular_snapshot(const fs::path& path) {
  const auto snapshot = FileSnapshot::ReadIfRegular(path);
  if (!snapshot)
    throw std::invalid_argument("calibration source is not a regular file: " + path.string());
  return *snapshot;
}

/// Opens a source without blocking and verifies its descriptor against the admitted snapshot.
common::io::FileHandle open_snapshot(const fs::path& path, const FileSnapshot& snapshot) {
  auto file = common::io::FileHandle::open_nonblocking(path);
  snapshot.RequireUnchanged(file.get(), path);
  return file;
}

/// Multiplies calibration extents with overflow detection.
std::size_t product(std::size_t a, std::size_t b) {
  return checked_multiply(a, b, "calibration dimensions overflow");
}

/// Consumes the supported NumPy header grammar from a borrowed string.
class NpyHeader {
public:
  /// Starts parsing at the beginning of the caller's header bytes.
  explicit NpyHeader(std::string_view text) : text_(text) {}

  /// Skips whitespace and consumes the requested prefix if present.
  bool token(std::string_view value) {
    const auto pos = text_.find_first_not_of(" \t\r\n");
    text_.remove_prefix(std::min(pos, text_.size()));
    if (!text_.starts_with(value))
      return false;
    text_.remove_prefix(value.size());
    return true;
  }

  /// Rejects a missing mandatory token.
  void expect(std::string_view value) {
    if (!token(value))
      throw std::invalid_argument("invalid NumPy calibration header");
  }

  /// Returns the contents of a matching single- or double-quoted header string.
  std::string_view quoted() {
    token("");
    if (text_.empty() || (text_.front() != '\'' && text_.front() != '"'))
      throw std::invalid_argument("expected NumPy header string");
    auto quote = text_.front();
    text_.remove_prefix(1);
    const auto n = text_.find(quote);
    if (n == text_.npos)
      throw std::invalid_argument("unterminated NumPy header string");
    auto result = text_.substr(0, n);
    text_.remove_prefix(n + 1);
    return result;
  }

  /// Parses a positive array dimension and advances past its digits.
  std::size_t extent() {
    token("");
    std::size_t value;
    const auto [end, error] = std::from_chars(text_.data(), text_.data() + text_.size(), value);
    if (error != std::errc{} || !value)
      throw std::invalid_argument("NumPy calibration dimensions must be positive");
    text_.remove_prefix(end - text_.data());
    return value;
  }

  /// Checks that only whitespace remains in the header.
  bool finished() {
    token("");
    return text_.empty();
  }

private:
  /// Unconsumed suffix of the original header.
  std::string_view text_;
};

/// Reads floating-point NumPy arrays in logical NCHW order from either row-major or column-major
/// storage.
struct Array {
  /// Borrows the reader's open array descriptor.
  const common::io::FileHandle& file;
  /// Snapshot length used to detect truncated payloads.
  std::size_t file_size;
  /// Reusable conversion window for strided or non-native array data.
  std::vector<std::uint8_t> buffer;
  /// Sample, channel, height and width extents in logical order.
  std::array<std::size_t, 4> shape{};
  /// Byte position of the first scalar after the header.
  std::size_t offset{};
  /// Stored width of each floating-point element in bytes.
  std::size_t bytes{};
  /// Indicates column-major storage with samples contiguous within each position.
  bool fortran{};
  /// Reverses scalar bytes when the file's order differs from native order.
  bool swap{};

  /// Validates the NumPy header, shape, scalar type and payload bounds before reading samples.
  Array(const common::io::FileHandle& source, std::size_t length_bytes)
      : file(source), file_size(length_bytes) {
    std::array<std::uint8_t, 12> prefix{};
    if (file_size < 10)
      throw std::invalid_argument("short NumPy calibration file");
    file.pread_all(prefix.data(), std::min(file_size, prefix.size()), 0);
    if (std::memcmp(prefix.data(), "\x93NUMPY", 6) || prefix[6] < 1 || prefix[6] > 3 ||
        prefix[7] != 0)
      throw std::invalid_argument("invalid NumPy calibration file");
    const unsigned n = prefix[6] == 1 ? 2 : 4;
    if (file_size < 8 + n)
      throw std::invalid_argument("short NumPy calibration header");
    std::size_t length = 0;
    for (unsigned i = 0; i < n; ++i)
      length |= std::size_t(prefix[8 + i]) << (8 * i);
    if (length > 10000 || length > file_size - 8 - n)
      throw std::invalid_argument("invalid NumPy calibration header length");
    offset = 8 + n + length;
    std::string fields(length, '\0');
    file.pread_all(fields.data(), length, 8 + n);
    NpyHeader header(fields);
    header.expect("{");
    std::set<std::string_view> keys;
    while (!header.token("}")) {
      auto key = header.quoted();
      if (!keys.insert(key).second)
        throw std::invalid_argument("duplicate NumPy header key");
      header.expect(":");
      if (key == "descr") {
        auto dtype = header.quoted();
        if (dtype.size() < 3 || (dtype[0] != '<' && dtype[0] != '>' && dtype[0] != '=') ||
            dtype[1] != 'f')
          throw std::invalid_argument("NumPy calibration requires floating NCHW data");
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
          if (i)
            header.expect(",");
          shape[i] = header.extent();
        }
        header.token(",");
        header.expect(")");
      } else if (key == "fortran_order") {
        fortran = header.token("True");
        if (!fortran)
          header.expect("False");
      } else
        throw std::invalid_argument("unknown NumPy header field");
      if (!header.token(",")) {
        header.expect("}");
        break;
      }
    }
    if (keys.size() != 3 || !header.finished())
      throw std::invalid_argument("incomplete NumPy calibration header");
    auto required = bytes;
    for (auto extent : shape)
      required = product(required, extent);
    if (required > file_size - offset)
      throw std::invalid_argument("truncated NumPy calibration array");
  }

  /// Copies a possibly unaligned scalar, adjusts byte order and converts it to float.
  template <class T>
  float value(const std::uint8_t* p) const {
    std::array<std::uint8_t, sizeof(T)> raw;
    std::memcpy(raw.data(), p, sizeof(T));
    if (swap)
      std::ranges::reverse(raw);
    return static_cast<float>(std::bit_cast<T>(raw));
  }

  /// Dispatches conversion according to the admitted floating-point width.
  float decode(const std::uint8_t* p) const {
    switch (bytes) {
      case 2:
        return value<std::float16_t>(p);
      case 4:
        return value<float>(p);
      case 8:
        return value<double>(p);
      default:
        return value<long double>(p);
    }
  }

  /// Reads real samples into contiguous planar floats, transposing Fortran storage and checking
  /// cancellation during conversion.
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
        for (std::size_t i = 0; i < count; ++i)
          output[begin + i] = decode(buffer.data() + i * bytes);
        begin += count;
      }
      return;
    }
    // A Fortran position contains one contiguous run of the selected samples.
    // Only combine runs when the intervening gap costs at most one useful run.
    const auto run = real * bytes, stride = shape[0] * bytes;
    const auto positions =
        stride - run <= run && run < window ? std::min(row, 1 + (window - run) / stride) : 1;
    buffer.resize((positions - 1) * stride + run);
    for (std::size_t begin = 0; begin < row;) {
      check_calibration_stop(stop);
      const auto count = std::min(positions, row - begin);
      file.pread_all(buffer.data(), (count - 1) * stride + run,
                     offset + begin * stride + first * bytes);
      for (std::size_t i = 0; i < count; ++i) {
        const auto position = begin + i, c = position % shape[1], yx = position / shape[1];
        const auto destination = (c * shape[2] + yx % shape[2]) * shape[3] + yx / shape[2];
        for (std::size_t n = 0; n < real; ++n)
          output[n * row + destination] = decode(buffer.data() + i * stride + n * bytes);
      }
      begin += count;
    }
  }
};
}  // namespace

namespace {
/// Freezes the admitted input and source identities used to select logical calibration rows.
struct CalibrationSelection {
  /// Copies the admitted request before resolving source paths.
  explicit CalibrationSelection(const AdmittedDeploymentInput& admitted) : input(admitted) {}

  /// Geometry and calibration request with the resolved source path.
  AdmittedDeploymentInput input;
  /// Snapshots for all selected sources and file-backed dependencies.
  std::map<fs::path, FileSnapshot> files;
  /// Deterministic directory sample order retained for verification and reading.
  std::vector<fs::path> images;

  /// Compares logical selection and geometry independently of execution batch size and task.
  bool matches(const CalibrationSelection& other) const {
    // The batch size and task affect execution, but do not change the selected logical rows.
    return input.calibration == other.input.calibration && input.channels == other.input.channels &&
           input.height == other.input.height && input.width == other.input.width &&
           files == other.files;
  }

  /// Rechecks directory membership, source snapshots and any supplied pixel object with
  /// cancellation support.
  void verify(const data::tensor::Object* pixels, std::stop_token stop) const {
    check_calibration_stop(stop);
    if (!images.empty() && !std::ranges::equal(directory_members(*input.calibration, stop), images))
      throw std::runtime_error("calibration directory selection changed");
    for (const auto& [path, snapshot] : files) {
      check_calibration_stop(stop);
      snapshot.RequireUnchanged(path);
    }
    if (pixels)
      pixels->require_unchanged();
  }

  /// Lends the verified file and size to a consumer, then rechecks the open source.
  void read_image(const fs::path& path, const auto& consume) const {
    const auto& snapshot = files.at(path);
    const auto file = open_snapshot(path, snapshot);
    consume(file, snapshot.bytes);
    snapshot.RequireUnchanged(file.get(), path);
  }
};

/// Shares the result of computing deployment identity for one stable selection.
struct CalibrationProof {
  /// Immutable selection for which a content fact may be reused.
  std::shared_ptr<const CalibrationSelection> selection;
  /// Wakes cancellable waiters when the active computation ends.
  std::condition_variable_any changed;
  /// Content identity available after successful publication.
  std::optional<DeploymentArtifactFact> fact;
  /// Excludes concurrent computation for the same selection.
  bool hashing = false;

  /// Starts a generation with a selection and no published fact.
  explicit CalibrationProof(std::shared_ptr<const CalibrationSelection> value)
      : selection(std::move(value)) {}
};

/// Coordinates one active content computation per matching selection and permits retry after
/// failure.
class HashClaim final {
public:
  /// Joins a matching generation or creates one, waiting with cancellation for the right to
  /// compute.
  explicit HashClaim(const std::shared_ptr<const CalibrationSelection>& selection,
                     std::stop_token stop) {
    std::unique_lock lock(mutex_);
    std::erase_if(active_, [](const auto& entry) { return entry.expired(); });
    for (const auto& entry : active_) {
      if (auto candidate = entry.lock(); candidate && candidate->selection->matches(*selection)) {
        generation_ = std::move(candidate);
        break;
      }
    }
    if (!generation_) {
      generation_ = std::make_shared<CalibrationProof>(selection);
      active_.emplace_back(generation_);
    }
    if (!generation_->changed.wait(lock, stop, [&] { return !generation_->hashing; }))
      throw CalibrationCancelled{};
    check_calibration_stop(stop);
    claimed_ = !generation_->fact;
    if (claimed_)
      generation_->hashing = true;
  }

  /// Disallows duplicating an active computation claim.
  HashClaim(const HashClaim&) = delete;
  /// Prevents overwriting an outstanding claim.
  HashClaim& operator=(const HashClaim&) = delete;

  /// Releases an acquired computation slot and wakes waiters even after failure.
  ~HashClaim() {
    if (!claimed_)
      return;
    {
      std::lock_guard lock(mutex_);
      generation_->hashing = false;
    }
    generation_->changed.notify_all();
  }

  /// Returns shared read access to the selected proof generation.
  std::shared_ptr<const CalibrationProof> generation() const { return generation_; }

  /// Stores the completed artifact fact and retains its generation for subsequent readers.
  void publish(DeploymentArtifactFact fact) {
    std::shared_ptr<const CalibrationProof> previous;
    {
      std::lock_guard lock(mutex_);
      generation_->fact.emplace(std::move(fact));
      previous = std::exchange(recent_, generation_);
    }
  }

private:
  /// Serializes proof registration, claim state and publication.
  static inline std::mutex mutex_;
  /// Weak registry of generations still held by readers.
  static inline std::vector<std::weak_ptr<CalibrationProof>> active_;
  /// Keeps the most recently published result available for reuse.
  static inline std::shared_ptr<CalibrationProof> recent_;
  /// Generation retained by this reader's claim.
  std::shared_ptr<CalibrationProof> generation_;
  /// Indicates responsibility for releasing the computation slot.
  bool claimed_{};
};
}  // namespace

void finish_calibration_operation(std::exception_ptr operation, cudaError_t retirement,
                                  std::exception_ptr allocator_failure, const char* label) {
  if (operation) {
    try {
      std::rethrow_exception(operation);
    } catch (const data::ReadCancelled&) {
      if (retirement == cudaSuccess && !allocator_failure)
        throw CalibrationCancelled{};
    } catch (const CalibrationCancelled&) {
      if (retirement == cudaSuccess && !allocator_failure)
        throw;
    }
  }
  if (allocator_failure)
    std::rethrow_exception(allocator_failure);
  frameworks::gpu::ensure_cuda_ok(retirement, label);
}

/// Owns admitted calibration inputs, reusable readers and per-batch scratch.
struct CalibrationReader::State {
  /// Shared immutable source selection verified across reads.
  std::shared_ptr<const CalibrationSelection> selection;
  /// Eligible compiled sample indices in admitted order.
  std::vector<std::uint32_t> slots;
  /// Reusable batch of physical reads for compiled images.
  std::vector<data::CompiledImageRead> reads;
  /// Open file backing an admitted array or initial dataset inspection.
  common::io::FileHandle file;
  /// Optional NumPy reader borrowing the file handle.
  std::optional<Array> array;
  /// Admitted dataset retaining its source and pixel storage.
  std::optional<data::CompiledDataset> compiled;
  /// Lazily bound reader for direct compiled image access.
  std::unique_ptr<data::CompiledSourceReader> reader;
  /// CUDA device associated with the compiled reader.
  int reader_device = -1;
  /// CUDA stream used by the direct source path.
  cudaStream_t stream{};
  /// Borrowed device pool used for direct reads and failure quarantine.
  frameworks::gpu::DeviceDmaPool* pool{};

  /// Returns the descriptor held by the dataset or the standalone file.
  const common::io::FileHandle& source_file() const noexcept {
    return compiled ? compiled->file() : file;
  }

  /// Reusable image decoder present for directory inputs.
  std::optional<CalibrationImageDecoder> decoder;
  /// Encoded image buffer reused across directory samples.
  std::vector<std::uint8_t> encoded;
  /// Count of eligible real samples before batch padding.
  std::size_t rows{};
  /// Float elements per image across all channels.
  std::size_t elements{};
  /// Float elements in a full fixed-size graph batch.
  std::size_t batch_elements{};
  /// Tracks normalized array rows already checked for range warnings so repeated calibration passes
  /// avoid duplicate reports.
  std::size_t reported_rows{};
  /// Keeps the verified content identity alive for this selection.
  std::shared_ptr<const CalibrationProof> proof_generation;

  /// Validates geometry and source layout, captures snapshots and rejects empty selections before
  /// execution.
  explicit State(const AdmittedDeploymentInput& selected, std::stop_token stop) {
    check_calibration_stop(stop);
    auto admitted = std::make_shared<CalibrationSelection>(selected);
    auto& input = admitted->input;
    auto& images = admitted->images;
    auto& files = admitted->files;
    if (!input.calibration || input.graph_batch <= 0 || input.channels <= 0 || input.height <= 0 ||
        input.width <= 0)
      throw std::invalid_argument("calibration requires admitted static input");
    auto& request = *input.calibration;
    if (request.image_limit <= 0)
      throw std::invalid_argument("calibration limit must be positive");
    request.path = fs::absolute(request.path);
    elements = product(input.channels, product(input.height, input.width));
    batch_elements = product(input.graph_batch, elements);
    product(batch_elements, sizeof(float));
    if (request.source == CalibrationSource::ImageDirectory) {
      if (input.channels != 1 && input.channels != 3)
        throw std::invalid_argument("unsupported calibration image channels");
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
        if (lower_extension(request.path) != ".npy")
          throw std::invalid_argument("normalized calibration file must be .npy");
        array.emplace(file, snapshot.bytes);
        if (array->shape[1] != std::size_t(input.channels) ||
            array->shape[2] != std::size_t(input.height) ||
            array->shape[3] != std::size_t(input.width))
          throw std::invalid_argument("NumPy calibration shape or source disagrees with admission");
        rows = array->shape[0];
      } else if (request.source == CalibrationSource::CompiledDataset) {
        /// Records cancellation actually observed during synchronous dataset admission.
        struct Observation {
          /// Stop request forwarded from the calibration caller.
          std::stop_token token;
          /// Latches observed interruption to distinguish cancellation from admission errors.
          mutable bool observed{};

          /// Tests and remembers a stop request for the dataset callback.
          bool cancelled() const noexcept {
            if (token.stop_requested())
              observed = true;
            return observed;
          }
        } observation{stop};

        try {
          const auto cancellation =
              common::concurrency::CancellationObservation::Borrow(observation);
          compiled = data::CompiledDataset::open(
              data::CompiledFile(request.path, std::move(file), cancellation),
              data::CompiledDataset::AccessPattern::Random, {.cancellation = cancellation});
        } catch (const std::runtime_error&) {
          if (observation.observed)
            throw CalibrationCancelled{};
          throw;
        }
        compiled->require_matching_path(request.path);
        if (const auto& object = compiled->pixel_object()) {
          if (compiled->projected())
            files.emplace(object->path(), object->snapshot());
          const auto& manifest = object->manifest();
          for (std::size_t i = 0; i < manifest.members.size(); ++i)
            if (manifest.control.backend == data::CompileBackend::File)
              files.emplace(manifest.paths[i], manifest.members[i].file);
        }
        const auto& header = compiled->header();
        if (input.height > std::numeric_limits<int>::max() ||
            input.width > std::numeric_limits<int>::max())
          throw std::invalid_argument("compiled calibration exceeds GPU kernel dimensions");
        if (header.channels != 3 || input.channels != 3 || header.image_height != input.height ||
            header.image_width != input.width)
          throw std::invalid_argument("compiled calibration geometry disagrees with model");
        for (std::uint32_t slot = 0; slot < compiled->slot_count(); ++slot) {
          check_calibration_stop(stop);
          if (!compiled->eligible(slot))
            continue;
          slots.push_back(slot);
          if (slots.size() == std::size_t(request.image_limit))
            break;
        }
        if (header.image_stride != elements * sizeof(float))
          throw std::invalid_argument("compiled calibration stride disagrees with model");
        reads.reserve(std::min(slots.size(), std::size_t(input.graph_batch)));
        rows = slots.size();
      } else
        throw std::invalid_argument("unresolved calibration source");
      snapshot.RequireUnchanged(source_file().get(), request.path);
    }
    if (!rows)
      throw std::invalid_argument("calibration source contains no eligible images");
    selection = std::move(admitted);
    if (rows < 32)
      common::logging::warn([&](auto& log) {
        log.warn("RF-DETR calibration has {} selected samples in {}", rows, request.path.string());
      });
  }
};

CalibrationReader::CalibrationReader(const AdmittedDeploymentInput& input, std::stop_token stop,
                                     std::optional<int> device, cudaStream_t stream)
    : state_(std::make_unique<State>(input, stop)) {
  require_sources_unchanged(stop);
  if (state_->compiled && device)
    (void)compiled_reader(*device, stream, stop);
}

CalibrationReader::~CalibrationReader() = default;

std::size_t CalibrationReader::size() const noexcept {
  return state_->rows;
}

std::size_t CalibrationReader::batch_elements() const noexcept {
  return state_->batch_elements;
}

const AdmittedDeploymentInput& CalibrationReader::input() const noexcept {
  return state_->selection->input;
}

const std::map<fs::path, FileSnapshot>& CalibrationReader::source_files() const noexcept {
  return state_->selection->files;
}

const data::CompiledDataset* CalibrationReader::compiled_source() const noexcept {
  return state_->compiled ? &*state_->compiled : nullptr;
}

data::CompiledSourceReader& CalibrationReader::compiled_reader(int device, cudaStream_t stream,
                                                               std::stop_token stop) {
  auto& state = *state_;
  if (!state.compiled)
    throw std::logic_error("compiled calibration was not selected");
  if (state.reader && state.reader_device != device)
    throw std::invalid_argument("compiled calibration device changed");
  if (state.reader && state.stream != stream)
    throw std::invalid_argument("compiled calibration stream changed");
  check_calibration_stop(stop);
  const ml::cuda::TorchCudaDeviceGuard guard(ml::cuda::checked_device_index(device));
  int actual = -1;
  frameworks::gpu::ensure_cuda_ok(cudaStreamGetDevice(stream, &actual),
                                  "calibration source stream device");
  if (actual != device)
    throw std::invalid_argument("compiled calibration stream/device mismatch");
  auto* pool = frameworks::gpu::DeviceDmaSession::Application().Find(device);
  if (!pool || !pool->available() || !pool->current_context())
    throw std::runtime_error("calibration device has no matching application source context");
  if (!state.reader) {
    const auto loading = data::data_loading_options(input().calibration->source_transfer);
    try {
      state.reader = std::make_unique<data::CompiledSourceReader>(*state.compiled, *pool, loading,
                                                                  data::DiskQueue{}, stop);
    } catch (const data::ReadCancelled&) {
      throw CalibrationCancelled{};
    }
    state.reader_device = device;
    state.stream = stream;
    state.pool = pool;
  }
  state.reader->require_available();
  return *state.reader;
}

std::span<const std::uint32_t> CalibrationReader::compiled_slots() const noexcept {
  return state_->slots;
}

void CalibrationReader::require_sources_unchanged(std::stop_token stop) const {
  const auto* dataset = compiled_source();
  state_->selection->verify(dataset ? dataset->pixel_object().get() : nullptr, stop);
}

std::function<void(std::stop_token)> CalibrationReader::source_verifier() const {
  const auto* dataset = compiled_source();
  return [selection = state_->selection, pixels = dataset ? dataset->pixel_object() : nullptr,
          proof = state_->proof_generation](std::stop_token stop) {
    static_cast<void>(proof);  // A live verifier keeps its completed digest eligible for reuse.
    selection->verify(pixels.get(), stop);
  };
}

void CalibrationReader::require_live_admission(std::stop_token stop) {
  auto& state = *state_;
  check_calibration_stop(stop);
  if (!state.compiled)
    return;
  if (state.reader)
    (void)compiled_reader(state.reader_device, state.stream, stop);
  else if (input().calibration->source_transfer == data::SourceTransfer::DmaRequired)
    throw std::runtime_error("required DMA calibration needs an explicit execution device");
}

DeploymentArtifactFact CalibrationReader::deployment_fact(std::stop_token stop) {
  auto& state = *state_;
  const auto verify = [&] {
    require_sources_unchanged(stop);
    require_live_admission(stop);
  };
  verify();
  auto* direct = state.reader && state.reader->actual() == data::SourceTransfer::DmaRequired
                     ? state.reader.get()
                     : nullptr;
  if (state.proof_generation)
    return *state.proof_generation->fact;
  HashClaim claim(state.selection, stop);
  verify();
  const auto generation = claim.generation();
  if (generation->fact) {
    state.proof_generation = generation;
    return *generation->fact;
  }
  common::io::Sha256Hasher hash;
  data::CalibrationPrefix prefix{};
  const auto update = [&](std::span<const std::uint8_t> bytes) {
    if (!direct) {
      hash.Update(bytes);
      return;
    }
    if (bytes.size() > sizeof(prefix.bytes) - prefix.count)
      throw std::logic_error("calibration metadata exceeds CUDA argument");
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
  const std::string preprocessing = state.compiled ? "compiled-unit-rgb-imagenet-v1"
                                    : state.array  ? "normalized-floating-nchw-v1"
                                                   : "upright-half-pixel-imagenet-v1";
  text(preprocessing);
  number(input().width);
  number(input().height);
  number(input().channels);
  number(state.rows);
  std::vector<std::uint8_t> buffer;
  const auto hash_span = [&](std::uint64_t bytes, const auto& read) {
    number(bytes);
    for (std::uint64_t offset = 0; offset < bytes;) {
      check_calibration_stop(stop);
      const auto count = std::min<std::uint64_t>(bytes - offset, 1U << 20);
      buffer.resize(count);
      read(offset, std::span(buffer));
      hash.Update(buffer);
      offset += count;
    }
  };
  const auto hash_file = [&](const auto& file, std::uint64_t bytes) {
    hash_span(bytes, [&](std::uint64_t offset, auto chunk) {
      file.pread_all(chunk.data(), chunk.size(), offset);
    });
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
      const ml::cuda::TorchCudaStreamGuard guard(ml::cuda::getStreamFromExternal(
          stream, ml::cuda::checked_device_index(state.reader_device)));

      /// Retains device work storage and the host digest together until stream completion or
      /// terminal custody transfer.
      struct HashStorage {
        /// Device tensor backing the running calibration digest state.
        at::Tensor bytes;
        /// Host destination for the final asynchronous digest copy.
        common::io::Sha256Digest result{};
      };

      frameworks::gpu::ReservedCudaRetirement retirement;
      auto storage = std::make_shared<HashStorage>();
      storage->bytes = at::empty(
          {static_cast<std::int64_t>(sizeof(data::CalibrationHash))},
          at::TensorOptions().dtype(at::kByte).device(ml::cuda::cuda_device(state.reader_device)));
      auto* result = reinterpret_cast<data::CalibrationHash*>(storage->bytes.data_ptr());
      try {
        direct->images(
            state.slots, stream,
            [&](std::size_t row, const data::CompiledSlice& image) {
              check_calibration_stop(stop);
              append_metadata(state.slots[row]);
              number(image.bytes);
              frameworks::gpu::ensure_cuda_ok(
                  data::append_calibration(result, prefix, image, row == 0,
                                           row + 1 == state.slots.size(), stream),
                  "GPU calibration SHA-256");
              prefix.count = 0;
            },
            stop);
        frameworks::gpu::ensure_cuda_ok(
            cudaMemcpyAsync(storage->result.data(), result->digest, digest.size(),
                            cudaMemcpyDeviceToHost, stream),
            "calibration digest result");
        frameworks::gpu::ensure_cuda_ok(cudaStreamSynchronize(stream),
                                        "calibration digest completion");
      } catch (...) {
        const auto failure = std::current_exception();
        const auto status = cudaStreamSynchronize(stream);
        if (status != cudaSuccess) {
          state.pool->Quarantine(status);
          std::move(retirement.lease)
              .Install(frameworks::gpu::TerminalCudaCustody::Share(std::move(storage)), status);
        }
        finish_calibration_operation(failure, status, {}, "retire cancelled calibration digest");
      }
      digest = storage->result;
    } else {
      for (auto slot : state.slots) {
        append_metadata(slot);
        const std::array<data::CompiledImageRead, 1> reads{{{slot, 0}}};
        auto cursor = dataset.used_ranges(reads);
        hash_span(dataset.header().image_stride, [&](std::size_t offset, auto chunk) {
          auto range = cursor.next(chunk.size());
          if (!range || range->destination_offset != offset || range->bytes != chunk.size())
            throw std::logic_error("invalid compiled calibration hash range");
          range->destination_offset = 0;
          if (!dataset.read_range(*range, std::as_writable_bytes(chunk), stop))
            throw CalibrationCancelled{};
        });
      }
    }
  } else if (state.array) {
    // Include the header (dtype, order and geometry) and exactly the selected NCHW storage.
    hash_file(state.file, state.array->offset + state.rows * state.elements * state.array->bytes);
  } else {
    for (const auto& path : state.selection->images) {
      state.selection->read_image(path, [&](const auto& file, std::uint64_t bytes) {
        text(path.filename().string());
        hash_file(file, bytes);
      });
    }
  }
  verify();
  claim.publish({1, DeploymentPrecision::MixedInt8Float16, std::string(kDeploymentRecipe),
                 common::io::sha256_hex(direct ? digest : hash.Finish()), preprocessing,
                 state.rows});
  state.proof_generation = generation;
  return *generation->fact;
}

CalibrationReader::Batch CalibrationReader::batch(std::size_t first) const {
  if (first >= size())
    throw std::invalid_argument("invalid calibration batch extent");
  const auto extent = std::size_t(input().graph_batch);
  const auto real = std::min(extent, size() - first);
  return {
    first, real, extent,
    compiled_source() ? compiled_slots().subspan(first, real) : std::span<const std::uint32_t>{},
    input().calibration->path};
}

void CalibrationReader::Batch::require_finite(std::size_t invalid) const {
  if (invalid < real)
    throw std::invalid_argument("nonfinite calibration sample " + std::to_string(first + invalid) +
                                " in " + path.string());
}

std::size_t CalibrationReader::read_batch(std::size_t first, std::span<float> output,
                                          std::stop_token stop) {
  auto& s = *state_;
  if (output.size() != batch_elements())
    throw std::invalid_argument("invalid calibration batch extent");
  const auto interval = batch(first);
  const auto count = interval.real;
  const auto verify_input = [&] {
    if (s.decoder)
      return;
    source_files().at(interval.path).RequireUnchanged(s.source_file().get(), interval.path);
    if (s.compiled && s.compiled->projected())
      s.compiled->pixel_object()->live()->require_unchanged();
  };
  verify_input();
  check_calibration_stop(stop);
  if (s.array)
    s.array->read(first, count, output.first(count * s.elements), stop);
  if (s.compiled) {
    s.reads.clear();
    for (std::size_t n = 0; n < count; ++n)
      s.reads.push_back({interval.slots[n], n * s.elements * sizeof(float)});
    auto gather = s.compiled->used_ranges(s.reads);
    auto bytes = std::as_writable_bytes(output.first(count * s.elements));
    while (auto range = gather.next())
      if (!s.compiled->read_range(*range, bytes, stop))
        throw CalibrationCancelled{};
  }
  for (std::size_t i = 0; i < count; ++i) {
    check_calibration_stop(stop);
    auto destination = output.subspan(i * s.elements, s.elements);
    const auto ordinal = first + i;
    if (s.decoder) {
      const auto& path = s.selection->images[ordinal];
      s.selection->read_image(path, [&](const auto& file, std::uint64_t bytes) {
        s.encoded.resize(checked_cast<std::size_t>(bytes, "calibration image too large"));
        file.pread_all(s.encoded.data(), s.encoded.size(), 0);
        try {
          s.decoder->read(s.encoded, static_cast<int>(input().channels),
                          static_cast<std::uint32_t>(input().width),
                          static_cast<std::uint32_t>(input().height), destination);
        } catch (const std::exception& e) {
          throw std::runtime_error("calibration image " + path.string() + ": " + e.what());
        }
      });
    }
    if (!std::ranges::all_of(destination, [](float value) { return std::isfinite(value); }))
      interval.require_finite(i);
    if (s.array)
      common::logging::warn([&](auto& log) {
        if (ordinal < s.reported_rows)
          return;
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
          log.warn("RF-DETR normalized calibration sample {} in {} spans [{}, {}]", ordinal,
                   interval.path.string(), minimum, maximum);
      });
  }
  verify_input();
  for (auto i = count; i < interval.destination_end(count - 1); ++i)
    std::copy_n(output.data() + (count - 1) * s.elements, s.elements,
                output.data() + i * s.elements);
  return count;
}
}  // namespace mmltk::backend::models::rfdetr::precision

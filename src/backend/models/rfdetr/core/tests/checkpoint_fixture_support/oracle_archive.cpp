#include "oracle_archive.h"
#include "backend/ml/torch/scalar_type.h"
#include "common/io/file_digest.h"
#include <c10/core/ScalarType.h>
#include <caffe2/serialize/inline_container.h>
#include <torch/csrc/jit/serialization/import_read.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <fstream>
#include <stdexcept>
#include <utility>

namespace mmltk::backend::models::rfdetr::testsupport {
using oracle_evidence::invalid;
using oracle_evidence::kArchiveLimit;

namespace {
constexpr std::uint64_t kStepStorageLimit = 64ULL * 1024U * 1024U * 1024U;
constexpr std::size_t kShardLimit = 256, kTensorLimit = 20000;
using Json = nlohmann::json;

at::ScalarType oracle_dtype(at::ScalarType dtype) {
  // The oracle admits a strict subset of the shared scalar vocabulary.
  switch (dtype) {
    case at::kFloat:
    case at::kHalf:
    case at::kBFloat16:
    case at::kDouble:
    case at::kLong:
    case at::kInt:
    case at::kByte:
    case at::kBool:
      return dtype;
    default:
      invalid("unsupported tensor dtype");
  }
}

at::ScalarType oracle_dtype(std::string_view external_name) {
  if (!external_name.starts_with("torch."))
    invalid("unsupported manifest tensor dtype");
  try {
    return oracle_dtype(
        mmltk::backend::ml::serialization::scalar_type_from_name(external_name.substr(6)));
  } catch (const std::runtime_error&) {
    invalid("unsupported manifest tensor dtype");
  }
}

std::uint64_t tensor_bytes(const OracleTensor& tensor) {
  std::uint64_t width = c10::elementSize(oracle_dtype(tensor.dtype));
  std::uint64_t product = 1;
  bool empty = false;
  for (const auto dimension : tensor.shape) {
    if (dimension < 0 || static_cast<std::uint64_t>(dimension) > kArchiveLimit)
      invalid("unbounded tensor dimension");
    empty |= dimension == 0;
    const auto extent = static_cast<std::uint64_t>(std::max<int64_t>(dimension, 1));
    if (product > kArchiveLimit / extent)
      invalid("unbounded tensor shape product");
    product *= extent;
  }
  if (empty)
    product = 0;
  if (product != static_cast<std::uint64_t>(tensor.elements))
    invalid("tensor element count mismatch");
  // Floating archives include one boolean finite mask per value.
  if (c10::isFloatingType(tensor.dtype))
    ++width;
  if (product > kArchiveLimit / width)
    invalid("unbounded tensor storage");
  return product * width;
}

OracleShardRecord shard_record(const Json& value) {
  OracleShardRecord result;
  result.file = value.at("file").get<std::string>();
  result.sha256 = value.at("sha256").get<std::string>();
  result.bytes = value.at("bytes").get<std::uint64_t>();
  if (!result.bytes || result.bytes > kArchiveLimit || value.at("tensors").size() > kTensorLimit)
    invalid("unbounded tensor archive");
  std::uint64_t bytes = 0;
  for (const auto& [name, item] : value.at("tensors").items()) {
    if (name.empty() || name.size() > 512 || name.starts_with("finite/"))
      invalid("invalid tensor name");
    OracleTensor tensor;
    tensor.defined = item.at("defined").get<bool>();
    if (tensor.defined) {
      tensor.shape = item.at("shape").get<std::vector<int64_t>>();
      tensor.stride = item.at("stride").get<std::vector<int64_t>>();
      tensor.dtype = oracle_dtype(item.at("dtype").get<std::string>());
      tensor.device = item.at("device").get<std::string>();
      tensor.finite_count = item.at("finite_count").get<int64_t>();
      tensor.elements = item.at("elements").get<int64_t>();
      if (tensor.shape.size() > 8 || tensor.stride.size() != tensor.shape.size() ||
          tensor.elements < 0 || tensor.finite_count < 0 || tensor.finite_count > tensor.elements)
        invalid("invalid tensor metadata");
      if (std::ranges::any_of(tensor.stride, [](int64_t stride) {
            return stride < 0 || static_cast<std::uint64_t>(stride) > kArchiveLimit;
          }))
        invalid("invalid source tensor stride");
      const auto size = tensor_bytes(tensor);
      if (size > kArchiveLimit - bytes)
        invalid("unbounded aggregate tensor storage");
      bytes += size;
    }
    result.tensors.emplace(name, std::move(tensor));
  }
  return result;
}
}  // namespace

[[noreturn]] void oracle_evidence::invalid(const std::string& message) {
  throw std::runtime_error("RF-DETR upstream oracle: " + message);
}

std::filesystem::path oracle_evidence::child(const std::filesystem::path& parent,
                                             const std::string& name) {
  if (std::filesystem::is_symlink(parent) || name.empty() || name.size() > 256 ||
      std::filesystem::path(name).filename() != name || name == "." || name == "..")
    invalid("invalid artifact filename");
  const auto value = parent / name;
  if (std::filesystem::is_symlink(value))
    invalid("artifact symlink is not admitted: " + name);
  return value;
}

void oracle_evidence::verify_hash(const std::filesystem::path& file, const std::string& hash) {
  if (hash.size() != 64 ||
      mmltk::common::io::sha256_hex(mmltk::common::io::sha256_file(file)) != hash)
    invalid("SHA256 mismatch: " + file.string());
}

Json oracle_evidence::read_index(const std::filesystem::path& path) {
  if (!std::filesystem::is_regular_file(path) || std::filesystem::is_symlink(path) ||
      std::filesystem::file_size(path) > kManifestLimit)
    invalid("invalid evidence JSON");
  std::ifstream input(path);
  std::vector<std::set<std::string>> keys;
  return Json::parse(input, [&](int, Json::parse_event_t event, Json& value) {
    if (event == Json::parse_event_t::object_start)
      keys.emplace_back();
    else if (event == Json::parse_event_t::key &&
             !keys.back().insert(value.get<std::string>()).second)
      invalid("duplicate evidence JSON key");
    else if (event == Json::parse_event_t::object_end)
      keys.pop_back();
    return true;
  });
}

std::string oracle_evidence::dtype_name(at::ScalarType dtype) {
  return "torch." + mmltk::backend::ml::serialization::scalar_type_name(oracle_dtype(dtype));
}

Json oracle_evidence::authenticated_index(const std::filesystem::path& directory,
                                          const Json& reference) {
  const auto path = child(directory, reference.at("file").get<std::string>());
  const auto bytes = reference.at("bytes").get<std::uint64_t>();
  if (!bytes || bytes > kManifestLimit || std::filesystem::file_size(path) != bytes)
    invalid("index size mismatch");
  verify_hash(path, reference.at("sha256").get<std::string>());
  return read_index(path);
}

OracleArchiveRecord oracle_evidence::archive_record(const std::filesystem::path& directory,
                                                    const Json& reference) {
  const auto index = authenticated_index(directory, reference);
  if (index.at("format") != "mmltk.rfdetr.step.v2" || index.at("shards").empty() ||
      index.at("shards").size() > kShardLimit)
    invalid("unbounded step shard inventory");
  OracleArchiveRecord result{directory, {}};
  std::set<std::string> files, names;
  std::uint64_t bytes = 0, metadata = 0;
  for (const auto& ref : index.at("shards")) {
    if (!files.insert(ref.at("file").get<std::string>()).second)
      invalid("duplicate shard index");
    const auto index_bytes = ref.at("bytes").get<std::uint64_t>();
    if (index_bytes > kManifestLimit - metadata)
      invalid("unbounded step metadata");
    metadata += index_bytes;
    auto shard = shard_record(authenticated_index(directory, ref));
    if (!files.insert(shard.file).second || shard.bytes > kStepStorageLimit - bytes)
      invalid("duplicate or unbounded physical storage");
    bytes += shard.bytes;
    for (const auto& [name, spec] : shard.tensors)
      if (!names.insert(name).second || names.size() > kTensorLimit)
        invalid("duplicate or unbounded logical tensor inventory");
    result.shards.push_back(std::move(shard));
  }
  if (bytes != index.at("bytes") || names.size() != index.at("tensor_count"))
    invalid("step accounting mismatch");
  return result;
}

OracleArchive::OracleArchive(const std::filesystem::path& directory, const Json& reference,
                             std::function<void(std::size_t)> physical_load)
    : OracleArchive(oracle_evidence::archive_record(directory, reference),
                    std::move(physical_load)) {
}

OracleArchive OracleArchive::select(const std::filesystem::path& directory, const Json& reference,
                                    std::span<const std::string> names) {
  if (names.empty() || names.size() > kTensorLimit)
    invalid("empty or unbounded tensor selection");
  auto record = oracle_evidence::archive_record(directory, reference);
  const std::set<std::string> selected(names.begin(), names.end());
  auto missing = selected;
  std::erase_if(record.shards, [&](const auto& shard) {
    bool needed = false;
    for (const auto& [name, spec] : shard.tensors)
      if (selected.contains(name)) {
        missing.erase(name);
        needed = true;
      }
    return !needed;
  });
  if (!missing.empty())
    invalid("required tensor missing: " + *missing.begin());
  OracleArchive result(std::move(record), {});
  std::erase_if(result.locations_,
                [&](const auto& item) { return !selected.contains(item.first); });
  std::erase_if(result.serialized_order_,
                [&](const auto& name) { return !selected.contains(name); });
  return result;
}

OracleArchive::OracleArchive(OracleArchiveRecord record,
                             std::function<void(std::size_t)> physical_load)
    : record_(std::move(record)), physical_load_(std::move(physical_load)) {
  for (std::size_t index = 0; index < record_.shards.size(); ++index) {
    for (const auto& [name, spec] : record_.shards[index].tensors) {
      if (!locations_.emplace(name, index).second)
        invalid("duplicate logical tensor");
    }
    // Validate every physical shard before exposing the logical view, retaining
    // only one bounded shard. Later reads reuse that shard or replace its cache.
    load_shard(index, true);
  }
}

void OracleArchive::load_shard(std::size_t index, bool remember_order) const {
  tensors_.clear();
  loaded_.reset();
  const auto& record = record_.shards.at(index);
  const auto& directory = record_.directory;
  const auto file = oracle_evidence::child(directory, record.file);
  if (std::filesystem::file_size(file) != record.bytes)
    invalid("archive size mismatch");
  oracle_evidence::verify_hash(file, record.sha256);
  caffe2::serialize::PyTorchStreamReader reader(file.string());
  std::uint64_t storage_budget = 0, storage_bytes = 0, metadata_bytes = 0;
  for (const auto& [name, spec] : record.tensors)
    if (spec.defined) {
      const auto size = tensor_bytes(spec);
      if (size > kArchiveLimit - storage_budget)
        invalid("unbounded aggregate tensor storage");
      storage_budget += size;
    }
  const auto records = reader.getAllRecords();
  if (records.size() > record.tensors.size() * 2 + 16)
    invalid("unbounded serialized record inventory");
  for (const auto& name : records) {
    const auto size = reader.getRecordSize(name);
    auto& total = name.starts_with("data/") ? storage_bytes : metadata_bytes;
    const auto limit = name.starts_with("data/") ? storage_budget : oracle_evidence::kManifestLimit;
    if (size > limit - total)
      invalid("unbounded serialized archive record");
    total += size;
  }
  const auto value = torch::jit::readArchiveAndTensors("data", "", "", std::nullopt, std::nullopt,
                                                       torch::Device(torch::kCPU), reader);
  if (!value.isGenericDict())
    invalid("ordinary Torch tensor dictionary required");
  const auto dictionary = value.toGenericDict();
  if (dictionary.size() > record.tensors.size() * 2)
    invalid("unexpected tensor archive inventory");
  // Admit every serialized value, including finite masks, before any tensor
  // operation can materialize an attacker-controlled strided logical view.
  for (const auto& item : dictionary) {
    if (!item.key().isString() || !item.value().isTensor())
      invalid("ordinary tensor entries required");
    const auto tensor = item.value().toTensor();
    if (tensor.layout() != torch::kStrided || !tensor.is_cpu() || !tensor.is_contiguous() ||
        tensor.numel() < 0 ||
        static_cast<std::uint64_t>(tensor.numel()) > kArchiveLimit / tensor.element_size())
      invalid("unbounded or noncontiguous serialized tensor");
    const auto storage_elements = tensor.storage().nbytes() / tensor.element_size();
    if (tensor.storage_offset() < 0 ||
        static_cast<std::uint64_t>(tensor.storage_offset()) > storage_elements ||
        static_cast<std::uint64_t>(tensor.numel()) >
            storage_elements - static_cast<std::uint64_t>(tensor.storage_offset()))
      invalid("serialized tensor exceeds its storage");
  }
  std::set<std::string> expected;
  for (const auto& [name, spec] : record.tensors) {
    if (!spec.defined) {
      continue;
    }
    expected.insert(name);
    if (!dictionary.contains(name) || !dictionary.at(name).isTensor())
      invalid("missing tensor: " + name);
    const auto tensor = dictionary.at(name).toTensor();
    if (tensor.sizes().vec() != spec.shape || tensor.numel() != spec.elements ||
        tensor.scalar_type() != spec.dtype || !tensor.is_cpu())
      invalid("tensor metadata mismatch: " + name);
    const auto finite = torch::isfinite(tensor);
    if (finite.sum().item<int64_t>() != spec.finite_count)
      invalid("finite inventory mismatch: " + name);
    if (tensor.is_floating_point()) {
      expected.insert("finite/" + name);
      if (!dictionary.contains("finite/" + name))
        invalid("missing finite mask: " + name);
      const auto mask = dictionary.at("finite/" + name).toTensor();
      if (mask.scalar_type() != torch::kBool || mask.sizes() != tensor.sizes() ||
          !torch::equal(finite, mask))
        invalid("finite mask mismatch: " + name);
    }
    tensors_.emplace(name, tensor);
  }
  for (const auto& item : dictionary) {
    if (!item.key().isString() || !expected.erase(item.key().toStringRef()))
      invalid("unexpected archive entry");
    if (remember_order && tensors_.contains(item.key().toStringRef()))
      serialized_order_.push_back(item.key().toStringRef());
  }
  if (!expected.empty())
    invalid("missing archive entries");
  loaded_ = index;
  if (physical_load_)
    physical_load_(index);
}

std::map<std::string, torch::Tensor> OracleArchive::read_tensors(std::span<const std::string> names,
                                                                 const torch::Device device) const {
  decltype(tensors_) result;
  std::map<std::size_t, std::vector<decltype(result)::iterator>> requests;
  std::uint64_t selected_bytes = 0;
  // Resolve the entire set and its owning-storage budget before physical reads.
  // Repeated names select one result, and undefined entries need no shard load.
  for (const auto& name : names) {
    const auto location = locations_.find(name);
    if (location == locations_.end())
      invalid("required tensor missing: " + name);
    const auto [selected, inserted] = result.try_emplace(name);
    if (!inserted)
      continue;
    const auto& spec = record_.shards[location->second].tensors.at(name);
    if (!spec.defined)
      continue;
    const auto bytes = static_cast<std::uint64_t>(spec.elements) * c10::elementSize(spec.dtype);
    if (bytes > kStepStorageLimit - selected_bytes)
      invalid("unbounded selected tensor storage");
    selected_bytes += bytes;
    requests[location->second].push_back(selected);
  }
  const auto gather = [&](const auto& request) {
    if (loaded_ != request.first)
      load_shard(request.first);
    for (const auto selected : request.second) {
      const auto found = tensors_.find(selected->first);
      if (found == tensors_.end())
        invalid("required tensor missing: " + selected->first);
      // A contiguous serialized view can still share a larger storage. Force an
      // owning copy so a selected value never pins unrelated shard storage.
      selected->second = found->second.to(device, found->second.scalar_type(), false, true);
    }
  };
  // Consume the current working shard before replacing it, when requested.
  if (loaded_) {
    const auto cached = requests.find(*loaded_);
    if (cached != requests.end()) {
      gather(*cached);
      requests.erase(cached);
    }
  }
  for (const auto& request : requests)
    gather(request);
  return result;
}

torch::Tensor OracleArchive::tensor(const std::string& name, const torch::Device device) const {
  return read_tensors(std::span<const std::string>(&name, 1), device).at(name);
}

bool OracleArchive::contains(const std::string& name) const {
  return locations_.contains(name);
}

std::vector<std::string> OracleArchive::ordered_defined_names(const std::string_view prefix) const {
  std::vector<std::string> result;
  for (const auto& name : serialized_order_)
    if (name.starts_with(prefix))
      result.push_back(name.substr(prefix.size()));
  return result;
}

std::set<std::string> OracleArchive::names(const std::string_view prefix) const {
  std::set<std::string> result;
  for (const auto& [name, value] : locations_)
    if (name.starts_with(prefix))
      result.insert(name.substr(prefix.size()));
  return result;
}
}  // namespace mmltk::backend::models::rfdetr::testsupport

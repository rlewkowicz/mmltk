#include "backend/ml/cuda/tensor_readback.h"
#include "class_layout.h"
#include "pch_linux.h"
#include <torch/torch.h>
#include "pch_std.h"
#include <nlohmann/json.hpp>
#include "model_state.h"
#include "backend/ml/torch/scalar_type.h"
#include "common/io/file_memory.h"
#include "common/system/runtime_paths.h"
#include "frameworks/process/subprocess_utils.h"

namespace mmltk::backend::models::rfdetr {
namespace {
/// JSON representation exchanged with the Python checkpoint converter.
using json = nlohmann::json;
/// Filesystem utilities for bridge manifests and tensor payloads.
namespace fs = std::filesystem;

/// Write a child-process diagnostic without throwing before termination.
void write_child_diagnostic(const char* data, size_t size) noexcept {
  while (size > 0U) {
    const ssize_t written = ::write(STDERR_FILENO, data, size);
    if (written > 0) {
      const auto consumed = static_cast<size_t>(written);
      data += consumed;
      size -= consumed;
      continue;
    }
    if (written < 0 && errno == EINTR) {
      continue;
    }
    return;
  }
}

/// Compute tensor payload bytes and reject overflow of the host size type.
size_t tensor_nbytes(const torch::Tensor& tensor) {
  const auto count = tensor.numel();
  const auto width = tensor.element_size();
  if (count < 0 ||
      (width && static_cast<std::uint64_t>(count) > std::numeric_limits<size_t>::max() / width))
    throw std::overflow_error("RF-DETR raw tensor extent overflows");
  return static_cast<size_t>(count) * width;
}

/// Derive a zero-padded binary payload filename from the manifest entry index.
std::string tensor_entry_filename(const size_t index) {
  return std::format("entry_{:06}.bin", index);
}

/// Create a unique temporary directory with the supplied prefix or throw.
fs::path make_temp_directory(const char* prefix) {
  const fs::path template_path = fs::temp_directory_path() / (std::string(prefix) + "XXXXXX");
  std::string template_string = template_path.string();
  char* created = ::mkdtemp(template_string.data());
  if (created == nullptr) {
    throw std::runtime_error(
        std::string("failed to create temporary RF-DETR checkpoint directory: ") +
        std::strerror(errno));
  }
  return {created};
}

/// Remove temporary contents recursively without propagating filesystem errors.
void remove_path_recursively_best_effort(const fs::path& path) {
  mmltk::common::io::remove_path_recursively_best_effort(path);
}

/// Owns scratch files for one Python checkpoint conversion.
struct ScopedTempDirectory {
  /// Create private bridge storage from the operation-specific prefix.
  explicit ScopedTempDirectory(const char* prefix) : path(make_temp_directory(prefix)) {}

  /// Attempt to remove the entire bridge workspace when leaving scope.
  ~ScopedTempDirectory() {
    try {
      remove_path_recursively_best_effort(path);
    } catch (...) {
      (void)0;
    }
  }

  /// Directory containing this conversion’s manifest and binary entries.
  fs::path path;
};

/// Write JSON metadata to a bridge file, reporting destination open failure.
void write_json_file(const fs::path& path, const json& payload) {
  std::ofstream stream(path);
  if (!stream.is_open()) {
    throw std::runtime_error("failed to write RF-DETR checkpoint manifest: " + path.string());
  }
  stream << payload.dump(2) << '\n';
}

/// Write contiguous tensor storage as raw bytes, rejecting stream overflow and write failures.
void write_raw_tensor_file(const fs::path& path, const torch::Tensor& tensor) {
  std::ofstream stream(path, std::ios::binary);
  if (!stream.is_open()) {
    throw std::runtime_error("failed to write RF-DETR checkpoint tensor payload: " + path.string());
  }
  const size_t bytes = tensor_nbytes(tensor);
  if (bytes > static_cast<size_t>(std::numeric_limits<std::streamsize>::max()))
    throw std::overflow_error("RF-DETR raw tensor stream extent overflows");
  if (bytes != 0U) {
    stream.write(static_cast<const char*>(tensor.data_ptr()), static_cast<std::streamsize>(bytes));
  }
  stream.close();
  if (!stream.good()) {
    throw std::runtime_error("failed to write RF-DETR checkpoint tensor payload: " + path.string());
  }
}

/// Open and parse a bridge manifest, propagating read and JSON failures.
json read_json_file(const fs::path& path) {
  std::ifstream stream(path);
  if (!stream.is_open()) {
    throw std::runtime_error("failed to read RF-DETR checkpoint manifest: " + path.string());
  }
  return json::parse(stream);
}

/// Read an optional typed metadata scalar and reject a supplied incompatible JSON type.
template <typename Value>
std::optional<Value> manifest_optional_value(const json& object, const char* key) {
  static_assert(std::is_same_v<Value, bool> || std::is_same_v<Value, int64_t> ||
                std::is_same_v<Value, double>);
  const auto found = object.find(key);
  if (found == object.end()) {
    return std::nullopt;
  }
  const bool matches = [&] {
    if constexpr (std::is_same_v<Value, bool>) {
      return found->is_boolean();
    } else if constexpr (std::is_same_v<Value, int64_t>) {
      return found->is_number_integer();
    } else {
      return found->is_number();
    }
  }();
  constexpr const char* expected_type = [] {
    if constexpr (std::is_same_v<Value, bool>) {
      return "a bool";
    } else if constexpr (std::is_same_v<Value, int64_t>) {
      return "an int";
    } else {
      return "numeric";
    }
  }();
  if (!matches) {
    throw std::runtime_error(std::string("RF-DETR checkpoint manifest metadata key is not ") +
                             expected_type + ": " + key);
  }
  return found->get<Value>();
}

/// Wait for bridge termination and report unsuccessful exits with the operation name.
void wait_for_child(const pid_t child_pid, const char* operation) {
  const int status = mmltk::frameworks::process::wait_child_process(child_pid);
  if (status < 0) {
    throw std::runtime_error(
        std::format("failed to wait for RF-DETR Python checkpoint bridge during {}: {}", operation,
                    std::strerror(errno)));
  }
  if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
    return;
  }
  std::string detail;
  if (WIFEXITED(status)) {
    detail = std::format(" with exit code {}", WEXITSTATUS(status));
  } else if (WIFSIGNALED(status)) {
    detail = std::format(" with signal {}", WTERMSIG(status));
  }
  throw std::runtime_error(
      std::format("RF-DETR Python checkpoint bridge failed during {}{}", operation, detail));
}

/// Locate the configured checkpoint bridge or its packaged runtime asset.
fs::path checkpoint_bridge_script_path() {
#ifdef MMLTK_RFDETR_PYTHON_CHECKPOINT_BRIDGE_SOURCE
  fs::path source_path = MMLTK_RFDETR_PYTHON_CHECKPOINT_BRIDGE_SOURCE;
  if (fs::exists(source_path)) {
    return source_path;
  }
#endif
  return mmltk::common::system::runtime_paths::python_asset_path("rfdetr_checkpoint_bridge.py");
}

/// Invoke the Python converter synchronously, failing if disabled or unsuccessful.
void run_python_bridge(const char* operation, const std::vector<std::string>& arguments) {
#if !MMLTK_RFDETR_PYTHON_CHECKPOINT_LOADER
  (void)operation;
  (void)arguments;
  throw std::runtime_error("RF-DETR upstream Python checkpoint loading is disabled at build time");
#else
  std::vector<std::string> command;
  command.reserve(arguments.size() + 2);
  command.emplace_back(MMLTK_RFDETR_PYTHON_EXECUTABLE);
  command.emplace_back(checkpoint_bridge_script_path().string());
  command.insert(command.end(), arguments.begin(), arguments.end());
  std::vector<char*> argv;
  argv.reserve(command.size() + 1);
  for (auto& part : command) {
    argv.push_back(part.data());
  }
  argv.push_back(nullptr);
  const pid_t child_pid = ::fork();
  if (child_pid < 0) {
    throw std::runtime_error(
        std::string("failed to fork RF-DETR Python checkpoint bridge during ") + operation + ": " +
        std::strerror(errno));
  }
  if (child_pid == 0) {
    ::unsetenv("LD_LIBRARY_PATH");
    ::unsetenv("PYTHONPATH");
    ::execv(argv.front(), argv.data());
    constexpr char exec_failure[] = "RF-DETR Python checkpoint bridge exec failed\n";
    write_child_diagnostic(exec_failure, sizeof(exec_failure) - 1U);
    std::_Exit(127);
  }
  wait_for_child(child_pid, operation);
#endif
}

/// Import upstream topology and class evidence, rejecting invalid or conflicting names.
void populate_metadata_from_manifest(const json& metadata_json,
                                     NativeCheckpointMetadata& metadata) {
  if (const auto config = metadata_json.find("native_configuration");
      config != metadata_json.end()) {
    metadata.native_configuration = config->dump();
    static_cast<void>(decode_checkpoint_configuration(metadata.native_configuration));
  }
  if (const auto topology = metadata_json.find("external_topology");
      topology != metadata_json.end()) {
    if (!topology->is_object() || topology->dump().size() > 65536U)
      throw std::invalid_argument("invalid external RF-DETR topology evidence");
    metadata.external_topology = topology->dump();
  }
  if (const auto layout = metadata_json.find("class_layout"); layout != metadata_json.end())
    metadata.class_layout = decode_class_layout(layout->dump());
  if (const auto evidence = metadata_json.find("class_name_evidence");
      evidence != metadata_json.end()) {
    if (!evidence->is_array() ||
        evidence->size() > mmltk::backend::data::catalog::kClassCatalogCapacity)
      throw std::invalid_argument("invalid upstream class-name evidence");
    mmltk::backend::data::catalog::OrderedClassCatalog names;
    for (const auto& entry : *evidence) {
      if (!entry.is_string())
        throw std::invalid_argument("invalid upstream class-name evidence entry");
      auto name = entry.get<std::string>();
      if (name.size() > mmltk::backend::data::catalog::kClassNameCapacity ||
          name.find('\0') != std::string::npos)
        throw std::invalid_argument("oversized upstream class-name evidence");
      names.names.push_back({std::move(name)});
    }
    if (!metadata.class_layout.class_name_evidence.names.empty() &&
        metadata.class_layout.class_name_evidence.names != names.names)
      throw std::invalid_argument("conflicting upstream class-name evidence");
    names.keypoints = std::move(metadata.class_layout.class_name_evidence.keypoints);
    metadata.class_layout.class_name_evidence = std::move(names);
  }
  model_state_detail::visit_archive_scalars(
      metadata, [&]<std::meta::info Field>(const char* key, auto& value) {
        if constexpr (model_state_detail::query_field<Field>)
          value = manifest_optional_value<int64_t>(metadata_json, key).value_or(0);
      });
  metadata.for_each_optional_field(
      [&metadata_json]<class Name, class Optional>(const Name& name, Optional& field) {
        field = manifest_optional_value<typename Optional::value_type>(metadata_json, name);
      });
}

/// Read tensor entries and metadata, rejecting missing, malformed or empty state dictionaries.
DecodedNativeModelState load_checkpoint_from_manifest(const fs::path& manifest_path) {
  const json manifest = read_json_file(manifest_path);
  DecodedNativeModelState checkpoint;
  if (const auto metadata_it = manifest.find("metadata"); metadata_it != manifest.end()) {
    if (!metadata_it->is_object()) {
      throw std::runtime_error("RF-DETR checkpoint manifest metadata is not an object: " +
                               manifest_path.string());
    }
    populate_metadata_from_manifest(*metadata_it, checkpoint.metadata);
  }
  const auto found = manifest.find("state_dict");
  if (found == manifest.end() || !found->is_array()) {
    throw std::runtime_error("RF-DETR checkpoint manifest is missing state_dict array: " +
                             manifest_path.string());
  }
  std::vector<NormalizedModelStateEntry> entries;
  entries.reserve(found->size());
  for (const auto& entry_json : *found) {
    if (!entry_json.is_object()) {
      throw std::runtime_error("RF-DETR checkpoint manifest entry is not an object: " +
                               manifest_path.string());
    }
    const auto name_it = entry_json.find("name");
    const auto tensor_it = entry_json.find("tensor_path");
    const auto dtype_it = entry_json.find("dtype");
    const auto sizes_it = entry_json.find("sizes");
    if (name_it == entry_json.end() || !name_it->is_string() || tensor_it == entry_json.end() ||
        !tensor_it->is_string() || dtype_it == entry_json.end() || !dtype_it->is_string() ||
        sizes_it == entry_json.end() || !sizes_it->is_array()) {
      throw std::runtime_error(
          "RF-DETR checkpoint manifest entry is missing name/tensor_path/dtype/sizes");
    }
    const fs::path tensor_path = manifest_path.parent_path() / tensor_it->get<std::string>();
    std::vector<int64_t> sizes;
    sizes.reserve(sizes_it->size());
    for (const auto& size_json : *sizes_it) {
      if (!size_json.is_number_integer()) {
        throw std::runtime_error("RF-DETR checkpoint manifest tensor shape is not integral");
      }
      sizes.push_back(size_json.get<int64_t>());
    }
    const auto scalar_type =
        mmltk::backend::ml::serialization::scalar_type_from_name(dtype_it->get<std::string>());
    torch::Tensor tensor =
        torch::empty(sizes, torch::TensorOptions().dtype(scalar_type).device(torch::kCPU));
    std::ifstream tensor_stream(tensor_path, std::ios::binary);
    if (!tensor_stream.is_open()) {
      throw std::runtime_error("failed to open RF-DETR checkpoint tensor payload: " +
                               tensor_path.string());
    }
    const size_t bytes = tensor_nbytes(tensor);
    if (bytes > 0) {
      tensor_stream.read(static_cast<char*>(tensor.data_ptr()),
                         static_cast<std::streamsize>(bytes));
      if (tensor_stream.gcount() != static_cast<std::streamsize>(bytes) || tensor_stream.bad()) {
        throw std::runtime_error("failed to read RF-DETR checkpoint tensor payload: " +
                                 tensor_path.string());
      }
    }
    entries.push_back({
      name_it->get<std::string>(),
      tensor.contiguous(),
    });
  }
  if (entries.empty()) {
    throw std::runtime_error("RF-DETR checkpoint manifest produced an empty state_dict: " +
                             manifest_path.string());
  }
  checkpoint.replace_entries(std::move(entries));
  return checkpoint;
}

/// Write tensor payload files and construct the matching checkpoint exchange metadata.
json manifest_from_model_state(const fs::path& root,
                               const std::vector<NormalizedModelStateEntry>& entries) {
  json manifest;
  manifest["state_dict"] = json::array();
  const fs::path tensor_dir = root / "tensors";
  fs::create_directories(tensor_dir);
  mmltk::backend::ml::cuda::TensorReadbackBuffers readback;
  const torch::Tensor* largest_cuda = nullptr;
  for (const auto& entry : entries) {
    const auto bytes = tensor_nbytes(entry.tensor);
    if (entry.tensor.is_cuda() && (!largest_cuda || bytes > tensor_nbytes(*largest_cuda)))
      largest_cuda = &entry.tensor;
  }
  if (largest_cuda) {
    readback.Begin();
    readback.Reserve(std::span(largest_cuda, 1));
    readback.Release();
  }
  for (size_t index = 0U; index < entries.size(); ++index) {
    readback.Begin();
    readback.Reserve(std::span(&entries[index].tensor, 1));
    {
      const torch::Tensor tensor = readback.Stage(0);
      readback.Complete();
      const fs::path tensor_path = tensor_dir / tensor_entry_filename(index);
      write_raw_tensor_file(tensor_path, tensor);
      manifest["state_dict"].push_back(
          {{"name", entries[index].name},
           {"tensor_path", fs::relative(tensor_path, root).string()},
           {"dtype", mmltk::backend::ml::serialization::scalar_type_name(tensor.scalar_type())},
           {"sizes", tensor.sizes().vec()}});
    }
    readback.Release();
  }
  return manifest;
}
}  // namespace

DecodedNativeModelState decode_upstream_python_model_state(const fs::path& checkpoint_path) {
  ScopedTempDirectory temp_dir("mmltk_rfdetr_load_");
  const fs::path manifest_path = temp_dir.path / "manifest.json";
  const fs::path tensor_dir = temp_dir.path / "tensors";
  fs::create_directories(tensor_dir);
  NativeCheckpointMetadata evidence;
  json scalars = json::object();
  model_state_detail::visit_archive_scalars(
      evidence, [&]<std::meta::info Field>(const char* key, const auto&) {
        if constexpr (model_state_detail::query_field<Field>)
          scalars[key] = "query";
      });
  evidence.for_each_optional_field([&]<class T>(const char* key, const std::optional<T>&) {
    if constexpr (std::is_same_v<T, bool>)
      scalars[key] = "bool";
    else if constexpr (std::is_same_v<T, int64_t>)
      scalars[key] = "int";
    else {
      static_assert(std::is_same_v<T, double>);
      scalars[key] = "float";
    }
  });
  run_python_bridge("checkpoint export", {
                                           "export-upstream",
                                           "--metadata-scalars",
                                           scalars.dump(),
                                           "--input",
                                           std::filesystem::absolute(checkpoint_path).string(),
                                           "--manifest",
                                           manifest_path.string(),
                                           "--tensor-dir",
                                           tensor_dir.string(),
                                         });
  return load_checkpoint_from_manifest(manifest_path);
}

void write_upstream_model_state(const fs::path& checkpoint_path,
                                const DecodedNativeModelState& model_state) {
  const auto& entries = model_state.entries();
  if (entries.empty()) {
    throw std::invalid_argument("RF-DETR upstream checkpoint model state must not be empty");
  }
  ScopedTempDirectory temp_dir("mmltk_rfdetr_save_");
  const fs::path manifest_path = temp_dir.path / "manifest.json";
  auto manifest = manifest_from_model_state(temp_dir.path, entries);
  if (!model_state.metadata.native_configuration.empty())
    manifest["metadata"]["native_configuration"] =
        json::parse(model_state.metadata.native_configuration);
  if (!model_state.metadata.external_topology.empty())
    manifest["metadata"]["external_topology"] = json::parse(model_state.metadata.external_topology);
  if (!model_state.metadata.class_layout.slots.empty())
    manifest["metadata"]["class_layout"] =
        json::parse(encode_class_layout(model_state.metadata.class_layout));
  if (model_state.metadata.num_queries > 0)
    manifest["metadata"]["num_queries"] = model_state.metadata.num_queries;
  if (model_state.metadata.num_select > 0)
    manifest["metadata"]["num_select"] = model_state.metadata.num_select;
  model_state.metadata.for_each_optional_field(
      [&]<class Name, class Optional>(const Name& name, const Optional& field) {
        if (field)
          manifest["metadata"][name] = *field;
      });
  write_json_file(manifest_path, manifest);
  const fs::path output = std::filesystem::absolute(checkpoint_path);
  fs::create_directories(output.parent_path());
  run_python_bridge("checkpoint write", {"write-upstream", "--output", output.string(),
                                         "--manifest", manifest_path.string()});
}
}  // namespace mmltk::backend::models::rfdetr

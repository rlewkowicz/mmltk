#include "backend/data/catalog/class_catalog.h"
#include "test_support/link_wrap.h"
#include "backend/data/catalog/keypoint_schema.h"
#include "backend/data/compiler/compile_output_options.h"
#include "backend/data/loading/compiled_source_reader.h"
#include "backend/data/loading/compiled_transfer.h"
#include "backend/data/loading/data_loading_options.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include <memory>
#include <optional>
#include "frameworks/gpu/image/image_buffer.h"
#include "frameworks/gpu/memory/device_dma_session.h"
#include "backend/data/compiled/compiled_migration.h"
#include "backend/data/compiled/compiled_projection.h"
#include "backend/data/compiled/compiled_dataset.h"
#include "backend/data/compiled/compiled_object_manifest.h"
#define ONNX_NAMESPACE mmltk_onnx
#include <onnx/onnx_pb.h>
#include <onnx/shape_inference/implementation.h>
#undef ONNX_NAMESPACE
#include "backend/ml/torch/tests/catch_support.h"
#include "test_support/async/async_test_assertions.hpp"
#include "test_support/gpu/cuda_test_utils.hpp"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "backend/models/rfdetr/core/model.h"
#include "backend/models/rfdetr/core/class_layout.h"
#include "backend/models/rfdetr/core/model_info.h"
#include "backend/models/rfdetr/core/evaluator.h"
#include "common/math/linear_assignment.h"
#include "backend/models/rfdetr/core/postprocess.h"
#include "backend/models/rfdetr/core/model_state.h"
#include "backend/models/rfdetr/core/tests/checkpoint_fixture_support/oracle_archive.h"
#include "calibration/calibration_reader.h"
#include "deployment_input.h"
#include "graph/onnx_graph.h"
#include "graph/onnx_metadata.h"
#include "precision/precision_graph.h"
#include "precision/precision_graph_io.h"
#include "precision/quantization_plan.h"
#include "backend/models/rfdetr/core/tests/model_config_fixture.h"
#include "backend/models/rfdetr/contract/weight_catalog.h"
#include "calibration/quantization_probe_ort.h"
#include "backend/models/rfdetr/core/keypoint_layout.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "calibration/quantization_calibration.h"
#include "backend/models/rfdetr/augmentation/gpu_augment_types.h"
#include "backend/ml/cuda/torch_cuda_utils.h"
#include "backend/data/tests/test_fixture.h"
#include "backend/ml/runtime/backend_factory.h"
#include "backend/ml/runtime/tensorrt_runtime.h"
#include "backend/models/rfdetr/core/class_artifact.h"
#include "backend/models/rfdetr/core/artifact_publication.h"
#include "backend/ml/runtime/onnx_environment.h"
#include <cuda_runtime_api.h>
#include <onnxruntime_cxx_api.h>
#include <bit>
#include <cmath>
#include <cctype>
#include <cstring>
#include <limits>
#include "common/io/file_digest.h"
#include "common/io/file_memory.h"
#include "common/math/checked_arithmetic.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/reflection/reflection_metadata.h"
#include "test_support/filesystem_test_utils.hpp"
#include "test_support/async/async_test_utils.hpp"
#include "test_support/process/environment_test_utils.hpp"
#include "test_support/process/linux_process_test_utils.hpp"
#include <sys/resource.h>
#include <sys/inotify.h>
#include <cerrno>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_exception.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <concepts>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <format>
#include <future>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <map>
#include <numeric>
#include <ranges>
#include <set>
#include <span>
#include <stdfloat>
#include <unordered_map>
#include <utility>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>
import mmltk.backend.models.rfdetr.model_export;

namespace {
namespace test = mmltk::testsupport;
namespace gpu = mmltk::frameworks::gpu;
namespace io = mmltk::common::io;
namespace datasets = mmltk::backend::data;
namespace data_test = mmltk::backend::data::testsupport;
namespace ml_cuda = mmltk::backend::ml::cuda;
namespace reflection = mmltk::frameworks::reflection;
constexpr char kDeploymentTags[] = "[rfdetr][onnx][deployment]";
namespace rf = mmltk::backend::models::rfdetr;
namespace runtime = mmltk::backend::ml::runtime;
namespace fs = std::filesystem;
using Json = nlohmann::json;

Json read_record(const fs::path& path) {
  std::ifstream in(path);
  REQUIRE(in.is_open());
  REQUIRE(fs::file_size(path) <= 32U * 1024U * 1024U);
  return Json::parse(in);
}

fs::path verified_file(const fs::path& directory, const Json& record,
                       std::string_view expected_md5 = {}) {
  const auto filename = fs::path(record.at("file").get<std::string>());
  REQUIRE(filename == filename.filename());
  const auto path = directory / filename;
  REQUIRE_FALSE(fs::is_symlink(path));
  REQUIRE(fs::is_regular_file(path));
  const auto digests = io::try_file_digests(path, !expected_md5.empty());
  REQUIRE(digests);
  REQUIRE(digests->snapshot.bytes == record.at("bytes").get<std::uintmax_t>());
  REQUIRE(io::sha256_hex(digests->sha256) == record.at("sha256").get<std::string>());
  if (!expected_md5.empty())
    REQUIRE(digests->md5 == expected_md5);
  return path;
}

void require_evidence(bool valid, const std::string& what) {
  if (!valid)
    throw std::invalid_argument("invalid deployment evidence: " + what);
}

std::string file_digest(const fs::path& path) {
  return io::sha256_hex(io::sha256_file(path));
}

void admit_sources(const Json& manifest, const Json& pins) {
  require_evidence(manifest.at("sources") == pins, "source pins");
  for (const auto& [source, license] : pins.at("deployment_licenses").items())
    require_evidence(manifest.at("source_hashes").at(source).at("LICENSE") == license,
                     source + " license");
  for (const auto& [name, pin] : pins.at("deployment_imports").items()) {
    if (pin.contains("source"))
      require_evidence(manifest.at("source_hashes")
                               .at(pin.at("source").get<std::string>())
                               .at(pin.at("file").get<std::string>()) == pin.at("sha256"),
                       name + " source bytes");
  }
}

std::map<std::string, std::string> deployed_versions(const fs::path& oracle, const Json& payload) {
  std::map<std::string, std::string> versions;
  for (const auto* file :
       {"rfdetr_oracle_requirements.txt", "rfdetr_deployment_requirements.txt"}) {
    std::ifstream in(oracle / file);
    require_evidence(in.is_open(), file);
    for (std::string line; std::getline(in, line);) {
      if (line.empty() || line.starts_with('#'))
        continue;
      const auto equals = line.find("==");
      require_evidence(equals != std::string::npos, "unpinned distribution");
      const auto begin = equals + 2;
      versions[line.substr(0, equals)] =
          line.substr(begin, line.find_first_of(" \t", begin) - begin);
    }
  }
  const auto donor = payload.at("versions").at("tensorrt").get<std::string>();
  require_evidence(
      !donor.empty() && (!versions.contains("tensorrt") || versions.at("tensorrt") == donor),
      "conflicting TensorRT donor pin");
  versions.emplace("tensorrt", donor);
  return versions;
}

void admit_distribution(const Json& actual, const std::string& distribution,
                        const std::map<std::string, std::string>& versions) {
  const auto expected = versions.find(distribution);
  require_evidence(expected != versions.end() && !expected->second.empty() &&
                       actual.at("distribution") == distribution &&
                       actual.at("version") == expected->second,
                   distribution + " distribution");
}

void admit_software(const Json& manifest, const fs::path& repository) {
  const auto oracle = repository / "tools/oracle";
  const auto pins = read_record(oracle / "rfdetr_sources.json");
  admit_sources(manifest, pins);
  require_evidence(
      manifest.at("mode") == "quantization" &&
          manifest.at("source_manifest_sha256") == file_digest(oracle / "rfdetr_sources.json"),
      "source manifest");
  for (const auto* key : {"producer_sha256", "fingerprint"})
    static_cast<void>(io::parse_sha256_hex(manifest.at(key).get<std::string>()));
  const auto& environment = manifest.at("environment");
  const auto& requirements = environment.at("requirements");
  const auto file = oracle / "rfdetr_deployment_requirements.txt";
  require_evidence(requirements.at("sha256") == file_digest(file) &&
                       requirements.at("bytes") == fs::file_size(file),
                   "deployment requirements");
  const auto payload = read_record(repository / "docker/nvidia-payload.json");
  const auto cuda = payload.at("versions").at("cuda").get<std::string>();
  const auto& donor = environment.at("donor");
  require_evidence(donor.at("torch") == payload.at("donor_metadata").at("torch_runtime_version") &&
                       donor.at("distributions").at("torch") ==
                           payload.at("donor_metadata").at("torch_distribution_version") &&
                       donor.at("cuda") == cuda.substr(0, cuda.rfind('.')),
                   "donor Torch/CUDA");
  require_evidence(environment.at("calibration_provider") == "CPUExecutionProvider" &&
                       environment.at("calibration_execution_order") == "PRIORITY_BASED",
                   "calibration execution");
  const auto& imports = environment.at("imports");
  const auto versions = deployed_versions(oracle, payload);
  require_evidence(imports.size() == pins.at("deployment_imports").size(), "import inventory");
  for (const auto& [name, pin] : pins.at("deployment_imports").items()) {
    const auto& actual = imports.at(name);
    fs::path root;
    if (pin.contains("source")) {
      root = pin.at("source") == "plus" ? "/plus-upstream" : "/upstream";
      if (pin.contains("version"))
        require_evidence(actual.at("version") == pin.at("version"), name + " version");
    } else {
      root = fs::path("/opt/rfdetr-oracle") / pin.at("overlay").get<std::string>();
      const auto distribution = pin.at("distribution").get<std::string>();
      admit_distribution(actual, distribution, versions);
      std::set<std::string> licenses;
      for (const auto& item : actual.at("licenses"))
        licenses.insert(item.at("sha256").get<std::string>());
      require_evidence(licenses == pin.at("license_sha256").get<std::set<std::string>>(),
                       name + " distribution license");
    }
    require_evidence(actual.at("path") == (root / pin.at("file").get<std::string>()).string() &&
                         actual.at("sha256") == pin.at("sha256"),
                     name + " imported bytes");
  }
}

using ImageIds = std::set<std::int64_t>;

ImageIds admit_split(const Json& selected) {
  ImageIds result;
  std::int64_t previous = -1;
  for (const auto& sample : selected) {
    const auto id = sample.at("image_id").get<std::int64_t>();
    require_evidence(
        id > previous && sample.at("image").at("file") == std::format("{:012}.jpg", id),
        "image identity/order");
    result.insert(id);
    previous = id;
  }
  require_evidence(!result.empty(), "empty split");
  return result;
}

void admit_ground_truth(const Json& ground_truth, const ImageIds& expected) {
  ImageIds images, annotated;
  for (const auto& image : ground_truth.at("images")) {
    const auto id = image.at("id").get<std::int64_t>();
    require_evidence(
        images.insert(id).second && image.at("file_name") == std::format("{:012}.jpg", id),
        "ground-truth image identity");
  }
  for (const auto& label : ground_truth.at("annotations"))
    annotated.insert(label.at("image_id").get<std::int64_t>());
  require_evidence(images == expected && annotated == expected, "ground-truth split membership");
}

void admit_normalized_input(const fs::path& path, const Json& record, const Json& samples,
                            std::uint32_t side) {
  const auto shape = Json::array({samples.size(), 3, side, side});
  require_evidence(record.at("shape") == shape && record.at("dtype") == "<f4" &&
                       record.at("rows").size() == samples.size(),
                   "normalized split geometry");
  const auto file = io::MappedFile::open_readonly(path.string());
  const std::span data(file.data(), file.size());
  const std::array<std::uint8_t, 8> signature{0x93, 'N', 'U', 'M', 'P', 'Y', 1, 0};
  require_evidence(data.size() >= 10 && std::ranges::equal(data.first(8), signature),
                   "normalized NumPy signature");
  const auto length = static_cast<std::size_t>(data[8]) + 256U * data[9];
  require_evidence(length <= data.size() - 10, "normalized NumPy header length");
  const std::string_view header(reinterpret_cast<const char*>(data.data() + 10), length);
  const auto fields =
      std::format("{{'descr': '<f4', 'fortran_order': False, 'shape': ({}, 3, {}, {}), }}",
                  samples.size(), side, side);
  require_evidence(
      header.starts_with(fields) && header.ends_with('\n') &&
          header.substr(fields.size()).find_first_not_of(" \n") == std::string_view::npos,
      "normalized NumPy header");
  const auto row_bytes = std::size_t{3} * side * side * sizeof(float);
  const auto pixels = data.subspan(10 + length);
  require_evidence(pixels.size() == samples.size() * row_bytes, "normalized NumPy payload length");
  for (std::size_t i = 0; i < samples.size(); ++i) {
    const auto& row = record.at("rows").at(i);
    require_evidence(row.at("image_id") == samples.at(i).at("image_id") &&
                         row.at("image_sha256") == samples.at(i).at("image").at("sha256"),
                     "normalized row source");
    require_evidence(row.at("sha256") ==
                         io::sha256_hex(io::sha256_bytes(pixels.subspan(i * row_bytes, row_bytes))),
                     "normalized row bytes");
  }
}

std::vector<std::string> admit_output_roles(const rf::ModelInfo& graph, rf::ModelTask task,
                                            const Json& record) {
  require_evidence(graph.output_contract && graph.output_contract->task == task &&
                       graph.outputs.size() == rf::RfdetrOutputSchema::count(task),
                   "task role count");
  std::vector<std::string> names, roles;
  for (const auto& output : graph.outputs) {
    const auto role = rf::RfdetrOutputSchema::canonical_role(output.name, true);
    require_evidence(role != rf::RfdetrOutputRole::Unspecified && role == output.role,
                     "upstream output name");
    names.emplace_back(output.name);
    roles.emplace_back(reflection::enum_name(role));
  }
  require_evidence(record.at("output_names") == names && record.at("output_roles") == roles,
                   "ordered output roles");
  return roles;
}
namespace pg = rf::precision;
static_assert(std::movable<pg::AdmittedGraph> && !std::copyable<pg::AdmittedGraph> &&
              !std::default_initializable<pg::AdmittedGraph>);
static_assert(
    std::same_as<decltype(std::declval<pg::AdmittedGraph&>().source()), const pg::Model&>);
static_assert(std::same_as<decltype(std::declval<pg::AdmittedGraph&>().input()),
                           const rf::AdmittedDeploymentInput&>);
static_assert(std::same_as<decltype(std::declval<pg::AdmittedGraph&>().source_files()),
                           const pg::AdmittedGraph::SourceFiles&>);

rf::DeploymentBuild mixed_build() {
  rf::DeploymentBuild build;
  build.precision = rf::DeploymentPrecision::MixedInt8Float16;
  build.calibration = rf::DeploymentCalibration{.source = rf::CalibrationSource::NormalizedArray,
                                                .path = "calibration.npy"};
  return build;
}

pg::Value value_info(std::string name, int type, std::initializer_list<std::int64_t> shape) {
  pg::Value value;
  value.set_name(std::move(name));
  auto* tensor = value.mutable_type()->mutable_tensor_type();
  tensor->set_elem_type(type);
  for (auto dim : shape)
    tensor->mutable_shape()->add_dim()->set_dim_value(dim);
  return value;
}

pg::Model graph_fixture(std::int64_t opset) {
  pg::Model model;
  model.set_ir_version(9);
  model.add_opset_import()->set_version(opset);
  return model;
}

void patch_strides(pg::Node& convolution, int patch) {
  auto& strides = *convolution.add_attribute();
  strides.set_name("strides");
  strides.set_type(pg::Attribute::INTS);
  strides.add_ints(patch);
  strides.add_ints(patch);
}

pg::Tensor& true_condition(pg::Graph& graph) {
  auto& predicate = *graph.add_initializer();
  predicate.set_name("condition");
  predicate.set_data_type(pg::Tensor::BOOL);
  predicate.add_int32_data(1);
  return predicate;
}

pg::Tensor& float_initializer(pg::Graph& graph, std::string name,
                              std::initializer_list<std::int64_t> shape) {
  auto& tensor = *graph.add_initializer();
  tensor.set_name(std::move(name));
  tensor.set_data_type(pg::Tensor::FLOAT);
  for (auto extent : shape)
    tensor.add_dims(extent);
  return tensor;
}

void float_vector(pg::Graph& graph, std::string name, std::span<const float> values) {
  auto& tensor =
      float_initializer(graph, std::move(name), {static_cast<std::int64_t>(values.size())});
  for (auto value : values)
    tensor.add_float_data(value);
}

datasets::CompiledDataset compiled_calibration_fixture(const data_test::FixtureSpec& spec) {
  data_test::create_compiled_fixture(spec, false);
  return datasets::CompiledDataset::open(data_test::compiled_bin_path(spec));
}

pg::Model tiny_graph(std::int64_t batch = 1, std::int64_t height = 1, std::int64_t width = 4) {
  auto model = graph_fixture(17);
  auto& g = *model.mutable_graph();
  g.set_name("detection");
  const auto rows = 3 * height * width / 4;
  *g.add_input() = value_info("pixels", pg::Tensor::FLOAT, {batch, 3, height, width});
  for (auto name : {"dets", "labels"})
    *g.add_output() = value_info(name, pg::Tensor::FLOAT, {batch, rows, 4});
  auto& weight = float_initializer(g, "weight", {4, 4});
  for (int i = 0; i < 16; ++i)
    weight.add_float_data(static_cast<float>(i) / 8);
  pg::append_integers(g, "dims", std::array<std::int64_t, 3>{batch, rows, 4});
  pg::append_op(*g.mutable_node(), "Reshape", "reshape", {"pixels", "dims"}, "rows");
  pg::append_op(*g.mutable_node(), "Identity", "alias", {"weight"}, "aliased");
  pg::append_op(*g.mutable_node(), "MatMul", "/transformer/decoder/linear/MatMul",
                {"rows", "aliased"}, "labels");
  pg::append_op(*g.mutable_node(), "Identity", "boxes", {"labels"}, "dets");
  return model;
}

int fixture_producer(const pg::Graph& graph, std::string_view output,
                     std::string_view op = "MatMul", int inputs = 2) {
  CAPTURE(output, op);
  int index = -1;
  for (int i = 0; i < graph.node_size(); ++i) {
    for (const auto& name : graph.node(i).output()) {
      if (name != output)
        continue;
      REQUIRE(index == -1);
      index = i;
    }
  }
  REQUIRE(index >= 0);
  const auto& node = graph.node(index);
  REQUIRE(node.op_type() == op);
  REQUIRE(node.input_size() == inputs);
  REQUIRE(node.output_size() == 1);
  return index;
}

class CpuProbe final {
public:
  explicit CpuProbe(const pg::Model& model) { open(model); }

  CpuProbe(int threads, const pg::Model& model) { open(model, threads); }

  CpuProbe(pg::Model& model, std::span<const std::string> additional) {
    auto& g = *model.mutable_graph();
    auto outputs = g.output_size();
    std::vector<const pg::Value*> additional_outputs;
    additional_outputs.reserve(additional.size());
    {
      const pg::Index values(g);
      for (const auto& name : additional) {
        if (values.is_output(name))
          continue;
        const auto* declaration = values.declaration(name);
        REQUIRE(declaration);
        additional_outputs.push_back(declaration);
      }
    }
    for (const auto* declaration : additional_outputs)
      *g.add_output() = *declaration;
    open(model);
    g.mutable_output()->DeleteSubrange(outputs, g.output_size() - outputs);
  }

  std::map<std::string, torch::Tensor> run(const torch::Tensor& input) {
    auto memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    auto value = Ort::Value::CreateTensor<float>(memory, input.data_ptr<float>(), input.numel(),
                                                 input.sizes().data(), input.dim());
    auto* name = input_.c_str();
    std::vector<const char*> output_names;
    for (const auto& s : names_)
      output_names.push_back(s.c_str());
    auto result =
        session_.Run(Ort::RunOptions{}, &name, &value, 1, output_names.data(), output_names.size());
    std::map<std::string, torch::Tensor> tensors;
    for (std::size_t i = 0; i < result.size(); ++i) {
      const auto type = result[i].GetTensorTypeAndShapeInfo();
      REQUIRE(type.GetElementType() == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT);
      tensors.emplace(names_[i], torch::from_blob(result[i].GetTensorMutableData<float>(),
                                                  type.GetShape(), torch::kFloat32)
                                     .clone());
    }
    return tensors;
  }

private:
  void open(const pg::Model& model, int threads = 1) {
    input_ = pg::image_input(model.graph()).name();
    Ort::SessionOptions options;
    options.SetIntraOpNumThreads(threads);
    options.SetInterOpNumThreads(threads);
    options.SetGraphOptimizationLevel(ORT_ENABLE_ALL);
    const auto bytes = model.SerializeAsString();
    session_ = Ort::Session(environment_.get(), bytes.data(), bytes.size(), options);
    for (const auto& v : model.graph().output())
      names_.push_back(v.name());
  }

  runtime::OnnxEnvironment environment_{ORT_LOGGING_LEVEL_ERROR, "deployment-graph"};
  Ort::Session session_{nullptr};
  std::vector<std::string> names_;
  std::string input_;
};

void convert_and_check_types(pg::Model& model) {
  pg::convert_fp16(model);
  REQUIRE_NOTHROW(mmltk_onnx::shape_inference::InferShapes(
      model, mmltk_onnx::OpSchemaRegistry::Instance(), mmltk_onnx::ShapeInferenceOptions(true, 1)));
}

void check_plan(const pg::Model& graph, const pg::Int8Plan& plan, const Json& expected) {
  pg::Index index(graph.graph());
  Json weights = Json::array(), slots = Json::array();
  for (const auto& [node, tensor, axis] : plan.weighted()) {
    weights.push_back(node);
    REQUIRE(index.require_input(node, 1) == tensor);
    if (!expected.contains("selected_weights"))
      continue;
    const auto& weight = expected.at("selected_weights").at(node);
    REQUIRE(tensor == weight.at("input").get<std::string>());
    REQUIRE(axis == weight.at("axis").get<int>());
    const auto* t = index.constant(tensor);
    REQUIRE(t != nullptr);
    REQUIRE(std::vector<std::int64_t>(t->dims().begin(), t->dims().end()) ==
            weight.at("shape").get<std::vector<std::int64_t>>());
    const auto bytes = pg::floating_bytes(*t);
    REQUIRE(io::sha256_hex(io::sha256_bytes(
                std::span(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()))) ==
            weight.at("sha256").get<std::string>());
  }
  std::unordered_map<std::string, const Json*> inventory;
  if (expected.contains("nodes"))
    for (const auto& node : expected.at("nodes"))
      inventory.emplace(node.at("name").get<std::string>(), &node);
  for (const auto& slot : plan.activations()) {
    slots.push_back({slot.node, slot.slot});
    REQUIRE(index.require_input(slot.node, slot.slot) == slot.tensor);
    if (expected.contains("nodes")) {
      REQUIRE(inventory.contains(slot.node));
      REQUIRE(inventory.at(slot.node)->at("inputs").at(slot.slot) == slot.tensor);
    }
  }
  REQUIRE(weights == expected.at("weighted"));
  REQUIRE(slots == expected.at("activations"));
}

torch::Tensor normalized_row(const fs::path& path, int side, std::size_t row) {
  auto file = io::MappedFile::open_readonly(path.string());
  const auto bytes = std::span(file.data(), file.size());
  REQUIRE(bytes.size() >= 10);
  const auto header = 10U + bytes[8] + 256U * bytes[9];
  const auto count = std::size_t{3} * side * side;
  const auto data =
      bytes.subspan(header).subspan(row * count * sizeof(float), count * sizeof(float));
  auto t = torch::empty({1, 3, side, side}, torch::kFloat32);
  std::memcpy(t.data_ptr<float>(), data.data(), data.size());
  return t;
}

void write_graph(const fs::path&, const pg::Model&);
void write_npy(const fs::path&, std::string, std::array<int, 4>, std::span<const float>,
               bool fortran = false);

void compare_rounding_axes(const pg::Model& upstream, const Json& cases) {
  const test::ScopedTempDir temp("upstream-rounding");
  const auto source = temp / "axes.onnx", inputs = temp / "ones.npy";
  std::vector<float> image(9, 1.F);
  write_npy(inputs, "<f4", {1, 3, 1, 3}, image);
  auto request = mixed_build();
  request.calibration->path = inputs;
  auto stream = ml_cuda::getStreamFromPool(false, 0);
  const auto* weight = pg::Index(upstream.graph()).constant("weight");
  REQUIRE(weight);
  for (const auto& reference : cases) {
    const auto axis = reference.at("axis").get<int>();
    CAPTURE(axis);
    auto source_model = graph_fixture(19);
    auto& g = *source_model.mutable_graph();
    g.set_name("rounding");
    *g.add_input() = value_info("pixels", pg::Tensor::FLOAT, {1, 3, 1, 3});
    *g.add_output() = value_info("dets", pg::Tensor::FLOAT, {1, 3, 4});
    *g.add_output() = value_info("labels", pg::Tensor::FLOAT, {1, 3, 3});
    *g.add_initializer() = *weight;
    pg::append_integers(g, "rows_shape", std::array<std::int64_t, 2>{3, 3});
    pg::append_integers(g, "labels_shape", std::array<std::int64_t, 3>{1, 3, 3});
    pg::append_op(*g.mutable_node(), "Reshape", "rows", {"pixels", "rows_shape"}, "flat");
    const std::string layer = "/transformer/decoder/projection";
    auto& projection = pg::append_op(*g.mutable_node(), axis == 0 ? "Gemm" : "MatMul", layer,
                                     {"flat", "weight"}, "y");
    if (axis == 0)
      pg::integer_attribute(projection, "transB", 1);
    pg::append_op(*g.mutable_node(), "Reshape", "logits", {"y", "labels_shape"}, "labels");
    auto& boxes = float_initializer(g, "boxes", {1, 3, 4});
    for (int n = 0; n < 12; ++n)
      boxes.add_float_data(0);
    pg::append_op(*g.mutable_node(), "Identity", "box_head", {"boxes"}, "dets");
    write_graph(source, source_model);
    auto admitted = pg::open_graph(source, request);
    pg::CalibrationReader reader(admitted.input());
    auto result = pg::prepare_mixed_graph(admitted, pg::plan_mixed_graph(admitted), reader, 0,
                                          stream.stream());
    pg::Index index(result.model.graph());
    const auto* dq = index.producer(index.require_input(layer, 1));
    REQUIRE(dq);
    REQUIRE(pg::integer(*dq, "axis", -1) == axis);
    const auto* quantized = index.constant(dq->input(0));
    REQUIRE(quantized);
    const auto* steps = index.constant(dq->input(1));
    REQUIRE(steps);
    auto scales = pg::FloatingElements(*steps);
    for (int r = 0; r < 3; ++r) {
      REQUIRE(scales[r] == reference.at("scales")[r].get<double>());
      for (int c = 0; c < 3; ++c)
        REQUIRE(int(std::bit_cast<std::int8_t>(quantized->raw_data().at(3 * r + c))) ==
                reference.at("integers")[r][c].get<int>());
    }
  }
}

void compare_preprocessed(const rf::AdmittedDeploymentInput& input, const fs::path& reference,
                          std::size_t rows) {
  pg::CalibrationReader reader(input);
  REQUIRE(reader.size() == rows);
  auto expected_input = input;
  expected_input.graph_batch = 1;
  expected_input.calibration =
      rf::DeploymentCalibration{rf::CalibrationSource::NormalizedArray, reference, 1};
  pg::CalibrationReader expected(expected_input);
  REQUIRE(expected.size() == rows);
  std::vector<float> batch(reader.batch_elements()), row(expected.batch_elements());
  for (int replay = 0; replay < 2; ++replay) {
    reader.require_sources_unchanged();
    for (std::size_t first = 0; first < rows;) {
      const auto real = reader.read_batch(first, batch);
      for (std::size_t n = 0; n < std::size_t(input.graph_batch); ++n) {
        REQUIRE(expected.read_batch(first + std::min(n, real - 1), row) == 1);
        auto observed = std::span(batch).subspan(n * row.size(), row.size());
        // Different CPU-vector interpolation orders can change the final normalized
        // value by a few FP32 ulps. Array conversion has identical stored FP32 bits.
        if (input.calibration->source == rf::CalibrationSource::NormalizedArray)
          REQUIRE(std::ranges::equal(row, observed));
        else {
          float peak = 0;
          for (std::size_t j = 0; j < row.size(); ++j)
            peak = std::max(peak, std::abs(row[j] - observed[j]));
          REQUIRE(peak <= 2e-6F);
        }
      }
      first += real;
    }
  }
}

void check_preprocessing_inventory(const fs::path& root, const Json& cases) {
  std::set<std::string> pending{"rotated-jpeg",
                                "webp",
                                "gray16",
                                "rle4",
                                "rle8",
                                "cmyk",
                                "xmp-before-trailing",
                                "raw-after-xmp",
                                "binary-before-xmp",
                                "xmp-element",
                                "trailing-exif",
                                "big-endian-c",
                                "fortran-half",
                                "fortran-big-endian",
                                "bmp-555",
                                "bmp-565",
                                "bmp-core-1",
                                "bmp-core-4",
                                "bmp-linear4",
                                "bmp-invalid-layout",
                                "bmp-short-delta",
                                "bmp-64",
                                "bmp-bitfields24",
                                "bmp-rle4-absolute",
                                "bmp-rle8-delta",
                                "bmp-32-bgrx",
                                "bmp-32-xbgr",
                                "bmp-32-bgxr",
                                "bmp-32-abgr",
                                "bmp-32-rgba",
                                "bmp-32-bgra",
                                "bmp-32-bgar",
                                "bmp-32-zero"};
  for (const auto& record : cases) {
    const auto name = record.at("name").get<std::string>();
    CAPTURE(name);
    REQUIRE(pending.erase(name) == 1);
    const bool images = record.at("directory").get<bool>();
    const fs::path filename = record.at("source").get<std::string>();
    REQUIRE(filename == filename.filename());
    const auto source = root / filename;
    REQUIRE(record.at("files").size() == 1);
    const auto input_file = verified_file(images ? source : root, record.at("files")[0]);
    if (images)
      REQUIRE(std::ranges::distance(fs::directory_iterator(source)) == 1);
    else
      REQUIRE(source == input_file);
    if (name == "bmp-invalid-layout" || name == "bmp-short-delta") {
      REQUIRE(images);
      REQUIRE(record.at("refusal") == (name == "bmp-invalid-layout" ? "OSError" : "ValueError"));
      pg::CalibrationReader reader(
          {rf::ModelTask::Detection, 1, 3, 5, 7,
           rf::DeploymentCalibration{rf::CalibrationSource::ImageDirectory, source, 1}});
      std::vector<float> batch(reader.batch_elements());
      CHECK_THROWS_WITH(reader.read_batch(0, batch),
                        Catch::Matchers::ContainsSubstring(input_file.filename().string()));
      continue;
    }
    const auto expected = verified_file(root, record.at("expected"));
    const auto count = images ? 1 : 3;
    const int channels = name == "rle4" ? 1 : 3;
    REQUIRE(record.at("channels") == channels);
    REQUIRE(record.at("shape") == Json::array({count, channels, 5, 7}));
    REQUIRE(record.at("dtype") == "<f4");
    const auto file = io::MappedFile::open_readonly(expected.string());
    const auto row_bytes = channels * 5 * 7 * sizeof(float);
    REQUIRE(file.size() > std::size_t(count) * row_bytes);
    const auto bytes = std::span(file.data(), file.size()).last(std::size_t(count) * row_bytes);
    REQUIRE(record.at("rows").size() == std::size_t(count));
    for (int n = 0; n < count; ++n)
      REQUIRE(record.at("rows")[n] ==
              io::sha256_hex(io::sha256_bytes(bytes.subspan(n * row_bytes, row_bytes))));
    REQUIRE(record.at("normalized_sha256") == io::sha256_hex(io::sha256_bytes(bytes)));
    compare_preprocessed({rf::ModelTask::Detection, 2, channels, 5, 7,
                          rf::DeploymentCalibration{images ? rf::CalibrationSource::ImageDirectory
                                                           : rf::CalibrationSource::NormalizedArray,
                                                    source, 1}},
                         expected, count);
  }
  REQUIRE(pending.empty());
}

pg::Names query_selection_dependents(const pg::Graph& graph) {
  pg::Names values;
  for (const auto& node : graph.node())
    if (node.op_type() == "TopK" || std::ranges::any_of(node.input(), [&](const auto& input) {
          return values.contains(input);
        }))
      values.insert(node.output().begin(), node.output().end());
  return values;
}

pg::CalibrationStatistics compare_measured(const pg::CalibrationStatistics& stats,
                                           const rf::testsupport::OracleArchive& oracle,
                                           const pg::Graph& graph, const fs::path& report_path) {
  auto reference = stats;
  const auto selected_queries = query_selection_dependents(graph);
  const auto ordered = oracle.ordered_defined_names("");
  REQUIRE_FALSE(ordered.empty());
  REQUIRE(ordered.size() == oracle.names("").size());
  std::size_t next = 0;
  Json report = Json::array();
  const auto compare = [&](std::string name, std::span<double> values, bool rounded = false) {
    CAPTURE(name);
    REQUIRE(next < ordered.size());
    REQUIRE(name == ordered[next]);
    ++next;
    const auto expected = oracle.tensor(name).to(torch::kDouble).flatten();
    REQUIRE(expected.numel() == std::ssize(values));
    REQUIRE_FALSE(values.empty());
    double maximum_absolute = 0, maximum_ratio = 0;
    std::size_t worst = 0;
    for (std::size_t i = 0; i < values.size(); ++i) {
      // Smoothing/ranges are continuous FP32 reductions. Bias correction also
      // contains FP16 casts and INT8 rounding: a sub-ULP smoothing difference can
      // change a quantized weight by one integer. Compare those results with the
      // existing half-precision bound; exact emission is checked separately using
      // identical upstream statistics, rather than two different calibrations.
      const double v = expected.data_ptr<double>()[i];
      REQUIRE(std::isfinite(values[i]));
      REQUIRE(std::isfinite(v));
      const auto absolute = std::abs(values[i] - v);
      const auto ratio =
          absolute / (rounded ? .002 + .015 * std::abs(v) : 2e-5 + 3e-4 * std::abs(v));
      maximum_absolute = std::max(maximum_absolute, absolute);
      if (ratio > maximum_ratio) {
        maximum_ratio = ratio;
        worst = i;
      }
    }
    const std::string_view range_prefix = "calibrate_ranges/";
    const bool after_selection = name.starts_with(range_prefix) &&
                                 selected_queries.contains(name.substr(range_prefix.size()));
    report.push_back({{"name", name},
                      {"elements", values.size()},
                      {"maximum_absolute", maximum_absolute},
                      {"maximum_tolerance_ratio", maximum_ratio},
                      {"depends_on_query_selection", after_selection},
                      {"worst_index", worst},
                      {"actual", values[worst]},
                      {"expected", expected.data_ptr<double>()[worst]}});
    std::copy_n(expected.data_ptr<double>(), values.size(), values.begin());
  };
  for (auto& [n, v] : reference.smoothing)
    compare("measure_smoothing_scales/" + n, v);
  for (auto& [n, v] : reference.ranges)
    compare("calibrate_ranges/" + n, {&v, 1});
  for (auto& [n, v] : reference.bias_shifts)
    compare("measure_mlp_bias_shifts/" + n, v, true);
  REQUIRE(next == ordered.size());
  fs::create_directories(report_path.parent_path());
  {
    std::ofstream output(report_path);
    output << report.dump(2);
    output.close();
    REQUIRE(output.good());
  }
  for (const auto& measurement : report) {
    CAPTURE(measurement);
    // TopK is discontinuous: different CPU/CUDA selections do not measure the
    // same decoder activations. Keep their ranges as drift evidence. Exact
    // emission is checked separately with identical reference statistics.
    if (!measurement.at("depends_on_query_selection").get<bool>())
      CHECK(measurement.at("maximum_tolerance_ratio").get<double>() <= 1.0);
  }
  return reference;
}

void compare_mixed(const pg::Model& model, const pg::Model& upstream, const Json& plan,
                   const pg::MixedGraphPlan& original, const pg::CalibrationStatistics& measured,
                   const rf::testsupport::OracleArchive& statistics) {
  const pg::Index actual(model.graph()), expected(upstream.graph());
  const pg::Index source(original.calibration.graph());
  const auto dq = [&](const pg::Index& index, const std::string& node,
                      int slot) -> const pg::Node& {
    const auto* quantized = index.producer(index.require_input(node, slot));
    REQUIRE(quantized);
    REQUIRE(quantized->op_type() == "DequantizeLinear");
    REQUIRE(quantized->input_size() == 3);
    return *quantized;
  };
  for (const auto& weighted : plan.at("weighted")) {
    const auto name = weighted.get<std::string>();
    CAPTURE(name);
    const auto& a = dq(actual, name, 1);
    const auto& e = dq(expected, name, 1);
    REQUIRE(pg::integer(a, "axis", -1) == pg::integer(e, "axis", -1));
    for (int i : {0, 1, 2}) {
      const auto* value = actual.constant(a.input(i));
      const auto* oracle = expected.constant(e.input(i));
      REQUIRE(value);
      REQUIRE(oracle);
      REQUIRE(value->data_type() == oracle->data_type());
      REQUIRE(std::ranges::equal(value->dims(), oracle->dims()));
      const auto actual_bytes = i == 1 ? pg::floating_bytes(*value) : value->raw_data();
      const auto expected_bytes = i == 1 ? pg::floating_bytes(*oracle) : oracle->raw_data();
      REQUIRE(actual_bytes.size() == expected_bytes.size());
      std::size_t different = 0;
      for (std::size_t offset = 0; offset < actual_bytes.size(); ++offset)
        different += actual_bytes[offset] != expected_bytes[offset];
      CAPTURE(i, different, actual_bytes.size());
      Json boundaries = Json::array();
      if (i == 0 && different) {
        for (const auto& norm : original.plan.smoothing()) {
          if (!std::ranges::any_of(norm.readers,
                                   [&](const auto& reader) { return reader.node == name; }))
            continue;
          const auto found = std::ranges::find(measured.smoothing, norm.node,
                                               &pg::ChannelStatistics::value_type::first);
          REQUIRE(found != measured.smoothing.end());
          const auto scales = statistics.tensor("measure_smoothing_scales/" + norm.node)
                                  .to(torch::kDouble)
                                  .contiguous();
          const auto* tensor = source.constant(source.require_input(name, 1));
          REQUIRE(tensor);
          const pg::FloatingElements weights(*tensor), actual_steps(*actual.constant(a.input(1))),
              expected_steps(*expected.constant(e.input(1)));
          const auto columns = static_cast<std::size_t>(tensor->dims(1));
          for (std::size_t offset = 0; offset < actual_bytes.size() && boundaries.size() < 4;
               ++offset) {
            if (actual_bytes[offset] == expected_bytes[offset])
              continue;
            const auto channel = offset / columns;
            const float weight_value = weights[offset];
            const double first = found->second.at(channel),
                         second = scales.data_ptr<double>()[channel];
            const float half = static_cast<float>(static_cast<std::float16_t>(weight_value));
            const float native_half =
                static_cast<float>(static_cast<std::float16_t>(double(half) * first));
            const float upstream_half =
                static_cast<float>(static_cast<std::float16_t>(double(half) * second));
            boundaries.push_back(
                {{"offset", offset},
                 {"original", weight_value},
                 {"native_smoothing", first},
                 {"upstream_smoothing", second},
                 {"native_half", native_half},
                 {"upstream_half", upstream_half},
                 {"native_quotient", native_half / actual_steps[offset % columns]},
                 {"upstream_quotient", upstream_half / expected_steps[offset % columns]},
                 {"native_int8", static_cast<int>(static_cast<std::int8_t>(actual_bytes[offset]))},
                 {"upstream_int8",
                  static_cast<int>(static_cast<std::int8_t>(expected_bytes[offset]))}});
          }
        }
      }
      INFO("rounding boundaries: " << boundaries.dump());
      REQUIRE(different == 0);
    }
  }
  std::map<std::string, std::string> shared;
  for (const auto& pair : plan.at("activations")) {
    const auto name = pair[0].get<std::string>();
    const int slot = pair[1].get<int>();
    const auto& a = dq(actual, name, slot);
    const auto& e = dq(expected, name, slot);
    auto* aq = actual.producer(a.input(0));
    auto* eq = expected.producer(e.input(0));
    REQUIRE(aq);
    REQUIRE(eq);
    REQUIRE(aq->op_type() == "QuantizeLinear");
    REQUIRE(aq->input(1) == a.input(1));
    REQUIRE(aq->input(2) == a.input(2));
    const auto* value = actual.constant(a.input(1));
    const auto* oracle = expected.constant(e.input(1));
    REQUIRE(value);
    REQUIRE(oracle);
    const double step = pg::FloatingElements(*value)[0],
                 expected_step = pg::FloatingElements(*oracle)[0];
    REQUIRE(std::abs(step - expected_step) <= 2e-5 + 3e-4 * expected_step);
    auto [binding, created] = shared.emplace(eq->input(0), a.output(0));
    if (!created)
      REQUIRE(binding->second == a.output(0));
  }
}

void compare_guard_rows(const pg::Graph& original, const pg::Node& gate, const pg::Node& soft) {
  // Slice the emitted predicate and probability graph at the actual score edge.
  // This keeps the production constants, axes, casts and Where branch ordering.
  auto model = graph_fixture(19);
  auto& g = *model.mutable_graph();
  g.set_name("native-guard");
  const auto& score = soft.input(0);
  *g.add_input() = value_info(score, pg::Tensor::FLOAT, {1, 1, 3, 3});
  *g.add_output() = value_info(gate.output(0), pg::Tensor::FLOAT, {1, 1, 3, 3});
  pg::Names needed{gate.output(0)};
  for (int i = original.node_size() - 1; i >= 0; --i) {
    const auto& n = original.node(i);
    if (!std::ranges::any_of(
            n.output(), [&](const auto& name) { return name != score && needed.contains(name); }))
      continue;
    for (const auto& input : n.input())
      needed.insert(input);
  }
  for (const auto& t : original.initializer())
    if (needed.contains(t.name()))
      *g.add_initializer() = t;
  for (const auto& n : original.node())
    if (std::ranges::any_of(n.output(),
                            [&](const auto& out) { return out != score && needed.contains(out); }))
      *g.add_node() = n;
  const float inf = -std::numeric_limits<float>::infinity(),
              nan = std::numeric_limits<float>::quiet_NaN();
  const auto scores =
      torch::tensor({inf, inf, inf, 0.F, inf, 0.F, nan, 0.F, 0.F}).reshape({1, 1, 3, 3});
  const auto expected =
      torch::tensor({0.F, 0.F, 0.F, .5F, 0.F, .5F, nan, nan, nan}).reshape_as(scores);
  const rf::AdmittedDeploymentInput input{rf::ModelTask::Detection, 1, 1, 3, 3, {}};
  for (bool half : {false, true}) {
    if (half)
      pg::prepare_deployment_graph(model, input, rf::DeploymentPrecision::Float16);
    const auto actual = CpuProbe(model, {}).run(scores).at(gate.output(0));
    CHECK(torch::allclose(actual, expected, 0, 0, true));
  }
}

std::string channel_digest(const pg::Index& index, const pg::PlannedWeight& w) {
  auto* tensor = index.constant(w.tensor);
  REQUIRE(tensor);
  auto bytes = pg::floating_bytes(*tensor);
  const std::vector<std::int64_t> dims(tensor->dims().begin(), tensor->dims().end());
  auto value = torch::from_blob(bytes.data(), dims, torch::kFloat32);
  if (w.axis == 1)
    value = value.transpose(0, 1);
  value = value.contiguous();
  return io::sha256_hex(io::sha256_bytes(
      std::span(static_cast<const std::uint8_t*>(value.const_data_ptr()), value.nbytes())));
}

constexpr std::string_view attention_prefix =
    "/backbone/backbone.0/encoder/encoder/encoder/layer.0/attention/";

pg::Model attention_fixture(int length) {
  auto model = graph_fixture(19);
  auto& g = *model.mutable_graph();
  g.set_name("attention");
  *g.add_input() = value_info("x", pg::Tensor::FLOAT, {1, 1, length, 16});
  *g.add_output() = value_info("projected", pg::Tensor::FLOAT, {1, 1, length, 16});
  const std::string prefix(attention_prefix);
  auto& weight = float_initializer(g, "w", {16, 16});
  for (int i = 0; i < 256; ++i)
    weight.add_float_data(i % 17 == 0 ? 1.F : 0.F);
  for (auto part : {"q", "k", "v"})
    pg::append_op(*g.mutable_node(), "MatMul", prefix + part, {"x", "w"}, part);
  auto& trans = pg::append_op(*g.mutable_node(), "Transpose", "transposed", {"k"}, "kt");
  auto* order = trans.add_attribute();
  order->set_name("perm");
  order->set_type(pg::Attribute::INTS);
  for (int dim : {0, 1, 3, 2})
    order->add_ints(dim);
  pg::append_op(*g.mutable_node(), "MatMul", prefix + "scores", {"q", "kt"}, "scores");
  pg::append_op(*g.mutable_node(), "Softmax", prefix + "probabilities", {"scores"}, "p");
  pg::append_op(*g.mutable_node(), "MatMul", prefix + "context", {"p", "v"}, "c");
  pg::append_op(*g.mutable_node(), "MatMul", prefix + "out", {"c", "w"}, "projected");
  pg::append_op(*g.mutable_node(), "MatMul", "/transformer/decoder/feedforward", {"x", "w"},
                "unrelated");
  return model;
}

std::map<std::string, torch::Tensor> run_reference(pg::Model& model,
                                                   std::span<const std::string> extra,
                                                   const torch::Tensor& pixels) {
  return CpuProbe(model, extra).run(pixels);
}

Json measure_values(const torch::Tensor& actual, const torch::Tensor& expected, bool half) {
  REQUIRE(actual.sizes() == expected.sizes());
  // CLEANUP-IGNORE: Independent export and continued-training comparisons reject nonfinite tensors before applying different numerical policies.
  REQUIRE(torch::isfinite(actual).all().item<bool>());
  REQUIRE(torch::isfinite(expected).all().item<bool>());
  const double relative = half ? .015 : .0003, absolute = half ? .002 : 2e-5;
  const auto difference = (actual - expected).abs();
  const auto ratio = difference / (expected.abs() * relative + absolute);
  return {{"elements", actual.numel()},
          {"maximum_absolute", difference.max().item<double>()},
          {"mean_absolute", difference.mean().item<double>()},
          {"maximum_tolerance_ratio", ratio.max().item<double>()},
          {"outside_pointwise_bound", ratio.gt(1).sum().item<std::int64_t>()},
          {"relative", relative},
          {"absolute", absolute}};
}

void check_values(const torch::Tensor& actual, const torch::Tensor& expected, bool half) {
  // Identical computations retain the existing upstream tensor policy.
  const auto measured = measure_values(actual, expected, half);
  const double relative = measured.at("relative"), absolute = measured.at("absolute");
  if (!torch::allclose(actual, expected, relative, absolute)) {
    const auto difference = (actual - expected).abs();
    const auto max_absolute = difference.max().item<double>();
    const auto max_ratio =
        (difference / (expected.abs() * relative + absolute)).max().item<double>();
    CAPTURE(max_absolute, max_ratio, relative, absolute);
    Json row_diagnostic;
    if (actual.dim() == 3 && actual.size(0) == 1 && actual.size(1) <= 500 &&
        actual.size(2) <= 256) {
      const auto distances =
          (actual.squeeze(0).unsqueeze(1) - expected.squeeze(0).unsqueeze(0)).abs().amax(-1);
      const auto [nearest, indices] = distances.min(1);
      const auto host_indices = indices.cpu().contiguous();
      const auto* values = host_indices.const_data_ptr<std::int64_t>();
      const std::set<std::int64_t> identities(values, values + host_indices.numel());
      row_diagnostic = {{"nearest_row_maximum", nearest.max().item<double>()},
                        {"nearest_row_mean", nearest.mean().item<double>()},
                        {"distinct_nearest_rows", identities.size()},
                        {"rows", actual.size(1)}};
    }
    INFO("query-order diagnostic: " << row_diagnostic.dump());
    FAIL_CHECK("raw output exceeds the RF-DETR pointwise tolerance");
  }
}
enum class PhysicalComparison {
  EquivalentExecution,
  IndependentDeployment
};

Json compare_physical_outputs(const std::map<std::string, torch::Tensor>& actual,
                              const rf::ModelInfo& info,
                              const rf::testsupport::OracleArchive& archive, const Json& record,
                              std::string_view precision, std::int64_t image_id,
                              std::string_view provider, PhysicalComparison comparison) {
  CAPTURE(provider, precision, image_id);
  REQUIRE(actual.size() == info.outputs.size());
  REQUIRE(record.at("output_roles").size() == info.outputs.size());
  const auto find_output = [&](rf::RfdetrOutputRole role) -> const torch::Tensor& {
    const auto found = std::ranges::find(info.outputs, role, &rf::TensorInfo::role);
    REQUIRE(found != info.outputs.end());
    return actual.at(found->name);
  };
  const auto reference = [&](std::string_view role) {
    return archive.tensor(std::format("{}/{}/{}", precision, image_id, role));
  };
  const auto& boxes = find_output(rf::RfdetrOutputRole::Boxes);
  const auto& logits = find_output(rf::RfdetrOutputRole::Logits);
  const auto expected_boxes = reference("Boxes"), expected_logits = reference("Logits");
  REQUIRE(boxes.sizes() == expected_boxes.sizes());
  REQUIRE(logits.sizes() == expected_logits.sizes());
  REQUIRE(boxes.size(0) == 1);
  // CLEANUP-IGNORE: The box and logit outputs independently require finite values before geometric assignment; continuation compares different tensor semantics.
  REQUIRE(torch::isfinite(boxes).all().item<bool>());
  REQUIRE(torch::isfinite(logits).all().item<bool>());
  // TopK tie order differs between CPU and CUDA. Match the unordered query
  // set once using both geometry and class scores, then apply that SAME
  // bijection to every role, including masks and joints. Assignment cannot
  // discard or duplicate a query, or remove differences in the selected set.
  const auto cost =
      (torch::cdist(boxes.to(torch::kFloat64), expected_boxes.to(torch::kFloat64), 1) +
       torch::cdist(logits.to(torch::kFloat64), expected_logits.to(torch::kFloat64), 1) /
           static_cast<double>(logits.size(-1)))
          .squeeze(0)
          .contiguous();
  const auto count = boxes.size(1);
  auto rows = torch::empty({count}, torch::kInt64), columns = torch::empty({count}, torch::kInt64);
  mmltk::common::math::RectangularLsApWorkspace workspace;
  REQUIRE(mmltk::common::math::solve_rectangular_linear_sum_assignment(
              count, count, cost.const_data_ptr<double>(), false, rows.data_ptr<std::int64_t>(),
              columns.data_ptr<std::int64_t>(),
              workspace) == mmltk::common::math::RectangularLsApStatus::kOk);
  REQUIRE(torch::equal(rows, torch::arange(count, torch::kInt64)));
  Json differences{{"provider", provider},
                   {"precision", precision},
                   {"image_id", image_id},
                   {"outputs", Json::object()}};
  for (const auto& entry : record.at("output_roles")) {
    const auto role = entry.get<std::string>();
    const auto tensor = std::ranges::find_if(info.outputs, [&](const auto& output) {
      return reflection::enum_name(output.role) == role;
    });
    REQUIRE(tensor != info.outputs.end());
    CAPTURE(role, tensor->name);
    const auto key = std::format("{}/{}/{}", precision, image_id, role);
    const auto expected = archive.tensor(key).index_select(1, columns);
    differences["outputs"][role] =
        measure_values(actual.at(tensor->name), expected, precision != "fp32");
    if (comparison == PhysicalComparison::EquivalentExecution)
      check_values(actual.at(tensor->name), expected, precision != "fp32");
  }
  return differences;
}

// Inspector I/O formats describe storage. Attribute arithmetic only to a
// compute layer with an explicit compute type or a typed execution tactic.
Json inspect_compute(const Json& report) {
  Json evidence = {{"int8", Json::array()}, {"float16", Json::array()}};
  const auto lower = [](std::string value) {
    std::ranges::transform(value, value.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
  };
  const auto contains = [](std::string_view text,
                           std::initializer_list<std::string_view> patterns) {
    return std::ranges::any_of(patterns, [&](auto pattern) { return text.contains(pattern); });
  };
  for (const auto& layer : report.is_array() ? report : report.at("Layers")) {
    if (!layer.is_object())
      continue;
    const auto layer_type = layer.value("LayerType", std::string{}),
               tactic_name = layer.value("TacticName", std::string{});
    const auto type = lower(layer_type), tactic = lower(tactic_name);
    const auto movement = [&](const std::string& field) {
      return contains(field,
                      {"quantiz", "reformat", "copy", "shuffle", "transpose", "memcpy", "bitcast"});
    };
    if (movement(type) || movement(tactic))
      continue;
    const auto arithmetic = [&](const std::string& field) {
      return contains(
          field, {"conv", "gemm", "matmul", "matrixmultiply", "fullyconnected", "attention",
                  "elementwise", "pointwise", "normalization", "pooling", "reduce", "softmax"});
    };
    if (!arithmetic(type) &&
        !(contains(type, {"foreignnode", "myelin", "fusion", "fused"}) && arithmetic(tactic)))
      continue;
    std::string precision;
    std::string reported;
    for (const auto key : {"ComputePrecision", "ArithmeticPrecision", "Precision"}) {
      if (layer.contains(key) && layer.at(key).is_string()) {
        reported = layer.at(key).get<std::string>();
        break;
      }
    }
    const auto explicit_type = lower(reported);
    if (explicit_type == "int8" || explicit_type == "signed int8" || explicit_type == "i8" ||
        explicit_type == "s8")
      precision = "int8";
    else if (explicit_type == "float16" || explicit_type == "fp16" || explicit_type == "half" ||
             explicit_type == "f16")
      precision = "float16";
    else if (explicit_type.empty() && !contains(tactic, {"uint8", "u8", "bf16", "bfloat16"})) {
      // Operand pairs in NVIDIA XMMA, CUTLASS and cuBLAS kernel names.
      const auto first = [&](std::initializer_list<std::string_view> pairs) {
        auto offset = std::string_view::npos;
        for (auto pair : pairs)
          offset = std::min(offset, tactic.find(pair));
        return offset;
      };
      const auto integer =
          first({"i8i8", "s8s8", "s8_s8", "i8_i8", "int8_int8", "s8xs8", "int8xint8"});
      const auto half = first({"f16f16", "f16_f16", "fp16_fp16", "half_half", "f16xf16", "h884gemm",
                               "h1688gemm", "h16816gemm"});
      if (integer < half)
        precision = "int8";
      else if (half < integer)
        precision = "float16";
    }
    if (!precision.empty())
      evidence[precision].push_back({{"name", layer.value("Name", std::string{})},
                                     {"type", layer_type},
                                     {"tactic", tactic_name},
                                     {"reported_precision", reported}});
  }
  return evidence;
}

// Both physical archives enter through the same named semantic roles. The dataset's
// compiled square canvas uses the same stretch geometry as the normalized input.
void match_engine_image(rf::EvaluationDatasetOwner& evaluator, rf::PostprocessLane& postprocess,
                        const rf::OutputTensors& output, std::size_t row, int side,
                        std::span<const std::uint32_t> category_order) {
  constexpr int candidates = 100;
  const auto selected = rf::select_output_batch_fixed_size(
      output, side, side, candidates, output.pred_masks.has_value(), &postprocess);
  const auto count = selected.counts.item<std::int64_t>();
  REQUIRE(count >= 0);
  REQUIRE(count <= candidates);
  auto scores = selected.scores.contiguous(), labels = selected.labels.clone().contiguous(),
       boxes = selected.boxes.contiguous();
  auto* mapped = labels.data_ptr<std::int64_t>();
  for (std::int64_t candidate = 0; candidate < count; ++candidate) {
    REQUIRE(std::in_range<std::size_t>(mapped[candidate]));
    REQUIRE(static_cast<std::size_t>(mapped[candidate]) < category_order.size());
    mapped[candidate] = category_order[mapped[candidate]];
  }
  std::vector<rf::EncodedMask> masks;
  if (selected.mask_logits) {
    masks.resize(count);
    rf::SelectedMaskWorkspace workspace;
    for (std::int64_t candidate = 0; candidate < count; ++candidate) {
      const auto mask = workspace.Materialize(
          *selected.mask_logits, selected.query_indices.narrow(1, candidate, 1), side, side);
      const auto* pixels = mask.const_data_ptr<bool>();
      rf::encode_mask_values_into(side, side, masks[candidate],
                                  [&](auto index) { return pixels[index]; });
    }
  }
  torch::Tensor xy;
  std::optional<rf::KeypointPredictionView> points;
  if (selected.keypoints) {
    xy = selected.keypoints
             ->narrow(-1, rf::KeypointPredictionPacket::index<^^rf::KeypointPrediction::x>(),
                      rf::KeypointPredictionView::joint_stride)
             .contiguous();
    points.emplace(xy.const_data_ptr<float>(), xy.stride(1), static_cast<std::size_t>(xy.size(2)));
  }
  evaluator.merge_matches(evaluator.match_predictions(
      row,
      {static_cast<int>(row + 1), scores.const_data_ptr<float>(), mapped,
       boxes.const_data_ptr<float>(), static_cast<std::size_t>(count)},
      {}, candidates, masks, points));
}

Json engine_ap(const rf::EvaluationDatasetOwner& evaluator) {
  const auto metrics = evaluator.evaluate(100, rf::EvaluationDetailRetention::CompactOnly);
  REQUIRE(evaluator.facts().ground_truth_count > 0);
  Json result;
  const auto add = [&](const char* name, const rf::MetricSummary& metric) {
    REQUIRE(metric.available);
    REQUIRE(std::isfinite(metric.ap));
    result[name] = metric.ap;
  };
  add("bbox", metrics.bbox);
  if (evaluator.facts().metric_set == rf::EvaluationMetricSet::BBoxAndMask) {
    REQUIRE(metrics.mask);
    REQUIRE(evaluator.facts().mask_rle_pair_count > 0);
    add("mask", *metrics.mask);
  }
  if (evaluator.facts().metric_set == rf::EvaluationMetricSet::BBoxAndKeypoint) {
    REQUIRE(metrics.keypoint);
    add("keypoint", *metrics.keypoint);
  }
  return result;
}

class ProbeLane final {
  struct Storage {
    torch::Tensor host, input;
    std::vector<torch::Tensor> tensors;
  };

public:
  explicit ProbeLane(runtime::RuntimeBackend& lane, std::optional<int> batch = {}) : lane_(lane) {
    const auto bind = [&](const runtime::RuntimeTensorDescriptor& field, torch::Tensor& tensor) {
      REQUIRE(field.element_type == runtime::RuntimeElementType::Float32);
      auto shape = field.shape;
      const auto axes = shape.active();
      if (batch) {
        REQUIRE_FALSE(axes.empty());
        shape.extents[0] = *batch;
      }
      tensor = torch::empty(
          at::IntArrayRef(axes.data(), axes.size()),
          torch::TensorOptions().device(torch::kCUDA, lane.device()).dtype(torch::kFloat32));
      return runtime::RuntimeTensorBuffer{tensor.data_ptr(), tensor.nbytes(), shape,
                                          field.element_type};
    };
    const auto& metadata = lane.model_info();
    input_view_ = bind(metadata.input, storage_->input);
    REQUIRE(metadata.output_count <= metadata.outputs.size());
    storage_->tensors.resize(metadata.output_count);
    outputs_.reserve(metadata.output_count);
    for (std::size_t i = 0; i < storage_->tensors.size(); ++i)
      outputs_.push_back(bind(metadata.outputs[i], storage_->tensors[i]));
  }

  void run_probe_lane(const torch::Tensor& host, auto visit) {
    REQUIRE(host.scalar_type() == storage_->input.scalar_type());
    REQUIRE(host.sizes() == storage_->input.sizes());
    REQUIRE(host.is_contiguous());
    const auto upload = [&](int, std::uintptr_t stream, std::span<runtime::RuntimeTensorBuffer>) {
      storage_->host = host;
      MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(input_view_.device_data, host.data_ptr(), host.nbytes(),
                                         cudaMemcpyHostToDevice,
                                         reinterpret_cast<cudaStream_t>(stream)));
    };
    auto receipt = lane_.Run(input_view_, outputs_, {.bind = upload}, {}, storage_);
    MMLTK_REQUIRE_CUDA(
        cudaStreamSynchronize(reinterpret_cast<cudaStream_t>(receipt.stream().native_handle)));
    lane_.ReleaseAfterCompletion(std::move(receipt));
    storage_->host.reset();
    for (std::size_t i = 0; i < storage_->tensors.size(); ++i)
      visit(lane_.model_info().outputs[i].name, storage_->tensors[i].cpu());
  }

  std::map<std::string, torch::Tensor> run(const torch::Tensor& host) {
    std::map<std::string, torch::Tensor> results;
    run_probe_lane(
        host, [&](const auto& name, auto tensor) { results.emplace(name, std::move(tensor)); });
    return results;
  }

private:
  runtime::RuntimeBackend& lane_;
  std::shared_ptr<Storage> storage_ = std::make_shared<Storage>();
  runtime::RuntimeTensorBuffer input_view_;
  std::vector<runtime::RuntimeTensorBuffer> outputs_;
};

std::map<std::string, torch::Tensor> run_engine_probe(
    const std::shared_ptr<runtime::TensorRtEngine>& engine, const torch::Tensor& host) {
  auto stream = ml_cuda::getStreamFromPool(false, 0);
  auto lane = runtime::make_runtime_backend(
      {.kind = runtime::RuntimeBackendKind::TensorRt,
       .model_path = engine->model_path(),
       .device = 0,
       .command_stream = {reinterpret_cast<std::uintptr_t>(stream.stream()), true},
       .prepared_engine = engine});
  ProbeLane probe(*lane);
  auto results = probe.run(host);
  REQUIRE(lane->Close() == runtime::kRuntimeSuccess);
  return results;
}

std::map<std::string, torch::Tensor> run_tensor_probe(const pg::Model& probe,
                                                      const torch::Tensor& host,
                                                      const fs::path& path) {
  write_graph(path, probe);
  auto engine = std::make_shared<runtime::TensorRtEngine>(
      path, runtime::TensorRtEngineOptions{
              .device = 0,
              .allow_tf32 = false,
              .profiling_verbosity = runtime::TensorRtProfilingVerbosity::Detailed});
  {
    std::ofstream file(path.string() + ".layers.json");
    file << engine->InspectLayers();
    REQUIRE(file.good());
  }
  return run_engine_probe(engine, host);
}

Json diagnose_nonfinite_engine(const pg::Model& source, const torch::Tensor& host,
                               const fs::path& directory,
                               std::optional<std::pair<int, int>> interval = {}) {
  auto declared = source;
  pg::infer_shapes(declared);
  const pg::Index index(declared.graph());
  std::vector<std::pair<std::string, pg::Value>> checkpoints;
  for (const auto& node : declared.graph().node()) {
    if (interval) {
      const auto position = index.unique_position(node.name());
      if (!position || *position <= interval->first || *position > interval->second ||
          !pg::one_of(node.op_type(),
                      {"MatMul", "Add", "Mul", "Div", "Softmax", "Where", "LayerNormalization"}))
        continue;
    } else if (node.op_type() != "LayerNormalization")
      continue;
    const auto* value = index.declaration(node.output(0));
    REQUIRE(value);
    checkpoints.emplace_back(node.name(), *value);
  }
  Json report = Json::array();
  int last_finite = -1;
  for (std::size_t first = 0; first < checkpoints.size();
       first += runtime::kMaximumRuntimeOutputs) {
    auto probe = declared;
    auto& graph = *probe.mutable_graph();
    graph.clear_output();
    auto names = pg::tensor_names(graph);
    const auto end = std::min(checkpoints.size(), first + runtime::kMaximumRuntimeOutputs);
    for (auto i = first; i < end; ++i) {
      auto value = checkpoints[i].second;
      const auto output = pg::unique_name("finite_probe_" + value.name(), names);
      auto& cast = pg::append_op(*graph.mutable_node(), "Cast", output, {value.name()}, output);
      pg::integer_attribute(cast, "to", pg::Tensor::FLOAT);
      value.set_name(output);
      value.mutable_type()->mutable_tensor_type()->set_elem_type(pg::Tensor::FLOAT);
      *graph.add_output() = std::move(value);
    }
    const auto path =
        directory / std::format("finite-probe-{}{}.onnx", interval ? "detail-" : "", first);
    const auto tensors = run_tensor_probe(probe, host, path);
    bool nonfinite = false;
    std::optional<int> first_nonfinite;
    const auto cpu = CpuProbe(probe).run(host);
    for (std::size_t i = 0; i < tensors.size(); ++i) {
      const auto& output = graph.output(static_cast<int>(i)).name();
      const auto& tensor = tensors.at(output);
      const auto finite = torch::isfinite(tensor);
      const auto count = finite.sum().item<std::int64_t>();
      report.push_back(
          {{"node", checkpoints[first + i].first},
           {"elements", tensor.numel()},
           {"finite", count},
           {"finite_maximum", count ? tensor.masked_select(finite).abs().max().item<double>() : 0.},
           {"cpu_maximum", cpu.at(output).abs().max().item<double>()}});
      if (!first_nonfinite) {
        const auto position = index.unique_position(checkpoints[first + i].first);
        REQUIRE(position);
        if (count == tensor.numel())
          last_finite = *position;
        else
          first_nonfinite = *position;
      }
      nonfinite |= count != tensor.numel();
    }
    {
      std::ofstream file(directory / (interval ? "nonfinite-activation-detail.json"
                                               : "nonfinite-activations.json"));
      file << report.dump(2);
      REQUIRE(file.good());
    }
    if (first_nonfinite && !interval)
      report.push_back(
          {{"detail", diagnose_nonfinite_engine(source, host, directory,
                                                std::pair{last_finite, *first_nonfinite})}});
    if (nonfinite)
      break;
  }
  return report;
}

void check_engine_archive(const fs::path& graph_path, const fs::path& engine_path,
                          const rf::ModelInfo& info, const Json& samples, const fs::path& held,
                          int side, const rf::testsupport::OracleArchive& archive,
                          const Json& record, std::string_view precision,
                          const fs::path& reference_engine_path,
                          const fs::path& reference_inspector, const fs::path& inspector_output,
                          const datasets::CompiledDataset& truth,
                          const rf::RfdetrOutputContract& contract,
                          std::shared_ptr<const rf::ResolvedClassLayout> layout, Json& observed) {
  // CLEANUP-IGNORE: Independent engine/archive and profile tests each retain their own CUDA stream and expose the same borrowed handle type.
  auto stream = ml_cuda::getStreamFromPool(false, 0);
  const runtime::BorrowedCommandStream command{reinterpret_cast<std::uintptr_t>(stream.stream()),
                                               true};
  rf::DeploymentGraph graph(graph_path, {}, std::nullopt);
  auto lane = graph.Compile(engine_path, 0, command, side, {}, {});
  const test::ScopedTempDir reference_directory("upstream-engine-execution");
  const auto reference_alias = reference_directory / "upstream.engine";
  fs::create_symlink(fs::absolute(reference_engine_path), reference_alias);
  auto reference_engine = std::make_shared<runtime::TensorRtEngine>(
      reference_alias, runtime::TensorRtEngineOptions{.device = 0});
  const rf::ClassArtifactAdmission built(engine_path);
  REQUIRE(built.deployment() == info.deployment);
  layout->require_execution(true);
  rf::PostprocessLane postprocess(layout);
  postprocess.Prepare(torch::Device(torch::kCPU));
  const auto mode = rf::resolve_evaluation_metric_set(truth, info.has_masks,
                                                      contract.task == rf::ModelTask::Keypoints);
  const auto expected_mode =
      contract.task == rf::ModelTask::Keypoints      ? rf::EvaluationMetricSet::BBoxAndKeypoint
      : contract.task == rf::ModelTask::Segmentation ? rf::EvaluationMetricSet::BBoxAndMask
                                                     : rf::EvaluationMetricSet::BBox;
  REQUIRE(mode == expected_mode);
  rf::EvaluationDatasetOwner native_metrics(truth, mode), upstream_metrics(native_metrics);
  const auto category_order = layout->catalog()->permutation_to(*native_metrics.class_catalog());
  if (contract.task == rf::ModelTask::Keypoints) {
    for (std::size_t category = 0; category < category_order.size(); ++category) {
      REQUIRE(layout->catalog()->keypoints(category).names ==
              native_metrics.class_catalog()->keypoints(category_order[category]).names);
    }
  }
  REQUIRE(native_metrics.image_count() == samples.size());
  ProbeLane probe(*lane);
  for (std::size_t i = 0; i < samples.size(); ++i) {
    auto host_input = normalized_row(held, side, i);
    const auto host = probe.run(host_input);
    const auto id = samples.at(i).at("image_id").get<std::int64_t>();
    // An identical serialized engine separates runtime binding/execution errors
    // from differences introduced by graph preparation and builder tactics.
    for (const auto& [name, tensor] : run_engine_probe(reference_engine, host_input)) {
      INFO("identical upstream serialized engine through native runtime");
      CAPTURE(name, precision, id);
      const auto role = rf::RfdetrOutputSchema::canonical_role(name, true);
      check_values(
          tensor,
          archive.tensor(std::format("{}/{}/{}", precision, id, reflection::enum_name(role))),
          precision != "fp32");
    }
    Json nonfinite_control;
    if (std::ranges::any_of(host, [](const auto& output) {
          return !torch::isfinite(output.second).all().template item<bool>();
        })) {
      const auto cpu = CpuProbe(pg::read_model(graph_path)).run(host_input);
      for (const auto& [name, tensor] : cpu)
        nonfinite_control[name] = {{"elements", tensor.numel()},
                                   {"finite", torch::isfinite(tensor).sum().item<std::int64_t>()}};
      nonfinite_control["gpu_activations"] = diagnose_nonfinite_engine(
          pg::read_model(graph_path), host_input, engine_path.parent_path());
    }
    INFO("identical prepared graph CPU finite control: " << nonfinite_control.dump());
    observed[std::string(precision)]["raw_output_differences"].push_back(
        compare_physical_outputs(host, info, archive, record, precision, id, "native TensorRT",
                                 PhysicalComparison::IndependentDeployment));
    const auto evaluate = [&](rf::EvaluationDatasetOwner& destination, bool upstream) {
      rf::OutputTensors tensors{};
      tensors.keypoints_per_class = contract.keypoints_per_class;
      rf::RfdetrOutputProjection::visit(
          tensors, [&]<rf::RfdetrOutputRole Role>(const auto&, auto& tensor) {
            const auto found = std::ranges::find(info.outputs, Role, &rf::TensorInfo::role);
            if (found != info.outputs.end())
              tensor = upstream ? archive
                                      .tensor(std::format("{}/{}/{}", precision, id,
                                                          reflection::enum_name(Role)))
                                      .cpu()
                                      .contiguous()
                                : host.at(found->name);
          });
      match_engine_image(destination, postprocess, tensors, i, side, category_order);
    };
    evaluate(native_metrics, false);
    evaluate(upstream_metrics, true);
  }
  REQUIRE(lane->Close() == runtime::kRuntimeSuccess);
  runtime::TensorRtEngine inspected(engine_path, {.device = 0});
  const auto details = inspected.InspectLayers();
  REQUIRE_FALSE(details.empty());
  fs::create_directories(inspector_output.parent_path());
  std::ofstream out(inspector_output);
  out.exceptions(std::ios::failbit | std::ios::badbit);
  out << details;
  out.close();
  const auto native_ap = engine_ap(native_metrics), upstream_ap = engine_ap(upstream_metrics);
  auto& measurement = observed[std::string(precision)];
  measurement["native"] = native_ap;
  measurement["upstream"] = upstream_ap;
  for (const auto& [metric, value] : native_ap.items()) {
    measurement["native_minus_upstream"][metric] =
        value.get<double>() - upstream_ap.at(metric).get<double>();
    measurement["native_minus_fp32"][metric] =
        value.get<double>() - observed.at("fp32").at("native").at(metric).get<double>();
  }
  std::ofstream ap(inspector_output.parent_path() / "held-out-ap.json");
  ap.exceptions(std::ios::badbit | std::ios::failbit);
  ap << observed.dump(2) << '\n';
  ap.close();
  if (precision == "mixed") {
    const auto native = inspect_compute(Json::parse(details));
    const auto upstream = inspect_compute(read_record(reference_inspector));
    std::ofstream arithmetic(inspector_output.string() + ".arithmetic.json");
    arithmetic.exceptions(std::ios::failbit | std::ios::badbit);
    arithmetic << Json{{"native", native}, {"upstream", upstream}}.dump(2) << '\n';
    arithmetic.close();
    for (const auto type : {"int8", "float16"}) {
      CAPTURE(precision, type, inspector_output);
      CHECK_FALSE(native.at(type).empty());
      CHECK_FALSE(upstream.at(type).empty());
    }
  }
}

struct Projection {
  std::string digest, input;
};

using Invocation = std::pair<std::string, unsigned>;
using SelectedInputs = std::map<Invocation, Projection>;

std::string projection_owner(const pg::Node& n) {
  std::string path(pg::weight_module(n));
  if (path.empty()) {
    // Torch's module scopes include numeric call suffixes for reused modules.
    // The invocation number is preserved by graph order within that module.
    std::string_view scope(n.name());
    scope = scope.substr(0, scope.rfind('/'));
    while (!scope.empty()) {
      auto end = scope.find('/');
      auto part = scope.substr(0, end);
      auto suffix = part.rfind('_');
      if (suffix != part.npos && suffix + 1 < part.size() &&
          part.find_first_not_of("0123456789", suffix + 1) == part.npos)
        part = part.substr(0, suffix);
      if (!part.empty()) {
        if (!path.empty())
          path.push_back('.');
        path += part;
      }
      if (end == scope.npos)
        break;
      scope.remove_prefix(end + 1);
    }
  }
  // PE and DINO have different wrapper paths in the two exporters. Their
  // registered block, patch and decoder projections are the common identities.
  for (auto anchor :
       {"transformer.decoder.", "blocks.", "layer.", "patch_embeddings.", "patch_embed."}) {
    if (const auto i = path.find(anchor); i != path.npos)
      return path.substr(i);
  }
  FAIL("selected projection has no semantic module identity: " << path);
  return {};
}

SelectedInputs semantic_inputs(const pg::Model& calibration, const pg::Int8Plan& plan) {
  const pg::Index index(calibration.graph());
  SelectedInputs selected;
  std::map<std::string, unsigned> calls;
  for (const auto& weight : plan.weighted()) {
    const auto& node = index.require_operation(weight.node);
    const auto module = projection_owner(node);
    selected.emplace(
        Invocation{module, calls[module]++},
        Projection{channel_digest(index, weight), index.require_input(weight.node, 0)});
  }
  return selected;
}

std::multiset<std::string> attention_roles(const pg::Model& calibration, const pg::Int8Plan& plan) {
  const pg::Index index(calibration.graph());
  std::multiset<std::string> roles;
  for (const auto& slot : plan.activations()) {
    const auto& n = index.require_operation(slot.node);
    REQUIRE(index.require_input(slot.node, slot.slot) == slot.tensor);
    if (index.constant(n.input(1)))
      continue;
    std::string_view scope = n.name();
    if (const auto source = pg::native_origin(n))
      scope = source->module;
    auto start = scope.find("layer.");
    if (start == scope.npos)
      start = scope.find("blocks.");
    REQUIRE(start != scope.npos);
    auto stop = scope.find_first_not_of("0123456789", scope.find('.', start) + 1);
    auto block = std::string(scope.substr(start, stop - start));
    auto* input = index.producer(n.input(0));
    while (input && pg::one_of(input->op_type(), {"Cast", "Identity", "Where"}))
      input = index.producer(input->input(input->op_type() == "Where" ? 2 : 0));
    const bool context = input && input->op_type() == "Softmax";
    roles.insert(block + (context ? "/context/" : "/scores/") + std::to_string(slot.slot));
  }
  return roles;
}

struct ComparisonRun {
  SelectedInputs weights;
  std::multiset<std::string> attention;
  std::map<std::string, torch::Tensor> values;
  pg::Names selected_query_values;
  Json rewrite_differences;
};

std::pair<std::string, int> activation_origin(const pg::Index& index, std::string value) {
  while (const auto* producer = index.producer(value)) {
    if (!pg::one_of(producer->op_type(), {"Cast", "Identity"})) {
      const auto out = std::ranges::find(producer->output(), value);
      REQUIRE(out != producer->output().end());
      return {producer->name(), static_cast<int>(out - producer->output().begin())};
    }
    value = producer->input(0);
  }
  return {std::move(value), -1};
}

struct MixedCopyComparison {
  pg::Model deployed;
  Json differences;
};

MixedCopyComparison verify_mixed_copy(const pg::Model& source,
                                      const rf::AdmittedDeploymentInput& input,
                                      const pg::Model& calibration, const pg::Int8Plan& plan,
                                      const torch::Tensor& pixels) {
  auto deployed = source;
  pg::prepare_deployment_graph(deployed, input, rf::DeploymentPrecision::MixedInt8Float16);
  pg::infer_shapes(deployed);
  const auto& graph = deployed.graph();
  const pg::Index before(calibration.graph()), after(graph);
  for (const auto& w : plan.weighted()) {
    CAPTURE(w.node);
    const auto& n = after.require_operation(w.node);
    REQUIRE(before.require_input(w.node, 1) == w.tensor);
    auto* f = before.constant(w.tensor);
    auto* h = after.constant(after.require_input(w.node, 1));
    REQUIRE(f);
    REQUIRE(h);
    REQUIRE(f->data_type() == pg::Tensor::FLOAT);
    REQUIRE(h->data_type() == pg::Tensor::FLOAT16);
    REQUIRE(std::ranges::equal(f->dims(), h->dims()));
    REQUIRE(
        w.axis ==
        (n.op_type() == "Conv" || (n.op_type() == "Gemm" && pg::integer(n, "transB", 0)) ? 0 : 1));
    const auto count = static_cast<std::int64_t>(pg::element_count(*f));
    auto floats = pg::floating_bytes(*f);
    const auto full = torch::from_blob(floats.data(), {count}, torch::kFloat32);
    const auto expected = torch::where(full.eq(0), full, full.sign() * full.abs().clamp(1e-7, 1e4))
                              .to(torch::kFloat16);
    const auto half = pg::floating_bytes(*h);
    REQUIRE(half.size() == expected.nbytes());
    REQUIRE(std::memcmp(half.data(), expected.const_data_ptr(), half.size()) == 0);
  }
  for (const auto& slot : plan.activations()) {
    CAPTURE(slot.node, slot.slot, slot.tensor);
    REQUIRE(before.require_input(slot.node, slot.slot) == slot.tensor);
    const auto& operand = after.require_input(slot.node, slot.slot);
    const auto* declaration = after.declaration(operand);
    REQUIRE(declaration);
    CHECK(declaration->type().tensor_type().elem_type() == pg::Tensor::FLOAT16);
    if (operand != slot.tensor)
      CHECK(activation_origin(before, slot.tensor) == activation_origin(after, operand));
  }
  REQUIRE(graph.input_size() == source.graph().input_size());
  REQUIRE(graph.output_size() == source.graph().output_size());
  auto bindings = [](const auto& original, const auto& converted) {
    for (int i = 0; i < original.size(); ++i) {
      CAPTURE(original.Get(i).name());
      const auto& a = original.Get(i);
      const auto& b = converted.Get(i);
      REQUIRE(a.name() == b.name());
      REQUIRE(a.type().tensor_type().elem_type() == pg::Tensor::FLOAT);
      REQUIRE(b.type().tensor_type().elem_type() == pg::Tensor::FLOAT);
      REQUIRE(pg::tensor_info(a).role == pg::tensor_info(b).role);
      REQUIRE(pg::tensor_info(a).shape == pg::tensor_info(b).shape);
    }
  };
  bindings(source.graph().input(), graph.input());
  bindings(source.graph().output(), graph.output());
  // Check the replaced operators at their own outputs, before the model can
  // amplify rounding or change its discrete query selection. Pinned upstream
  // test_int8_graph.py uses rtol=1e-5, atol=1e-4 for this rewrite.
  auto arithmetic = source;
  pg::normalize_native_weights(arithmetic);
  pg::lift_qdq_opset(arithmetic);
  pg::rewrite_patches(arithmetic, 32);
  pg::rewrite_patches(arithmetic, 1);
  pg::infer_shapes(arithmetic);
  auto original = source;
  pg::infer_shapes(original);
  std::vector<std::string> replaced;
  const pg::Index rewritten(arithmetic.graph());
  for (const auto& node : original.graph().node()) {
    if (node.op_type() != "Conv")
      continue;
    const auto* replacement = rewritten.producer(node.output(0));
    REQUIRE(replacement);
    if (replacement->op_type() != "Conv")
      replaced.push_back(node.output(0));
  }
  const auto baseline = run_reference(original, replaced, pixels);
  const auto mixed = run_reference(arithmetic, replaced, pixels);
  for (const auto& name : replaced) {
    CAPTURE(name);
    REQUIRE(torch::allclose(mixed.at(name), baseline.at(name), 1e-5, 1e-4));
  }
  Json differences;
  const auto selected_queries = query_selection_dependents(arithmetic.graph());
  for (const auto& output : source.graph().output()) {
    const auto& name = output.name();
    CAPTURE(name);
    differences[name] = measure_values(mixed.at(name), baseline.at(name), false);
    if (!selected_queries.contains(name))
      check_values(mixed.at(name), baseline.at(name), false);
  }
  return {std::move(deployed), std::move(differences)};
}

ComparisonRun compare_prepared_graph(const pg::AdmittedGraph& admitted, const torch::Tensor& pixels,
                                     const Json* expected_plan = nullptr) {
  auto calibration = admitted.source();
  pg::prepare_calibration_graph(calibration, admitted.input());
  auto plan = pg::plan_int8(calibration, admitted.input().task);
  if (expected_plan)
    check_plan(calibration, plan, *expected_plan);
  ComparisonRun run{
    semantic_inputs(calibration, plan),
    attention_roles(calibration, plan),
    {},
    {},
    verify_mixed_copy(admitted.source(), admitted.input(), calibration, plan, pixels).differences};
  const auto selected_queries = query_selection_dependents(calibration.graph());
  std::map<std::string, unsigned> digest_counts;
  for (const auto& [id, projection] : run.weights)
    ++digest_counts[projection.digest];
  std::vector<std::string> probes;
  std::map<Invocation, std::string> keys;
  for (const auto& [id, projection] : run.weights) {
    // Always observe shared-weight invocations. Named roles also compare
    // the first backbone, decoder and keypoint feed-forward/projection inputs.
    const auto& owner = id.first;
    if (digest_counts.at(projection.digest) == 1 && !owner.ends_with("layer.0.mlp.fc1") &&
        !owner.ends_with("blocks.6.mlp.fc1") && !owner.ends_with("layers.0.linear1") &&
        !owner.ends_with("layers.0.kp_cross_attn.value_proj"))
      continue;
    if (std::ranges::find(probes, projection.input) == probes.end())
      probes.push_back(projection.input);
    keys.emplace(id, projection.input);
  }
  REQUIRE_FALSE(probes.empty());
  auto values = run_reference(calibration, probes, pixels);
  for (const auto& v : calibration.graph().output()) {
    auto role = rf::RfdetrOutputSchema::canonical_role(v.name(), !pg::native_trace(calibration));
    const std::string key(reflection::enum_name(role));
    run.values.emplace(key, values.at(v.name()));
    if (selected_queries.contains(v.name()))
      run.selected_query_values.insert(key);
  }
  for (const auto& [id, tensor] : keys) {
    const auto key = std::format("{}/call-{}/input-0", id.first, id.second);
    run.values.emplace(key, values.at(tensor).flatten());
    if (selected_queries.contains(tensor))
      run.selected_query_values.insert(key);
  }
  return run;
}

void compare_fp16_weights(const pg::Model& computed, const pg::Model& expected) {
  pg::Index candidate(computed.graph()), reference(expected.graph());
  reference.visit_constants([&](const std::string& name, const pg::Tensor& expected_tensor) {
    CAPTURE(name);
    const auto* actual = candidate.constant(name);
    REQUIRE(actual);
    REQUIRE(actual->data_type() == expected_tensor.data_type());
    REQUIRE(std::ranges::equal(actual->dims(), expected_tensor.dims()));
    if (expected_tensor.data_type() == pg::Tensor::FLOAT16 ||
        expected_tensor.data_type() == pg::Tensor::FLOAT)
      REQUIRE(pg::floating_bytes(*actual) == pg::floating_bytes(expected_tensor));
  });
}
}  // namespace

TEST_CASE("Inspector arithmetic is attributable to signed and floating compute",
          "[rfdetr][deployment]") {
  const Json integer_io = Json::array({{{"Format/Datatype", "Row major Int8"}}});
  Json layers = Json::array(
      {{{"LayerType", "Reformat"},
        {"Name", "Conv"},
        {"TacticName", "copy_i8i8"},
        {"Inputs", integer_io}},
       {{"LayerType", "Quantize"}, {"Precision", "Int8"}, {"Outputs", integer_io}},
       {{"LayerType", "Dequantize"}, {"Precision", "Half"}, {"Inputs", integer_io}},
       {{"LayerType", "CaskConvolution"},
        {"Precision", "UInt8"},
        {"TacticName", "conv_uint8_uint8"}},
       {{"LayerType", "CaskGemm"},
        {"Name", "numbered gemm"},
        {"Inputs", integer_io},
        {"TacticName", "sm80_xmma_gemm_f16f16_i8i8"}},
       {{"LayerType", "ForeignNode"}, {"TacticName", "copy_i8i8"}},
       {{"LayerType", "CaskConvolution"}, {"Inputs", integer_io}, {"Outputs", integer_io}}});
  const auto all_float = inspect_compute(layers);
  CHECK(all_float.at("int8").empty());
  REQUIRE(all_float.at("float16").size() == 1);
  CHECK(all_float.at("float16").front().at("name") == "numbered gemm");
  layers.push_back({{"LayerType", "CaskConvolution"},
                    {"TacticName", "sm80_xmma_fprop_implicit_gemm_i8i8_i8i32"}});
  layers.push_back({{"LayerType", "MatrixMultiply"}, {"ComputePrecision", "INT8"}});
  const auto mixed = inspect_compute(Json{{"Layers", layers}});
  CHECK(mixed.at("int8").size() == 2);
  CHECK(mixed.at("float16") == all_float.at("float16"));
}

TEST_CASE("Deployment admission binds calibration to the source's image geometry and task",
          "[rfdetr][deployment]") {
  using Source = rf::CalibrationSource;
  using Precision = rf::DeploymentPrecision;
  rf::ModelInfo info;
  info.input = {"pixels", {2, 3, 32, 48}, "float32"};
  info.outputs = {{"pred_logits", {2, 4, 3}, "float32"},
                  {"pred_boxes", {2, 4, 4}, "float32"},
                  {"pred_masks", {2, 4, 12, 16}, "float32"}};
  rf::DeploymentBuild build;
  build.batch_size = 2;
  CHECK(build.precision == Precision::Float16);
  REQUIRE_FALSE(rf::admit_deployment_input(info, build).calibration);
  build.calibration.emplace();
  build.calibration->source = Source::TrainingSplit;
  CHECK_THROWS_AS(rf::admit_deployment_input(info, build), std::invalid_argument);
  build.precision = Precision::MixedInt8Float16;
  CHECK_THROWS_AS(rf::admit_deployment_input(info, build), std::invalid_argument);
  const auto input = rf::admit_deployment_input(info, build, "selected-training.bin");
  CHECK(input.task == rf::ModelTask::Segmentation);
  CHECK(input.graph_batch == 2);
  CHECK(input.channels == 3);
  CHECK(input.height == 32);
  CHECK(input.width == 48);
  REQUIRE(input.calibration);
  CHECK(input.calibration->path == "selected-training.bin");
  CHECK(input.calibration->source == Source::CompiledDataset);
  CHECK(build.calibration->source == Source::TrainingSplit);
  CHECK(build.calibration->path.empty());
  SECTION("fixed and dynamic floating builds retain the graph batch") {
    build.precision = GENERATE(Precision::Float16, Precision::Float32);
    build.calibration.reset();
    const auto batch = GENERATE(2, -1);
    info.input.shape[0] = batch;
    build.maximum_batch_size = batch < 0 ? build.batch_size + 1 : 0;
    for (auto& output : info.outputs)
      output.shape[0] = batch;
    const auto floating = rf::admit_deployment_input(info, build);
    CHECK(floating.graph_batch == batch);
    CHECK_FALSE(floating.calibration);
  }
  SECTION("a singleton profile can return a fixed per-image result") {
    build = {.precision = Precision::Float16, .batch_size = 1, .maximum_batch_size = 1};
    info.input.shape[0] = -1;
    for (auto& output : info.outputs)
      output.shape[0] = 1;
    CHECK(rf::admit_deployment_input(info, build).graph_batch == -1);
  }
  SECTION("invalid graph or request") {
    SECTION("dynamic batch") {
      info.input.shape[0] = -1;
      build.maximum_batch_size = build.batch_size;
    }
    SECTION("fixed batch mismatch") {
      build.batch_size = 1;
    }
    SECTION("fixed output batch mismatch") {
      for (auto& output : info.outputs)
        output.shape[0] = 1;
    }
    SECTION("missing source") {
      build.calibration.reset();
    }
    SECTION("explicit training path") {
      build.calibration->path = "held-out.bin";
    }
    SECTION("unavailable channel") {
      info.input.shape[1] = 1;
    }
    SECTION("non-FP32 calibration input") {
      info.input.dtype = "float16";
    }
    SECTION("image input rank") {
      info.input.shape.pop_back();
    }
    SECTION("invalid batch extent") {
      info.input.shape[0] = GENERATE(-2, 0);
    }
    SECTION("nonpositive channel or spatial extent") {
      const auto axis = GENERATE(1, 2, 3);
      info.input.shape[axis] = GENERATE(0, -1);
    }
    SECTION("unselected explicit path") {
      build.calibration->source = Source::NormalizedArray;
    }
    CHECK_THROWS_AS(rf::admit_deployment_input(info, build, "selected-training.bin"),
                    std::invalid_argument);
  }
  SECTION("a malformed request reports its field and constraint") {
    std::string_view cause;
    SECTION("unknown precision") {
      build.precision = static_cast<Precision>(255);
      cause = "precision (InvalidValue)";
    }
    SECTION("unknown calibration source") {
      build.calibration->source = static_cast<Source>(255);
      cause = "source (InvalidValue)";
    }
    SECTION("nonpositive fixed batch size") {
      build.batch_size = 0;
      cause = "batch_size (BelowMinimum)";
    }
    SECTION("nonpositive calibration image limit") {
      build.calibration->image_limit = 0;
      cause = "image_limit (BelowMinimum)";
    }
    CHECK_THROWS_MATCHES(
        build.validate(), std::invalid_argument,
        Catch::Matchers::Message(std::format("invalid RF-DETR deployment field {}", cause)));
  }
  SECTION("explicit and selected paths share the reflected byte limit") {
    const bool training_split = GENERATE(false, true);
    if (!training_split)
      build.calibration->source = Source::CompiledDataset;
    const auto admit = [&](const fs::path& path) {
      if (training_split)
        return rf::admit_deployment_input(info, build, path);
      build.calibration->path = path;
      return rf::admit_deployment_input(info, build);
    };
    constexpr auto path_policy = reflection::policy_of_member<&rf::DeploymentCalibration::path>();
    fs::path path = std::string(path_policy.maximum_bytes, 'a');
    const auto admitted = admit(path);
    REQUIRE(admitted.calibration);
    CHECK(admitted.calibration->path == path);
    CHECK(admitted.calibration->source == Source::CompiledDataset);
    path += "a";
    CHECK_THROWS_AS(admit(path), std::invalid_argument);
  }
  SECTION("calibration readers admit only the channels they can supply") {
    struct Example {
      Source source;
      int channels;
      bool accepted;
    };

    constexpr Example examples[] = {
      {Source::ImageDirectory, 1, true},  {Source::ImageDirectory, 3, true},
      {Source::ImageDirectory, 4, false}, {Source::CompiledDataset, 1, false},
      {Source::CompiledDataset, 3, true}, {Source::CompiledDataset, 4, false},
      {Source::NormalizedArray, 1, true}, {Source::NormalizedArray, 3, true},
      {Source::NormalizedArray, 4, true}};
    for (const auto& [source, channels, accepted] : examples) {
      CAPTURE(source, channels);
      info.input.shape[1] = channels;
      build.calibration->source = source;
      build.calibration->path = "calibration-input";
      if (accepted) {
        const auto admitted = rf::admit_deployment_input(info, build);
        CHECK(admitted.channels == channels);
        CHECK(admitted.calibration == build.calibration);
      } else {
        CHECK_THROWS_AS(rf::admit_deployment_input(info, build), std::invalid_argument);
      }
    }
  }
}

TEST_CASE("Deployment evidence binds source, sample and role identities", kDeploymentTags) {
  SECTION("exporter source") {
    const Json pins{
      {"deployment", {{"revision", "pinned"}}},
      {"deployment_licenses", {{"deployment", "license-digest"}}},
      {"deployment_imports",
       {{"exporter",
         {{"source", "deployment"}, {"file", "exporter.py"}, {"sha256", "exporter-digest"}}}}}};
    Json manifest{
      {"sources", pins},
      {"source_hashes",
       {{"deployment", {{"LICENSE", "license-digest"}, {"exporter.py", "exporter-digest"}}}}}};
    REQUIRE_NOTHROW(admit_sources(manifest, pins));
    manifest["source_hashes"]["deployment"]["exporter.py"] = "other-bytes";
    CHECK_THROWS_AS(admit_sources(manifest, pins), std::invalid_argument);
    manifest["source_hashes"]["deployment"]["exporter.py"] = "exporter-digest";
    manifest["sources"]["deployment"]["revision"] = "other-revision";
    CHECK_THROWS_AS(admit_sources(manifest, pins), std::invalid_argument);
  }
  SECTION("held-out labels") {
    const Json samples =
        Json::array({{{"image_id", 11}, {"image", {{"file", "000000000011.jpg"}}}}});
    const Json ground_truth{
      {"images", Json::array({{{"id", 11}, {"file_name", "000000000011.jpg"}}})},
      {"annotations", Json::array({{{"image_id", 11}}})}};
    REQUIRE_NOTHROW(admit_ground_truth(ground_truth, admit_split(samples)));
    CHECK_THROWS_AS(admit_ground_truth(ground_truth, ImageIds{42}), std::invalid_argument);
  }
  SECTION("ordered graph roles") {
    const auto task = rf::ModelTask::Detection;
    rf::ModelInfo graph;
    graph.output_contract = rf::RfdetrOutputContract{1U, task, {}};
    graph.outputs = {{"dets", {1, 100, 4}, "float32", rf::RfdetrOutputRole::Boxes},
                     {"labels", {1, 100, 7}, "float32", rf::RfdetrOutputRole::Logits}};
    Json record{{"output_names", {"dets", "labels"}}, {"output_roles", {"Boxes", "Logits"}}};
    REQUIRE_NOTHROW(admit_output_roles(graph, task, record));
    record["output_roles"] = {"Logits", "Boxes"};
    CHECK_THROWS_AS(admit_output_roles(graph, task, record), std::invalid_argument);
    record["output_roles"] = Json::array();
    CHECK_THROWS_AS(admit_output_roles(graph, task, record), std::invalid_argument);
  }
}

TEST_CASE(
    "RF-DETR export preserves registered module and arithmetic origins on individual ONNX "
    "operations",
    kDeploymentTags) {
  for (std::string_view preset : {"rf-detr-seg-nano", "rf-detr-femto", "rf-detr-keypoint-preview"})
    DYNAMIC_SECTION(preset) {
      namespace catalog = mmltk::backend::data::catalog;
      auto config = rf::test_support::small_preset_config(preset);
      config.dec_layers = config.group_detr = 1;
      catalog::OrderedClassCatalog names;
      names.names = {{"person"}};
      if (config.has_keypoints())
        names.keypoints = std::vector{catalog::coco_person_keypoint_schema()};
      const catalog::ClassCatalog classes(names);
      const auto layout = rf::native_training_class_layout(classes);
      config.num_classes = mmltk::common::math::checked_cast<int>(
          layout.slots.size(), "test classifier exceeds supported width");
      if (config.has_keypoints())
        config.keypoints_per_class = rf::native_training_keypoint_counts(classes);
      rf::NativeRfDetrModel model(config, layout);
      model.eval();
      const test::ScopedTempDir temporary("rfdetr-graph-origins");
      rf::ExportOnnxRequest request;
      request.deployment.precision = rf::DeploymentPrecision::Float32;
      request.weights_path = "in-memory.pt";
      request.output_path = temporary / "model.onnx";
      rf::export_onnx(model, request);
      mmltk_onnx::ModelProto onnx;
      std::ifstream stream(request.output_path, std::ios::binary);
      REQUIRE(onnx.ParseFromIstream(&stream));
      const auto& nodes = onnx.graph().node();
      std::set<std::string> seen;
      for (const auto& node : nodes)
        REQUIRE(seen.insert(node.name()).second);
      const auto operations = [&](std::string_view path, std::string_view op) {
        return std::ranges::count_if(nodes, [&](const auto& node) {
          return node.op_type() == op && node.name().starts_with("/native/") &&
                 node.name().contains(path);
        });
      };
      const bool pe = config.backbone.kind == rf::BackboneKind::PeCoreTiny;
      CHECK(operations(pe ? ".patch_embed.proj/" : ".patch_embeddings.projection/", "Conv") > 0);
      if (pe) {
        CHECK(operations(".blocks.0.attn.qkv/", "MatMul") == 1);
        CHECK(operations(".blocks.0.attn.proj/", "MatMul") == 1);
      } else {
        for (auto projection :
             {".layer.0.attention.attention.query/", ".layer.0.attention.attention.key/",
              ".layer.0.attention.attention.value/"})
          CHECK(operations(projection, "MatMul") == 1);
      }
      const std::string_view attention = pe ? ".blocks.0.attn/" : ".layer.0.attention.attention/";
      CHECK(operations(attention, "MatMul") == 2);
      CHECK(operations(attention, "Softmax") == 1);
      CHECK(operations(".mlp.fc1/", "MatMul") > 0);
      CHECK(operations(".mlp.fc2/", "MatMul") > 0);
      CHECK(operations("decoder.layers.0.linear1/", "MatMul") > 0);
      CHECK(operations("decoder.layers.0.linear2/", "MatMul") > 0);
      CHECK(operations("bbox_embed.layers.", "MatMul") > 0);
      if (config.has_masks())
        CHECK(operations("segmentation_head.", "Conv") > 0);
      if (config.has_keypoints())
        CHECK(operations("kp_cross_attn.value_proj/", "MatMul") > 0);
      auto info = pg::inspect(onnx, request.output_path);
      const auto input = rf::admit_deployment_input(info, mixed_build());
      const auto original = onnx;
      pg::prepare_calibration_graph(onnx, input);
      const auto selected = pg::plan_int8(onnx, input.task);
      REQUIRE_FALSE(selected.weighted().empty());
      const auto pixels =
          torch::sin(torch::arange(input.channels * input.height * input.width, torch::kFloat32))
              .reshape({1, input.channels, input.height, input.width});
      verify_mixed_copy(original, input, onnx, selected, pixels);
      if (preset == "rf-detr-femto") {
        request.deployment.batch_size = 2;
        request.output_path = temporary / "fixed-two.onnx";
        rf::export_onnx(model, request);
        const auto batched_model = pg::read_model(request.output_path);
        const auto batched_info = pg::inspect(batched_model, request.output_path);
        REQUIRE(batched_info.input.shape.front() == 2);
        const auto inputs = torch::cat({pixels, -pixels});
        auto actual = CpuProbe(batched_model).run(inputs);
        CpuProbe singles(original);
        for (int row = 0; row < 2; ++row) {
          const auto expected = singles.run(inputs.narrow(0, row, 1));
          for (const auto& output : batched_info.outputs) {
            REQUIRE(output.shape.front() == 2);
            check_values(actual.at(output.name).narrow(0, row, 1), expected.at(output.name), false);
          }
        }
      }
      auto contains_weight = [&](std::string_view key) {
        return std::ranges::any_of(selected.weighted(),
                                   [&](const auto& w) { return w.node.contains(key); });
      };
      for (auto forbidden :
           {"self_attn", "bbox_embed", "class_embed", "segmentation_head", "backbone.0.projector"})
        CHECK_FALSE(contains_weight(forbidden));
      CHECK(contains_weight("decoder.layers.0.linear1/"));
      CHECK(contains_weight("decoder.layers.0.linear2/"));
      if (pe) {
        CHECK_FALSE(contains_weight(".blocks.0.mlp.fc1/"));
        CHECK(contains_weight(".blocks.6.mlp.fc1/"));
      } else {
        CHECK(contains_weight(".layer.0.mlp.fc1/"));
        CHECK(contains_weight(".layer.0.attention.attention.query/"));
      }
      if (config.has_keypoints())
        CHECK(std::ranges::count_if(selected.weighted(), [](const auto& w) {
                return w.node.contains(".kp_cross_attn.");
              }) == 4);
      // Turn the real guard's zero branch into its probability branch. A name
      // match alone would incorrectly accept this changed operation.
      bool changed_guard = false;
      for (int i = 0; i < onnx.graph().node_size(); ++i) {
        auto& n = *onnx.mutable_graph()->mutable_node(i);
        const auto origin = pg::native_origin(n);
        if (n.op_type() != "Where" || !origin ||
            !origin->module.contains(attention.substr(0, attention.size() - 1)))
          continue;
        const pg::Index index(onnx.graph());
        const auto* probabilities = n.input_size() == 3 ? index.producer(n.input(2)) : nullptr;
        if (!probabilities || probabilities->op_type() != "Softmax")
          continue;
        compare_guard_rows(onnx.graph(), n, *probabilities);
        n.mutable_input()->SwapElements(1, 2);
        CHECK_THROWS_AS(pg::plan_int8(onnx, input.task), std::invalid_argument);
        n.mutable_input()->SwapElements(1, 2);
        pg::append_op(*onnx.mutable_graph()->mutable_node(), "Identity", "unexpected-reader",
                      {probabilities->output(0)}, "extra-probability");
        CHECK_THROWS_AS(pg::plan_int8(onnx, input.task), std::invalid_argument);
        onnx.mutable_graph()->mutable_node()->RemoveLast();
        for (auto& context : *onnx.mutable_graph()->mutable_node())
          for (auto& in : *context.mutable_input())
            if (in == n.output(0))
              in = probabilities->output(0);
        onnx.mutable_graph()->mutable_node()->DeleteSubrange(i, 1);
        CHECK_THROWS_AS(pg::plan_int8(onnx, input.task), std::invalid_argument);
        changed_guard = true;
        break;
      }
      REQUIRE(changed_guard);
    }
}

TEST_CASE("Deployment evidence admits both pinned TensorRT files from the selected donor",
          "[rfdetr][deployment][dma_inputs]") {
  const auto* root = std::getenv("MMLTK_REPO_ROOT");
  REQUIRE(root != nullptr);
  const auto oracle = fs::path(root) / "tools/oracle";
  const auto payload = read_record(fs::path(root) / "docker/nvidia-payload.json");
  const auto pins = read_record(oracle / "rfdetr_sources.json");
  const auto versions = deployed_versions(oracle, payload);
  for (const auto* name : {"tensorrt", "tensorrt.tensorrt"}) {
    const auto distribution =
        pins.at("deployment_imports").at(name).at("distribution").get<std::string>();
    Json record{{"distribution", distribution}, {"version", payload.at("versions").at("tensorrt")}};
    REQUIRE_NOTHROW(admit_distribution(record, distribution, versions));
    record["version"] = "mismatch";
    CHECK_THROWS_AS(admit_distribution(record, distribution, versions), std::invalid_argument);
    CHECK_THROWS_AS(admit_distribution(record, "unknown", versions), std::invalid_argument);
  }
}

TEST_CASE(
    "Pinned deployment references bind training state, graph plans and raw task outputs to "
    "independent held-out images",
    "[rfdetr][onnx][quantization_oracle]") {
  const auto* supplied = std::getenv("MMLTK_RFDETR_QUANTIZATION_DIR");
  if (!supplied)
    SKIP("deployment references require explicit upstream quantization evidence");
  REQUIRE(*supplied != '\0');
  const fs::path evidence(supplied), root = evidence / "references";
  const auto manifest = read_record(evidence / "manifest.json");
  REQUIRE(manifest.at("format") == "mmltk.rfdetr.quantization.v1");
  REQUIRE(manifest.at("status") == "quantization_references_complete_native_comparison_pending");
  const auto* repository = std::getenv("MMLTK_REPO_ROOT");
  REQUIRE(repository != nullptr);
  REQUIRE(*repository != '\0');
  admit_software(manifest, repository);
  const auto& samples = manifest.at("samples");
  const auto held_ids = admit_split(samples.at("held-out"));
  const auto calibration_ids = admit_split(samples.at("calibration"));
  REQUIRE(held_ids.size() == 3);
  REQUIRE(calibration_ids.size() == 5);
  for (const auto id : held_ids)
    REQUIRE_FALSE(calibration_ids.contains(id));
  for (const auto* split : {"calibration", "held-out"}) {
    std::set<fs::path> files;
    REQUIRE_FALSE(fs::is_symlink(root / split));
    for (const auto& sample : samples.at(split))
      files.insert(verified_file(root / split, sample.at("image")));
    // These generated split directories are closed reference inventories.
    for (const auto& entry : fs::directory_iterator(root / split))
      REQUIRE(files.contains(entry.path()));
  }
  REQUIRE(samples.at("ground_truth").size() == 2);
  for (const auto* source : {"instances", "person_keypoints"})
    admit_ground_truth(read_record(verified_file(root, samples.at("ground_truth").at(source))),
                       held_ids);
  check_preprocessing_inventory(root / "preprocessing", manifest.at("preprocessing"));
  const auto& crafted = manifest.at("crafted");
  REQUIRE(crafted.at("axes").size() == 2);
  REQUIRE(crafted.at("refusals").size() == 3);
  const rf::AdmittedDeploymentInput crafted_input{rf::ModelTask::Detection, 1, 3, 1, 3,
                                                  mixed_build().calibration};
  auto rounding = pg::read_model(verified_file(root, crafted.at("graph")));
  compare_rounding_axes(rounding, crafted.at("axes"));
  pg::prepare_calibration_graph(rounding, crafted_input);
  check_plan(rounding, pg::plan_int8(rounding, crafted_input.task), crafted);
  for (const auto& refusal : crafted.at("refusals")) {
    auto graph = pg::read_model(verified_file(root, refusal.at("graph")));
    CAPTURE(refusal.at("case"));
    CHECK_THROWS_AS(pg::check_graph_input(graph, crafted_input, true), std::invalid_argument);
  }
  const auto& cases = manifest.at("cases");
  REQUIRE(cases.size() == 7);
  for (const auto* preset :
       {"rf-detr-nano", "rf-detr-atto", "rf-detr-seg-nano", "rf-detr-seg-small",
        "rf-detr-seg-medium", "rf-detr-seg-large", "rf-detr-keypoint-preview"})
    DYNAMIC_SECTION(preset) {
      CAPTURE(preset);
      const auto directory = root / preset;
      const auto record = read_record(verified_file(directory, cases.at(preset)));
      Json numerical;
      const auto& topology = record.at("native_configuration");
      const test::ScopedTempDir native_output("native-deployment-reference");
      const auto native_path = native_output / "model.onnx";
      const auto& entry = *rf::find_preset_catalog_entry(preset);
      const auto task = entry.task;
      REQUIRE(record.at("upstream_class") == std::string(entry.upstream_class));
      REQUIRE(topology.at("resolution") == entry.resolution);
      REQUIRE(record.at("preset") == preset);
      const bool licensed = entry.license == rf::ModelLicense::PlatformModel10;
      const auto& component =
          manifest.at("environment")
              .at("imports")
              .at(licensed ? "rfdetr_plus.models.detection" : "rfdetr.variants");
      REQUIRE(record.at("component_path") == component.at("path"));
      REQUIRE(record.at("component").at("sha256") == component.at("sha256"));
      REQUIRE(record.at("component_source") ==
              manifest.at("sources").at(licensed ? "plus" : "deployment"));
      REQUIRE(record.at("checkpoint").at("file") == std::string(entry.canonical_weight_filename));
      [[maybe_unused]] const auto weights =
          verified_file(directory, record.at("checkpoint"), entry.canonical_weight_md5);
      const auto state = read_record(verified_file(directory, record.at("mapped_state")));
      REQUIRE(state.at("class_embed.weight").at("shape").at(0) == topology.at("num_classes"));
#if MMLTK_RFDETR_PYTHON_CHECKPOINT_LOADER
      {
        const auto resolved =
            rf::resolve_model_state(weights, preset, topology.at("resolution").get<int>());
        const auto& config = resolved.artifacts.config;
        REQUIRE(config.task == task);
        REQUIRE(config.num_queries == topology.at("num_queries"));
        REQUIRE(config.num_classes == topology.at("num_classes"));
        REQUIRE(config.group_detr == topology.at("group_detr"));
        REQUIRE(config.keypoints_per_class ==
                topology.at("keypoints_per_class").get<std::vector<std::uint16_t>>());
        rf::NativeRfDetrModel native(config, resolved.artifacts.class_layout);
        native.commit_normalized_state(
            native.stage_normalized_state(resolved.model_state.entries(),
                                          rf::detail::NormalizedModelStateAdmission::RequiredCore));
        const auto match_state = [&](const auto& tensors) {
          for (const auto& member : tensors) {
            CAPTURE(member.key());
            const auto& expected = state.at(member.key());
            const auto value = member.value().detach().contiguous();
            REQUIRE(value.sizes().vec() ==
                    expected.at("shape").template get<std::vector<std::int64_t>>());
            const std::span bytes(static_cast<const std::uint8_t*>(value.const_data_ptr()),
                                  value.nbytes());
            REQUIRE(io::sha256_hex(io::sha256_bytes(bytes)) ==
                    expected.at("sha256").template get<std::string>());
          }
        };
        match_state(native.named_parameters());
        match_state(native.named_buffers());
        native.eval();
        rf::ExportOnnxRequest request;
        request.deployment.precision = rf::DeploymentPrecision::Float32;
        request.weights_path = weights;
        request.output_path = native_path;
        rf::export_onnx(native, request);
      }
#endif
      REQUIRE(record.at("inputs").size() == 2);
      for (const auto* split : {"calibration", "held-out"}) {
        const auto& input = record.at("inputs").at(split);
        admit_normalized_input(verified_file(directory, input), input, samples.at(split),
                               entry.resolution);
      }
      const auto plan = read_record(verified_file(directory, record.at("plan")));
      REQUIRE_FALSE(plan.at("weighted").empty());
      REQUIRE(plan.at("selected_weights").size() == plan.at("weighted").size());
      REQUIRE_FALSE(plan.at("excluded_weights").empty());
      REQUIRE(plan.at("activations").size() >= plan.at("weighted").size());
      const rf::RfdetrOutputContract contract{
        1U, task, topology.at("keypoints_per_class").get<std::vector<std::uint16_t>>()};
      const auto fp32_path = verified_file(directory, record.at("graphs").at("fp32"));
      const auto fp16_path = verified_file(directory, record.at("graphs").at("fp16"));
      const auto held_path = verified_file(directory, record.at("inputs").at("held-out"));
      const auto pixels = normalized_row(held_path, entry.resolution, 0);
      const auto& ort_runner = record.at("mixed_onnx_runner");
      REQUIRE(ort_runner.at("function") == "rfdetr.export._tensorrt.quantize._probe_session");
      REQUIRE(ort_runner.at("providers") == Json::array({"CPUExecutionProvider"}));
      REQUIRE(ort_runner.at("execution_order") == "PRIORITY_BASED");
      REQUIRE(ort_runner.at("graph_optimization") == "ORT_ENABLE_ALL");
      REQUIRE(ort_runner.at("intra_threads") == 0);
      REQUIRE(ort_runner.at("inter_threads") == 0);
      REQUIRE(ort_runner.at("graph_sha256") == record.at("graphs").at("mixed").at("sha256"));
      REQUIRE(ort_runner.at("input_sha256") == record.at("inputs").at("held-out").at("sha256"));
      REQUIRE(record.at("engine_output_runner") ==
              "rfdetr.export._tensorrt.inference._run_tensorrt_session");
      const rf::testsupport::OracleArchive ort_outputs(directory, record.at("mixed_onnx_outputs")),
          engine_outputs(directory, record.at("outputs"));
      const auto check_mixed_output = [&](const auto& computed, const rf::ModelInfo& info,
                                          std::size_t ordinal, PhysicalComparison comparison) {
        const auto id = samples.at("held-out").at(ordinal).at("image_id").get<std::int64_t>();
        numerical["mixed_cpu"].push_back(compare_physical_outputs(
            computed, info, ort_outputs, record, "mixed", id, "upstream ORT CPU", comparison));
        // TensorRT is compared independently by check_engine_archive. ORT 1.27.1's
        // CPU FP16 QuantizeLinear truncates, unlike ONNX's round-to-nearest-even.
      };
      {
        const auto calibration_path =
            verified_file(directory, record.at("inputs").at("calibration"));
        auto build = mixed_build();
        build.calibration->path = calibration_path;
        auto graph = pg::open_graph(fp32_path, build, {}, contract);
        auto images = graph.input();
        images.calibration = rf::DeploymentCalibration{rf::CalibrationSource::ImageDirectory,
                                                       root / "calibration", 100};
        compare_preprocessed(images, calibration_path, calibration_ids.size());
        pg::CalibrationReader reader(graph.input());
        auto stream = ml_cuda::getStreamFromPool(false, 0);
        std::vector<pg::CalibrationPass> passes;
        const auto original = pg::plan_mixed_graph(graph);
        auto prepared = pg::prepare_mixed_graph(graph, original, reader, 0, stream.stream(), {},
                                                [&](auto pass, auto, auto) {
                                                  if (passes.empty() || passes.back() != pass)
                                                    passes.push_back(pass);
                                                });
        const auto prepared_path =
            evidence / "native-engine-inspectors" / preset / "calibrated.onnx";
        fs::create_directories(prepared_path.parent_path());
        write_graph(prepared_path, prepared.model);
        const auto reference_statistics = compare_measured(
            prepared.statistics, rf::testsupport::OracleArchive(directory, record.at("statistics")),
            original.calibration.graph(),
            evidence / "native-engine-inspectors" / preset / "calibration-comparison.json");
        auto independent =
            pg::read_model(verified_file(directory, record.at("graphs").at("mixed")));
        const auto emitted =
            pg::apply_mixed_calibration(graph, original.plan, reference_statistics);
        compare_mixed(emitted, independent, plan, original, reference_statistics,
                      rf::testsupport::OracleArchive(directory, record.at("statistics")));
        CpuProbe actual_session(0, prepared.model), expected_session(0, independent),
            fixed_session(0, emitted);
        for (std::size_t i = 0; i < held_ids.size(); ++i) {
          auto normalized = normalized_row(held_path, entry.resolution, i);
          auto actual = actual_session.run(normalized);
          check_mixed_output(actual, graph.model_info(), i,
                             PhysicalComparison::IndependentDeployment);
          const auto control = expected_session.run(normalized);
          {
            INFO("same upstream graph on installed CPU provider versus archived CPU reference");
            check_mixed_output(control, graph.model_info(), i,
                               PhysicalComparison::EquivalentExecution);
          }
          const auto fixed = fixed_session.run(normalized);
          for (const auto& [name, expected] : control) {
            {
              INFO("native emission with identical upstream statistics");
              check_values(fixed.at(name), expected, true);
            }
          }
        }
        if (task != rf::ModelTask::Detection) {
          REQUIRE(passes.size() == 1);
          REQUIRE(passes.front() == pg::CalibrationPass::Ranges);
          REQUIRE(prepared.statistics.smoothing.empty());
          REQUIRE(prepared.statistics.bias_shifts.empty());
        }
      }
      auto reference = [&] {
        auto graph = pg::open_graph(fp32_path, mixed_build(), {}, contract);
        const auto baseline = CpuProbe(graph.source()).run(pixels);
        auto result = compare_prepared_graph(graph, pixels, &plan);
        numerical["upstream_patch_rewrite"] = result.rewrite_differences;
        for (const auto& [name, tensor] : baseline) {
          const auto role = rf::RfdetrOutputSchema::canonical_role(name, true);
          const std::string key(reflection::enum_name(role));
          numerical["upstream_calibration_preparation"][key] =
              measure_values(result.values.at(key), tensor, false);
          if (!result.selected_query_values.contains(key))
            check_values(result.values.at(key), tensor, false);
        }
        return result;
      }();
      {
        auto graph = pg::open_graph(fp32_path, rf::DeploymentBuild{}, {}, contract);
        auto deployment = graph.source();
        pg::prepare_deployment_graph(deployment, graph.input(), rf::DeploymentPrecision::Float16);
        auto expected = pg::read_model(fp16_path);
        compare_fp16_weights(deployment, expected);
        const auto actual = run_reference(deployment, {}, pixels);
        const auto independent = run_reference(expected, {}, pixels);
        for (const auto& [name, tensor] : independent)
          check_values(actual.at(name), tensor, true);
      }
      const std::map<std::string_view, std::pair<int, int>> expected_counts{
        {"rf-detr-seg-nano", {50, 50}},
        {"rf-detr-seg-small", {86, 122}},
        {"rf-detr-seg-medium", {92, 128}},
        {"rf-detr-seg-large", {56, 56}},
        {"rf-detr-keypoint-preview", {74, 74}}};
      if (auto count = expected_counts.find(preset); count != expected_counts.end()) {
        REQUIRE(plan.at("weighted").size() == std::size_t(count->second.first));
        REQUIRE(plan.at("activations").size() == std::size_t(count->second.second));
      }
      if (task == rf::ModelTask::Keypoints) {
        CHECK(std::ranges::count_if(plan.at("weighted"), [](const auto& n) {
                return n.template get<std::string>().contains("/kp_cross_attn/");
              }) == 16);
      }
#if MMLTK_RFDETR_PYTHON_CHECKPOINT_LOADER
      {
        auto build = mixed_build();
        build.calibration->path = verified_file(directory, record.at("inputs").at("calibration"));
        auto graph = pg::open_graph(native_path, build);
        {
          pg::CalibrationReader reader(graph.input());
          auto stream = ml_cuda::getStreamFromPool(false, 0);
          auto mixed = pg::prepare_mixed_graph(graph, pg::plan_mixed_graph(graph), reader, 0,
                                               stream.stream());
          CpuProbe native_session(0, mixed.model);
          for (std::size_t i = 0; i < held_ids.size(); ++i) {
            const auto image = normalized_row(held_path, entry.resolution, i);
            const auto actual = native_session.run(image);
            check_mixed_output(actual, graph.model_info(), i,
                               PhysicalComparison::IndependentDeployment);
          }
        }
        const auto actual = compare_prepared_graph(graph, pixels);
        numerical["native_patch_rewrite"] = actual.rewrite_differences;
        REQUIRE(actual.weights.size() == reference.weights.size());
        for (const auto& [id, projection] : reference.weights) {
          CAPTURE(id.first, id.second);
          REQUIRE(actual.weights.contains(id));
          CHECK(actual.weights.at(id).digest == projection.digest);
        }
        REQUIRE(actual.attention == reference.attention);
        for (const auto& [key, tensor] : reference.values) {
          CAPTURE(key);
          REQUIRE(actual.values.contains(key));
          numerical["native_calibration_preparation"][key] =
              measure_values(actual.values.at(key), tensor, false);
          REQUIRE(actual.selected_query_values.contains(key) ==
                  reference.selected_query_values.contains(key));
          if (!actual.selected_query_values.contains(key))
            check_values(actual.values.at(key), tensor, false);
        }
      }
#endif
      std::set<std::string> expected_outputs, expected_mixed;
      std::vector<datasets::testsupport::CocoFixtureImage> held_images;
      for (const auto& sample : samples.at("held-out"))
        held_images.push_back({sample.at("image_id").get<std::uint64_t>(),
                               verified_file(root / "held-out", sample.at("image"))});
      const bool joints = task == rf::ModelTask::Keypoints;
      const auto annotation_path = verified_file(
          root, samples.at("ground_truth").at(joints ? "person_keypoints" : "instances"));
      const auto truth = datasets::testsupport::compile_coco_fixture(
          {.root_dir = native_output.path().string(),
           .split = "held-out",
           .width = static_cast<int>(entry.resolution),
           .height = static_cast<int>(entry.resolution)},
          annotation_path, held_images, joints);
      Json observed{
        {"images", Json::array()},
        {"annotations", samples.at("ground_truth").at(joints ? "person_keypoints" : "instances")}};
      for (const auto& image : held_images)
        observed["images"].push_back(image.id);
      for (const std::string_view precision : {"fp32", "fp16", "mixed"}) {
        CAPTURE(precision);
        const auto path = verified_file(directory, record.at("graphs").at(precision));
        const auto info = rf::load_onnx_model_info(path, {}, contract);
        const auto roles = admit_output_roles(info, task, record);
        for (const auto id : held_ids)
          for (const auto& role : roles) {
            const auto key = std::format("{}/{}/{}", precision, id, role);
            expected_outputs.insert(key);
            if (precision == "mixed")
              expected_mixed.insert(key);
          }
        const auto reference_engine_path =
            verified_file(directory, record.at("engines").at(precision));
        const auto inspector = verified_file(directory, record.at("inspectors").at(precision));
        rf::ExportOnnxRequest request;
        request.onnx_path = fs::exists(native_path) ? native_path : fp32_path;
        const auto engine_directory = evidence / "native-engine-inspectors" / preset;
        fs::create_directories(engine_directory);
        request.output_path = engine_directory / (std::string(precision) + "-prepared.onnx");
        request.deployment.precision = precision == "fp32" ? rf::DeploymentPrecision::Float32
                                       : precision == "fp16"
                                           ? rf::DeploymentPrecision::Float16
                                           : rf::DeploymentPrecision::MixedInt8Float16;
        if (precision == "mixed") {
          request.deployment.calibration = mixed_build().calibration;
          request.deployment.calibration->path =
              verified_file(directory, record.at("inputs").at("calibration"));
        }
        if (!fs::exists(native_path) && task == rf::ModelTask::Keypoints) {
          // The upstream raw graph requires an explicit semantic descriptor. Bind
          // the verified COCO person joint schema to its actual active physical slot.
          auto layout = rf::unresolved_class_layout(info.num_classes);
          layout.foreground.names = {{"person"}};
          layout.foreground.keypoints =
              std::vector{datasets::catalog::coco_person_keypoint_schema()};
          REQUIRE(std::ranges::count_if(contract.keypoints_per_class,
                                        [](auto count) { return count > 0; }) == 1);
          const auto active = std::ranges::find_if(contract.keypoints_per_class,
                                                   [](auto count) { return count > 0; }) -
                              contract.keypoints_per_class.begin();
          for (auto& slot : layout.slots)
            slot = {rf::ClassSlotRole::Unused, {}};
          layout.slots.at(active) = {rf::ClassSlotRole::Foreground, 0};
          REQUIRE(entry.official_class_layout == rf::OfficialClassLayout::PersonBackgroundFirst);
          REQUIRE(active == 1);
          layout.slots.at(0) = {rf::ClassSlotRole::Background, {}};
          layout.no_object = rf::NoObjectEncoding::ExplicitBackground;
          layout.provenance = {rf::ClassLayoutOrigin::VerifiedAsset,
                               std::string(entry.canonical_weight_filename),
                               record.at("checkpoint").at("sha256").get<std::string>()};
          request.class_layout_path = native_output / "source-classes.json";
          std::ofstream descriptor(request.class_layout_path);
          descriptor << rf::encode_class_descriptor({1, io::sha256_hex(io::sha256_file(fp32_path)),
                                                     layout, rf::rfdetr_output_roles(info),
                                                     contract});
          descriptor.close();
          REQUIRE(descriptor.good());
        }
        rf::export_onnx(request);
        const rf::ClassArtifactAdmission graph_proof(request.output_path);
        const auto actual_info = rf::load_onnx_model_info(
            request.output_path, graph_proof.output_roles(), graph_proof.output_contract());
        REQUIRE(actual_info.deployment);
        CHECK(actual_info.deployment->precision == request.deployment.precision);
        const auto engine_path = engine_directory / (std::string(precision) + ".engine");
        auto layout = graph_proof.Resolve(actual_info.num_classes, actual_info.class_layout);
        if (!rf::ResolvedClassLayout(layout).semantic()) {
          REQUIRE(entry.official_class_layout == rf::OfficialClassLayout::CocoSparse);
          layout = rf::coco_class_layout({rf::ClassLayoutOrigin::VerifiedAsset,
                                          std::string(entry.canonical_weight_filename),
                                          record.at("checkpoint").at("sha256").get<std::string>()});
        }
        REQUIRE(layout.slots.size() == static_cast<std::size_t>(actual_info.num_classes));
        check_engine_archive(
            request.output_path, engine_path, actual_info, samples.at("held-out"), held_path,
            entry.resolution, engine_outputs, record, precision, reference_engine_path, inspector,
            root.parent_path() / "native-engine-inspectors" / preset /
                (std::string(precision) + ".json"),
            truth, contract, std::make_shared<const rf::ResolvedClassLayout>(std::move(layout)),
            observed);
        if (precision == "mixed")
          continue;  // Already compared every role from the calibrated graph above.
        CpuProbe session(pg::read_model(path));
        for (std::size_t i = 0; i < held_ids.size(); ++i) {
          const auto id = samples.at("held-out").at(i).at("image_id").get<std::int64_t>();
          const auto actual = session.run(normalized_row(held_path, entry.resolution, i));
          numerical["upstream_cpu_vs_tensorrt"].push_back(compare_physical_outputs(
              actual, info, engine_outputs, record, precision, id, "upstream TensorRT",
              PhysicalComparison::IndependentDeployment));
        }
      }
      rf::ModelInfo canonical_info;
      std::map<std::string, torch::Tensor> canonical_outputs;
      for (const auto& role : record.at("output_roles")) {
        const auto name = role.get<std::string>();
        auto& output = canonical_info.outputs.emplace_back();
        output.name = name;
        output.role = reflection::enum_from_name<rf::RfdetrOutputRole>(name);
        canonical_outputs.emplace(name, reference.values.at(name));
      }
      numerical["prepared_cpu_vs_tensorrt"] = compare_physical_outputs(
          canonical_outputs, canonical_info, engine_outputs, record, "fp32",
          samples.at("held-out").at(0).at("image_id").get<std::int64_t>(), "prepared CPU graph",
          PhysicalComparison::IndependentDeployment);
      std::ofstream numerical_report(evidence / "native-engine-inspectors" / preset /
                                     "numerical-comparison.json");
      numerical_report << numerical.dump(2) << '\n';
      numerical_report.close();
      REQUIRE(numerical_report.good());
      REQUIRE(ort_outputs.names("") == expected_mixed);
      REQUIRE(ort_outputs.ordered_defined_names("").size() == expected_mixed.size());
      REQUIRE(engine_outputs.names("") == expected_outputs);
      REQUIRE(engine_outputs.ordered_defined_names("").size() == expected_outputs.size());
    }
}

TEST_CASE(
    "FP32 graph preparation validates every binding and preserves ordered activation operands",
    kDeploymentTags) {
  auto graph = tiny_graph();
  auto& g = *graph.mutable_graph();
  auto info = pg::inspect(graph, "tiny");
  const auto admitted = rf::admit_deployment_input(info, mixed_build());
  SECTION("Identity aliases carry the effective per-output-channel weight") {
    pg::prepare_calibration_graph(graph, admitted);
    REQUIRE(graph.opset_import(0).version() == 19);
    auto plan = pg::plan_int8(graph, admitted.task);
    REQUIRE(plan.weighted().size() == 1);
    CHECK(plan.weighted()[0].axis == 1);
    CHECK(plan.weighted()[0].tensor == "aliased");
    REQUIRE(plan.activations().size() == 1);
    CHECK(plan.activations()[0].tensor == "rows");
    CHECK(plan.activations()[0].slot == 0);
  }
  SECTION("a saved plan resolves a working copy by operation and slot") {
    const auto original_name = g.node(2).name();
    auto calibration = graph;
    pg::prepare_calibration_graph(calibration, admitted);
    const auto plan = pg::plan_int8(calibration, admitted.task);
    REQUIRE(plan.activations().size() == 1);
    const auto& slot = plan.activations().front();
    const pg::Index source(g), calibrated(calibration.graph());
    REQUIRE(source.require_input(original_name, 0) == slot.tensor);
    REQUIRE(calibrated.require_input(slot.node, slot.slot) == slot.tensor);
    auto deployed = graph;
    pg::prepare_deployment_graph(deployed, admitted, rf::DeploymentPrecision::MixedInt8Float16);
    auto& target = *deployed.mutable_graph();
    const auto position = pg::Index(target).unique_position(slot.node);
    REQUIRE(position);
    auto& operation = *target.mutable_node(*position);
    std::string error;
    int input_slot = slot.slot;
    SECTION("missing operation") {
      operation.clear_name();
      error = "missing ONNX operation: " + slot.node;
    }
    SECTION("ambiguous operation") {
      pg::append_op(*target.mutable_node(), "Identity", slot.node, {"labels"}, "other");
      error = "ambiguous ONNX operation: " + slot.node;
    }
    SECTION("slot outside the current arity") {
      input_slot = GENERATE(-1, 2);
      error = std::format("missing ONNX input slot {} on operation: {}", input_slot, slot.node);
    }
    SECTION("absent optional input") {
      operation.set_input(input_slot, "");
      error = std::format("missing ONNX input slot {} on operation: {}", input_slot, slot.node);
    }
    const pg::Index current(target);
    CHECK_THROWS_MATCHES(current.require_input(slot.node, input_slot), std::invalid_argument,
                         Catch::Matchers::Message(error));
    CHECK(calibrated.require_input(slot.node, slot.slot) == slot.tensor);
  }
  SECTION("placement skips ambiguous and unnamed candidates") {
    const auto ambiguous = g.node(2).name();
    const std::string unique = "/transformer/decoder/other/MatMul";
    pg::append_op(*g.mutable_node(), "MatMul", ambiguous, {"rows", "weight"}, "second");
    pg::append_op(*g.mutable_node(), "MatMul", "", {"rows", "weight"}, "third");
    pg::append_op(*g.mutable_node(), "MatMul", unique, {"rows", "weight"}, "fourth");
    const auto plan = pg::plan_int8(graph, admitted.task);
    REQUIRE(plan.weighted().size() == 1);
    CHECK(plan.weighted().front().node == unique);
  }
  SECTION("later dynamic input") {
    auto& later = *g.add_input();
    later = value_info("later", pg::Tensor::FLOAT, {1, 1});
    later.mutable_type()->mutable_tensor_type()->mutable_shape()->mutable_dim(0)->set_dim_param(
        "batch");
    CHECK_THROWS_AS(pg::prepare_calibration_graph(graph, admitted), std::invalid_argument);
  }
  SECTION("later half input") {
    *g.add_input() = value_info("later", pg::Tensor::FLOAT16, {1});
    CHECK_THROWS_AS(pg::prepare_calibration_graph(graph, admitted), std::invalid_argument);
  }
  SECTION("overridable weight") {
    *g.add_input() = value_info("weight", pg::Tensor::FLOAT, {4, 4});
    CHECK_THROWS_AS(pg::prepare_calibration_graph(graph, admitted), std::invalid_argument);
  }
  SECTION("as-supplied roles allow a permutation that mixed conversion rejects") {
    g.mutable_output()->SwapElements(0, 1);
    REQUIRE_NOTHROW(pg::inspect(graph, "permuted"));
    CHECK_THROWS_AS(pg::prepare_calibration_graph(graph, admitted), std::invalid_argument);
  }
  SECTION("nested tensor admission checks every stored type before the half refusal") {
    auto* branch = g.add_node()->add_attribute()->mutable_g();
    auto* op = branch->add_node();
    op->set_name("child");
    auto* values = op->add_attribute();
    values->mutable_t()->set_data_type(pg::Tensor::FLOAT16);
    values->add_tensors()->set_data_type(pg::Tensor::FLOAT);
    auto* last = values->add_tensors();
    last->set_data_type(pg::Tensor::DOUBLE);
    CHECK_THROWS_WITH(pg::check_graph_input(graph, admitted, true),
                      "explicit deployment requires FP32 source floating values: child");
    last->set_data_type(pg::Tensor::FLOAT);
    CHECK_THROWS_WITH(pg::check_graph_input(graph, admitted, true),
                      "source contains an FP16 tensor attribute: child");
    values->mutable_t()->set_data_type(pg::Tensor::FLOAT);
    last->set_data_type(pg::Tensor::FLOAT16);
    CHECK_THROWS_WITH(pg::check_graph_input(graph, admitted, true),
                      "source contains an FP16 tensor attribute: child");
  }
  SECTION("nested explicit quantization") {
    auto* branch = g.add_node()->add_attribute()->mutable_g();
    pg::append_op(*branch->mutable_node(), "DynamicQuantizeLinear", "quantized", {"pixels"}, "q");
    CHECK_THROWS_AS(pg::prepare_calibration_graph(graph, admitted), std::invalid_argument);
  }
  SECTION("name resembles the native exporter without its parameter topology") {
    g.mutable_node(fixture_producer(g, "labels"))
        ->set_name("/native/backbone.0.encoder.query/aten::linear/MatMul_0");
    pg::prepare_calibration_graph(graph, admitted);
    CHECK_THROWS_AS(pg::plan_int8(graph, admitted.task), std::invalid_argument);
  }
  SECTION("nonfinite planned weights are refused before image access") {
    g.mutable_initializer(0)->set_float_data(2, std::numeric_limits<float>::infinity());
    pg::prepare_calibration_graph(graph, admitted);
    CHECK_THROWS_AS(pg::plan_int8(graph, admitted.task), std::invalid_argument);
  }
}

TEST_CASE(
    "Precision graph lifts scoped reductions and unsized Split without changing their semantics",
    kDeploymentTags) {
  auto model = tiny_graph();
  auto* g = model.mutable_graph();
  auto& branch = pg::append_op(*g->mutable_node(), "If", "branch", {"condition"}, "out");
  auto* a = branch.add_attribute();
  a->set_name("then_branch");
  a->set_type(pg::Attribute::GRAPH);
  auto* nested = a->mutable_g();
  auto& reduce =
      pg::append_op(*nested->mutable_node(), "ReduceMean", "mean", {"labels"}, "mean_axes");
  auto* axes = reduce.add_attribute();
  axes->set_name("axes");
  axes->set_type(pg::Attribute::INTS);
  axes->add_ints(-1);
  auto& split = pg::append_op(*nested->mutable_node(), "Split", "split", {"labels"}, "left");
  split.add_output("right");
  SECTION("unique names and default split count") {
    pg::lift_qdq_opset(model);
    REQUIRE(model.opset_import(0).version() == 19);
    REQUIRE(reduce.input_size() == 2);
    CHECK(reduce.input(1) == "mean_axes_1");
    CHECK(pg::integers(nested->initializer(0)) == std::vector<std::int64_t>{-1});
    CHECK(pg::integer(split, "num_outputs", 0) == 2);
  }
  SECTION("initializer cleanup retains graph results and nested captures") {
    const std::array<std::int64_t, 1> data{7};
    for (auto name : {"direct-result", "nested-result", "public-result", "unread", "unlisted"})
      pg::append_integers(*g, name, data);
    *g->add_output() = value_info("public-result", pg::Tensor::INT64, {1});
    *nested->add_output() = value_info("direct-result", pg::Tensor::INT64, {1});
    auto& alternatives =
        pg::append_op(*nested->mutable_node(), "Alternatives", "alternatives", {}, "selected");
    alternatives.set_domain("example");
    auto& graphs = *alternatives.add_attribute();
    graphs.set_name("choices");
    graphs.set_type(pg::Attribute::GRAPHS);
    *graphs.add_graphs()->add_output() = value_info("nested-result", pg::Tensor::INT64, {1});
    const pg::Index original(*g);
    CHECK(original.readers("nested-result").empty());
    CHECK_FALSE(original.is_output("nested-result"));
    pg::drop_unread_initializers(
        *g, {"weight", "direct-result", "nested-result", "public-result", "unread"});
    const pg::Index current(*g);
    for (auto name : {"weight", "direct-result", "nested-result", "public-result", "unlisted"})
      CHECK(current.constant(name));
    CHECK_FALSE(current.constant("unread"));
  }
  SECTION("schema changes outside the reviewed whitelist") {
    pg::append_op(*nested->mutable_node(), "Pad", "pad", {"pixels"}, "padded");
    CHECK_THROWS_AS(pg::lift_qdq_opset(model), std::invalid_argument);
  }
}

TEST_CASE("FP16 graph converts constants and blocked boundaries with FP32 inputs and outputs",
          kDeploymentTags) {
  // CLEANUP-IGNORE: The shared graph fixture and inspection prefix precede independent FP16 conversion and FP32 admission cases.
  auto graph = tiny_graph();
  auto& g = *graph.mutable_graph();
  auto info = pg::inspect(graph, "tiny");
  const auto input = rf::admit_deployment_input(info, rf::DeploymentBuild{});
  auto& weight = *g.mutable_initializer(0);
  weight.set_float_data(0, -0.F);
  weight.set_float_data(1, -1e-12F);
  weight.set_float_data(2, 1e8F);
  weight.set_float_data(3, std::numeric_limits<float>::infinity());
  weight.set_float_data(4, std::numeric_limits<float>::quiet_NaN());
  auto& clipped = pg::append_op(*g.mutable_node(), "Min", "blocked", {"labels", "dets"}, "minimum");
  (void)clipped;
  *g.add_output() = value_info("minimum", pg::Tensor::FLOAT, {1, 3, 4});
  *g.add_output() = g.input(0);
  pg::prepare_deployment_graph(graph, input, rf::DeploymentPrecision::Float16);
  const pg::Index index(g);
  REQUIRE(g.input(0).type().tensor_type().elem_type() == pg::Tensor::FLOAT);
  for (const auto& v : g.output())
    REQUIRE(v.type().tensor_type().elem_type() == pg::Tensor::FLOAT);
  REQUIRE(index.constant("weight")->data_type() == pg::Tensor::FLOAT16);
  const auto& data = index.constant("weight")->int32_data();
  const auto bits = [](float x) {
    return std::bit_cast<std::uint16_t>(static_cast<std::float16_t>(x));
  };
  CHECK(data[0] == 0x8000);
  CHECK(data[1] == bits(-1e-7F));
  CHECK(data[2] == bits(1e4F));
  CHECK(data[3] == 0x7c00);
  CHECK((data[4] & 0x7c00) == 0x7c00);
  CHECK((data[4] & 0x03ff) != 0);
  REQUIRE(index.constant("dims")->data_type() == pg::Tensor::INT64);
  const auto blocked =
      std::ranges::find_if(g.node(), [](const auto& n) { return n.name() == "blocked"; });
  REQUIRE(blocked != g.node().end());
  for (const auto& in : blocked->input()) {
    const auto* cast = index.producer(in);
    REQUIRE(cast);
    CHECK(cast->op_type() == "Cast");
    CHECK(pg::integer(*cast, "to", 0) == pg::Tensor::FLOAT);
  }
}

TEST_CASE("Patch conversion preserves C-row-column layout, bias and deployment alignment order",
          kDeploymentTags) {
  for (int patch : {4, 12, 16})
    DYNAMIC_SECTION(patch) {
      auto model = graph_fixture(19);
      auto& g = *model.mutable_graph();
      g.set_name("patch-grid");
      *g.add_input() = value_info("image", pg::Tensor::FLOAT, {1, 3, patch * 2, patch * 3});
      *g.add_output() = value_info("out", pg::Tensor::FLOAT, {1, 2, 2, 3});
      auto& weight = float_initializer(g, "kernel", {2, 3, patch, patch});
      for (int i = 0; i < 6 * patch * patch; ++i)
        weight.add_float_data(static_cast<float>(i % 32 - 14) / 32);
      float_vector(g, "bias", std::array{1.F, -2.F});
      auto& conv =
          pg::append_op(*g.mutable_node(), "Conv", "/backbone/backbone.0/encoder/patch/Conv",
                        {"image", "kernel", "bias"}, "out");
      patch_strides(conv, patch);
      auto pixels = (torch::arange(3 * patch * 2 * patch * 3, torch::kFloat32).remainder(8) - 3)
                        .reshape({1, 3, patch * 2, patch * 3});
      const auto expected = CpuProbe(model, {}).run(pixels).at("out");
      pg::rewrite_patches(model, 32);
      CHECK((g.node(0).op_type() == "Conv") == ((3 * patch * patch) % 32 != 0));
      pg::rewrite_patches(model, 1);
      const auto actual = CpuProbe(model, {}).run(pixels).at("out");
      CHECK(torch::equal(expected, actual));
      REQUIRE(std::ranges::count_if(g.node(),
                                    [](const auto& n) { return n.op_type() == "MatMul"; }) == 1);
    }
}

TEST_CASE("Mixed deployment resolves planned patches across both alignment passes",
          kDeploymentTags) {
  for (const auto& patches : std::array{std::vector{12}, std::vector{16}, std::vector{12, 16}})
    DYNAMIC_SECTION(patches.size() << " patches, first " << patches.front()) {
      auto source = tiny_graph();
      source.mutable_opset_import(0)->set_version(19);
      auto& g = *source.mutable_graph();
      *g.mutable_input(0) = value_info("pixels", pg::Tensor::FLOAT, {1, 3, 48, 48});
      *g.mutable_output(0) = value_info("dets", pg::Tensor::FLOAT, {1, 1, 4});
      *g.mutable_output(1) = value_info("labels", pg::Tensor::FLOAT, {1, 1, 4});
      g.clear_node();
      auto* dims = g.mutable_initializer(1);
      dims->set_int64_data(1, 1);
      pg::append_integers(g, "spatial", std::array<std::int64_t, 2>{2, 3});
      std::vector<std::string> vectors;
      const std::string parent = "/backbone/backbone.0/encoder/patch";
      for (const auto patch : patches) {
        const auto id = std::to_string(patch);
        auto& kernel = float_initializer(g, "kernel" + id, {4, 3, patch, patch});
        for (int i = 0; i < 12 * patch * patch; ++i)
          kernel.add_float_data(static_cast<float>(i % 13 - 6) / static_cast<float>(16 * patch));
        auto& conv = pg::append_op(*g.mutable_node(), "Conv",
                                   parent + "/Conv" + (vectors.empty() ? "" : "_1"),
                                   {"pixels", kernel.name()}, "features" + id);
        patch_strides(conv, patch);
        pg::append_op(*g.mutable_node(), "ReduceMean", "pool" + id, {conv.output(0), "spatial"},
                      "pooled" + id);
        vectors.push_back("pooled" + id);
      }
      auto pooled = vectors.front();
      if (vectors.size() == 2) {
        pg::append_op(*g.mutable_node(), "Add", "combine", {pooled, vectors.back()}, "combined");
        pooled = "combined";
      }
      pg::append_op(*g.mutable_node(), "Reshape", "rows", {pooled, "dims"}, "rows");
      pg::append_op(*g.mutable_node(), "MatMul", "/transformer/decoder/layers.0/linear1/MatMul",
                    {"rows", "weight"}, "labels");
      pg::append_op(*g.mutable_node(), "Identity", "boxes", {"labels"}, "dets");
      const rf::AdmittedDeploymentInput input{rf::ModelTask::Detection, 1, 3, 48, 48, {}};
      const auto pixels =
          torch::sin(torch::arange(3 * 48 * 48, torch::kFloat32)).reshape({1, 3, 48, 48});
      auto calibration = source;
      pg::prepare_calibration_graph(calibration, input);
      const auto plan = pg::plan_int8(calibration, input.task);
      const bool aligned = std::ranges::find(patches, 16) != patches.end();
      REQUIRE(plan.weighted().size() == std::size_t(aligned ? 2 : 1));
      const auto deployed = verify_mixed_copy(source, input, calibration, plan, pixels).deployed;
      const pg::Index index(deployed.graph());
      const auto* matrix = index.constant(index.require_input(parent + "/MatMul", 1));
      REQUIRE(matrix);
      REQUIRE(matrix->dims(0) == (aligned ? 768 : 432));
      CHECK(std::ranges::count_if(deployed.graph().node(), [](const auto& n) {
              return n.op_type() == "Conv";
            }) == static_cast<int>(patches.size() - 1));
    }
}

TEST_CASE(
    "Semantic projection inventory distinguishes shared matrix invocations and operand sources",
    kDeploymentTags) {
  auto graph = tiny_graph();
  auto& g = *graph.mutable_graph();
  const std::string first = "/transformer/decoder/ref_point_head/layers.0/MatMul";
  g.mutable_node(fixture_producer(g, "labels"))->set_name(first);
  pg::append_op(*g.mutable_node(), "MatMul",
                "/transformer/decoder/ref_point_head_1/layers.0/MatMul", {"labels", "weight"},
                "next");
  pg::append_op(*g.mutable_node(), "MatMul", "/transformer/decoder/layers.0/linear1/MatMul",
                {"next", "aliased"}, "last");
  const auto selected = semantic_inputs(graph, pg::plan_int8(graph, rf::ModelTask::Detection));
  REQUIRE(selected.size() == 3);
  const auto& start = selected.at({"transformer.decoder.ref_point_head.layers.0", 0});
  const auto& repeated = selected.at({"transformer.decoder.ref_point_head.layers.0", 1});
  const auto& decoder = selected.at({"transformer.decoder.layers.0.linear1", 0});
  CHECK(start.digest == repeated.digest);
  CHECK(start.digest == decoder.digest);
  CHECK(start.input == "rows");
  CHECK(repeated.input == "labels");
  CHECK(decoder.input == "next");
}

TEST_CASE(
    "INT8 attention takes both matrix operands only with its complete compatible backbone block",
    kDeploymentTags) {
  for (const int length : {325, 326})
    DYNAMIC_SECTION(length) {
      auto model = attention_fixture(length);
      auto& g = *model.mutable_graph();
      pg::infer_shapes(model);
      const auto plan = pg::plan_int8(model, rf::ModelTask::Detection);
      REQUIRE(plan.weighted().size() == std::size_t(length == 325 ? 5 : 1));
      REQUIRE(plan.activations().size() == std::size_t(length == 325 ? 9 : 1));
      if (length == 325) {
        CHECK(plan.activations()[3].tensor == "q");
        CHECK(plan.activations()[4].tensor == "kt");
        CHECK(plan.activations()[5].tensor == "p");
        CHECK(plan.activations()[6].tensor == "v");
        const pg::Index index(g);
        for (std::size_t i = 3; i <= 6; ++i) {
          const auto& slot = plan.activations()[i];
          CHECK(slot.slot == int((i - 3) % 2));
          CHECK(index.require_input(slot.node, slot.slot) == slot.tensor);
        }
      }
      pg::append_op(*g.mutable_node(), "Identity", "second-reader", {"p"}, "duplicate");
      CHECK_THROWS_AS(pg::plan_int8(model, rf::ModelTask::Detection), std::invalid_argument);
    }
}

TEST_CASE("FP16 restoration redirects a branch capture while preserving its local declarations",
          kDeploymentTags) {
  auto model = tiny_graph();
  auto& g = *model.mutable_graph();
  true_condition(g);
  auto& branch = pg::append_op(*g.mutable_node(), "If", "choose", {"condition"}, "chosen");
  branch.add_output("direct");
  for (const auto* label : {"then_branch", "else_branch"}) {
    auto* arm = branch.add_attribute();
    arm->set_name(label);
    arm->set_type(pg::Attribute::GRAPH);
    auto& nested = *arm->mutable_g();
    nested.set_name(label);
    *nested.add_output() = value_info("result", pg::Tensor::FLOAT, {1, 3, 1, 4});
    *nested.add_output() = g.input(0);
    auto& cast = pg::append_op(*nested.mutable_node(), "Cast", "as-float", {"pixels"}, "result");
    pg::integer_attribute(cast, "to", pg::Tensor::FLOAT);
  }
  *g.add_output() = value_info("chosen", pg::Tensor::FLOAT, {1, 3, 1, 4});
  *g.add_output() = value_info("direct", pg::Tensor::FLOAT, {1, 3, 1, 4});
  pg::convert_fp16(model);
  const pg::Index index(g);
  const auto* exposed = index.producer("chosen");
  REQUIRE(exposed);
  REQUIRE(exposed->op_type() == "Cast");
  const auto* chosen = index.producer(exposed->input(0));
  REQUIRE(chosen);
  REQUIRE(chosen->op_type() == "If");
  for (const auto& arm : chosen->attribute()) {
    const auto& cast = arm.g().node(0);
    CHECK(cast.input(0) == "pixels_fp16");
    CHECK(pg::integer(cast, "to", 0) == pg::Tensor::FLOAT16);
    CHECK(arm.g().output(0).type().tensor_type().elem_type() == pg::Tensor::FLOAT16);
    REQUIRE(arm.g().output_size() == 2);
    CHECK(arm.g().output(1).name() == "pixels_fp16");
    CHECK(arm.g().output(1).type().tensor_type().elem_type() == pg::Tensor::FLOAT16);
  }
  const auto input_cast = index.unique_position("Cast_pixels_fp16_in");
  const auto reader = index.unique_position("choose");
  REQUIRE(input_cast);
  REQUIRE(reader);
  CHECK(*input_cast < *reader);
}

TEST_CASE("FP16 graph inputs retain overridable defaults before the image binding",
          kDeploymentTags) {
  auto model = tiny_graph();
  auto& graph = *model.mutable_graph();
  *graph.add_input() = value_info("weight", pg::Tensor::FLOAT, {4, 4});
  graph.mutable_input()->SwapElements(0, 1);
  auto info = pg::inspect(model, "overridable");
  REQUIRE(info.input.name == "pixels");
  const auto admission = rf::admit_deployment_input(info, rf::DeploymentBuild{});
  CHECK_THROWS_AS(pg::check_graph_input(model, admission, true), std::invalid_argument);
  const auto pixels = torch::arange(12, torch::kFloat32).reshape({1, 3, 1, 4});
  const auto expected = CpuProbe(model, {}).run(pixels);
  pg::prepare_deployment_graph(model, admission, rf::DeploymentPrecision::Float16);
  REQUIRE(graph.input(0).name() == "weight");
  REQUIRE(graph.initializer(0).name() == "weight");
  REQUIRE(graph.initializer(0).data_type() == pg::Tensor::FLOAT);
  check_values(CpuProbe(model, {}).run(pixels).at("labels"), expected.at("labels"), true);
}

namespace {
void declare_external_span(pg::Tensor& tensor, const std::string& location, std::size_t offset,
                           std::size_t length) {
  tensor.set_data_location(pg::Tensor::EXTERNAL);
  const auto field = [&](const char* key, const std::string& value) {
    auto* entry = tensor.add_external_data();
    entry->set_key(key);
    entry->set_value(value);
  };
  field("location", location);
  field("offset", std::to_string(offset));
  field("length", std::to_string(length));
}

void write_graph(const fs::path& path, const pg::Model& model) {
  std::ofstream out(path, std::ios::binary);
  REQUIRE(model.SerializeToOstream(&out));
}
}  // namespace

TEST_CASE(
    "Explicit ONNX publication binds the selected precision and refuses contradictory provenance",
    kDeploymentTags) {
  const test::ScopedTempDir temp("prepared-precision-contract");
  const auto input = temp / "input.onnx", output = temp / "converted.onnx";
  auto graph = tiny_graph();
  write_graph(input, graph);
  REQUIRE_FALSE(rf::load_onnx_model_info(input).deployment);
  const auto scratch = temp / "parser-storage", retired = temp / "original-storage";
  fs::create_directory(scratch);
  const test::ScopedEnvironmentVariable temporary("TMPDIR", scratch.string());
  const bool replace = GENERATE(false, true);
  std::vector<fs::path> sentinels;
  const auto copy = temp / "republished.onnx";
  {
    rf::DeploymentGraph source(input, {}, rf::DeploymentBuild{});
    rf::ClassArtifactPublication::InstalledBundle installed;
    source.Publish(output, 0, {}, {}, {}, {}, &installed);
    const auto named = std::move(installed).Admit(output, {});
    CHECK_FALSE(named->companion_digest());
    CHECK(source.prepared_model().deployment == rf::load_onnx_model_info(output).deployment);
    CHECK(fs::is_empty(scratch));
    if (replace) {
      fs::rename(scratch, retired);
      fs::create_directory(scratch);
      for (const auto& entry : fs::directory_iterator(retired))
        fs::create_directory(scratch / entry.path().filename());
      fs::create_directory(scratch / "replacement");
      for (const auto& entry : fs::directory_iterator(scratch)) {
        auto marker = entry.path() / "owner";
        test::write_text_file(marker, "replacement contents");
        sentinels.push_back(marker);
      }
    }
    CHECK_NOTHROW(source.Publish(copy, 0, {}, {}));
  }
  for (const auto& marker : sentinels)
    CHECK(test::read_text_file(marker) == "replacement contents");
  CHECK(fs::is_empty(replace ? retired : scratch));
  CHECK(file_digest(copy) == file_digest(output));
  const auto converted = pg::read_model(output);
  const auto fact = pg::inspect(converted, output).deployment;
  REQUIRE(fact);
  CHECK(fact->precision == rf::DeploymentPrecision::Float16);
  CHECK(fact->source_sha256.size() == 64);
  CHECK(std::ranges::any_of(converted.graph().initializer(), [](const auto& weight) {
    return weight.data_type() == pg::Tensor::FLOAT16;
  }));
  CHECK_NOTHROW(rf::DeploymentGraph(output, {}, std::nullopt));
  CHECK_THROWS(rf::DeploymentGraph(output, {}, rf::DeploymentBuild{}));
  auto duplicate = converted;
  const auto found = std::ranges::find_if(converted.metadata_props(), [&](const auto& item) {
    return item.value() == rf::encode_deployment_fact(*fact);
  });
  REQUIRE(found != converted.metadata_props().end());
  *duplicate.add_metadata_props() = *found;
  CHECK_THROWS_WITH(pg::inspect(duplicate, output), "duplicate ONNX deployment provenance");
  graph.set_ir_version(10);
  auto& g = *graph.mutable_graph();
  pg::append_op(*g.mutable_node(), "Identity", "native-logits", {"labels"}, "pred_logits");
  pg::append_op(*g.mutable_node(), "Identity", "native-boxes", {"dets"}, "pred_boxes");
  g.mutable_output(0)->set_name("pred_logits");
  g.mutable_output(1)->set_name("pred_boxes");
  const auto layout = rf::unresolved_class_layout(4);
  const rf::RfdetrOutputContract contract{1U, rf::ModelTask::Detection, {}};
  pg::mark_native_trace(graph, contract.task);
  pg::set_native_metadata(graph, layout, contract);
  const auto native_path = temp / "native.onnx";
  write_graph(native_path, graph);
  auto native = pg::read_model(native_path);
  pg::simplify_graph(native);
  REQUIRE(native.metadata_props_size() == 3);
  CHECK(native.metadata_props(0).key() == "mmltk.rfdetr.trace");
  CHECK(native.metadata_props(0).value() == "1");
  CHECK(native.metadata_props(1).key() == "mmltk.rfdetr.class_layout");
  CHECK(native.metadata_props(2).key() == "mmltk.rfdetr.output_contract");
  const auto info = pg::inspect(native, native_path);
  CHECK(info.class_layout == layout);
  CHECK(info.output_contract == contract);
  CHECK(pg::inspect(native, native_path, {}, contract).output_contract == contract);
  auto conflict = contract;
  conflict.task = rf::ModelTask::Segmentation;
  CHECK_THROWS_WITH(pg::inspect(native, native_path, {}, conflict),
                    "ONNX task/schema metadata disagrees with descriptor");
  auto duplicate_contract = native;
  *duplicate_contract.add_metadata_props() = native.metadata_props(2);
  CHECK_THROWS_WITH(pg::inspect(duplicate_contract, native_path, {}, contract),
                    "duplicate ONNX output contract metadata");
  auto duplicate_layout = native;
  *duplicate_layout.add_metadata_props() = native.metadata_props(1);
  CHECK_THROWS_WITH(pg::inspect(duplicate_layout, native_path),
                    "duplicate ONNX class layout metadata");
  const std::array expected{"Logits", "Boxes"};
  REQUIRE(native.graph().output_size() == 2);
  for (int i = 0; i < native.graph().output_size(); ++i) {
    const auto& value = native.graph().output(i);
    REQUIRE(value.metadata_props_size() == 1);
    CHECK(value.metadata_props(0).key() == "mmltk.rfdetr.output_role");
    CHECK(value.metadata_props(0).value() == expected.at(i));
  }
  auto* logits = native.mutable_graph()->mutable_output(0);
  const auto original = logits->metadata_props(0);
  *logits->add_metadata_props() = original;
  CHECK_THROWS_WITH(pg::inspect(native, native_path), "duplicate ONNX output role metadata");
}

TEST_CASE("ONNX publication resolves parent symlinks before dot components",
          "[rfdetr][deployment][publication]") {
  const test::ScopedTempDir temp("rfdetr-symlink-parent");
  const auto work = temp / "work", elsewhere = temp / "elsewhere";
  fs::create_directories(work);
  fs::create_directories(elsewhere / "child");
  fs::create_directory_symlink(elsewhere / "child", work / "link");
  const auto input = work / "source.onnx", destination = work / "link" / ".." / "source.onnx",
             descriptor = work / "meaning.json";
  write_graph(input, tiny_graph());
  const auto original = file_digest(input);
  const auto meaning = rf::unresolved_class_layout(4);
  test::write_text_file(descriptor, rf::encode_class_descriptor({1, original, meaning}));
  const auto proof = std::make_shared<rf::ClassArtifactAdmission>(input, descriptor);
  rf::DeploymentGraph graph(input, {proof},
                            rf::DeploymentBuild{.precision = rf::DeploymentPrecision::Float32});
  rf::ClassArtifactPublication::InstalledBundle installed;
  graph.Publish(destination, 0, {0, true}, {}, {}, {}, &installed);
  CHECK(file_digest(input) == original);
  CHECK_FALSE(fs::exists(rf::class_companion_path(input)));
  {
    const auto refused = temp / "refused.onnx";
    rf::ClassArtifactPublication candidate(refused);
    fs::copy_file(input, candidate.staged_artifact());
    CHECK_THROWS_WITH(candidate.Publish(
                          {}, [] { return false; }, [] {}, nullptr, &installed.file.sha256),
                      Catch::Matchers::ContainsSubstring("differs from its prepared payload"));
    CHECK_FALSE(fs::exists(refused));
  }
  REQUIRE(fs::equivalent(destination, elsewhere / "source.onnx"));
  const rf::ClassArtifactAdmission result(destination);
  REQUIRE(result.companion_descriptor());
  CHECK(result.companion_descriptor()->layout == meaning);
  CHECK(result.companion_descriptor()->version == 2U);
  CHECK(result.companion_descriptor()->artifact_sha256 == file_digest(destination));
  CHECK(result.deployment().has_value());
  proof->RequireUnchanged();
  const auto replacement =
      GENERATE(false, true) ? destination : rf::class_companion_path(destination);
  CAPTURE(replacement);
  const auto staged = temp / "replacement";
  fs::copy_file(replacement, staged);
  fs::rename(staged, replacement);
  CHECK_THROWS(std::move(installed).Admit(destination, {}));
}

TEST_CASE("RF graph precision claims require reachable signed computation",
          "[rfdetr][deployment][onnx]") {
  const test::ScopedTempDir temp("rfdetr-claimed-precision");
  auto graph = tiny_graph();
  const auto input = temp / "input.onnx", descriptor = temp / "meaning.json";
  rf::DeploymentArtifactFact mixed{1,
                                   rf::DeploymentPrecision::MixedInt8Float16,
                                   std::string(rf::kDeploymentRecipe),
                                   std::string(64, '0'),
                                   "normalized-floating-nchw-v1",
                                   1};
  SECTION("digest-bound external mixed claim on FP32 bytes") {
    write_graph(input, graph);
    auto layout = rf::unresolved_class_layout(4);
    test::write_text_file(
        descriptor, rf::encode_class_descriptor({2, file_digest(input), layout, {}, {}, mixed}));
    auto proof = std::make_shared<rf::ClassArtifactAdmission>(input, descriptor);
    CHECK_THROWS(rf::inspect_onnx_artifact(proof));
    CHECK_THROWS(rf::DeploymentGraph(input, {proof}, std::nullopt));
  }
  SECTION("inferred intermediate precision of standard typed operations") {
    const bool inferred_half = GENERATE(false, true), embedded = GENERATE(false, true),
               random = GENERATE(false, true);
    const auto dtype = inferred_half ? pg::Tensor::FLOAT16 : pg::Tensor::FLOAT;
    auto& g = *graph.mutable_graph();
    const int dets = fixture_producer(g, "dets", "Identity", 1);
    g.mutable_node(fixture_producer(g, "labels"))->set_output(0, "scores");
    g.mutable_node(dets)->set_input(0, "scores");
    if (random) {
      auto& n =
          pg::append_op(*g.mutable_node(), "RandomNormalLike", "samples", {"scores"}, "typed");
      pg::integer_attribute(n, "dtype", dtype);
    } else {
      pg::append_op(*g.mutable_node(), "Shape", "size", {"scores"}, "extents");
      auto& n = pg::append_op(*g.mutable_node(), "ConstantOfShape", "filled", {"extents"}, "typed");
      auto* a = n.add_attribute();
      a->set_name("value");
      a->set_type(pg::Attribute::TENSOR);
      auto* t = a->mutable_t();
      t->set_data_type(dtype);
      t->add_dims(1);
      if (inferred_half)
        t->add_int32_data(0x3c00);
      else
        t->add_float_data(1.F);
    }
    pg::append_op(*g.mutable_node(), "Neg", "negate", {"typed"}, "negated");
    auto& cast = pg::append_op(*g.mutable_node(), "Cast", "abi", {"negated"}, "labels");
    pg::integer_attribute(cast, "to", pg::Tensor::FLOAT);
    const rf::DeploymentArtifactFact fact{1, rf::DeploymentPrecision::Float32,
                                          std::string(rf::kDeploymentRecipe)};
    if (embedded)
      pg::set_deployment_fact(graph, fact);
    write_graph(input, graph);
    if (!embedded)
      test::write_text_file(
          descriptor, rf::encode_class_descriptor(
                          {2, file_digest(input), rf::unresolved_class_layout(4), {}, {}, fact}));
    const auto proof =
        std::make_shared<rf::ClassArtifactAdmission>(input, embedded ? fs::path{} : descriptor);
    if (inferred_half)
      CHECK_THROWS(rf::inspect_onnx_artifact(proof));
    else
      CHECK(rf::inspect_onnx_artifact(proof).model.deployment == fact);
    CHECK(g.value_info_size() == 0);
    proof->RequireUnchanged();
  }
  SECTION("live DOUBLE cast under a floating declaration") {
    auto& g = *graph.mutable_graph();
    g.mutable_node(fixture_producer(g, "labels"))->set_output(0, "raw");
    pg::integer_attribute(pg::append_op(*g.mutable_node(), "Cast", "wide", {"raw"}, "wide_value"),
                          "to", pg::Tensor::DOUBLE);
    pg::integer_attribute(
        pg::append_op(*g.mutable_node(), "Cast", "narrow", {"wide_value"}, "labels"), "to",
        pg::Tensor::FLOAT);
    pg::set_deployment_fact(
        graph, {1, rf::DeploymentPrecision::Float32, std::string(rf::kDeploymentRecipe)});
    CHECK_THROWS(pg::inspect(graph, input));
  }
  SECTION("UINT8 QDQ or dead QDQ cannot certify a mixed model") {
    auto& g = *graph.mutable_graph();
    const bool connected = GENERATE(true, false);
    auto* point = g.add_initializer();
    point->set_name("zero8");
    point->set_data_type(connected ? pg::Tensor::UINT8 : pg::Tensor::INT8);
    point->add_int32_data(0);
    auto* scale = g.add_initializer();
    scale->set_name("scale16");
    scale->set_data_type(pg::Tensor::FLOAT16);
    scale->add_int32_data(0x3c00);
    pg::append_op(*g.mutable_node(), "QuantizeLinear", "Q", {"rows", "scale16", "zero8"},
                  "quantized");
    pg::append_op(*g.mutable_node(), "DequantizeLinear", "DQ", {"quantized", "scale16", "zero8"},
                  "restored");
    if (connected)
      g.mutable_node(fixture_producer(g, "labels"))->set_input(0, "restored");
    pg::set_deployment_fact(graph, mixed);
    CHECK_THROWS(pg::inspect(graph, input));
  }
}

namespace {
void check_graph_lane(runtime::RuntimeBackend& lane,
                      const std::map<std::string, torch::Tensor>& expected,
                      const torch::Tensor& host, bool half, std::optional<int> batch = {}) {
  REQUIRE(lane.model_info().output_count == expected.size());
  ProbeLane(lane, batch).run_probe_lane(host, [&](const auto& name, const auto& actual) {
    CAPTURE(name);
    INFO("actual raw output: " << actual);
    INFO("expected raw output: " << expected.at(name));
    check_values(actual, expected.at(name), half);
  });
}
}  // namespace

TEST_CASE("RF TensorRT floating dynamic profiles execute minimum optimum and maximum batches",
          "[rfdetr][deployment][onnx][gpu]") {
  const test::ScopedTempDir temp("rfdetr-dynamic-profile");
  auto model = tiny_graph(1, 2, 2);
  auto& g = *model.mutable_graph();
  const auto batch_dimension = [](auto& value) {
    return value.mutable_type()->mutable_tensor_type()->mutable_shape()->mutable_dim(0);
  };
  batch_dimension(*g.mutable_input(0))->set_dim_param("batch");
  for (auto& out : *g.mutable_output())
    batch_dimension(out)->set_dim_param("batch");
  auto* reshape = g.mutable_initializer(1);
  reshape->clear_raw_data();
  reshape->clear_int64_data();
  for (int value : {0, 3, 4})
    reshape->add_int64_data(value);
  const auto path = temp / "selected-dynamic";
  write_graph(path, model);
  CHECK_THROWS(rf::DeploymentGraph(path, {}, std::nullopt));
  rf::DeploymentBuild mixed = mixed_build();
  CHECK_THROWS(rf::DeploymentGraph(path, {}, mixed));
  auto quantized = model;
  auto& qg = *quantized.mutable_graph();
  qg.mutable_node(fixture_producer(qg, "labels"))->set_input(0, "quantized_rows");
  pg::append_op(*qg.mutable_node(), "DynamicQuantizeLinear", "dynamic_quant", {"rows"},
                "quantized_rows");
  const auto qpath = temp / "dynamic-quantized.onnx";
  write_graph(qpath, quantized);
  CHECK_THROWS(rf::DeploymentGraph(qpath, {}, std::nullopt, {}, {.optimum = 2, .maximum = 4}));
  auto stream = ml_cuda::getStreamFromPool(false, 0);
  const runtime::BorrowedCommandStream command{reinterpret_cast<std::uintptr_t>(stream.stream()),
                                               true};
  SECTION("specialized output batch must span the admitted input profile") {
    const bool dynamic = GENERATE(true, false);
    const bool as_supplied = GENERATE(true, false);
    const int maximum = dynamic ? 4 : 0;
    if (!dynamic)
      batch_dimension(*g.mutable_input(0))->set_dim_value(2);
    for (auto& out : *g.mutable_output())
      batch_dimension(out)->Clear();
    const int dets = fixture_producer(g, "dets", "Identity", 1);
    g.mutable_node(fixture_producer(g, "labels"))->set_output(0, "unpooled");
    auto& reduce = *g.mutable_node(dets);
    reduce.set_op_type("ReduceMean");
    reduce.set_input(0, "unpooled");
    auto* axes = reduce.add_attribute();
    axes->set_name("axes");
    axes->set_type(pg::Attribute::INTS);
    axes->add_ints(0);
    pg::append_op(*g.mutable_node(), "Identity", "pooled_logits", {"dets"}, "labels");
    const auto selected = temp / "pooled.onnx", destination = temp / "previous.engine";
    write_graph(selected, model);
    test::write_text_file(destination, "prior generation");
    std::optional<rf::DeploymentBuild> recipe;
    if (!as_supplied)
      recipe = rf::DeploymentBuild{.precision = rf::DeploymentPrecision::Float16,
                                   .batch_size = 2,
                                   .maximum_batch_size = maximum};
    rf::DeploymentGraph pooled(selected, {}, recipe, {}, {.optimum = 2, .maximum = maximum});
    bool accepted = false, published = false;
    CHECK_THROWS_WITH(
        pooled.Compile(
            destination, 0, command, 2, {}, {}, [&](const auto&) { published = true; },
            [&](const auto&, const auto&) { accepted = true; }),
        Catch::Matchers::ContainsSubstring("output batch"));
    CHECK_FALSE(accepted);
    CHECK_FALSE(published);
    CHECK(test::read_text_file(destination) == "prior generation");
    CHECK_FALSE(fs::exists(rf::class_companion_path(destination)));
  }
  SECTION("ordinary dynamic outputs follow each admitted input batch") {
    runtime::TensorRtEngineOptions conflicting;
    conflicting.parser_input = path;
    conflicting.serialized_engine_file = rf::ClassArtifactAdmission(path).file();
    CHECK_THROWS_WITH(
        runtime::TensorRtEngine(path, conflicting),
        Catch::Matchers::ContainsSubstring("conflicts with serialized engine evidence"));
    rf::DeploymentGraph source(path, {}, std::nullopt, {}, {.optimum = 2, .maximum = 4});
    auto lane = source.Compile(temp / "dynamic.engine", 0, command, 2, {}, {});
    CHECK(lane->model_info().model_path == path);
    CpuProbe reference(model);
    for (const int batch : {1, 2, 4}) {
      const auto pixels = torch::arange(batch * 12, torch::kFloat32).reshape({batch, 3, 2, 2});
      check_graph_lane(*lane, reference.run(pixels), pixels, false, batch);
    }
    REQUIRE(lane->Close() == runtime::kRuntimeSuccess);
  }
}

TEST_CASE("Reduced precision owns model-relative external tensor spans before relocating a graph",
          kDeploymentTags) {
  const test::ScopedTempDir temp("external-precision");
  const auto path = temp / "source.onnx", sidecar = temp / "tensor.data";
  auto model = tiny_graph();
  auto& g = *model.mutable_graph();
  auto& w = *g.mutable_initializer(0);
  auto payload = pg::floating_bytes(w);
  w.clear_float_data();
  declare_external_span(w, "tensor.data", 5, payload.size());
  pg::append_op(*g.mutable_node(), "Min", "island", {"weight", "weight"}, "retained");
  true_condition(g);
  auto& branch = pg::append_op(*g.mutable_node(), "If", "select", {"condition"}, "branch_value");
  for (auto key : {"then_branch", "else_branch"}) {
    auto* a = branch.add_attribute();
    a->set_type(pg::Attribute::GRAPH);
    a->set_name(key);
    auto& nested = *a->mutable_g();
    nested.set_name(key);
    auto& c = pg::append_op(*nested.mutable_node(), "Constant", "shared-range", {}, "result");
    auto* attr = c.add_attribute();
    attr->set_name("value");
    attr->set_type(pg::Attribute::TENSOR);
    *attr->mutable_t() = w;
    *nested.add_output() = value_info("result", pg::Tensor::FLOAT, {4, 4});
  }
  write_graph(path, model);
  REQUIRE(pg::inspect(pg::read_model(path), path).input.name == "pixels");
  SECTION("nonregular model and tensor inputs identify the selected path") {
    const auto directory = temp / "directory.onnx";
    REQUIRE(fs::create_directory(directory));
    CHECK_THROWS_WITH(pg::open_graph(directory, mixed_build()),
                      Catch::Matchers::ContainsSubstring(directory.string()));
    REQUIRE(::mkfifo(sidecar.c_str(), 0600) == 0);
    CHECK_THROWS_WITH(pg::open_graph(path, mixed_build()),
                      Catch::Matchers::ContainsSubstring(sidecar.string()));
  }
  SECTION("output, companion and timing cache protect every sidecar alias") {
    test::write_text_file(sidecar, "start" + payload);
    const auto engine = temp / "model.engine", timing = temp / "timing";
    const auto companion = rf::class_companion_path(engine);
    SECTION("engine aliases a sidecar") {
      fs::create_hard_link(sidecar, engine);
    }
    SECTION("engine companion aliases a sidecar") {
      fs::create_symlink(sidecar, companion);
    }
    SECTION("timing lock aliases a sidecar") {
      fs::create_hard_link(sidecar, timing.string() + ".lock");
    }
    SECTION("timing aliases a sidecar") {
      fs::create_symlink(sidecar, timing);
    }
    SECTION("graph and timing are the same output") {
      fs::create_symlink(path, timing);
    }
    rf::DeploymentGraph source(path, {}, rf::DeploymentBuild{});
    CHECK_THROWS_AS(source.RequireDestinations(std::array{engine}, timing), std::invalid_argument);
    CHECK_FALSE(fs::exists(engine.string() + ".classes.lock"));
  }
  SECTION("a rebound cache selection cannot write through another inode") {
    test::write_text_file(sidecar, "start" + payload);
    const auto cache = temp / "cache", alias = temp / "alias",
               lock = fs::path(cache.string() + ".lock");
    test::write_text_file(cache, "previous");
    test::write_text_file(lock, "");
    fs::create_symlink(cache, alias);
    const runtime::TensorRtTimingCache admitted(alias);
    const auto original = io::FileSnapshot::Read(sidecar);
    bool accessed = false;
    const auto observe = [&](const auto&) {
      accessed = true;
    };
    SECTION("a new cache generation under the permanent lock is admitted") {
      test::write_text_file(temp / "next", "winner");
      fs::rename(temp / "next", cache);
      admitted.WithLock(
          {}, [&](const auto& stored) { CHECK(test::read_text_file(stored) == "winner"); });
    }
    SECTION("a retargeted selected symlink is refused") {
      fs::remove(alias);
      fs::create_symlink(sidecar, alias);
      CHECK_THROWS(admitted.WithLock({}, observe));
    }
    SECTION("a replaced lock is refused") {
      fs::rename(lock, temp / "previous-lock");
      test::write_text_file(lock, "replacement");
      CHECK_THROWS(admitted.WithLock({}, observe));
    }
    SECTION("an added cache hardlink is refused before any atomic update") {
      fs::create_hard_link(cache, temp / "second-name");
      CHECK_THROWS_AS(admitted.WithLock({}, observe), std::invalid_argument);
    }
    CHECK_FALSE(accessed);
    original.RequireUnchanged(sidecar);
  }
  SECTION("file missing or span truncated") {
    CHECK_THROWS(pg::open_graph(path, mixed_build()));
    std::ofstream(sidecar, std::ios::binary).write(payload.data(), payload.size());
    CHECK_THROWS_AS(pg::open_graph(path, mixed_build()), std::invalid_argument);
  }
  SECTION("omitted and zero lengths read exactly to the end of the file") {
    if (GENERATE(false, true))
      w.mutable_external_data(2)->set_value("0");
    else
      w.mutable_external_data()->RemoveLast();
    write_graph(path, model);
    test::write_text_file(sidecar, "start" + payload);
    REQUIRE(pg::open_graph(path, mixed_build()).source().graph().initializer(0).raw_data() ==
            payload);
    std::ofstream(sidecar, std::ios::app | std::ios::binary).put('x');
    CHECK_THROWS_AS(pg::open_graph(path, mixed_build()), std::invalid_argument);
  }
  SECTION("malformed and out-of-range spans refuse admission") {
    test::write_text_file(sidecar, "start" + payload);
    for (const auto& [field, value] : std::array<std::pair<int, const char*>, 4>{
           {{1, "-1"}, {1, "1000"}, {2, "2"}, {2, "18446744073709551616"}}}) {
      CAPTURE(field, value);
      auto bad = model;
      bad.mutable_graph()->mutable_initializer(0)->mutable_external_data(field)->set_value(value);
      write_graph(path, bad);
      CHECK_THROWS_AS(pg::open_graph(path, mixed_build()), std::invalid_argument);
    }
  }
  SECTION("source path and opened protobuf identify the same file") {
    const auto selected = temp / "selected.onnx", other = temp / "other.onnx";
    fs::create_symlink(path.filename(), selected);
    {
      std::ofstream out(sidecar, std::ios::binary);
      out << "start";
      out.write(payload.data(), payload.size());
    }
    auto admitted = pg::open_graph(selected, mixed_build());
    const auto& identity = admitted.source_files().at(selected);
    REQUIRE(identity == io::FileSnapshot::Read(path));
    REQUIRE(admitted.source().graph().initializer(0).raw_data() == payload);
    REQUIRE_NOTHROW(admitted.require_sources_unchanged());
    {
      std::ofstream out(other, std::ios::binary);
      out.put(static_cast<char>(0xff));
    }
    REQUIRE(fs::remove(selected));
    fs::create_symlink(other.filename(), selected);
    CHECK_THROWS_AS(identity.RequireUnchanged(selected), std::runtime_error);
    CHECK_THROWS_AS(admitted.require_sources_unchanged(), std::runtime_error);
    CHECK_THROWS_AS(pg::open_graph(selected, mixed_build()), std::runtime_error);
  }
  SECTION("independent working copies share the admitted source snapshot") {
    {
      std::ofstream out(sidecar, std::ios::binary);
      out << "start";
      out.write(payload.data(), payload.size());
      out << "tail";
    }
    auto admitted = pg::open_graph(path, mixed_build());
    REQUIRE(admitted.source_files().size() == 2);
    REQUIRE(admitted.source_files().contains(sidecar));
    const auto original = admitted.source().SerializeAsString();
    REQUIRE(fs::remove(sidecar));
    CHECK_THROWS_AS(admitted.require_sources_unchanged(), std::runtime_error);
    auto calibration = admitted.source();
    pg::prepare_calibration_graph(calibration, admitted.input());
    REQUIRE(pg::plan_int8(calibration, admitted.input().task).weighted().size() == 1);
    auto deployment = admitted.source();
    pg::prepare_deployment_graph(deployment, admitted.input(),
                                 rf::DeploymentPrecision::MixedInt8Float16);
    const pg::Index index(deployment.graph());
    REQUIRE(index.constant("weight")->data_type() == pg::Tensor::FLOAT);
    CHECK(index.constant("weight")->raw_data() == payload);
    int nested_constants = 0;
    pg::visit_graphs(deployment.graph(), [&](const pg::Graph& scope) {
      for (const auto& n : scope.node())
        if (n.name() == "shared-range") {
          const auto& tensor = pg::attribute(n, "value")->t();
          REQUIRE(tensor.data_type() == pg::Tensor::FLOAT16);
          REQUIRE(tensor.raw_data().size() == payload.size() / 2);
          CHECK(tensor.external_data_size() == 0);
          ++nested_constants;
        }
    });
    CHECK(nested_constants == 2);
    CHECK(admitted.source().SerializeAsString() == original);
  }
}

TEST_CASE(
    "File admission embeds retained function and training tensors in their original protobuf "
    "fields",
    kDeploymentTags) {
  const test::ScopedTempDir temp("retained-onnx-spans");
  const auto path = temp / "source.onnx";
  const auto shared = temp / "shared.data", training = temp / "training.data";
  const std::array<std::uint8_t, 16> bytes{0, 0xab, 0x21, 0x03, 0x00, 0x80, 0x7f, 0xff,
                                           1, 0,    0,    0,    0,    0,    0,    0};
  const std::array<std::uint8_t, 8> updates{0, 0, 0, 0, 0, 0, 0x19, 0xc4};
  // The two encodings describe the same model. Compare the whole protobuf after unlinking its inputs.
  const auto fixture = [&](bool external) {
    const auto tensor = [&](const std::string& name, int type, int elements, std::size_t offset,
                            std::size_t length, const char* file = "shared.data") {
      pg::Tensor result;
      result.set_name(name);
      result.set_data_type(type);
      result.add_dims(elements);
      if (external)
        declare_external_span(result, file, offset, length);
      else {
        result.set_data_location(pg::Tensor::DEFAULT);
        const auto* data =
            std::string_view(file) == "training.data" ? updates.data() : bytes.data();
        result.set_raw_data(data + offset, length);
      }
      return result;
    };
    const auto sparse = [&](const std::string& name) {
      mmltk_onnx::SparseTensorProto result;
      result.add_dims(2);
      *result.mutable_values() = tensor(name, pg::Tensor::FLOAT16, 1, 4, 2);
      *result.mutable_indices() = tensor(name + "-indices", pg::Tensor::INT64, 1, 8, 8);
      return result;
    };
    const auto attribute = [](pg::Attribute* attr, const char* name,
                              pg::Attribute::AttributeType type) -> pg::Attribute& {
      attr->set_name(name);
      attr->set_type(type);
      return *attr;
    };
    auto model = tiny_graph();
    model.set_ir_version(11);
    auto& function = *model.add_functions();
    function.set_name("StoredConstants");
    function.set_domain("test.local");
    function.add_opset_import()->set_version(17);
    auto& literals = attribute(function.add_attribute_proto(), "constants", pg::Attribute::TENSORS);
    *literals.add_tensors() = tensor("packed", pg::Tensor::UINT4, 3, 2, 2);
    *literals.add_tensors() = tensor("bytes", pg::Tensor::UINT8, 2, 6, 2);
    auto& defaults = attribute(function.add_attribute_proto(), "branches", pg::Attribute::GRAPHS);
    auto& nested = *defaults.add_graphs();
    nested.set_name("default-graph");
    *nested.add_sparse_initializer() = sparse("default-sparse");
    auto& repeated =
        attribute(function.add_attribute_proto(), "sparse-list", pg::Attribute::SPARSE_TENSORS);
    *repeated.add_sparse_tensors() = sparse("first");
    *repeated.add_sparse_tensors() = sparse("second");
    auto& node = *function.add_node();
    node.set_op_type("Constant");
    node.add_output("local-value");
    function.add_output("local-value");
    *attribute(node.add_attribute(), "sparse_value", pg::Attribute::SPARSE_TENSOR)
         .mutable_sparse_tensor() = sparse("local-sparse");
    function.add_input("condition");
    auto& branch = *function.add_node();
    branch.set_op_type("If");
    branch.add_input("condition");
    branch.add_output("selected");
    function.add_output("selected");
    for (auto name : {"then_branch", "else_branch"}) {
      auto& body = *attribute(branch.add_attribute(), name, pg::Attribute::GRAPH).mutable_g();
      body.set_name(name);
      *body.add_initializer() = tensor("result", pg::Tensor::UINT8, 1, 1, 1);
      *body.add_output() = value_info("result", pg::Tensor::UINT8, {1});
    }
    auto& info = *model.add_training_info();
    auto& init = *info.mutable_initialization();
    init.set_name("retained-initialization");
    *init.add_initializer() = tensor("seed", pg::Tensor::UINT8, 1, 6, 1, "training.data");
    auto& algorithm = *info.mutable_algorithm();
    algorithm.set_name("retained-algorithm");
    auto& constant = pg::append_op(*algorithm.mutable_node(), "Constant", "update", {}, "value");
    *attribute(constant.add_attribute(), "value", pg::Attribute::TENSOR).mutable_t() =
        tensor("update", pg::Tensor::INT8, 2, 6, 2, "training.data");
    model.add_training_info();  // Absent optional graphs must survive the walk.
    return model;
  };
  write_graph(path, fixture(true));
  test::write_binary_file(shared, bytes);
  SECTION("a missing or truncated training-only source refuses admission") {
    CHECK_THROWS(pg::open_graph(path, mixed_build()));
    test::write_binary_file(training, std::span(updates).first(7));
    CHECK_THROWS_AS(pg::open_graph(path, mixed_build()), std::invalid_argument);
  }
  SECTION("a training sidecar replaced by a directory fails named revalidation") {
    test::write_binary_file(training, updates);
    const auto admission = pg::open_graph(path, mixed_build());
    REQUIRE(fs::remove(training));
    REQUIRE(fs::create_directory(training));
    CHECK_THROWS_WITH(admission.require_sources_unchanged(),
                      Catch::Matchers::ContainsSubstring(training.string()));
  }
  SECTION("physical spans and sparse indices survive replacement and removal") {
    test::write_binary_file(training, updates);
    const auto admission = pg::open_graph(path, mixed_build());
    REQUIRE(admission.source_files().size() == 3);
    for (const auto& source : {path, shared, training})
      CHECK(admission.source_files().at(source) == io::FileSnapshot::Read(source));
    REQUIRE_NOTHROW(admission.require_sources_unchanged());
    const auto replacement = temp / "replacement";
    test::write_binary_file(replacement, bytes);
    fs::rename(replacement, shared);
    CHECK_THROWS_AS(admission.require_sources_unchanged(), std::runtime_error);
    for (const auto& source : {path, shared, training})
      REQUIRE(fs::remove(source));
    CHECK(admission.source().SerializeAsString() == fixture(false).SerializeAsString());
  }
}

TEST_CASE("File admission reads more ONNX sidecars than its descriptor limit",
          "[rfdetr][onnx][deployment][onnx-sidecar-descriptors]") {
  constexpr rlim_t budget = 32;
  rlimit limit{};
  REQUIRE(::getrlimit(RLIMIT_NOFILE, &limit) == 0);
  if (limit.rlim_cur > budget) {
    // Re-exec only this case so the rest of the suite retains its descriptor limit and workers.
    limit.rlim_cur = budget;
    const auto child = ::fork();
    if (child == 0) {
      if (::setrlimit(RLIMIT_NOFILE, &limit) == 0)
        ::execl("/proc/self/exe", "deployment-graph", "[onnx-sidecar-descriptors]",
                static_cast<char*>(nullptr));
      std::_Exit(127);
    }
    REQUIRE(child > 0);
    test::ScopedTestChild owner{child};
    const int status = owner.Wait();
    REQUIRE(WIFEXITED(status));
    REQUIRE(WEXITSTATUS(status) == 0);
    return;
  }
  const test::ScopedTempDir temp("many-onnx-sidecars");
  const auto path = temp / "source.onnx";
  auto model = tiny_graph();
  auto& graph = *model.mutable_graph();
  const int initializers = graph.initializer_size();
  constexpr int sidecars = 48;
  for (int i = 0; i < sidecars; ++i) {
    auto& tensor = *graph.add_initializer();
    const auto name = "weight-" + std::to_string(i);
    tensor.set_name(name);
    tensor.set_data_type(pg::Tensor::UINT8);
    declare_external_span(tensor, name, 0, 1);
    test::write_binary_file(temp / name, std::array{static_cast<std::uint8_t>(i)});
  }
  write_graph(path, model);
  const auto admission = pg::open_graph(path, mixed_build());
  REQUIRE(admission.source_files().size() == sidecars + 1);
  for (int i = 0; i < sidecars; ++i) {
    const auto& tensor = admission.source().graph().initializer(initializers + i);
    CHECK(tensor.raw_data() == std::string(1, static_cast<char>(i)));
  }
  REQUIRE_NOTHROW(admission.require_sources_unchanged());
}

TEST_CASE(
    "FP16 conversion preserves physical producer types on blocked and LayerNormalization edges",
    kDeploymentTags) {
  auto model = tiny_graph();
  auto& g = *model.mutable_graph();
  const auto input = torch::arange(12, torch::kFloat32).reshape({1, 3, 1, 4}) / 4;
  SECTION("original floating Cast downstream of Min") {
    pg::append_op(*g.mutable_node(), "Min", "minimum", {"labels", "dets"}, "min");
    auto& cast = pg::append_op(*g.mutable_node(), "Cast", "existing-cast", {"min"}, "converted");
    pg::integer_attribute(cast, "to", pg::Tensor::FLOAT);
    pg::append_op(*g.mutable_node(), "Add", "sum", {"converted", "labels"}, "out");
    *g.add_output() = value_info("out", pg::Tensor::FLOAT, {1, 3, 4});
  }
  SECTION("FP32 stash results returned and consumed by half addition") {
    auto& scale = float_initializer(g, "scale", {4});
    for (int i = 0; i < 4; ++i)
      scale.add_float_data(1);
    auto& norm = pg::append_op(*g.mutable_node(), "LayerNormalization", "native-style-norm",
                               {"labels", "scale"}, "normalized");
    norm.add_output("mean");
    norm.add_output("inv");
    pg::append_op(*g.mutable_node(), "Add", "sum", {"normalized", "mean"}, "out");
    *g.add_output() = value_info("out", pg::Tensor::FLOAT, {1, 3, 4});
    *g.add_output() = value_info("mean", pg::Tensor::FLOAT, {1, 3, 1});
    *g.add_output() = value_info("inv", pg::Tensor::FLOAT, {1, 3, 1});
  }
  const auto before = CpuProbe(model, {}).run(input);
  convert_and_check_types(model);
  const pg::Index index(g);
  if (before.contains("mean")) {
    REQUIRE(index.producer("mean")->op_type() == "LayerNormalization");
    CHECK(index.producer("inv") == index.producer("mean"));
    const auto readers = index.readers("mean");
    REQUIRE(readers.size() == 1);
    CHECK(readers[0].node->op_type() == "Cast");
    CHECK(pg::integer(*readers[0].node, "to", 0) == pg::Tensor::FLOAT16);
  }
  const auto after = CpuProbe(model, {}).run(input);
  for (const auto& [name, value] : before)
    check_values(after.at(name), value, true);
}

TEST_CASE("FP16 branch results and readers use the physical storage of scoped initializers",
          kDeploymentTags) {
  auto model = tiny_graph();
  auto& graph = *model.mutable_graph();
  auto& predicate = true_condition(graph);
  const std::array<float, 4> outer{21301.F, -24300.F, .125F, 2.F};
  float_vector(graph, "captured", outer);
  *graph.add_output() = value_info("captured", pg::Tensor::FLOAT, {4});
  auto& choose =
      pg::append_op(*graph.mutable_node(), "If", "choose", {"condition"}, "branch-weight");
  choose.add_output("minimum");
  choose.add_output("outer-minimum");
  for (const auto& out : choose.output())
    *graph.add_output() = value_info(out, pg::Tensor::FLOAT, {4});
  for (bool positive : {true, false}) {
    auto& arm = *choose.add_attribute();
    arm.set_name(positive ? "then_branch" : "else_branch");
    arm.set_type(pg::Attribute::GRAPH);
    auto& g = *arm.mutable_g();
    g.set_name(arm.name());
    const float sign = positive ? 1.F : -1.F;
    float_vector(g, "W", std::array{sign * 20000.F, sign * 1e-10F, -0.F, sign * 2.25F});
    pg::append_op(*g.mutable_node(), "Min", "local-min", {"W", "W"}, "local-low");
    pg::append_op(*g.mutable_node(), "Min", "capture-min", {"captured", "captured"}, "capture-low");
    for (auto name : {"W", "local-low", "capture-low"})
      *g.add_output() = value_info(name, pg::Tensor::FLOAT, {4});
  }
  convert_and_check_types(model);
  const pg::Index parent(graph);
  REQUIRE(parent.constant("captured")->data_type() == pg::Tensor::FLOAT);
  const auto result =
      std::ranges::find_if(graph.node(), [](const auto& n) { return n.name() == "choose"; });
  REQUIRE(result != graph.node().end());
  for (const auto& arm : result->attribute()) {
    const pg::Index branch(arm.g());
    REQUIRE(branch.constant("W")->data_type() == pg::Tensor::FLOAT);
    const auto readers = branch.readers("W");
    REQUIRE(readers.size() == 2);
    CHECK(readers[0].node->op_type() == "Min");
    CHECK(readers[0].node == readers[1].node);
    CHECK(readers[0].slot == 0);
    CHECK(readers[1].slot == 1);
    REQUIRE(branch.constant(arm.g().output(0).name())->data_type() == pg::Tensor::FLOAT16);
    for (const auto& out : arm.g().output())
      CHECK(out.type().tensor_type().elem_type() == pg::Tensor::FLOAT16);
  }
  const auto pixels = torch::ones({1, 3, 1, 4}, torch::kFloat32);
  const auto captured = torch::tensor({outer[0], outer[1], outer[2], outer[3]});
  for (bool positive : {true, false}) {
    predicate.set_int32_data(0, positive);
    const auto actual = CpuProbe(model, {}).run(pixels);
    const float sign = positive ? 1.F : -1.F;
    const auto held = torch::tensor({sign * 10000.F, sign * 1e-7F, -0.F, sign * 2.25F})
                          .to(torch::kFloat16)
                          .to(torch::kFloat32);
    const auto minimum = torch::tensor({sign * 20000.F, sign * 1e-10F, -0.F, sign * 2.25F})
                             .to(torch::kFloat16)
                             .to(torch::kFloat32);
    CHECK(torch::equal(actual.at("branch-weight"), held));
    CHECK(torch::equal(actual.at("minimum"), minimum));
    CHECK(torch::equal(actual.at("captured"), captured));
    CHECK(
        torch::equal(actual.at("outer-minimum"), captured.to(torch::kFloat16).to(torch::kFloat32)));
  }
}

TEST_CASE("Generated FP16 cast node names coexist with source names and unnamed blocked operations",
          kDeploymentTags) {
  auto model = tiny_graph();
  auto& g = *model.mutable_graph();
  pg::append_op(*g.mutable_node(), "Identity", "Cast_pixels_fp16_in", {"labels"}, "reserved");
  pg::append_op(*g.mutable_node(), "Min", "", {"reserved", "dets"}, "first");
  pg::append_op(*g.mutable_node(), "Min", "", {"labels", "reserved"}, "second");
  for (auto name : {"first", "second"})
    *g.add_output() = value_info(name, pg::Tensor::FLOAT, {1, 3, 4});
  const auto pixels = torch::arange(12, torch::kFloat32).reshape({1, 3, 1, 4}) / 4;
  const auto expected = CpuProbe(model, {}).run(pixels);
  convert_and_check_types(model);
  pg::Names names;
  for (const auto& n : g.node())
    if (!n.name().empty())
      REQUIRE(names.insert(n.name()).second);
  CHECK(std::ranges::count_if(
            g.node(), [](const auto& n) { return n.name().empty() && n.op_type() == "Min"; }) == 2);
  REQUIRE(names.contains("Cast_pixels_fp16_in"));
  const pg::Index index(g);
  REQUIRE(index.producer("pixels_fp16")->op_type() == "Cast");
  CHECK(index.producer("pixels_fp16")->name() != "Cast_pixels_fp16_in");
  const auto actual = CpuProbe(model, {}).run(pixels);
  for (const auto& [name, value] : expected)
    check_values(actual.at(name), value, true);
}

TEST_CASE(
    "Attention placement distinguishes projected values from hidden reaching weights and control "
    "operands",
    kDeploymentTags) {
  for (const int length : {8, 400})
    DYNAMIC_SECTION(length) {
      auto model = attention_fixture(length);
      auto& g = *model.mutable_graph();
      const auto insert_before = [&](int index) {
        for (int i = g.node_size() - 1; i > index; --i)
          g.mutable_node()->SwapElements(i, i - 1);
      };
      SECTION("Q normalization hides only the limited projection walk") {
        auto& scale = float_initializer(g, "norm-scale", {16});
        for (int i = 0; i < 16; ++i)
          scale.add_float_data(1);
        const int scores = fixture_producer(g, "scores");
        g.mutable_node(scores)->set_input(0, "normalized-q");
        pg::append_op(*g.mutable_node(), "LayerNormalization", "q-norm", {"q", "norm-scale"},
                      "normalized-q");
        insert_before(scores);
        pg::infer_shapes(model);
        if (length == 400)
          CHECK_THROWS_AS(pg::plan_int8(model, rf::ModelTask::Detection), std::invalid_argument);
        else {
          const auto plan = pg::plan_int8(model, rf::ModelTask::Detection);
          REQUIRE(plan.weighted().size() == 5);
          REQUIRE(plan.activations().size() == 9);
          CHECK(plan.activations()[3].tensor == "normalized-q");
          // A later GELU exclusion of hidden Q must invalidate the fused placement.
          pg::append_op(*g.mutable_node(), "Erf", "side-gelu", {"q"}, "activated");
          pg::append_op(*g.mutable_node(), "Relu", "floating-reader", {"activated"}, "side-result");
          CHECK_THROWS_AS(pg::plan_int8(model, rf::ModelTask::Detection), std::invalid_argument);
        }
      }
      SECTION("a genuine Gather index is not a data projection") {
        *g.add_input() = value_info("selector", pg::Tensor::FLOAT, {1});
        float_initializer(g, "selector-weight", {1, 1}).add_float_data(0);
        const int context = fixture_producer(g, "c");
        g.mutable_node(context)->set_input(1, "gathered");
        const auto prefix = std::string(attention_prefix);
        pg::append_op(*g.mutable_node(), "MatMul", prefix + "sel", {"selector", "selector-weight"},
                      "selector-value");
        insert_before(context);
        auto& cast =
            pg::append_op(*g.mutable_node(), "Cast", "selector-cast", {"selector-value"}, "index");
        pg::integer_attribute(cast, "to", pg::Tensor::INT64);
        insert_before(context + 1);
        pg::append_op(*g.mutable_node(), "Gather", "take-value", {"v", "index"}, "gathered");
        insert_before(context + 2);
        pg::infer_shapes(model);
        const auto plan = pg::plan_int8(model, rf::ModelTask::Detection);
        REQUIRE(std::ranges::any_of(plan.weighted(),
                                    [&](const auto& w) { return w.node == prefix + "sel"; }));
        CHECK(plan.weighted().size() == std::size_t(length == 400 ? 2 : 6));
      }
    }
}

TEST_CASE("A shared projection keeps both attention blocks floating in either graph order",
          kDeploymentTags) {
  for (bool floating_first : {false, true})
    DYNAMIC_SECTION(floating_first) {
      auto model = attention_fixture(8);
      auto& g = *model.mutable_graph();
      std::vector<pg::Node> branch(g.node().begin() + 1, g.node().begin() + 8);
      auto& shared = g.node(0);
      for (auto& node : branch) {
        node.set_name("/transformer/decoder/float/" +
                      node.name().substr(node.name().rfind('/') + 1));
        for (auto& input : *node.mutable_input())
          if (input != shared.output(0) && input != "x" && input != "w")
            input = "float_" + input;
        for (auto& out : *node.mutable_output())
          out = "float_" + out;
      }
      int insertion = floating_first ? 1 : 8;
      for (const auto& node : branch) {
        *g.add_node() = node;
        for (int i = g.node_size() - 1; i > insertion; --i)
          g.mutable_node()->SwapElements(i, i - 1);
        ++insertion;
      }
      pg::infer_shapes(model);
      const auto plan = pg::plan_int8(model, rf::ModelTask::Detection);
      REQUIRE(plan.weighted().size() == 1);
      CHECK(plan.weighted()[0].node == "/transformer/decoder/feedforward");
    }
}

namespace {
void write_npy(const fs::path& path, std::string dtype, std::array<int, 4> shape,
               std::span<const float> data, bool fortran) {
  auto header =
      std::format("{{'descr': '{}', 'shape': ({}, {}, {}, {}), 'fortran_order': {}, }}", dtype,
                  shape[0], shape[1], shape[2], shape[3], fortran ? "True" : "False");
  header.append((64 - (11 + header.size()) % 64) % 64, ' ');
  header += '\n';
  std::ofstream out(path, std::ios::binary);
  const std::array<unsigned char, 10> prefix{0x93,
                                             'N',
                                             'U',
                                             'M',
                                             'P',
                                             'Y',
                                             1,
                                             0,
                                             static_cast<unsigned char>(header.size()),
                                             static_cast<unsigned char>(header.size() / 256)};
  out.write(reinterpret_cast<const char*>(prefix.data()), prefix.size());
  out << header;
  out.write(reinterpret_cast<const char*>(data.data()), data.size_bytes());
  REQUIRE(out.good());
}

pg::Model detection_mlp(int batch) {
  auto model = tiny_graph(batch);
  auto& graph = *model.mutable_graph();
  graph.mutable_node()->DeleteSubrange(2, 2);
  float_vector(graph, "gamma", std::array{1.F, 2.F, 0.F, .5F});
  float_vector(graph, "beta", std::array{.125F, -.25F, 0.F, .5F});
  constexpr auto prefix = "/backbone/backbone.0/encoder/";
  pg::append_op(*graph.mutable_node(), "LayerNormalization", std::string(prefix) + "norm",
                {"rows", "gamma", "beta"}, "normalized");
  pg::append_op(*graph.mutable_node(), "MatMul", std::string(prefix) + "first",
                {"normalized", "weight"}, "first");
  pg::append_op(*graph.mutable_node(), "Add", "bias1", {"beta", "first"}, "biased");
  pg::append_op(*graph.mutable_node(), "Erf", "activation", {"biased"}, "activated");
  pg::append_op(*graph.mutable_node(), "MatMul", std::string(prefix) + "second",
                {"activated", "weight"}, "second");
  pg::append_op(*graph.mutable_node(), "Add", "bias2", {"second", "beta"}, "labels");
  pg::append_op(*graph.mutable_node(), "MatMul", "/transformer/decoder/reader",
                {"normalized", "aliased"}, "dets");
  return model;
}
}  // namespace

TEST_CASE("Compiled calibration proves the requested GPU before reusing logical identity",
          "[rfdetr][deployment][dma_inputs]") {
  bool raw{};
  SECTION("authorized file") {
    raw = false;
  }
  SECTION("enrolled raw") {
    raw = true;
  }
  const test::ScopedTempDir temp("calibration-device");
  datasets::testsupport::PhysicalTargets targets(raw, temp.path());
  const auto compiled = compiled_calibration_fixture({.root_dir = (temp / "original").string(),
                                                      .width = 8,
                                                      .height = 8,
                                                      .num_images = 4,
                                                      .background_images = 2,
                                                      .pixel_evidence = true});
  rf::AdmittedDeploymentInput input{
    rf::ModelTask::Detection,
    2,
    3,
    8,
    8,
    rf::DeploymentCalibration{rf::CalibrationSource::CompiledDataset, compiled.path(), 3}};
  const auto oracle = pg::CalibrationReader(input).deployment_fact();
  input.calibration->path = targets.publish(compiled.path(), temp / "physical");
  auto& session = gpu::DeviceDmaSession::Application();
  // Keep calibration, cancellation and source checks on a single GPU. With two,
  // also prove that the ambient device cannot override the requested one.
  const int device = session.devices().size() > 1 ? 1 : 0;
  CAPTURE(device);
  auto* requested = session.Find(device);
  auto* ambient = session.Find(0);
  REQUIRE(requested);
  REQUIRE(ambient);
  requested->context().Bind();
  gpu::ImageStream stream(requested->context());
  const auto native = reinterpret_cast<cudaStream_t>(stream.native_handle());
  ambient->context().Bind();
  for (auto choice : {datasets::SourceTransfer::Auto, datasets::SourceTransfer::DmaRequired}) {
    input.calibration->source_transfer = choice;
    pg::CalibrationReader reader(input, {}, device, native);
    REQUIRE(reader.compiled_reader(device, native).actual() ==
            datasets::SourceTransfer::DmaRequired);
    REQUIRE(reader.deployment_fact().calibration_sha256 == oracle.calibration_sha256);
    REQUIRE(reader.deployment_fact().calibration_rows == 3);
    if (choice == datasets::SourceTransfer::DmaRequired) {
      auto model = tiny_graph(2, 8, 8);
      auto build = mixed_build();
      build.batch_size = 2;
      build.calibration = input.calibration;
      const auto path = temp / "physical.onnx";
      write_graph(path, model);
      auto admitted = pg::open_graph(path, build);
      auto incompatible = input;
      incompatible.calibration->source_transfer = datasets::SourceTransfer::H2d;
      pg::CalibrationReader compatibility(incompatible, {}, device, native);
      REQUIRE_THROWS_AS(pg::prepare_mixed_graph(admitted, pg::plan_mixed_graph(admitted),
                                                compatibility, device, native, {}, {}),
                        std::invalid_argument);
      requested->context().Bind();
      const auto result = pg::prepare_mixed_graph(admitted, pg::plan_mixed_graph(admitted), reader,
                                                  device, native, {}, {});
      ambient->context().Bind();
      double peak{};
      for (auto slot : reader.compiled_slots())
        for (int c = 0; c < 3; ++c)
          for (int pixel = 0; pixel < 64; ++pixel)
            peak = std::max(peak, std::abs((double(compiled.image_pixels(slot)[64 * c + pixel]) -
                                            rf::kModelRgbMean[c]) /
                                           rf::kModelRgbStd[c]));
      CHECK(std::abs(result.statistics.ranges.at("rows") - peak) <= 2e-6);
    }
    REQUIRE_THROWS_AS(reader.compiled_reader(device == 0 ? 1 : 0, native), std::invalid_argument);
    int current = -1;
    MMLTK_REQUIRE_CUDA(cudaGetDevice(&current));
    REQUIRE(current == 0);
    if (!raw && choice == datasets::SourceTransfer::DmaRequired) {
      pg::CalibrationReader unbound(input);
      CHECK_THROWS_WITH(unbound.deployment_fact(),
                        Catch::Matchers::ContainsSubstring("explicit execution device"));
      pg::CalibrationReader shared(input, {}, device, native);
      REQUIRE(shared.deployment_fact() == reader.deployment_fact());
      std::stop_source stopped;
      stopped.request_stop();
      REQUIRE_THROWS_AS(shared.deployment_fact(stopped.get_token()), pg::CalibrationCancelled);
      const auto member = reader.compiled_source()->object()->manifest().paths.front();
      std::filesystem::rename(member, member.string() + ".held");
      // The registered immutable inode remains admitted after rename. Explicit
      // calibration provenance still rejects the changed named source.
      REQUIRE_NOTHROW(shared.require_live_admission());
      REQUIRE_NOTHROW(reader.require_live_admission());
      REQUIRE_THROWS(shared.require_sources_unchanged());
      REQUIRE_THROWS(shared.deployment_fact());
      REQUIRE_THROWS(reader.deployment_fact());
    }
  }
}

namespace {
// Observe only the thread making this one proof request. Filter preads by
// descriptor identity so unrelated library work cannot satisfy the gate.
struct CalibrationHashObservation {
  const io::FileSnapshot& source;
  std::optional<test::TestGate::Receipt> hold{};
  bool fail{};
  std::promise<void> waiting{};
  std::size_t reads{}, bytes{};
  static inline thread_local CalibrationHashObservation* current{};

  rf::DeploymentArtifactFact Run(pg::CalibrationReader& reader, std::stop_token stop = {}) {
    auto* previous = std::exchange(current, this);
    test::ScopedTestCleanup restore([&] { current = previous; });
    return reader.deployment_fact(stop);
  }
};
}  // namespace

MMLTK_DECLARE_TEST_WRAP(pread, decltype(pread));

extern "C" ssize_t __wrap_pread(int descriptor, void* output, std::size_t size, off_t offset) {
  const auto result = __real_pread(descriptor, output, size, offset);
  auto* observed = CalibrationHashObservation::current;
  if (!observed || result <= 0)
    return result;
  struct stat file{};
  if (::fstat(descriptor, &file) || file.st_dev != observed->source.device ||
      file.st_ino != observed->source.inode)
    return result;
  ++observed->reads;
  observed->bytes += static_cast<std::size_t>(result);
  if (observed->hold && observed->reads == 1) {
    observed->hold->ArriveAndWait();
    if (observed->fail) {
      errno = EIO;
      return -1;
    }
  }
  return result;
}

extern "C" void real_calibration_wait(std::condition_variable*, std::unique_lock<std::mutex>&) asm(
    "__real__ZNSt18condition_variable4waitERSt11unique_lockISt5mutexE");
extern "C" void
observe_calibration_wait(std::condition_variable*, std::unique_lock<std::mutex>&) asm(
    "__wrap__ZNSt18condition_variable4waitERSt11unique_lockISt5mutexE");

extern "C" void observe_calibration_wait(std::condition_variable* condition,
                                         std::unique_lock<std::mutex>& lock) {
  // The stop-aware wait has registered its callback and still holds the wait
  // mutex. A cancellation or publication now wakes this exact wait.
  if (auto* observed = CalibrationHashObservation::current; observed && !observed->hold)
    test::release_test_promise(observed->waiting);
  real_calibration_wait(condition, lock);
}

TEST_CASE(
    "Calibration selection replays normalized, directory and compiled samples with exact logical "
    "cardinality",
    kDeploymentTags) {
  const test::ScopedTempDir temp("deployment-calibration-reader");
  auto request =
      rf::DeploymentCalibration{rf::CalibrationSource::NormalizedArray, temp / "pixels.npy", 1};
  rf::AdmittedDeploymentInput admission{rf::ModelTask::Detection, 2, 3, 1, 4, request};
  std::vector<float> pixels(36);
  std::iota(pixels.begin(), pixels.end(), -20.F);
  SECTION("concurrent readers share one completed hash or retry an abandoned claim") {
    using namespace std::chrono_literals;
    enum class Outcome {
      Success,
      Cancel,
      Failure
    };
    const auto outcome = GENERATE(Outcome::Success, Outcome::Cancel, Outcome::Failure);
    write_npy(request.path, "<f4", {3, 3, 1, 4}, pixels);
    const auto file = io::FileSnapshot::Read(request.path);
    auto other = admission;
    other.graph_batch = 3;
    pg::CalibrationReader first(admission), next(other), withdrawn(admission);
    test::TestGate gate("first calibration hash read");
    CalibrationHashObservation claimant{file, gate.receipt(), outcome == Outcome::Failure},
        waiter{file}, successor{file};
    std::stop_source stop, cancel_claim;
    std::future<rf::DeploymentArtifactFact> waiting, retry;
    auto work = test::launch_async([&] { return claimant.Run(first, cancel_claim.get_token()); });
    test::AwaitedTestGate held(gate, 20s);
    waiting = test::launch_async([&] { return waiter.Run(withdrawn, stop.get_token()); });
    test::await_test_promise(waiter.waiting, "withdrawn proof waiter", 20s);
    stop.request_stop();
    MMLTK_EXPECT_FUTURE_FAILURE(REQUIRE_THROWS_AS, waiting, "cancel proof waiter", 20s,
                                pg::CalibrationCancelled);
    CHECK(waiter.reads == 0);
    retry = test::launch_async([&] { return successor.Run(next); });
    test::await_test_promise(successor.waiting, "surviving proof waiter", 20s);
    if (outcome == Outcome::Cancel)
      cancel_claim.request_stop();
    gate.Release();
    const auto proof = test::await_test_future(retry, "publish calibration proof", 20s);
    if (outcome == Outcome::Success)
      CHECK(work.get() == proof);
    if (outcome == Outcome::Cancel)
      CHECK_THROWS_AS(work.get(), pg::CalibrationCancelled);
    if (outcome == Outcome::Failure)
      CHECK_THROWS_WITH(work.get(), Catch::Matchers::ContainsSubstring("pread failed"));
    CHECK(claimant.reads == 1);
    CHECK(claimant.bytes == file.bytes);
    CHECK(successor.reads == (outcome == Outcome::Success ? 0U : 1U));
    CHECK(successor.bytes == (outcome == Outcome::Success ? 0U : file.bytes));
    CHECK(waiter.Run(withdrawn) == proof);
    CHECK(waiter.reads == 0);
    CHECK(proof.calibration_rows == 3);
    CHECK_FALSE(proof.calibration_sha256.empty());
  }
  SECTION("array cap, final row and replay") {
    write_npy(request.path, "<f4", {3, 3, 1, 4}, pixels);
    pg::CalibrationReader reader(admission);
    REQUIRE(reader.size() == 3);
    REQUIRE(reader.batch_elements() == 24);
    const auto proof = reader.deployment_fact();
    REQUIRE(proof.calibration_rows == 3);
    REQUIRE(pg::CalibrationReader(admission).deployment_fact() == proof);
    std::vector<float> batch(24);
    for (int pass = 0; pass < 3; ++pass) {
      REQUIRE(reader.read_batch(0, batch) == 2);
      CHECK(std::equal(batch.begin(), batch.end(), pixels.begin()));
      REQUIRE(reader.read_batch(2, batch) == 1);
      for (int i : {0, 12})
        CHECK(std::equal(batch.begin() + i, batch.begin() + i + 12, pixels.begin() + 24));
    }
    std::stop_source stop;
    stop.request_stop();
    CHECK_THROWS(reader.read_batch(0, batch, stop.get_token()));
    fs::rename(request.path, temp / "previous.npy");
    pixels.back() += 1;
    write_npy(request.path, "<f4", {3, 3, 1, 4}, pixels);
    CHECK(pg::CalibrationReader(admission).deployment_fact().calibration_sha256 !=
          proof.calibration_sha256);
    CHECK_THROWS(reader.read_batch(0, batch));
    CHECK_THROWS(reader.require_sources_unchanged());
    CHECK_THROWS(reader.deployment_fact());
  }
  SECTION("big-endian Fortran rows and floating subnormals") {
    pixels[0] = std::numeric_limits<float>::denorm_min();
    std::vector<float> encoded;
    for (int x = 0; x < 4; ++x)
      for (int c = 0; c < 3; ++c)
        for (int n = 0; n < 3; ++n) {
          auto bits = std::bit_cast<std::uint32_t>(pixels[n * 12 + c * 4 + x]);
          encoded.push_back(std::bit_cast<float>(std::byteswap(bits)));
        }
    write_npy(request.path, ">f4", {3, 3, 1, 4}, encoded, true);
    pg::CalibrationReader reader(admission);
    std::vector<float> batch(reader.batch_elements());
    REQUIRE(reader.read_batch(0, batch) == 2);
    CHECK(std::memcmp(batch.data(), pixels.data(), batch.size() * sizeof(float)) == 0);
    REQUIRE(reader.read_batch(2, batch) == 1);
    CHECK(std::memcmp(batch.data(), pixels.data() + 24, 12 * sizeof(float)) == 0);
  }
  SECTION("sparse Fortran rows read only the selected physical runs") {
    constexpr int rows = 16385, positions = 12;
    std::vector<float> storage(rows * positions);
    for (int position = 0; position < positions; ++position)
      for (int n : {0, 1, rows - 1})
        storage[position * rows + n] =
            float((position % 3) * 4 + position / 3 + (n == rows - 1 ? 2 : n) * positions) / 32;
    write_npy(request.path, "<f4", {rows, 3, 1, 4}, storage, true);
    pg::CalibrationReader reader(admission);
    std::vector<float> batch(reader.batch_elements());
    for (int first : {0, rows - 1}) {
      const auto start = test::thread_rchar();
      const auto real = reader.read_batch(first, batch);
      const auto end = test::thread_rchar();
      REQUIRE(real == (first == 0 ? 2 : 1));
      // Include the procfs counter read itself and leave a page of headroom.
      CHECK(end - start <= real * positions * sizeof(float) + 4096);
      for (int n = 0; n < 2; ++n)
        for (int i = 0; i < positions; ++i)
          CHECK(batch[n * positions + i] == float(i + (first == 0 ? n : 2) * positions) / 32);
    }
  }
  SECTION("array type, geometry and sample failures") {
    for (auto dtype : {"|O", "<i4", "<u4"}) {
      write_npy(request.path, dtype, {3, 3, 1, 4}, pixels);
      CHECK_THROWS(pg::CalibrationReader{admission});
    }
    for (auto shape : {std::array{0, 3, 1, 4}, std::array{3, 4, 1, 4}, std::array{3, 3, 4, 1},
                       std::array{4, 3, 1, 4}}) {
      write_npy(request.path, "<f4", shape, pixels);
      CHECK_THROWS(pg::CalibrationReader{admission});
    }
    pixels.back() = std::numeric_limits<float>::infinity();
    write_npy(request.path, "<f4", {3, 3, 1, 4}, pixels);
    pg::CalibrationReader reader(admission);
    std::vector<float> out(reader.batch_elements());
    REQUIRE(reader.read_batch(0, out) == 2);
    CHECK_THROWS_WITH(reader.read_batch(2, out),
                      Catch::Matchers::ContainsSubstring("nonfinite calibration sample 2"));
  }
  SECTION("immediate sorted regular directory entries") {
    admission.calibration =
        rf::DeploymentCalibration{rf::CalibrationSource::ImageDirectory, temp.path(), 2};
    fs::create_directory(temp / "a.jpg");
    for (auto f : {"._a.jpeg", "b.JPEG", "c.PnG", "d.webp", "a.txt"})
      std::ofstream(temp / f).put('x');
    pg::CalibrationReader reader(admission);
    REQUIRE(reader.size() == 2);
    CHECK(reader.source_files().contains(temp / "b.JPEG"));
    CHECK(reader.source_files().contains(temp / "c.PnG"));
    std::vector<float> batch(reader.batch_elements());
    CHECK_THROWS_WITH(reader.read_batch(0, batch), Catch::Matchers::ContainsSubstring("b.JPEG"));
    const auto proof = reader.deployment_fact();
    const auto retained = [&] {
      pg::CalibrationReader second(admission);
      REQUIRE(second.deployment_fact() == proof);
      return second.source_verifier();
    }();
    std::ofstream(temp / "d.webp", std::ios::app).put('z');
    CHECK_NOTHROW(retained({}));
    REQUIRE(pg::CalibrationReader(admission).deployment_fact() == proof);
    std::ofstream(temp / "a.BMP").put('x');
    CHECK_THROWS_WITH(retained({}), "calibration directory selection changed");
    CHECK_THROWS(reader.require_sources_unchanged());
  }
  SECTION(
      "projected calibration replays and hashes the full logical RGB row across the digest "
      "window") {
    const auto source = datasets::testsupport::projection_source(temp.path());
    const auto projection = temp / "projection";
    constexpr std::string_view names[]{"person", "scope"};
    constexpr std::uint32_t side = 352;
    (void)datasets::project_compiled_dataset(source, projection, side, names);
    const auto compiled = datasets::CompiledDataset::open(projection / "train.bin");
    REQUIRE(compiled.projected());
    REQUIRE(compiled.header().image_stride > (1U << 20));
    admission.width = admission.height = side;
    admission.calibration =
        rf::DeploymentCalibration{rf::CalibrationSource::CompiledDataset, compiled.path(), 1};
    std::optional<pg::CalibrationReader> original(std::in_place, admission);
    REQUIRE(original->compiled_source());
    const std::weak_ptr original_pixels(original->compiled_source()->pixel_object());
    auto verify = original->source_verifier();
    const auto proof = original->deployment_fact();
    original.reset();
    REQUIRE_FALSE(original_pixels.expired());
    verify({});
    pg::CalibrationReader reader(admission);
    REQUIRE(reader.compiled_source());
    CHECK(reader.compiled_source()->pixel_object() != original_pixels.lock());
    CHECK(reader.deployment_fact() == proof);
    REQUIRE(reader.size() == 1);
    const auto slot = compiled.eligible_slots().front();
    REQUIRE(reader.compiled_slots().front() == slot);
    std::vector<float> scratch;
    const auto row = compiled.cpu_pixels(slot, scratch);
    REQUIRE(row.size_bytes() == compiled.header().image_stride);
    std::vector<float> batch(reader.batch_elements());
    for (int pass = 0; pass < 2; ++pass) {
      REQUIRE(reader.read_batch(0, batch) == 1);
      CHECK(std::ranges::equal(std::span(batch).first(row.size()), row));
      CHECK(std::ranges::equal(std::span(batch).last(row.size()), row));
    }
    // Construct the persisted little-endian identity from a single full render.
    constexpr std::string_view recipe = "compiled-unit-rgb-imagenet-v1";
    const auto& entry = compiled.image_entry(slot);
    std::vector<std::uint8_t> payload;
    const auto append = [&](std::uint64_t value) {
      for (unsigned bit = 0; bit < 64; bit += 8)
        payload.push_back(static_cast<std::uint8_t>(value >> bit));
    };
    append(recipe.size());
    payload.append_range(recipe);
    for (auto field : std::array<std::uint64_t, 12>{
           side, side, 3, 1, static_cast<std::uint64_t>(compiled.header().resize_mode), slot,
           entry.has_source_image_id, entry.source_image_id,
           static_cast<std::uint64_t>(entry.source), entry.original_width, entry.original_height,
           row.size_bytes()})
      append(field);
    const auto* pixels_begin = reinterpret_cast<const std::uint8_t*>(row.data());
    payload.insert(payload.end(), pixels_begin, pixels_begin + row.size_bytes());
    CHECK(reader.deployment_fact().calibration_sha256 == io::sha256_hex(io::sha256_bytes(payload)));
    std::stop_source stop;
    stop.request_stop();
    CHECK_THROWS_AS(reader.read_batch(0, batch, stop.get_token()), pg::CalibrationCancelled);
    const auto member = compiled.pixel_object()->manifest().paths.front();
    fs::rename(member, member.string() + ".held");
    CHECK_THROWS(verify({}));
    verify = {};
    CHECK(original_pixels.expired());
    CHECK_THROWS(reader.read_batch(0, batch));
    CHECK_THROWS(reader.deployment_fact());
  }
  SECTION("compiled selection reads the published unit RGB by eligible slot") {
    data_test::FixtureSpec spec{.root_dir = (temp / "dataset").string(),
                                .width = 8,
                                .height = 8,
                                .num_images = 4,
                                .background_images = 2,
                                .pixel_evidence = true};
    auto compiled = compiled_calibration_fixture(spec);
    admission.width = admission.height = 8;
    admission.calibration =
        rf::DeploymentCalibration{rf::CalibrationSource::CompiledDataset, compiled.path(), 3};
    pg::CalibrationReader reader(admission);
    REQUIRE(reader.size() == 3);
    REQUIRE(std::ranges::equal(reader.compiled_slots(),
                               compiled.eligible_slots() | std::views::take(3)));
    std::vector<float> batch(reader.batch_elements());
    REQUIRE(reader.read_batch(2, batch) == 1);
    const auto tail = reader.batch(2);
    REQUIRE(tail.real == 1);
    REQUIRE(tail.slots.size() == 1);
    CHECK(tail.slots.front() == reader.compiled_slots()[2]);
    CHECK(tail.destination_end(0) == 2);
    CHECK_THROWS_AS(reader.batch(3), std::invalid_argument);
    const auto compiled_pixels =
        std::span(compiled.image_pixels(reader.compiled_slots()[2]), 3U * 8 * 8);
    REQUIRE(std::ranges::equal(compiled_pixels, std::span(batch).first(compiled_pixels.size())));
    REQUIRE(std::ranges::equal(compiled_pixels, std::span(batch).last(compiled_pixels.size())));
    const auto fact = reader.deployment_fact();
    REQUIRE(fact.calibration_rows == 3);
    auto strict = admission;
    strict.calibration->source_transfer = datasets::SourceTransfer::DmaRequired;
    REQUIRE_THROWS(pg::CalibrationReader(strict).deployment_fact());
    for (const auto* volume_name : {"a-shard", "z-shard"}) {
      const auto volume = temp / volume_name,
                 root = temp / (std::string("m-dataset-") + volume_name);
      std::filesystem::create_directory(volume);
      const std::array sources{datasets::CompiledSplitSource{"train", compiled.path()}};
      (void)datasets::migrate_compiled_dataset(sources, root,
                                               {.format = datasets::CompileFormat::Tensor13,
                                                .shards = 1,
                                                .destinations = {volume.string()}});
      auto selected = admission;
      selected.calibration->path = root / "train.bin";
      std::optional<pg::CalibrationReader> original(std::in_place, selected);
      REQUIRE(original->compiled_source());
      const auto& tensor_pixels = original->compiled_source()->pixel_object();
      REQUIRE(tensor_pixels);
      const std::weak_ptr original_pixels(tensor_pixels);
      const auto shard = tensor_pixels->manifest().members.front().file;
      CalibrationHashObservation initial{shard}, hit{shard};
      const auto proof = initial.Run(*original);
      REQUIRE(initial.bytes > 0);
      original.reset();
      CHECK(original_pixels.expired());
      pg::CalibrationReader tensor_reader(selected);
      REQUIRE(tensor_reader.compiled_source());
      const auto& dataset = *tensor_reader.compiled_source();
      REQUIRE(dataset.object());
      REQUIRE(dataset.class_catalog() == dataset.object()->class_catalog());
      CHECK(dataset.file().get() == dataset.object()->live()->file().get());
      CHECK(tensor_reader.source_files().at(selected.calibration->path) ==
            dataset.object()->snapshot());
      CHECK(std::ranges::equal(tensor_reader.compiled_slots(), reader.compiled_slots()));
      std::stop_source stopped;
      stopped.request_stop();
      CHECK_THROWS_AS(pg::CalibrationReader(selected, stopped.get_token()),
                      pg::CalibrationCancelled);
      CHECK_THROWS_AS(tensor_reader.read_batch(2, batch, stopped.get_token()),
                      pg::CalibrationCancelled);
      CHECK_THROWS_AS(tensor_reader.deployment_fact(stopped.get_token()), pg::CalibrationCancelled);
      REQUIRE(tensor_reader.read_batch(2, batch) == 1);
      CHECK(std::ranges::equal(compiled_pixels, std::span(batch).first(compiled_pixels.size())));
      CHECK(std::ranges::equal(compiled_pixels, std::span(batch).last(compiled_pixels.size())));
      REQUIRE(hit.Run(tensor_reader) == proof);
      CHECK(hit.reads == 0);
      CHECK(proof.calibration_sha256 == fact.calibration_sha256);
      const auto member = dataset.object()->manifest().paths.front();
      CHECK(tensor_reader.source_files().at(member) ==
            dataset.object()->manifest().members.front().file);
      if (std::string_view(volume_name) == "a-shard") {
        std::filesystem::rename(member, volume / "retained");
        CHECK_THROWS(tensor_reader.read_batch(2, batch));
        CHECK_THROWS(tensor_reader.deployment_fact());
        continue;
      }
      selected.calibration->image_limit = 2;
      pg::CalibrationReader changed(selected);
      const auto verify = changed.source_verifier();
      std::filesystem::permissions(member, std::filesystem::perms::owner_write,
                                   std::filesystem::perm_options::add);
      std::filesystem::resize_file(member, 1);
      CHECK_THROWS(changed.deployment_fact());
      CHECK_THROWS(verify({}));
    }
    const auto overwrite = [&](std::uint32_t slot, float value) {
      std::fstream file(compiled.path(), std::ios::binary | std::ios::in | std::ios::out);
      file.seekp(compiled.pixel_offset(slot));
      file.write(reinterpret_cast<const char*>(&value), sizeof(value));
      file.close();
      REQUIRE(file);
    };
    auto slots = compiled.eligible_slots();
    const auto unrelated = std::ranges::find_if(slots, [&](auto slot) {
      return std::ranges::find(reader.compiled_slots(), slot) == reader.compiled_slots().end();
    });
    REQUIRE(unrelated != slots.end());
    overwrite(*unrelated, .823F);
    CHECK_THROWS(reader.require_sources_unchanged());
    CHECK(pg::CalibrationReader(admission).deployment_fact() == fact);
    overwrite(reader.compiled_slots().front(), .741F);
    CHECK(pg::CalibrationReader(admission).deployment_fact().calibration_sha256 !=
          fact.calibration_sha256);
    ++admission.width;
    CHECK_THROWS(pg::CalibrationReader{admission});
  }
}

TEST_CASE(
    "Prepared graph staging preserves embedded roles and genuinely external keypoint descriptors",
    kDeploymentTags) {
  const test::ScopedTempDir temp("prepared-keypoint-metadata");
  const auto path = temp / "source.onnx";
  auto model = tiny_graph();
  model.set_ir_version(10);
  auto& g = *model.mutable_graph();
  using Role = rf::RfdetrOutputRole;
  std::array roles{rf::RfdetrNamedOutputRole{"dets", Role::Boxes},
                   rf::RfdetrNamedOutputRole{"labels", Role::Logits},
                   rf::RfdetrNamedOutputRole{"joints", Role::Keypoints}};
  const rf::RfdetrOutputContract contract{1U, rf::ModelTask::Keypoints, {1}};
  constexpr auto packet = rf::KeypointPredictionPacket::size;
  *g.add_output() = value_info("joints", pg::Tensor::FLOAT, {1, 3, 1, packet});
  auto& payload = float_initializer(g, "joints", {1, 3, 1, packet});
  for (std::size_t i = 0; i < 3 * packet; ++i)
    payload.add_float_data(0);
  SECTION("foreign names and joint schema supplied by descriptor") {
    write_graph(path, model);
    auto admitted = pg::open_graph(path, rf::DeploymentBuild{}, roles, contract);
    pg::stage_prepared_graph(admitted, model, temp / "staged.onnx");
    CHECK_THROWS(pg::open_graph(temp / "staged.onnx", rf::DeploymentBuild{}));
    CHECK(pg::open_graph(temp / "staged.onnx", rf::DeploymentBuild{}, roles, contract)
              .model_info()
              .output_contract == contract);
  }
  SECTION("descriptor cannot replace stripped embedded schema or role") {
    roles.back().name = "keypoints";
    g.mutable_output(2)->set_name("keypoints");
    payload.set_name("keypoints");
    pg::append_onnx_metadata(model, "mmltk.rfdetr.output_contract",
                             [&] { return rf::encode_output_contract(contract); });
    for (int i = 0; i < g.output_size(); ++i) {
      pg::append_onnx_metadata(*g.mutable_output(i), "mmltk.rfdetr.output_role",
                               [&] { return std::string(reflection::enum_name(roles[i].role)); });
    }
    write_graph(path, model);
    auto admitted = pg::open_graph(path, mixed_build(), roles, contract);
    auto missing = model;
    missing.clear_metadata_props();
    CHECK_THROWS_WITH(pg::stage_prepared_graph(admitted, missing, temp / "missing-schema.onnx"),
                      Catch::Matchers::ContainsSubstring("embedded"));
    missing = model;
    missing.mutable_graph()->mutable_output(2)->clear_metadata_props();
    CHECK_THROWS_WITH(pg::stage_prepared_graph(admitted, missing, temp / "missing-role.onnx"),
                      Catch::Matchers::ContainsSubstring("embedded"));
  }
}

TEST_CASE("ORT probe calls observe the load and run cancellation flags", kDeploymentTags) {
  runtime::OnnxEnvironment environment(ORT_LOGGING_LEVEL_ERROR, "probe-stop");
  const auto bytes = tiny_graph().SerializeAsString();
  std::stop_source stop;
  stop.request_stop();
  Ort::SessionOptions load;
  CHECK_THROWS_AS(pg::load_probe_session(environment.get(), bytes, load, stop.get_token()),
                  pg::CalibrationCancelled);
  Ort::SessionOptions fresh;
  auto session = pg::load_probe_session(environment.get(), bytes, fresh, {});
  Ort::IoBinding binding(session);
  auto cpu = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
  std::array<float, 12> pixels{};
  std::array<std::int64_t, 4> shape{1, 3, 1, 4};
  auto input = Ort::Value::CreateTensor<float>(cpu, pixels.data(), pixels.size(), shape.data(),
                                               shape.size());
  binding.BindInput("pixels", input);
  binding.BindOutput("labels", cpu);
  Ort::RunOptions run;
  CHECK_THROWS_AS(pg::run_probe_session(session, binding, run, stop.get_token()),
                  pg::CalibrationCancelled);
}

TEST_CASE("Calibration probe reports the first genuine operation or retirement status",
          kDeploymentTags) {
  const auto canceled = std::make_exception_ptr(pg::CalibrationCancelled{});
  CHECK_THROWS_AS(pg::finish_calibration_operation(canceled, cudaSuccess),
                  pg::CalibrationCancelled);
  const auto read_stop = std::make_exception_ptr(datasets::ReadCancelled{});
  CHECK_THROWS_AS(pg::finish_calibration_operation(read_stop, cudaSuccess),
                  pg::CalibrationCancelled);
  CHECK_THROWS_WITH(pg::finish_calibration_operation(read_stop, cudaErrorUnknown, {},
                                                     "retire cancelled calibration digest"),
                    Catch::Matchers::ContainsSubstring("retire cancelled calibration digest"));
  const auto ort_error =
      std::make_exception_ptr(Ort::Exception("invalid calibration graph", ORT_INVALID_GRAPH));
  try {
    pg::finish_calibration_operation(ort_error, cudaErrorLaunchFailure);
    FAIL("lost ORT operation failure");
  } catch (const Ort::Exception& error) {
    CHECK(error.GetOrtErrorCode() == ORT_INVALID_GRAPH);
  }
  const auto device_error =
      std::make_exception_ptr(gpu::CudaError(cudaErrorInvalidValue, "initial upload"));
  try {
    pg::finish_calibration_operation(device_error, cudaErrorLaunchFailure);
    FAIL("lost CUDA operation failure");
  } catch (const gpu::CudaError& error) {
    CHECK(error.status() == cudaErrorInvalidValue);
  }
  CHECK_THROWS_AS(
      pg::finish_calibration_operation(std::make_exception_ptr(91), cudaErrorLaunchFailure), int);
  try {
    pg::finish_calibration_operation(canceled, cudaErrorLaunchFailure);
    FAIL("lost CUDA settlement failure");
  } catch (const gpu::CudaError& error) {
    CHECK(error.status() == cudaErrorLaunchFailure);
  }
  try {
    pg::finish_calibration_operation(canceled, cudaErrorUnknown, ort_error);
    FAIL("lost allocator failure");
  } catch (const Ort::Exception& error) {
    CHECK(error.GetOrtErrorCode() == ORT_INVALID_GRAPH);
  }
}

TEST_CASE("RF deployment settles each failed installation and retains the first genuine cause",
          "[rfdetr][deployment][custody]") {
  const bool cancel = GENERATE(false, true);
  const bool generic_failure = GENERATE(false, true);
  const bool model_failure = GENERATE(false, true);
  const auto operation = cancel ? std::make_exception_ptr(rf::ArtifactPublicationCancelled{})
                                : std::make_exception_ptr(runtime::CudaOperationError(
                                      cudaErrorInvalidValue, "initial acceptance"));
  unsigned settled = 0;
  try {
    try {
      rf::retire_failed_artifact(operation, [&] {
        ++settled;
        if (generic_failure)
          throw runtime::CudaOperationError(cudaErrorLaunchFailure, "generic lane retirement");
      });
    } catch (...) {
      rf::retire_failed_artifact(std::current_exception(), [&] {
        ++settled;
        if (model_failure)
          throw runtime::CudaOperationError(cudaErrorUnknown, "RF model retirement");
      });
    }
  } catch (const rf::ArtifactPublicationCancelled&) {
    CHECK(cancel);
    CHECK_FALSE(generic_failure);
    CHECK_FALSE(model_failure);
  } catch (const runtime::CudaOperationError& error) {
    REQUIRE((!cancel || generic_failure || model_failure));
    const auto status = !cancel           ? cudaErrorInvalidValue
                        : generic_failure ? cudaErrorLaunchFailure
                                          : cudaErrorUnknown;
    const auto component = !cancel           ? "initial acceptance"
                           : generic_failure ? "generic lane retirement"
                                             : "RF model retirement";
    CHECK(error.status() == status);
    CHECK(std::string_view(error.what()).starts_with(component));
  }
  CHECK(settled == 2);
}

TEST_CASE(
    "Native CUDA mixed calibration uses real rows, shared activation bindings and independent "
    "source copies",
    "[rfdetr][onnx][deployment][gpu]") {
  const test::ScopedTempDir temp("mixed-emission");
  const auto input = temp / "calibration.npy";
  std::vector<float> images(36);
  for (std::size_t i = 0; i < images.size(); ++i)
    images[i] = float(int(i % 7) - 3) * float(i + 1) / 13;
  write_npy(input, "<f4", {3, 3, 1, 4}, images);
  auto stream = ml_cuda::getStreamFromPool(false, 0);
  auto build = mixed_build();
  build.calibration->path = input;
  const auto prepare = [&](int batch, const pg::Model& model, std::stop_token stop = {},
                           const pg::CalibrationProgress& progress = {}) {
    build.batch_size = batch;
    auto source = temp / ("source-" + std::to_string(batch) + ".onnx");
    write_graph(source, model);
    auto admitted = pg::open_graph(source, build);
    pg::CalibrationReader reader(admitted.input());
    auto mixed = pg::prepare_mixed_graph(admitted, pg::plan_mixed_graph(admitted), reader, 0,
                                         stream.stream(), stop, progress);
    CHECK(admitted.source().SerializeAsString() == model.SerializeAsString());
    return mixed;
  };
  SECTION("one calibrated generation publishes ONNX and executes its TensorRT engine") {
    const auto source_path = temp / "selected.engine", published = temp / "mixed.onnx",
               engine = temp / "mixed.engine";
    auto model = tiny_graph(1, 2, 2);
    write_graph(source_path, model);
    write_npy(input, "<f4", {3, 3, 2, 2}, images);
    const runtime::BorrowedCommandStream command{reinterpret_cast<std::uintptr_t>(stream.stream()),
                                                 true};
    std::shared_ptr<runtime::RuntimeBackend> lane;
    {
      rf::DeploymentGraph graph(source_path, {}, build);
      graph.Publish(published, 0, command, {});
      const auto fact = rf::load_onnx_model_info(published).deployment;
      REQUIRE(fact);
      REQUIRE(fact->precision == rf::DeploymentPrecision::MixedInt8Float16);
      REQUIRE(fact->calibration_rows == 3);
      REQUIRE(fact->source_sha256.size() == 64);
      const auto graph_bytes = file_digest(published);
      const auto other = temp / "other-device.onnx";
      CHECK_THROWS_WITH(graph.Publish(other, 1, command, {}),
                        Catch::Matchers::ContainsSubstring("calibration device"));
      CHECK_FALSE(fs::exists(other));
      const io::FileHandle watch(::inotify_init1(IN_CLOEXEC | IN_NONBLOCK));
      REQUIRE(watch.get() >= 0);
      REQUIRE(::inotify_add_watch(watch.get(), input.c_str(), IN_ACCESS) >= 0);
      std::stop_source cancel;
      const bool withdraw = GENERATE(false, true);
      unsigned publications = 0;
      test::write_text_file(engine, "prior engine");
      const auto compile = [&] {
        return graph.Compile(
            engine, 0, command, 2, {}, cancel.get_token(),
            [&](const fs::path& path) {
              ++publications;
              CHECK(path == engine);
              CHECK(rf::ClassArtifactAdmission(engine).deployment() == fact);
            },
            [&](const auto& prepared, const rf::ModelInfo& info) {
              CHECK(info.model_path == source_path.string());
              CHECK(prepared->model_info().model_path == source_path);
              CHECK(info.deployment == fact);
              if (withdraw)
                cancel.request_stop();
            });
      };
      if (withdraw) {
        CHECK_THROWS_AS(compile(), rf::ArtifactPublicationCancelled);
        CHECK(publications == 0);
        CHECK(test::read_text_file(engine) == "prior engine");
        CHECK_FALSE(fs::exists(rf::class_companion_path(engine)));
      } else {
        lane = compile();
        CHECK(publications == 1);
      }
      CHECK(file_digest(published) == graph_bytes);
      // Revalidating calibration selection may stat its files. A second calibration must read pixels.
      inotify_event event{};
      const auto observed = ::read(watch.get(), &event, sizeof(event));
      const int error = errno;
      REQUIRE(observed == -1);
      CHECK(error == EAGAIN);
    }
    if (lane) {
      auto second_stream = ml_cuda::getStreamFromPool(false, 0);
      auto second =
          lane->MakeLane({reinterpret_cast<std::uintptr_t>(second_stream.stream()), true});
      CHECK(second->model_info().model_path == source_path);
      REQUIRE(lane->Close() == runtime::kRuntimeSuccess);
      // Compute the small matrix independently with ONNX's ties-to-even rule.
      // The pinned ORT CPU FP16 quantizer truncates and is not a valid oracle
      // for TensorRT here (onnxruntime/core/util/qmath.h, MLFloat16 overload).
      const auto calibration = torch::from_blob(images.data(), {36}, torch::kFloat32);
      const auto activation_scale =
          (calibration.abs().max() / 127).to(torch::kFloat16).to(torch::kFloat32);
      const auto weights = (torch::arange(16, torch::kFloat32) / 8).reshape({4, 4});
      const auto weight_scale =
          (std::get<0>(weights.abs().max(0)) / 127).to(torch::kFloat16).to(torch::kFloat32);
      const auto dequantized_weights =
          ((weights / weight_scale).round().clamp(-127, 127) * weight_scale)
              .to(torch::kFloat16)
              .to(torch::kFloat32);
      for (const float sign : {1.F, -1.F}) {
        const auto pixels = (torch::arange(12, torch::kFloat32) * sign / 8).reshape({1, 3, 2, 2});
        const auto dequantized_pixels =
            ((pixels / activation_scale).round().clamp(-128, 127) * activation_scale)
                .to(torch::kFloat16)
                .to(torch::kFloat32);
        const auto expected =
            torch::matmul(dequantized_pixels.reshape({1, 3, 4}), dequantized_weights)
                .to(torch::kFloat16)
                .to(torch::kFloat32);
        check_graph_lane(*second, {{"dets", expected}, {"labels", expected}}, pixels, true);
      }
      REQUIRE(second->Close() == runtime::kRuntimeSuccess);
    }
  }
  SECTION("compiled RGB receives the native normalization exactly once") {
    data_test::FixtureSpec spec{.root_dir = (temp / "compiled-source").string(),
                                .width = 8,
                                .height = 8,
                                .num_images = 3,
                                .background_images = 2,
                                .pixel_evidence = true};
    auto compiled = compiled_calibration_fixture(spec);
    build.calibration =
        rf::DeploymentCalibration{rf::CalibrationSource::CompiledDataset, compiled.path(), 2};
    auto model = tiny_graph(1, 8, 8);
    const auto result = prepare(1, model);
    double expected = 0;
    for (auto slot : compiled.eligible_slots() | std::views::take(2)) {
      const auto* data = compiled.image_pixels(slot);
      for (int c = 0; c < 3; ++c)
        for (int p = 0; p < 64; ++p) {
          const double value =
              (double(data[c * 64 + p]) - rf::kModelRgbMean[c]) / rf::kModelRgbStd[c];
          expected = std::max(expected, std::abs(value));
        }
    }
    REQUIRE(std::abs(result.statistics.ranges.at("rows") - expected) <= 2e-6);
  }
  SECTION("fresh mixed graph rejects a nonfinite weight before opening calibration") {
    auto model = detection_mlp(1);
    auto calibrated = model;
    const rf::AdmittedDeploymentInput input_shape{rf::ModelTask::Detection, 1, 3, 1, 4,
                                                  build.calibration};
    pg::prepare_calibration_graph(calibrated, input_shape);
    const auto plan = pg::plan_int8(calibrated, rf::ModelTask::Detection);
    REQUIRE_FALSE(plan.weighted().empty());
    const auto& target = plan.weighted().front().tensor;
    auto* weights = model.mutable_graph()->mutable_initializer();
    const auto found =
        std::ranges::find_if(*weights, [&](const auto& tensor) { return tensor.name() == target; });
    REQUIRE(found != weights->end());
    if (found->float_data_size())
      found->set_float_data(0, std::numeric_limits<float>::infinity());
    else {
      REQUIRE(found->raw_data().size() >= sizeof(float));
      const float invalid = std::numeric_limits<float>::infinity();
      std::memcpy(found->mutable_raw_data()->data(), &invalid, sizeof invalid);
    }
    auto source = temp / "nonfinite.onnx";
    write_graph(source, model);
    build.calibration->path = temp / "missing.npy";
    CHECK_THROWS_WITH(rf::DeploymentGraph(source, {}, build),
                      Catch::Matchers::ContainsSubstring("nonfinite planned weight"));
  }
  SECTION("logical means and shared readers across batch sizes") {
    auto one = prepare(1, detection_mlp(1)), two = prepare(2, detection_mlp(2));
    REQUIRE(one.statistics.smoothing.size() == 1);
    REQUIRE(one.statistics.bias_shifts.size() == 2);
    REQUIRE(two.statistics.bias_shifts.size() == one.statistics.bias_shifts.size());
    for (const auto& [first, second] :
         std::views::zip(one.statistics.bias_shifts, two.statistics.bias_shifts)) {
      REQUIRE(first.first == second.first);
      const auto& shift = first.second;
      const auto& other = second.second;
      REQUIRE(other.size() == shift.size());
      for (std::size_t i = 0; i < shift.size(); ++i)
        CHECK(std::abs(other[i] - shift[i]) < 2e-5);
    }
    pg::Index index(two.model.graph());
    auto shared = index.require_input("/backbone/backbone.0/encoder/first", 0);
    CHECK(shared == index.require_input("/transformer/decoder/reader", 0));
    REQUIRE(index.producer(shared)->op_type() == "DequantizeLinear");
    REQUIRE(
        index.producer(index.require_input("/backbone/backbone.0/encoder/first", 1))->op_type() ==
        "DequantizeLinear");
    CHECK(index.require_input("bias1", 0) != index.require_input("bias2", 1));
    CHECK(index.require_input("bias1", 0) != "beta");
    auto admitted = pg::open_graph(temp / "source-2.onnx", build);
    auto stage = temp / "verified.onnx";
    pg::stage_prepared_graph(admitted, two.model, stage);
    CHECK(rf::load_onnx_model_info(stage).output_contract == admitted.model_info().output_contract);
    CHECK_THROWS(pg::stage_prepared_graph(admitted, two.model, stage));
  }
  SECTION("nonprojecting reader and unrepresentable normalized terms suppress smoothing") {
    auto graph = detection_mlp(1);
    pg::append_op(*graph.mutable_graph()->mutable_node(), "Relu", "unrelated", {"normalized"},
                  "snooped");
    auto skipped = prepare(1, graph);
    REQUIRE(skipped.statistics.smoothing.empty());
    graph = detection_mlp(1);
    auto* w = graph.mutable_graph()->mutable_initializer(0);
    for (int i = 0; i < w->float_data_size(); ++i)
      w->set_float_data(i, 0.F);
    graph.mutable_graph()->mutable_initializer(3)->set_float_data(0, 65504.F);
    REQUIRE(prepare(1, graph).statistics.smoothing.empty());
  }
  SECTION("norm and bias measurements follow graph order across shared and skipped targets") {
    auto model = detection_mlp(2);
    const auto baseline = prepare(2, model).statistics;
    auto& graph = *model.mutable_graph();
    const std::string encoder = "/backbone/backbone.0/encoder/";
    for (auto& node : *graph.mutable_node()) {
      if (node.name() == encoder + "norm")
        node.set_name(encoder + "z-norm");
      if (node.name() == "bias1")
        node.set_name("z-bias");
      if (node.name() == "bias2")
        node.set_name("a-bias");
    }
    pg::append_op(*graph.mutable_node(), "MatMul", "/heads/float-reader", {"normalized", "weight"},
                  "floating");
    // With zero weight rows the scale stays one, so 65504 exactly fails the strict FP16 fit check.
    auto& huge = float_initializer(graph, "large-scale", {4});
    for (int i = 0; i < 4; ++i)
      huge.add_float_data(65504.F);
    auto& zeros = float_initializer(graph, "zeros", {4, 4});
    for (int i = 0; i < 16; ++i)
      zeros.add_float_data(0.F);
    pg::append_op(*graph.mutable_node(), "LayerNormalization", encoder + "skip",
                  {"rows", "large-scale", "beta"}, "skip-output");
    pg::append_op(*graph.mutable_node(), "MatMul", encoder + "zero-projection",
                  {"skip-output", "zeros"}, "unused");
    pg::append_op(*graph.mutable_node(), "LayerNormalization", encoder + "a-norm",
                  {"rows", "beta", "gamma"}, "a-normalized");
    pg::append_op(*graph.mutable_node(), "MatMul", encoder + "last", {"a-normalized", "weight"},
                  "last");
    pg::append_op(*graph.mutable_node(), "Identity", "existing-probe-name", {"rows"},
                  "a-normalized__channel_max");
    const auto plan = pg::plan_int8(model, rf::ModelTask::Detection);
    REQUIRE(plan.smoothing().size() == 3);
    const auto& norm = plan.smoothing().front();
    REQUIRE(norm.node == encoder + "z-norm");
    REQUIRE(norm.channels == 4);
    REQUIRE(norm.readers.size() == 3);
    CHECK(norm.readers[0].node == encoder + "first");
    CHECK(norm.readers[1].node == "/transformer/decoder/reader");
    CHECK(norm.readers[2].node == "/heads/float-reader");
    CHECK(plan.smoothing()[1].node == encoder + "skip");
    CHECK(plan.smoothing()[2].node == encoder + "a-norm");
    REQUIRE(plan.biases().size() == 2);
    CHECK(plan.biases()[0].projection == encoder + "first");
    CHECK(plan.biases()[0].slot == 0);
    CHECK(plan.biases()[1].projection == encoder + "second");
    CHECK(plan.biases()[1].slot == 1);
    auto mixed = prepare(2, model);
    const auto& stats = mixed.statistics;
    REQUIRE(stats.smoothing.size() == 2);
    CHECK(stats.smoothing[0].first == encoder + "z-norm");
    CHECK(stats.smoothing[1].first == encoder + "a-norm");
    CHECK(stats.smoothing[0].second != stats.smoothing[1].second);
    REQUIRE(stats.bias_shifts.size() == 2);
    CHECK(stats.bias_shifts[0].first == "z-bias");
    CHECK(stats.bias_shifts[1].first == "a-bias");
    CHECK(stats.bias_shifts[0].second != stats.bias_shifts[1].second);
    const auto same_channels = [](const auto& before, const auto& after) {
      REQUIRE(before.size() == after.size());
      for (std::size_t i = 0; i < before.size(); ++i)
        CHECK(std::abs(before[i] - after[i]) <= 2e-5 + 3e-4 * std::abs(before[i]));
    };
    REQUIRE(baseline.smoothing.size() == 1);
    REQUIRE(baseline.bias_shifts.size() == 2);
    same_channels(baseline.smoothing[0].second, stats.smoothing[0].second);
    for (std::size_t i = 0; i < 2; ++i)
      same_channels(baseline.bias_shifts[i].second, stats.bias_shifts[i].second);
    const pg::Index deployed(mixed.model.graph());
    CHECK(deployed.require_input("/heads/float-reader", 1).contains("_smoothed"));
    CHECK_FALSE(deployed.require_input(encoder + "skip", 1).contains("_smoothed"));
    CHECK(deployed.require_input(encoder + "a-norm", 1).contains("_smoothed"));
  }
  SECTION("segmentation and keypoints calibrate only sorted unique activation ranges") {
    for (auto task : {rf::ModelTask::Segmentation, rf::ModelTask::Keypoints}) {
      CAPTURE(task);
      auto model = detection_mlp(2);
      auto& graph = *model.mutable_graph();
      const bool joints = task == rf::ModelTask::Keypoints;
      const auto name = joints ? "keypoints" : "masks";
      const std::int64_t width = joints ? rf::KeypointPredictionPacket::size : 1;
      *graph.add_output() = value_info(name, pg::Tensor::FLOAT, {2, 3, 1, width});
      auto& head = float_initializer(graph, "head-output", {2, 3, 1, width});
      for (std::int64_t i = 0; i < 6 * width; ++i)
        head.add_float_data(0);
      pg::append_op(*graph.mutable_node(), "Identity", "task-output", {head.name()}, name);
      rf::RfdetrOutputContract contract{1U, task, {}};
      if (joints)
        contract.keypoints_per_class = {1};
      pg::append_onnx_metadata(model, "mmltk.rfdetr.output_contract",
                               [&] { return rf::encode_output_contract(contract); });
      const auto plan = pg::plan_int8(model, task);
      CHECK(plan.smoothing().empty());
      CHECK(plan.biases().empty());
      std::vector<std::size_t> measured;
      auto mixed = prepare(2, model, {}, [&](auto pass, auto completed_images, auto total) {
        REQUIRE(pass == pg::CalibrationPass::Ranges);
        REQUIRE(total == 3);
        measured.push_back(completed_images);
      });
      REQUIRE((measured == std::vector<std::size_t>{2, 3}));
      CHECK(mixed.statistics.smoothing.empty());
      CHECK(mixed.statistics.bias_shifts.empty());
      REQUIRE((std::ranges::equal(mixed.statistics.ranges | std::views::keys,
                                  std::array{"activated", "normalized"})));
    }
  }
  SECTION("a request stopped during each measured pass settles the borrowed stream") {
    for (auto pass : {pg::CalibrationPass::Smoothing, pg::CalibrationPass::Ranges,
                      pg::CalibrationPass::Biases}) {
      std::stop_source stop;
      const auto stop_after_batch = [&](auto current, auto real, auto total) {
        REQUIRE(total == 3);
        if (current == pass && real == 2)
          stop.request_stop();
      };
      CHECK_THROWS_AS(prepare(2, detection_mlp(2), stop.get_token(), stop_after_batch),
                      pg::CalibrationCancelled);
      CHECK(stop.stop_requested());
      MMLTK_REQUIRE_CUDA(cudaStreamQuery(stream.stream()));
    }
    REQUIRE_FALSE(prepare(2, detection_mlp(2)).statistics.ranges.empty());
  }
  SECTION("concurrent stop preserves an independent operation error and settles the stream") {
    std::stop_source stop;
    try {
      prepare(2, detection_mlp(2), stop.get_token(), [&](auto, auto, auto) {
        stop.request_stop();
        throw Ort::Exception("independent operation error", ORT_INVALID_ARGUMENT);
      });
      FAIL("lost calibration operation error");
    } catch (const Ort::Exception& error) {
      CHECK(error.GetOrtErrorCode() == ORT_INVALID_ARGUMENT);
    }
    CHECK(cudaStreamQuery(stream.stream()) == cudaSuccess);
  }
  SECTION("two streams can replay one immutable source with independent probe buffers") {
    const auto source = temp / "shared.onnx";
    write_graph(source, detection_mlp(1));
    auto admitted = pg::open_graph(source, build);
    pg::CalibrationReader first(admitted.input()), second(admitted.input());
    std::future<pg::MixedGraph> overlapping;
    const auto earlier = pg::prepare_mixed_graph(
        admitted, pg::plan_mixed_graph(admitted), first, 0, stream.stream(), {},
        [&](pg::CalibrationPass pass, std::size_t real, std::size_t) {
          if (pass == pg::CalibrationPass::Smoothing && real == 1)
            overlapping = test::launch_async([&] {
              auto other = ml_cuda::getStreamFromPool(false, 0);
              return pg::prepare_mixed_graph(admitted, pg::plan_mixed_graph(admitted), second, 0,
                                             other.stream());
            });
        });
    REQUIRE(overlapping.valid());
    auto later = overlapping.get();
    REQUIRE(earlier.statistics.ranges == later.statistics.ranges);
    REQUIRE(earlier.statistics.smoothing == later.statistics.smoothing);
    REQUIRE(earlier.statistics.bias_shifts == later.statistics.bias_shifts);
  }
  SECTION("nonfinite graph activations and unrepresentable scale fail") {
    for (float value :
         {std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN(), 1e8F}) {
      auto model = tiny_graph();
      auto& graph = *model.mutable_graph();
      float_initializer(graph, "value", {}).add_float_data(value);
      const int rows = fixture_producer(graph, "rows", "Reshape");
      graph.mutable_node(rows)->set_output(0, "pre");
      pg::append_op(*graph.mutable_node(), "Add", "inject", {"pre", "value"}, "rows");
      for (int i = graph.node_size() - 1; i > rows + 1; --i)
        graph.mutable_node()->SwapElements(i, i - 1);
      CHECK_THROWS(prepare(1, model));
    }
  }
  SECTION("per-channel half steps, tie-to-even and symmetric weight clipping") {
    auto graph = tiny_graph();
    auto* t = graph.mutable_graph()->mutable_initializer(0);
    t->clear_float_data();
    for (float v : {127.F, 0.F, 1.F, -127.F, .5F, 0.F, -1.F, -.5F, 1.5F, 0.F, .5F, -1.5F, -2.5F,
                    0.F, 1.F, 2.5F})
      t->add_float_data(v);
    const auto result = prepare(1, graph);
    const pg::Index index(result.model.graph());
    const auto* dq = index.producer(index.require_input("/transformer/decoder/linear/MatMul", 1));
    REQUIRE(dq);
    REQUIRE(pg::integer(*dq, "axis", -1) == 1);
    auto* q = index.constant(dq->input(0));
    REQUIRE(q);
    REQUIRE(q->raw_data().size() == 16);
    const auto& bytes = q->raw_data();
    for (auto [i, v] : std::array<std::pair<int, int>, 8>{
           {{0, 127}, {3, -127}, {4, 0}, {7, 0}, {8, 2}, {11, -2}, {12, -2}, {15, 2}}})
      CHECK(int(std::bit_cast<std::int8_t>(bytes[i])) == v);
    auto scale = pg::FloatingElements(*index.constant(dq->input(1)));
    REQUIRE(scale[0] == 1.F);
    REQUIRE(scale[1] == 0x1p-14F);
    REQUIRE(index.constant(dq->input(2))->raw_data() == std::string(4, '\0'));
    const auto* activation_dq =
        index.producer(index.require_input("/transformer/decoder/linear/MatMul", 0));
    REQUIRE(activation_dq);
    const auto* activation_q = index.producer(activation_dq->input(0));
    REQUIRE(activation_q);
    REQUIRE(activation_q->op_type() == "QuantizeLinear");
    REQUIRE(activation_dq->op_type() == "DequantizeLinear");
    CHECK(index.unique_position(activation_q->name()).value() <
          index.unique_position(activation_dq->name()).value());
    CHECK(index.unique_position(activation_dq->name()).value() <
          index.unique_position("/transformer/decoder/linear/MatMul").value());
    for (int slot : {1, 2})
      CHECK(activation_q->input(slot) == activation_dq->input(slot));
    const auto* point = index.constant(activation_q->input(2));
    const auto* step = index.constant(activation_q->input(1));
    REQUIRE(point);
    REQUIRE(step);
    CHECK(point->data_type() == pg::Tensor::INT8);
    CHECK(point->raw_data() == std::string(1, '\0'));
    CHECK(point->dims_size() == 0);
    CHECK(step->dims_size() == 0);
    CHECK(step->data_type() == pg::Tensor::FLOAT16);
    REQUIRE(step->raw_data().size() == sizeof(std::float16_t));
    std::float16_t actual_step;
    std::memcpy(&actual_step, step->raw_data().data(), sizeof(actual_step));
    const auto peak = std::ranges::max_element(images, {}, [](float v) { return std::abs(v); });
    CHECK(float(actual_step) == float(static_cast<std::float16_t>(std::abs(*peak) / 127.0)));
    auto activation = *activation_q;
    activation.set_input(0, "half");
    auto saturation = graph_fixture(19);
    auto& g = *saturation.mutable_graph();
    g.set_name("activation-saturation");
    *g.add_input() = value_info("x", pg::Tensor::FLOAT, {2});
    *g.add_output() = value_info("y", pg::Tensor::FLOAT, {2});
    const auto cast = [&](const std::string& from, const std::string& to, int type) {
      auto& node = pg::append_op(*g.mutable_node(), "Cast", "cast_" + to, {from}, to);
      pg::integer_attribute(node, "to", type);
    };
    for (int slot : {1, 2})
      *g.add_initializer() = *index.constant(activation.input(slot));
    cast("x", "half", pg::Tensor::FLOAT16);
    *g.add_node() = activation;
    cast(activation.output(0), "y", pg::Tensor::FLOAT);
    // The deployed activation Q accepts every signed INT8 code at saturation.
    auto inputs = torch::tensor({-1000.F, 1000.F});
    REQUIRE(torch::equal(CpuProbe(saturation).run(inputs).at("y"), torch::tensor({-128.F, 127.F})));
  }
}

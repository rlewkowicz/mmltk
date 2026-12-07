#define ONNX_NAMESPACE mmltk_onnx
#define ONNX_ML 1
#include <onnx/onnx_pb.h>
#undef ONNX_NAMESPACE
#include "src/backend/ml/torch/tests/catch_support.h"
#include "src/backend/models/rfdetr/contract/preset_catalog.h"
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
#include "src/backend/models/rfdetr/core/model.h"
#include "src/backend/models/rfdetr/core/model_info.h"
#include "src/backend/models/rfdetr/core/model_state.h"
#include "src/backend/models/rfdetr/export/deployment_input.h"
#if MMLTK_RFDETR_PYTHON_CHECKPOINT_LOADER
#include "src/backend/models/rfdetr/core/tests/checkpoint_fixture_support/upstream_oracle_fixture.h"
#endif
#include "src/common/io/file_digest.h"
#include "src/common/io/file_memory.h"
#include "src/common/math/checked_arithmetic.h"
#include "src/frameworks/reflection/reflected_field_policy.h"
#include "src/frameworks/reflection/reflection_metadata.h"
#include "src/test_support/filesystem_test_utils.hpp"
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_exception.hpp>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
import mmltk.backend.models.rfdetr.model_export;
namespace {
namespace rf = mmltk::backend::models::rfdetr;
namespace fs = std::filesystem;
using Json = nlohmann::json;
Json read_record(const fs::path& path) {
 std::ifstream in(path);
 REQUIRE(in.is_open());
 REQUIRE(fs::file_size(path) <= 32U * 1024U * 1024U);
 return Json::parse(in);
}
fs::path verified_file(const fs::path& directory, const Json& record, std::string_view expected_md5 = {}) {
 const auto filename = fs::path(record.at("file").get<std::string>());
 REQUIRE(filename == filename.filename());
 const auto path = directory / filename;
 REQUIRE_FALSE(fs::is_symlink(path));
 REQUIRE(fs::is_regular_file(path));
 const auto digests = mmltk::common::io::try_file_digests(path, !expected_md5.empty());
 REQUIRE(digests);
 REQUIRE(digests->snapshot.bytes == record.at("bytes").get<std::uintmax_t>());
 REQUIRE(mmltk::common::io::sha256_hex(digests->sha256) == record.at("sha256"));
 if (!expected_md5.empty()) REQUIRE(digests->md5 == expected_md5);
 return path;
}
void require_evidence(bool valid, const std::string& what) {
 if (!valid) throw std::invalid_argument("invalid deployment evidence: " + what);
}
std::string file_digest(const fs::path& path) { return mmltk::common::io::sha256_hex(mmltk::common::io::sha256_file(path)); }
void admit_sources(const Json& manifest, const Json& pins) {
 require_evidence(manifest.at("sources") == pins, "source pins");
 for (const auto& [source, license] : pins.at("deployment_licenses").items())
  require_evidence(manifest.at("source_hashes").at(source).at("LICENSE") == license, source + " license");
 for (const auto& [name, pin] : pins.at("deployment_imports").items()) {
  if (pin.contains("source"))
   require_evidence(manifest.at("source_hashes").at(pin.at("source").get<std::string>()).at(pin.at("file").get<std::string>()) == pin.at("sha256"), name + " source bytes");
 }
}
std::map<std::string, std::string> deployed_versions(const fs::path& oracle) {
 std::map<std::string, std::string> versions;
 for (const auto* file : {"rfdetr_oracle_requirements.txt", "rfdetr_deployment_requirements.txt"}) {
  std::ifstream in(oracle / file);
  require_evidence(in.is_open(), file);
  for (std::string line; std::getline(in, line);) {
   if (line.empty() || line.starts_with('#')) continue;
   const auto equals = line.find("==");
   require_evidence(equals != std::string::npos, "unpinned distribution");
   const auto begin = equals + 2;
   versions[line.substr(0, equals)] = line.substr(begin, line.find_first_of(" \t", begin) - begin);
  }
 }
 return versions;
}
void admit_software(const Json& manifest, const fs::path& repository) {
 const auto oracle = repository / "tools/oracle";
 const auto pins = read_record(oracle / "rfdetr_sources.json");
 admit_sources(manifest, pins);
 require_evidence(manifest.at("mode") == "quantization" && manifest.at("source_manifest_sha256") == file_digest(oracle / "rfdetr_sources.json"), "source manifest");
 for (const auto* key : {"producer_sha256", "fingerprint"}) static_cast<void>(mmltk::common::io::parse_sha256_hex(manifest.at(key).get<std::string>()));
 const auto& environment = manifest.at("environment");
 const auto& requirements = environment.at("requirements");
 const auto file = oracle / "rfdetr_deployment_requirements.txt";
 require_evidence(requirements.at("sha256") == file_digest(file) && requirements.at("bytes") == fs::file_size(file), "deployment requirements");
 const auto payload = read_record(repository / "docker/nvidia-payload.json");
 const auto cuda = payload.at("versions").at("cuda").get<std::string>();
 const auto& donor = environment.at("donor");
 require_evidence(donor.at("torch") == payload.at("donor_metadata").at("torch_runtime_version") &&
                  donor.at("distributions").at("torch") == payload.at("donor_metadata").at("torch_distribution_version") &&
                  donor.at("cuda") == cuda.substr(0, cuda.rfind('.')), "donor Torch/CUDA");
 require_evidence(environment.at("calibration_provider") == "CPUExecutionProvider" && environment.at("calibration_execution_order") == "PRIORITY_BASED", "calibration execution");
 const auto& imports = environment.at("imports");
 const auto versions = deployed_versions(oracle);
 require_evidence(imports.size() == pins.at("deployment_imports").size(), "import inventory");
 for (const auto& [name, pin] : pins.at("deployment_imports").items()) {
  const auto& actual = imports.at(name);
  fs::path root;
  if (pin.contains("source")) {
   root = pin.at("source") == "plus" ? "/plus-upstream" : "/upstream";
   if (pin.contains("version")) require_evidence(actual.at("version") == pin.at("version"), name + " version");
  } else {
   root = fs::path("/opt/rfdetr-oracle") / pin.at("overlay").get<std::string>();
   const auto distribution = pin.at("distribution").get<std::string>();
   require_evidence(actual.at("distribution") == distribution && actual.at("version") == versions.at(distribution), name + " distribution");
   std::set<std::string> licenses;
   for (const auto& item : actual.at("licenses")) licenses.insert(item.at("sha256").get<std::string>());
   require_evidence(licenses == pin.at("license_sha256").get<std::set<std::string>>(), name + " distribution license");
  }
  require_evidence(actual.at("path") == (root / pin.at("file").get<std::string>()).string() && actual.at("sha256") == pin.at("sha256"), name + " imported bytes");
 }
}
using ImageIds = std::set<std::int64_t>;
ImageIds admit_split(const Json& selected) {
 ImageIds result;
 std::int64_t previous = -1;
 for (const auto& sample : selected) {
  const auto id = sample.at("image_id").get<std::int64_t>();
  require_evidence(id > previous && sample.at("image").at("file") == std::format("{:012}.jpg", id), "image identity/order");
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
  require_evidence(images.insert(id).second && image.at("file_name") == std::format("{:012}.jpg", id), "ground-truth image identity");
 }
 for (const auto& label : ground_truth.at("annotations")) annotated.insert(label.at("image_id").get<std::int64_t>());
 require_evidence(images == expected && annotated == expected, "ground-truth split membership");
}
void admit_normalized_input(const fs::path& path, const Json& record, const Json& samples, std::uint32_t side) {
 const auto shape = Json::array({samples.size(), 3, side, side});
 require_evidence(record.at("shape") == shape && record.at("dtype") == "<f4" && record.at("rows").size() == samples.size(), "normalized split geometry");
 const auto file = mmltk::common::io::MappedFile::open_readonly(path.string());
 const std::span data(file.data(), file.size());
 const std::array<std::uint8_t, 8> signature{0x93, 'N', 'U', 'M', 'P', 'Y', 1, 0};
 require_evidence(data.size() >= 10 && std::ranges::equal(data.first(8), signature), "normalized NumPy signature");
 const auto length = static_cast<std::size_t>(data[8]) + 256U * data[9];
 require_evidence(length <= data.size() - 10, "normalized NumPy header length");
 const std::string_view header(reinterpret_cast<const char*>(data.data() + 10), length);
 const auto fields = std::format("{{'descr': '<f4', 'fortran_order': False, 'shape': ({}, 3, {}, {}), }}", samples.size(), side, side);
 require_evidence(header.starts_with(fields) && header.ends_with('\n') && header.substr(fields.size()).find_first_not_of(" \n") == std::string_view::npos, "normalized NumPy header");
 const auto row_bytes = std::size_t{3} * side * side * sizeof(float);
 const auto pixels = data.subspan(10 + length);
 require_evidence(pixels.size() == samples.size() * row_bytes, "normalized NumPy payload length");
 for (std::size_t i = 0; i < samples.size(); ++i) {
  const auto& row = record.at("rows").at(i);
  require_evidence(row.at("image_id") == samples.at(i).at("image_id") && row.at("image_sha256") == samples.at(i).at("image").at("sha256"), "normalized row source");
  require_evidence(row.at("sha256") == mmltk::common::io::sha256_hex(mmltk::common::io::sha256_bytes(pixels.subspan(i * row_bytes, row_bytes))), "normalized row bytes");
 }
}
std::vector<std::string> admit_output_roles(const rf::ModelInfo& graph, rf::ModelTask task, const Json& record) {
 require_evidence(graph.output_contract && graph.output_contract->task == task && graph.outputs.size() == rf::RfdetrOutputSchema::count(task), "task role count");
 std::vector<std::string> names, roles;
 for (const auto& output : graph.outputs) {
  const auto role = rf::RfdetrOutputSchema::canonical_role(output.name, true);
  require_evidence(role != rf::RfdetrOutputRole::Unspecified && role == output.role, "upstream output name");
  names.emplace_back(output.name);
  roles.emplace_back(mmltk::frameworks::reflection::enum_name(role));
 }
 require_evidence(record.at("output_names") == names && record.at("output_roles") == roles, "ordered output roles");
 return roles;
}
}  // namespace
TEST_CASE("Deployment admission binds calibration to the source's image geometry and task", "[rfdetr][deployment]") {
 using Source = rf::CalibrationSource;
 using Precision = rf::DeploymentPrecision;
 rf::ModelInfo info;
 info.input = {"pixels", {2, 3, 32, 48}, "float32"};
 info.outputs = {{"pred_logits", {2, 4, 3}, "float32"}, {"pred_boxes", {2, 4, 4}, "float32"}, {"pred_masks", {2, 4, 12, 16}, "float32"}};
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
  for (auto& output : info.outputs) output.shape[0] = batch;
  const auto floating = rf::admit_deployment_input(info, build);
  CHECK(floating.graph_batch == batch);
  CHECK_FALSE(floating.calibration);
 }
 SECTION("invalid graph or request") {
  SECTION("dynamic batch") { info.input.shape[0] = -1; }
  SECTION("fixed batch mismatch") { build.batch_size = 1; }
  SECTION("fixed output batch mismatch") {
   for (auto& output : info.outputs) output.shape[0] = 1;
  }
  SECTION("missing source") { build.calibration.reset(); }
  SECTION("explicit training path") { build.calibration->path = "held-out.bin"; }
  SECTION("unavailable channel") { info.input.shape[1] = 1; }
  SECTION("non-FP32 calibration input") { info.input.dtype = "float16"; }
  SECTION("image input rank") { info.input.shape.pop_back(); }
  SECTION("invalid batch extent") { info.input.shape[0] = GENERATE(-2, 0); }
  SECTION("nonpositive channel or spatial extent") {
   const auto axis = GENERATE(1, 2, 3);
   info.input.shape[axis] = GENERATE(0, -1);
  }
  SECTION("unselected explicit path") { build.calibration->source = Source::NormalizedArray; }
  CHECK_THROWS_AS(rf::admit_deployment_input(info, build, "selected-training.bin"), std::invalid_argument);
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
  CHECK_THROWS_MATCHES(build.validate(), std::invalid_argument, Catch::Matchers::Message(std::format("invalid RF-DETR deployment field {}", cause)));
 }
 SECTION("explicit and selected paths share the reflected byte limit") {
  const bool training_split = GENERATE(false, true);
  if (!training_split) build.calibration->source = Source::CompiledDataset;
  const auto admit = [&](const fs::path& path) {
   if (training_split) return rf::admit_deployment_input(info, build, path);
   build.calibration->path = path;
   return rf::admit_deployment_input(info, build);
  };
  constexpr auto path_policy = mmltk::frameworks::reflection::policy_of_member<&rf::DeploymentCalibration::path>();
  fs::path path = std::string(path_policy.maximum_bytes, 'a');
  const auto admitted = admit(path);
  REQUIRE(admitted.calibration);
  CHECK(admitted.calibration->path == path);
  CHECK(admitted.calibration->source == Source::CompiledDataset);
  path += "a";
  CHECK_THROWS_AS(admit(path), std::invalid_argument);
 }
 SECTION("calibration readers admit only the channels they can supply") {
  struct Example { Source source; int channels; bool accepted; };
  constexpr Example examples[] = {{Source::ImageDirectory, 1, true}, {Source::ImageDirectory, 3, true}, {Source::ImageDirectory, 4, false},
                                  {Source::CompiledDataset, 1, false}, {Source::CompiledDataset, 3, true}, {Source::CompiledDataset, 4, false},
                                  {Source::NormalizedArray, 1, true}, {Source::NormalizedArray, 3, true}, {Source::NormalizedArray, 4, true}};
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
TEST_CASE("Deployment evidence binds source, sample and role identities", "[rfdetr][onnx][deployment]") {
 SECTION("exporter source") {
  const Json pins{{"deployment", {{"revision", "pinned"}}}, {"deployment_licenses", {{"deployment", "license-digest"}}},
                  {"deployment_imports", {{"exporter", {{"source", "deployment"}, {"file", "exporter.py"}, {"sha256", "exporter-digest"}}}}}};
  Json manifest{{"sources", pins}, {"source_hashes", {{"deployment", {{"LICENSE", "license-digest"}, {"exporter.py", "exporter-digest"}}}}}};
  REQUIRE_NOTHROW(admit_sources(manifest, pins));
  manifest["source_hashes"]["deployment"]["exporter.py"] = "other-bytes";
  CHECK_THROWS_AS(admit_sources(manifest, pins), std::invalid_argument);
  manifest["source_hashes"]["deployment"]["exporter.py"] = "exporter-digest";
  manifest["sources"]["deployment"]["revision"] = "other-revision";
  CHECK_THROWS_AS(admit_sources(manifest, pins), std::invalid_argument);
 }
 SECTION("held-out labels") {
  const Json samples = Json::array({{{"image_id", 11}, {"image", {{"file", "000000000011.jpg"}}}}});
  const Json ground_truth{{"images", Json::array({{{"id", 11}, {"file_name", "000000000011.jpg"}}})},
                          {"annotations", Json::array({{{"image_id", 11}}})}};
  REQUIRE_NOTHROW(admit_ground_truth(ground_truth, admit_split(samples)));
  CHECK_THROWS_AS(admit_ground_truth(ground_truth, ImageIds{42}), std::invalid_argument);
 }
 SECTION("ordered graph roles") {
  const auto task = rf::ModelTask::Detection;
  rf::ModelInfo graph;
  graph.output_contract = rf::RfdetrOutputContract{1U, task, {}};
  graph.outputs = {{"dets", {1, 100, 4}, "float32", rf::RfdetrOutputRole::Boxes}, {"labels", {1, 100, 7}, "float32", rf::RfdetrOutputRole::Logits}};
  Json record{{"output_names", {"dets", "labels"}}, {"output_roles", {"Boxes", "Logits"}}};
  REQUIRE_NOTHROW(admit_output_roles(graph, task, record));
  record["output_roles"] = {"Logits", "Boxes"};
  CHECK_THROWS_AS(admit_output_roles(graph, task, record), std::invalid_argument);
  record["output_roles"] = Json::array();
  CHECK_THROWS_AS(admit_output_roles(graph, task, record), std::invalid_argument);
 }
}
TEST_CASE("RF-DETR export preserves registered module and arithmetic origins on individual ONNX operations", "[rfdetr][onnx][deployment]") {
 for (std::string_view preset : {"rf-detr-seg-nano", "rf-detr-femto", "rf-detr-keypoint-preview"}) DYNAMIC_SECTION(preset) {
  namespace catalog = mmltk::backend::data::catalog;
  auto config = rf::native_config_from_preset(*rf::find_preset_catalog_entry(preset));
  config.resolution = config.patch_size * config.num_windows * 2;
  config.num_queries = config.num_select = 3;
  config.dec_layers = config.group_detr = 1;
  catalog::OrderedClassCatalog names;
  names.names = {{"person"}};
  if (config.has_keypoints()) names.keypoints = std::vector{catalog::coco_person_keypoint_schema()};
  const catalog::ClassCatalog classes(names);
  const auto layout = rf::native_training_class_layout(classes);
  config.num_classes = mmltk::common::math::checked_cast<int>(layout.slots.size(), "test classifier exceeds supported width");
  if (config.has_keypoints()) config.keypoints_per_class = rf::native_training_keypoint_counts(classes);
  rf::NativeRfDetrModel model(config, layout);
  model.eval();
  const mmltk::testsupport::ScopedTempDir temporary("rfdetr-graph-origins");
  rf::ExportOnnxRequest request;
  request.weights_path = "in-memory.pt";
  request.output_path = temporary.path() / "model.onnx";
  rf::export_onnx(model, request);
  mmltk_onnx::ModelProto onnx;
  std::ifstream stream(request.output_path, std::ios::binary);
  REQUIRE(onnx.ParseFromIstream(&stream));
  const auto& nodes = onnx.graph().node();
  std::set<std::string> seen;
  for (const auto& node : nodes) REQUIRE(seen.insert(node.name()).second);
  const auto operations = [&](std::string_view path, std::string_view op) {
   return std::ranges::count_if(nodes, [&](const auto& node) {
    return node.op_type() == op && node.name().starts_with("/native/") && node.name().contains(path);
   });
  };
  const bool pe = config.backbone.kind == rf::BackboneKind::PeCoreTiny;
  CHECK(operations(pe ? ".patch_embed.proj/" : ".patch_embeddings.projection/", "Conv") > 0);
  if (pe) {
   CHECK(operations(".blocks.0.attn.qkv/", "MatMul") == 1);
   CHECK(operations(".blocks.0.attn.proj/", "MatMul") == 1);
  } else {
   for (auto projection : {".layer.0.attention.attention.query/", ".layer.0.attention.attention.key/", ".layer.0.attention.attention.value/"})
    CHECK(operations(projection, "MatMul") == 1);
  }
  const auto attention = pe ? ".blocks.0.attn/" : ".layer.0.attention.attention/";
  CHECK(operations(attention, "MatMul") == 2);
  CHECK(operations(attention, "Softmax") == 1);
  CHECK(operations(".mlp.fc1/", "MatMul") > 0);
  CHECK(operations(".mlp.fc2/", "MatMul") > 0);
  CHECK(operations("decoder.layers.0.linear1/", "MatMul") > 0);
  CHECK(operations("decoder.layers.0.linear2/", "MatMul") > 0);
  CHECK(operations("bbox_embed.layers.", "MatMul") > 0);
  if (config.has_masks()) CHECK(operations("segmentation_head.", "Conv") > 0);
  if (config.has_keypoints()) CHECK(operations("kp_cross_attn.value_proj/", "MatMul") > 0);
 }
}
TEST_CASE("Pinned deployment references bind training state, graph plans and raw task outputs to independent held-out images", "[rfdetr][onnx][quantization_oracle]") {
 const auto* supplied = std::getenv("MMLTK_RFDETR_QUANTIZATION_DIR");
 if (!supplied) SKIP("deployment references require explicit upstream quantization evidence");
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
 for (const auto id : held_ids) REQUIRE_FALSE(calibration_ids.contains(id));
 for (const auto* split : {"calibration", "held-out"}) {
  std::set<fs::path> files;
  REQUIRE_FALSE(fs::is_symlink(root / split));
  for (const auto& sample : samples.at(split)) files.insert(verified_file(root / split, sample.at("image")));
  // These generated split directories are closed reference inventories.
  for (const auto& entry : fs::directory_iterator(root / split)) REQUIRE(files.contains(entry.path()));
 }
 REQUIRE(samples.at("ground_truth").size() == 2);
 for (const auto* source : {"instances", "person_keypoints"})
  admit_ground_truth(read_record(verified_file(root, samples.at("ground_truth").at(source))), held_ids);
 const auto& crafted = manifest.at("crafted");
 REQUIRE(crafted.at("axes").size() == 2);
 REQUIRE(crafted.at("refusals").size() == 3);
 verified_file(root, crafted.at("graph"));
 for (const auto& refusal : crafted.at("refusals")) verified_file(root, refusal.at("graph"));
 const auto& cases = manifest.at("cases");
 REQUIRE(cases.size() == 7);
 for (const auto* preset : {"rf-detr-nano", "rf-detr-atto", "rf-detr-seg-nano", "rf-detr-seg-small", "rf-detr-seg-medium", "rf-detr-seg-large", "rf-detr-keypoint-preview"}) {
  CAPTURE(preset);
  const auto directory = root / preset;
  const auto record = read_record(verified_file(directory, cases.at(preset)));
  const auto& topology = record.at("native_configuration");
  const auto& entry = *rf::find_preset_catalog_entry(preset);
  const auto task = entry.task;
  REQUIRE(record.at("upstream_class") == std::string(entry.upstream_class));
  REQUIRE(topology.at("resolution") == entry.resolution);
  REQUIRE(record.at("preset") == preset);
  const bool licensed = entry.license == rf::ModelLicense::PlatformModel10;
  const auto& component = manifest.at("environment").at("imports").at(licensed ? "rfdetr_plus.models.detection" : "rfdetr.variants");
  REQUIRE(record.at("component_path") == component.at("path"));
  REQUIRE(record.at("component").at("sha256") == component.at("sha256"));
  REQUIRE(record.at("component_source") == manifest.at("sources").at(licensed ? "plus" : "deployment"));
  REQUIRE(record.at("checkpoint").at("file") == std::string(entry.canonical_weight_filename));
  [[maybe_unused]] const auto weights = verified_file(directory, record.at("checkpoint"), entry.canonical_weight_md5);
  const auto state = read_record(verified_file(directory, record.at("mapped_state")));
  REQUIRE(state.at("class_embed.weight").at("shape").at(0) == topology.at("num_classes"));
#if MMLTK_RFDETR_PYTHON_CHECKPOINT_LOADER
  {
   const auto resolved = rf::resolve_model_state(weights, preset, topology.at("resolution").get<int>());
   const auto& config = resolved.artifacts.config;
   REQUIRE(config.task == task);
   REQUIRE(config.num_queries == topology.at("num_queries"));
   REQUIRE(config.num_classes == topology.at("num_classes"));
   REQUIRE(config.group_detr == topology.at("group_detr"));
   REQUIRE(config.keypoints_per_class == topology.at("keypoints_per_class").get<std::vector<std::uint16_t>>());
   rf::NativeRfDetrModel native(config, resolved.artifacts.class_layout);
   native.commit_normalized_state(native.stage_normalized_state(resolved.model_state.entries(), rf::detail::NormalizedModelStateAdmission::RequiredCore));
   const auto match_state = [&](const auto& tensors) {
    for (const auto& member : tensors) {
     CAPTURE(member.key());
     const auto& expected = state.at(member.key());
     const auto value = member.value().detach().contiguous();
     REQUIRE(value.sizes().vec() == expected.at("shape").template get<std::vector<std::int64_t>>());
     const std::span bytes(static_cast<const std::uint8_t*>(value.const_data_ptr()), value.nbytes());
     REQUIRE(mmltk::common::io::sha256_hex(mmltk::common::io::sha256_bytes(bytes)) == expected.at("sha256"));
    }
   };
   match_state(native.named_parameters());
   match_state(native.named_buffers());
  }
#endif
  REQUIRE(record.at("inputs").size() == 2);
  for (const auto* split : {"calibration", "held-out"}) {
   const auto& input = record.at("inputs").at(split);
   admit_normalized_input(verified_file(directory, input), input, samples.at(split), entry.resolution);
  }
  const auto plan = read_record(verified_file(directory, record.at("plan")));
  REQUIRE_FALSE(plan.at("weighted").empty());
  REQUIRE(plan.at("selected_weights").size() == plan.at("weighted").size());
  REQUIRE_FALSE(plan.at("excluded_weights").empty());
  REQUIRE(plan.at("activations").size() >= plan.at("weighted").size());
  const rf::RfdetrOutputContract contract{1U, task, topology.at("keypoints_per_class").get<std::vector<std::uint16_t>>()};
  std::set<std::string> expected_outputs;
  for (const auto* precision : {"fp32", "fp16", "mixed"}) {
   CAPTURE(precision);
   const auto path = verified_file(directory, record.at("graphs").at(precision));
   const auto info = rf::load_onnx_model_info(path, {}, contract);
   const auto roles = admit_output_roles(info, task, record);
   for (const auto id : held_ids)
    for (const auto& role : roles) expected_outputs.insert(std::format("{}/{}/{}", precision, id, role));
   verified_file(directory, record.at("engines").at(precision));
   verified_file(directory, record.at("inspectors").at(precision));
  }
  for (const auto* archive : {"statistics", "outputs"}) {
#if MMLTK_RFDETR_PYTHON_CHECKPOINT_LOADER
   const rf::testsupport::OracleArchive physical(directory, record.at(archive));
   const auto tensors = physical.names("");
   REQUIRE_FALSE(tensors.empty());
   REQUIRE(physical.ordered_defined_names("").size() == tensors.size());
#else
   const auto index = read_record(verified_file(directory, record.at(archive)));
   REQUIRE(index.at("format") == "mmltk.rfdetr.step.v2");
   REQUIRE(index.at("tensor_count").get<std::size_t>() > 0);
   std::set<std::string> tensors;
   for (const auto& shard : index.at("shards")) {
    auto metadata = read_record(verified_file(directory, shard));
    verified_file(directory, metadata);
    for (const auto& [key, tensor] : metadata.at("tensors").items()) {
     REQUIRE(tensors.insert(key).second);
     REQUIRE(tensor.at("defined") == true);
    }
   }
   REQUIRE(index.at("tensor_count").get<std::size_t>() == tensors.size());
#endif
   if (std::string_view(archive) == "outputs") REQUIRE(tensors == expected_outputs);
  }
 }
}

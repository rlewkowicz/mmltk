module;
#define ONNX_NAMESPACE mmltk_onnx
#include "calibration_reader.h"
#include "precision_graph.h"
#include "precision_graph_io.h"
#include "quantization_calibration.h"
#include "src/backend/ml/runtime/backend_factory.h"
#include "src/backend/ml/runtime/tensorrt_runtime.h"
#include "src/backend/models/rfdetr/core/artifact_publication.h"
#include "src/backend/models/rfdetr/core/class_artifact.h"
#include "src/common/io/file_digest.h"
#include "src/common/io/file_memory.h"
#include "src/common/io/staging_directory.h"
#include <algorithm>
#include <array>
#include <limits>
#include "src/backend/models/rfdetr/contract/prediction_limits.h"
#include <filesystem>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>
module mmltk.backend.models.rfdetr.model_export;
import mmltk.backend.ml.cuda.torch_scope;
namespace mmltk::backend::models::rfdetr {
namespace fs = std::filesystem;
namespace runtime = ml::runtime;
namespace {
void check_stop(std::stop_token stop) {
 if (stop.stop_requested()) throw ArtifactPublicationCancelled{};
}
std::shared_ptr<const ClassArtifactAdmission> admit(const fs::path& path, const fs::path& descriptor, std::shared_ptr<const ClassArtifactAdmission> proof, std::stop_token stop) {
 check_stop(stop);
 if (!proof) return std::make_shared<ClassArtifactAdmission>(path, descriptor, nullptr, stop);
 if (!proof->Matches(path, descriptor, stop)) throw std::invalid_argument("deployment input differs from admitted artifact");
 proof->RequireUnchanged(stop);
 return proof;
}
std::function<void(std::stop_token)> source_verifier(std::shared_ptr<const ClassArtifactAdmission> admission,precision::AdmittedGraph::SourceFiles files,
                                                     std::function<void(std::stop_token)> calibration={}) {
 return [admission=std::move(admission),files=std::move(files),calibration=std::move(calibration)](std::stop_token stop) {
  admission->RequireNamedSourcesUnchanged(stop);
  for (const auto& [path,snapshot]:files) { check_stop(stop); snapshot.RequireUnchanged(path); }
  try { if (calibration) calibration(stop); } catch (const precision::CalibrationCancelled&) { throw ArtifactPublicationCancelled{}; }
 };
}
void require_engine_bindings(const ModelInfo& info,const ModelClassLayout& classes) {
 const ResolvedClassLayout layout(classes);
 layout.require_execution();
 validate_rfdetr_output_contract(*info.output_contract,&layout);
 if (info.num_queries>std::numeric_limits<std::int32_t>::max() || (info.outputs.front().dtype!="float16" && info.outputs.front().dtype!="float32"))
  throw std::invalid_argument("RF-DETR graph bindings exceed execution limits");
 static_cast<void>(checked_prediction_extent(info.num_queries,info.num_classes,kMaximumPredictionTensorBytes/sizeof(float)));
}
void compare_bindings(const ModelInfo& source, const ModelInfo& engine, int resolution) {
 if (engine.input.shape.size() != 4 || engine.input.shape[2] <= 0 || engine.input.shape[2] != engine.input.shape[3] ||
     (resolution && engine.input.shape[2] != resolution)) throw std::invalid_argument("RF-DETR engine resolution disagrees with the requested model");
 const auto agrees = [](const TensorInfo& expected, const TensorInfo& actual) {
  return expected.name == actual.name && expected.dtype == actual.dtype && expected.role == actual.role &&
   std::ranges::equal(expected.shape,actual.shape,[](auto before,auto after) { return before < 0 || before == after; });
 };
 if (!agrees(source.input,engine.input) || source.input.shape != engine.input.shape ||
     !std::ranges::equal(source.outputs,engine.outputs,agrees) || source.output_contract != engine.output_contract)
  throw std::invalid_argument("built TensorRT engine bindings disagree with the admitted RF-DETR source");
}
}
struct DeploymentGraph::State {
 std::shared_ptr<const ClassArtifactAdmission> admission;
 std::optional<DeploymentBuild> requested;
 DeploymentBuild effective;
 precision::AdmittedGraph graph;
 std::optional<precision::MixedGraphPlan> plan;
 std::optional<precision::CalibrationReader> calibration;
 std::optional<DeploymentArtifactFact> fact;
 ModelClassLayout classes;
 std::optional<std::string> key;
 State(const fs::path& path, std::shared_ptr<const ClassArtifactAdmission> proof, std::optional<DeploymentBuild> build, std::stop_token stop, int optimum, int maximum)
  : admission(admit(path,proof ? proof->descriptor_path() : fs::path{},proof,stop)), requested(build),
    effective(build.value_or(DeploymentBuild{DeploymentPrecision::Float32,optimum,{},maximum})),
    graph(precision::open_graph(path,effective,admission->output_roles(),admission->output_contract(),{},!build,admission->deployment())),
    fact(graph.model_info().deployment),
    classes(admission->Resolve(graph.model_info().num_classes,graph.model_info().class_layout,stop)) {
  if (requested) {
   check_stop(stop);
   if (requested->precision == DeploymentPrecision::MixedInt8Float16) {
    plan.emplace(precision::plan_mixed_graph(graph,stop));
    calibration.emplace(graph.input(),stop);
    fact = calibration->deployment_fact(stop);
   } else {
    // A precision fact authenticates a prepared floating graph, including explicit FP32.
    if (requested->precision == DeploymentPrecision::Float32)
     precision::check_graph_input(graph.source(),graph.input(),false);
    fact = DeploymentArtifactFact{1, requested->precision, std::string(kDeploymentRecipe)};
   }
  }
 }
};
DeploymentGraph::DeploymentGraph(const fs::path& path,std::shared_ptr<const ClassArtifactAdmission> admission,std::optional<DeploymentBuild> build,std::stop_token stop,int optimum,int maximum)
try : state_(std::make_unique<State>(path,std::move(admission),std::move(build),stop,optimum,maximum)) {}
catch (const precision::CalibrationCancelled&) { throw ArtifactPublicationCancelled{}; }
DeploymentGraph::~DeploymentGraph() = default;
void DeploymentGraph::RequireEngineResolution(int resolution) const {
 const auto& info=state_->graph.model_info();
 require_engine_bindings(info,state_->classes);
 const auto& input=state_->graph.input();
 if (input.height!=input.width || (resolution && input.height!=resolution))
  throw std::invalid_argument("RF-DETR engine resolution disagrees with the requested model");
}
InspectedOnnxArtifact inspect_onnx_artifact(std::shared_ptr<const ClassArtifactAdmission> admission,std::stop_token stop,bool retain_parser_input) {
 admission->RequireUnchanged(stop);
 auto graph=precision::open_source_graph(admission->artifact_path(),admission->output_roles(),admission->output_contract(),admission->deployment(),nullptr,false,{},retain_parser_input);
 auto info=graph.model_info();
 info.class_layout=admission->Resolve(info.num_classes,info.class_layout,stop);
 static_cast<void>(validate_rfdetr_output_layout(info));
 std::shared_ptr<std::string> parser_input;
 if (retain_parser_input) {
  check_stop(stop);
  parser_input=std::make_shared<std::string>();
  if (!graph.source().SerializeToString(parser_input.get())) throw std::runtime_error("serialize admitted ONNX runtime input");
 }
 auto verify=source_verifier(std::move(admission),graph.source_files());
 verify(stop);
 return {std::move(parser_input),std::move(info),std::move(verify)};
}
void DeploymentGraph::RequireUnchanged(std::stop_token stop) const {
 state_->admission->RequireNamedSourcesUnchanged(stop);
 state_->graph.require_sources_unchanged();
 try { if (state_->calibration) state_->calibration->require_sources_unchanged(stop); }
 catch (const precision::CalibrationCancelled&) { throw ArtifactPublicationCancelled{}; }
}
std::function<void(std::stop_token)> DeploymentGraph::SourceVerifier() const {
 auto selection=state_->calibration ? state_->calibration->source_verifier() : std::function<void(std::stop_token)>{};
 return source_verifier(state_->admission,state_->graph.source_files(),std::move(selection));
}
void DeploymentGraph::RequireDestinations(std::span<const fs::path> outputs,const runtime::TensorRtTimingCache& timing,std::span<const fs::path> extra) const {
 const auto& s = *state_;
 std::vector<fs::path> sources(extra.begin(),extra.end());
 for (const auto& [path,_] : s.graph.source_files()) sources.push_back(path);
 sources.append_range(class_artifact_paths(s.admission->artifact_path(), s.admission->descriptor_path()));
 if (s.calibration) {
  sources.push_back(s.calibration->input().calibration->path);
  for (const auto& [path,_] : s.calibration->source_files()) sources.push_back(path);
 }
 timing.RequireUnchanged();
 require_distinct_artifact_paths(sources,outputs,timing.paths());
}
std::string DeploymentGraph::identity(std::stop_token stop) {
 auto& s = *state_;
 RequireUnchanged(stop);
 if (s.key) return *s.key;
 common::io::Sha256Hasher hash;
 const auto append = [&](std::string_view field) {
  const std::uint64_t bytes = field.size();
  hash.Update({reinterpret_cast<const std::uint8_t*>(&bytes),sizeof(bytes)});
  hash.Update({reinterpret_cast<const std::uint8_t*>(field.data()),field.size()});
 };
 append(kDeploymentRecipe);
 hash.Update(s.admission->file()->sha256);
 for (const auto* digest : {&s.admission->companion_digest(),&s.admission->descriptor_digest()}) append(*digest ? common::io::sha256_hex(**digest) : "");
 const auto primary = common::io::resolved_file_entry(s.admission->artifact_path());
 for (const auto& [path,snapshot] : s.graph.source_files()) {
  if (common::io::resolved_file_entry(path) == primary) continue;
  append(path.lexically_relative(s.admission->artifact_path().parent_path()).string());
  const auto digest = common::io::try_file_digests(path,false,[&]{return stop.stop_requested();});
  if (!digest) throw ArtifactPublicationCancelled{};
  if (digest->snapshot != snapshot) throw std::runtime_error("ONNX sidecar changed while hashing: "+path.string());
  hash.Update(digest->sha256);
 }
 append(s.requested ? "prepare" : "as-supplied");
 append(s.fact ? encode_deployment_fact(*s.fact) : "");
 append(std::to_string(s.graph.input().graph_batch));
 append(std::to_string(s.effective.batch_size));
 append(std::to_string(s.effective.maximum_batch_size));
 RequireUnchanged(stop);
 s.key = common::io::sha256_hex(hash.Finish());
 return *s.key;
}
void DeploymentGraph::Publish(const fs::path& destination,int device,runtime::BorrowedCommandStream stream,std::stop_token stop,const std::function<void()>& verify, const ClassArtifactAdmission* trace_source, bool simplify, std::optional<ArtifactDestination> observed) {
 auto& s = *state_;
 RequireUnchanged(stop);
 RequireDestinations(std::array{destination});
 ClassArtifactPublication output(destination,s.admission->descriptor_path(),std::move(observed), stop);
 mmltk_onnx::ModelProto model;
 if (s.calibration) {
  if (!s.plan) throw std::logic_error("calibration graph was already consumed");
  try { model = precision::prepare_mixed_graph(s.graph,std::move(*s.plan),*s.calibration,device,reinterpret_cast<cudaStream_t>(stream.native_handle),stop).model; }
  catch (const precision::CalibrationCancelled&) { throw ArtifactPublicationCancelled{}; }
  s.plan.reset();
 } else {
  model = s.graph.source();
  if (s.requested) precision::prepare_deployment_graph(model,s.graph.input(),s.effective.precision);
 }
 if (simplify) precision::simplify_graph(model);
 auto published_fact = s.fact;
 if (s.requested) {
  common::io::Sha256Hasher digest;
  const auto graph_identity = identity(stop);
  digest.Update({reinterpret_cast<const std::uint8_t*>(graph_identity.data()),graph_identity.size()});
  if (trace_source) {
   digest.Update(trace_source->file()->sha256);
   for (const auto* descriptor : {&trace_source->companion_digest(),&trace_source->descriptor_digest()}) {
    const std::array<std::uint8_t,1> present{static_cast<std::uint8_t>(descriptor->has_value())};
    digest.Update(present);
    if (*descriptor) digest.Update(**descriptor);
   }
  }
  published_fact->source_sha256 = common::io::sha256_hex(digest.Finish());
 }
 if (published_fact) precision::set_deployment_fact(model,*published_fact);
 precision::stage_prepared_graph(s.graph,model,output.staged_artifact());
 const auto& info = s.graph.model_info();
 std::optional<ModelClassDescriptor> descriptor;
 // Preserve class/role/schema facts supplied only by an external descriptor.
 if (s.admission->companion_digest() || s.admission->descriptor_digest())
  descriptor = ModelClassDescriptor{published_fact ? 2U : 1U,{},s.classes,rfdetr_output_roles(info),info.output_contract,published_fact};
 RequireUnchanged(stop);
 output.Publish(std::move(descriptor),[&]{return stop.stop_requested();},[&]{if (verify) verify(); RequireUnchanged(stop);});
}
std::shared_ptr<runtime::RuntimeBackend> DeploymentGraph::Compile(const fs::path& destination,int device,runtime::BorrowedCommandStream stream,
 int resolution,const runtime::TensorRtTimingCache& timing,std::stop_token stop,const std::function<void(const fs::path&)>& published,
 const std::function<void(const std::shared_ptr<runtime::RuntimeBackend>&,const ModelInfo&)>& accept,const std::function<void()>& verify, std::optional<ArtifactDestination> observed) {
 auto& s = *state_;
 if (!observed && !destination.empty()) observed=ArtifactDestination::Observe(destination, stop);
 RequireEngineResolution(resolution);
 if (!stream) throw std::invalid_argument("RF-DETR build command stream is invalid");
 RequireUnchanged(stop);
 RequireDestinations(std::array{destination},timing);
 if (s.requested) {
  const auto anchor = destination.empty() ? fs::temp_directory_path()/"model.engine" : fs::absolute(destination);
  fs::create_directories(anchor.parent_path());
  common::io::StagingDirectory stage(anchor,".",".graph-XXXXXX","stage prepared RF-DETR ONNX");
  const auto path = stage.path()/"model.onnx";
  Publish(path,device,stream,stop,verify);
  DeploymentGraph prepared(path,{},std::nullopt,stop,s.effective.batch_size,s.effective.maximum_batch_size);
  return prepared.Compile(destination,device,stream,resolution,timing,stop,published,accept,[&] {
   if (verify) verify();
   RequireUnchanged(stop);
  },std::move(observed));
 }
 std::optional<ClassArtifactPublication> output;
 if (!destination.empty()) output.emplace(destination,s.admission->descriptor_path(),std::move(observed), stop);
 runtime::TensorRtEngineOptions options;
 options.device = device;
 options.allow_tf32 = false;
 options.allow_fp16 = false;
 options.workspace_bytes.reset();
 options.profiling_verbosity = runtime::TensorRtProfilingVerbosity::Detailed;
 options.timing_cache = timing;
 options.stop = stop;
 options.continue_build = [&] {return !stop.stop_requested();};
 const auto& info = s.graph.model_info();
 if (s.graph.input().graph_batch < 0) {
  auto minimum = info.input.shape, optimum = minimum, maximum = minimum;
  minimum[0] = 1; optimum[0] = s.effective.batch_size; maximum[0] = s.effective.maximum_batch_size;
  options.optimization_profiles.push_back({info.input.name,minimum,optimum,maximum});
 }
 std::optional<common::io::StagingDirectory> inline_graph;
 common::io::FileHandle pinned;
 if (s.graph.source_files().size() == 1) {
  pinned = common::io::FileHandle::open_nonblocking(s.admission->artifact_path());
  s.admission->file()->snapshot.RequireUnchanged(pinned.get(),s.admission->artifact_path());
  options.parser_input = fs::path("/proc/self/fd")/std::to_string(pinned.get());
 } else {
  inline_graph.emplace(fs::temp_directory_path()/"model.onnx",".",".inline-XXXXXX","stage admitted ONNX tensor bytes");
  options.parser_input = inline_graph->path()/"model.onnx";
  precision::stage_prepared_graph(s.graph,s.graph.source(),options.parser_input);
 }
 auto engine = std::make_shared<runtime::TensorRtEngine>(s.admission->artifact_path(),std::move(options));
 if (engine->cancelled()) throw ArtifactPublicationCancelled{};
 auto lane = runtime::make_runtime_backend({.kind=runtime::RuntimeBackendKind::TensorRt,.model_path=s.admission->artifact_path(),.device=device,.command_stream=stream,.prepared_engine=engine});
 auto actual = project_runtime_model(lane->model_info(),"tensorrt");
 actual.class_layout = s.classes;
 actual.output_contract = info.output_contract;
 apply_rfdetr_output_roles(actual,rfdetr_output_roles(info));
 static_cast<void>(validate_rfdetr_output_layout(actual));
 compare_bindings(info,actual,resolution);
 require_engine_bindings(actual,s.classes);
 actual.deployment = s.fact;
 timing.RequireUnchanged();
 if (accept) accept(lane,actual);
 if (verify) verify();
 RequireUnchanged(stop);
 if (output) {
  engine->Save(output->staged_artifact());
  RequireUnchanged(stop);
  output->Publish(ModelClassDescriptor{s.fact ? 2U : 1U,{},s.classes,rfdetr_output_roles(actual),actual.output_contract,s.fact},[&]{return stop.stop_requested();},[&]{timing.RequireUnchanged();if (verify) verify(); RequireUnchanged(stop);});
  if (published) published(destination);
 }
 return lane;
}
void build_tensorrt_engine(const BuildEngineRequest& request) {
 validate_build_engine_request(request);
 build_tensorrt_engine(request,{ml::cuda::current_torch_cuda_stream(request.device_id),true});
}
void build_tensorrt_engine(const BuildEngineRequest& request,runtime::BorrowedCommandStream stream,std::shared_ptr<const ClassArtifactAdmission> admission,
                           std::stop_token stop,const std::function<void(const fs::path&)>& published) {
 if (stop.stop_requested()) return;
 validate_build_engine_request(request);
 try {
  auto observed=ArtifactDestination::Observe(request.output_path, stop);
  const runtime::TensorRtTimingCache timing(request.timing_cache);
  auto proof=admit(request.onnx_path,request.class_layout_path,std::move(admission),stop);
  const std::optional<DeploymentBuild> build = request.as_supplied ? std::nullopt : std::optional{request.deployment};
  DeploymentGraph source(request.onnx_path,proof,build,stop,request.deployment.batch_size,request.deployment.maximum_batch_size);
  auto lane = source.Compile(fs::absolute(request.output_path),request.device_id,stream,request.resolution,timing,stop,published,{},{},std::move(observed));
  const auto status = lane->Close();
  if (status != runtime::kRuntimeSuccess) throw runtime::CudaOperationError(status,"RF-DETR TensorRT engine close");
 } catch (const ArtifactPublicationCancelled&) { if (!stop.stop_requested()) throw; }
}
} // namespace mmltk::backend::models::rfdetr

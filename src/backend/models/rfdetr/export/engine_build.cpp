module;
/// Selects the project ONNX types used during engine preparation.
#define ONNX_NAMESPACE mmltk_onnx
#include "calibration/calibration_reader.h"
#include "deployment_input.h"
#include "precision/precision_graph.h"
#include "precision/precision_graph_io.h"
#include "calibration/quantization_calibration.h"
#include "backend/ml/runtime/backend_factory.h"
#include "backend/ml/runtime/tensorrt_runtime.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "backend/models/rfdetr/core/artifact_publication.h"
#include "backend/models/rfdetr/core/class_artifact.h"
#include "backend/models/rfdetr/core/model_info.h"
#include "common/io/file_digest.h"
#include "common/io/file_memory.h"
#include "common/io/staging_directory.h"
#include <algorithm>
#include <array>
#include <limits>
#include <utility>
#include <stdexcept>
#include <exception>
#include <functional>
#include "backend/models/rfdetr/contract/prediction_limits.h"
#include <filesystem>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>
module mmltk.backend.models.rfdetr.model_export;
import mmltk.backend.ml.cuda.torch_scope;

namespace mmltk::backend::models::rfdetr {
/// Path and file operations for source and destination validation.
namespace fs = std::filesystem;
/// Inference backend, borrowed stream and TensorRT build interfaces.
namespace runtime = ml::runtime;

namespace {
/// Visits the admitted companion and descriptor digests in identity order.
void visit_descriptor_digests(const ClassArtifactAdmission& admission, const auto& visit) {
  visit(admission.companion_digest());
  visit(admission.descriptor_digest());
}

/// Converts a requested stop into publication cancellation.
void check_stop(std::stop_token stop) {
  if (stop.stop_requested())
    throw ArtifactPublicationCancelled{};
}

/// Creates source admission evidence or revalidates an existing proof against the selected artifact
/// and descriptor.
std::shared_ptr<const ClassArtifactAdmission> admit(const fs::path& path,
                                                    const fs::path& descriptor,
                                                    ArtifactEvidence& evidence,
                                                    std::stop_token stop) {
  if (!evidence.proof)
    evidence.proof =
        std::make_shared<const ClassArtifactAdmission>(path, descriptor, nullptr, stop);
  else {
    if (!evidence.BindSelection(path, descriptor, stop))
      throw std::invalid_argument("deployment input differs from admitted artifact");
    evidence.proof->RequireUnchanged(stop);
  }
  return evidence.proof;
}

/// Resolves admitted class layout against the graph's model metadata.
ModelInfo admitted_onnx_info(const precision::AdmittedGraph& graph,
                             const ClassArtifactAdmission& admission, std::stop_token stop) {
  auto info = graph.model_info();
  info.admit_layout(admission.Resolve(info.num_classes, info.class_layout, stop));
  return info;
}

/// Requires executable class semantics, FP16 or FP32 outputs and a query-by-class score plane
/// within the prediction budget.
void require_engine_bindings(const ModelInfo& info) {
  const ResolvedClassLayout layout(*info.class_layout);
  layout.require_execution();
  validate_rfdetr_output_contract(*info.output_contract, &layout);
  if (info.num_queries > std::numeric_limits<std::int32_t>::max() ||
      (info.outputs.front().dtype != "float16" && info.outputs.front().dtype != "float32"))
    throw std::invalid_argument("RF-DETR graph bindings exceed execution limits");
  static_cast<void>(checked_prediction_extent(info.num_queries, info.num_classes,
                                              kMaximumPredictionTensorBytes / sizeof(float)));
}
}  // namespace

/// Freezes deployment inputs and retains a single verified payload for export or compilation.
struct DeploymentGraph::State {
  /// Shared proof binding the graph to its class metadata.
  std::shared_ptr<const ClassArtifactAdmission> admission;
  /// Explicit deployment recipe, absent for as-supplied graph use.
  std::optional<DeploymentBuild> requested;
  /// Resolved precision and batch profile used for admission.
  DeploymentBuild effective;
  /// Workflow settings retained across graph preparation and publication.
  DeploymentGraphOptions options;
  /// Admitted ONNX graph and its original source files.
  std::optional<precision::AdmittedGraph> graph;
  /// Structural INT8 decisions and working graph for mixed precision.
  std::optional<precision::MixedGraphPlan> plan;
  /// Reader retaining the admitted measurement samples.
  std::optional<precision::CalibrationReader> calibration;
  /// Resolved model geometry and executable output information.
  ModelInfo info;
  /// Deployment metadata derived from the source or selected recipe.
  std::optional<DeploymentArtifactFact> fact;
  /// Protected input paths checked against outputs and timing cache destinations.
  std::vector<fs::path> inputs;
  /// Source proof and change checks used throughout the operation.
  ArtifactEvidence sources;
  /// Memoized deployment identity returned after revalidation.
  std::optional<std::string> key;

  /// Pins a prepared graph with the metadata required to verify its reuse.
  struct Prepared {
    /// Open descriptor preserving the prepared payload.
    common::io::FileHandle file;
    /// Original file observation used to detect subsequent mutation.
    common::io::FileSnapshot snapshot;
    /// Device associated with calibrated graph preparation.
    std::optional<int> calibration_device;
    /// Optional content digest of the prepared payload.
    std::optional<common::io::Sha256Digest> digest{};
  };

  /// Retained preparation shared by publication and engine compilation.
  std::optional<Prepared> prepared;

  /// Admits the selected graph, resolves class metadata and registers every protected source,
  /// including calibration files.
  State(const fs::path& path, ArtifactEvidence evidence, std::optional<DeploymentBuild> build,
        std::stop_token stop, DeploymentGraphOptions selection)
      : admission(admit(path, evidence.proof ? evidence.proof->descriptor_path() : fs::path{},
                        evidence, stop)),
        requested(build),
        effective(build.value_or(DeploymentBuild{
          DeploymentPrecision::Float32, selection.optimum, {}, selection.maximum})),
        options(std::move(selection)),
        graph(precision::open_graph(path, effective, admission->output_roles(),
                                    admission->output_contract(), options.selected_training_split,
                                    !build, admission->deployment())),
        info(admitted_onnx_info(*graph, *admission, stop)),
        fact(info.deployment) {
    if (requested) {
      check_stop(stop);
      if (requested->precision == DeploymentPrecision::MixedInt8Float16) {
        plan.emplace(precision::plan_mixed_graph(*graph, stop));
        calibration.emplace(
            graph->input(), stop, options.calibration_device,
            reinterpret_cast<cudaStream_t>(options.calibration_stream.native_handle));
        fact = calibration->deployment_fact(stop);
        inputs.push_back(calibration->input().calibration->path);
        for (const auto& [name, _] : calibration->source_files())
          inputs.push_back(name);
      } else {
        if (requested->precision == DeploymentPrecision::Float32)
          precision::check_graph_input(graph->source(), graph->input(), false);
        fact = DeploymentArtifactFact{1, requested->precision, std::string(kDeploymentRecipe)};
      }
    }
    for (const auto& [name, _] : graph->source_files())
      inputs.push_back(name);
    inputs.append_range(
        class_artifact_paths(admission->artifact_path(), admission->descriptor_path()));
    if (options.trace_source)
      inputs.append_range(class_artifact_paths(options.trace_source->artifact_path(),
                                               options.trace_source->descriptor_path()));
    evidence.RetainOnnxFiles(graph->source_files(), info.deployment);
    if (calibration)
      evidence.RetainSource({{}, [verify = calibration->source_verifier()](std::stop_token token) {
                               try {
                                 verify(token);
                               } catch (const precision::CalibrationCancelled&) {
                                 throw ArtifactPublicationCancelled{};
                               }
                             }});
    if (options.trace_source) {
      sources.proof = options.trace_source;
      sources.RetainSource(std::move(evidence));
    } else
      sources = std::move(evidence);
  }
};

DeploymentGraph::DeploymentGraph(const fs::path& path, ArtifactEvidence selection,
                                 std::optional<DeploymentBuild> build, std::stop_token stop,
                                 DeploymentGraphOptions options) try
    : state_(std::make_unique<State>(path, std::move(selection), std::move(build), stop,
                                     std::move(options))) {
} catch (const precision::CalibrationCancelled&) {
  throw ArtifactPublicationCancelled{};
}

std::unique_ptr<DeploymentGraph> DeploymentGraph::FromModel(const ExportOnnxRequest& request,
                                                            ArtifactEvidence selected,
                                                            runtime::BorrowedCommandStream stream,
                                                            std::stop_token stop,
                                                            const fs::path& training_split) {
  validate_export_onnx_source(request);
  check_stop(stop);
  const auto& path = request.weights_path.empty() ? request.onnx_path : request.weights_path;
  admit(path, request.class_layout_path, selected, stop);
  selected.RequireNamedSourcesUnchanged(stop);
  std::shared_ptr<common::io::StagingDirectory> trace;
  DeploymentGraphOptions options{.simplify = request.simplify,
                                 .selected_training_split = training_split,
                                 .calibration_device = request.device_id,
                                 .calibration_stream = stream};
  fs::path graph_path = path;
  if (!request.weights_path.empty()) {
    trace = std::make_shared<common::io::StagingDirectory>(fs::temp_directory_path() / "model.onnx",
                                                           ".", ".trace-XXXXXX",
                                                           "stage selected deployment weights");
    auto baseline = request;
    graph_path = baseline.output_path = trace->path() / "model.onnx";
    baseline.deployment = {.precision = DeploymentPrecision::Float32,
                           .batch_size = request.deployment.batch_size};
    ExportOnnxSession session;
    try {
      session.Run(baseline, stream, stop, {}, selected.proof);
    } catch (...) {
      retire_failed_artifact(std::current_exception(), [&] {
        if (const auto status = session.Close(); status != kModelExportSuccess)
          throw runtime::CudaOperationError(status, "retire failed deployment trace");
      });
    }
    if (const auto status = session.Close(); status != kModelExportSuccess)
      throw runtime::CudaOperationError(status, "retire deployment trace");
    check_stop(stop);
    options.trace_source = std::move(selected.proof);
    options.simplify = false;
    // The verifier outlives this builder on installed and cloned inference lanes.
    selected.verify_sources = [verify = std::move(selected.verify_sources),
                               trace = std::move(trace)](std::stop_token token) {
      if (verify)
        verify(token);
    };
  }
  auto graph = std::make_unique<DeploymentGraph>(graph_path, std::move(selected),
                                                 request.deployment, stop, std::move(options));
  graph->RequireUnchanged(stop);
  return graph;
}

DeploymentGraph::~DeploymentGraph() = default;

void DeploymentGraph::RequireEngineResolution(int resolution) const {
  const auto& info = state_->info;
  require_engine_bindings(info);
  if (info.input.shape.size() != 4 || info.input.shape[2] <= 0 ||
      info.input.shape[2] != info.input.shape[3] ||
      (resolution && info.input.shape[2] != resolution))
    throw std::invalid_argument("RF-DETR engine resolution disagrees with the requested model");
}

InspectedOnnxArtifact inspect_onnx_artifact(std::shared_ptr<const ClassArtifactAdmission> admission,
                                            std::stop_token stop, bool retain_parser_input) {
  admission->RequireUnchanged(stop);
  auto graph = precision::open_source_graph(admission->artifact_path(), admission->output_roles(),
                                            admission->output_contract(), admission->deployment(),
                                            nullptr, false, {}, retain_parser_input);
  auto info = admitted_onnx_info(graph, *admission, stop);
  std::shared_ptr<std::string> parser_input;
  if (retain_parser_input) {
    check_stop(stop);
    parser_input = std::make_shared<std::string>();
    if (!graph.source().SerializeToString(parser_input.get()))
      throw std::runtime_error("serialize admitted ONNX runtime input");
  }
  ArtifactEvidence inspected{std::move(admission)};
  inspected.RetainOnnxFiles(graph.source_files(), info.deployment);
  inspected.RequireNamedSourcesUnchanged(stop);
  return {std::move(parser_input), std::move(info), std::move(inspected)};
}

void DeploymentGraph::RequireUnchanged(std::stop_token stop) const {
  state_->sources.RequireNamedSourcesUnchanged(stop);
  if (state_->calibration) {
    try {
      state_->calibration->require_live_admission(stop);
    } catch (const precision::CalibrationCancelled&) {
      throw ArtifactPublicationCancelled{};
    }
  }
  if (const auto& payload = state_->prepared;
      payload && common::io::FileSnapshot::Read(payload->file.get()) != payload->snapshot)
    throw std::runtime_error("prepared ONNX payload changed since verification");
}

const ArtifactEvidence& DeploymentGraph::SourceEvidence() const {
  return state_->sources;
}

void DeploymentGraph::RequireDestinations(std::span<const fs::path> outputs,
                                          const runtime::TensorRtTimingCache& timing,
                                          std::span<const fs::path> extra) const {
  auto sources = state_->inputs;
  sources.append_range(extra);
  timing.RequireUnchanged();
  require_distinct_artifact_paths(sources, outputs, timing.paths());
}

std::string DeploymentGraph::identity(std::stop_token stop) {
  auto& s = *state_;
  RequireUnchanged(stop);
  if (s.key)
    return *s.key;
  common::io::Sha256Hasher hash;
  const auto append = [&](std::string_view field) {
    const std::uint64_t bytes = field.size();
    hash.Update({reinterpret_cast<const std::uint8_t*>(&bytes), sizeof(bytes)});
    hash.Update({reinterpret_cast<const std::uint8_t*>(field.data()), field.size()});
  };
  append(kDeploymentRecipe);
  hash.Update(s.admission->file()->sha256);
  visit_descriptor_digests(*s.admission, [&](const auto& digest) {
    append(digest ? common::io::sha256_hex(*digest) : "");
  });
  const auto primary = common::io::resolved_file_entry(s.admission->artifact_path());
  for (const auto& [path, snapshot] : s.graph->source_files()) {
    if (common::io::resolved_file_entry(path) == primary)
      continue;
    append(path.lexically_relative(s.admission->artifact_path().parent_path()).string());
    const auto digest =
        common::io::try_file_digests(path, false, [&] { return stop.stop_requested(); });
    if (!digest)
      throw ArtifactPublicationCancelled{};
    if (digest->snapshot != snapshot)
      throw std::runtime_error("ONNX sidecar changed while hashing: " + path.string());
    hash.Update(digest->sha256);
  }
  append(s.requested ? "prepare" : "as-supplied");
  // Native half-precision attention now preserves FP32 accumulation. Retire only
  // prepared cache entries; furnished artifacts retain their declared semantics.
  if (s.requested && s.effective.precision != DeploymentPrecision::Float32 &&
      precision::native_trace(s.graph->source()))
    append("native-sdpa-fp32-accumulation-v1");
  append(s.fact ? encode_deployment_fact(*s.fact) : "");
  append(std::to_string(s.info.input.shape.front()));
  append(std::to_string(s.effective.batch_size));
  append(std::to_string(s.effective.maximum_batch_size));
  RequireUnchanged(stop);
  s.key = common::io::sha256_hex(hash.Finish());
  return *s.key;
}

void DeploymentGraph::Prepare(int device, runtime::BorrowedCommandStream stream,
                              std::stop_token stop) {
  auto& s = *state_;
  if (s.calibration && s.options.calibration_device && *s.options.calibration_device != device)
    throw std::invalid_argument("mixed ONNX preparation requires the admitted calibration device");
  if (s.prepared) {
    if (s.prepared->calibration_device && *s.prepared->calibration_device != device)
      throw std::invalid_argument(
          "prepared mixed ONNX generation belongs to a different calibration device");
    return;
  }
  // Cache identity uses the original admission, including every external tensor.
  const auto graph_identity = identity(stop);
  mmltk_onnx::ModelProto model;
  if (s.calibration) {
    try {
      // A failed attempt may have retired its working plan. Rebuild it from the immutable source.
      if (!s.plan)
        s.plan.emplace(precision::plan_mixed_graph(*s.graph, stop));
      auto working = std::exchange(s.plan, std::nullopt);
      model =
          precision::prepare_mixed_graph(*s.graph, std::move(*working), *s.calibration, device,
                                         reinterpret_cast<cudaStream_t>(stream.native_handle), stop)
              .model;
    } catch (const precision::CalibrationCancelled&) {
      throw ArtifactPublicationCancelled{};
    }
  } else {
    model = s.graph->source();
    if (s.requested)
      precision::prepare_deployment_graph(model, s.graph->input(), s.effective.precision);
  }
  if (s.options.simplify)
    precision::simplify_graph(model);
  auto published_fact = s.fact;
  if (s.requested) {
    common::io::Sha256Hasher digest;
    digest.Update(
        {reinterpret_cast<const std::uint8_t*>(graph_identity.data()), graph_identity.size()});
    if (const auto& trace = s.options.trace_source) {
      digest.Update(trace->file()->sha256);
      visit_descriptor_digests(*trace, [&](const auto& descriptor) {
        const std::array<std::uint8_t, 1> present{
          static_cast<std::uint8_t>(descriptor.has_value())};
        digest.Update(present);
        if (descriptor)
          digest.Update(*descriptor);
      });
    }
    published_fact->source_sha256 = common::io::sha256_hex(digest.Finish());
  }
  if (published_fact)
    precision::set_deployment_fact(model, *published_fact);
  auto candidate = precision::stage_prepared_graph(*s.graph, model);
  require_deployment_output_batch(candidate.model, s.effective.maximum_batch_size);
  RequireUnchanged(stop);
  candidate.model.admit_layout(*s.info.class_layout);
  s.info = std::move(candidate.model);
  s.prepared.emplace(std::move(candidate.file), candidate.snapshot,
                     s.calibration ? std::optional{device} : std::nullopt);
  s.graph.reset();
  s.calibration.reset();
}

const ModelInfo& DeploymentGraph::prepared_model() const {
  if (!state_->prepared)
    throw std::logic_error("deployment graph has not been prepared");
  return state_->info;
}

void DeploymentGraph::Publish(const fs::path& destination, int device,
                              runtime::BorrowedCommandStream stream, std::stop_token stop,
                              const std::function<void()>& verify,
                              std::optional<ArtifactDestination> observed,
                              ClassArtifactPublication::InstalledBundle* installed) {
  auto& s = *state_;
  RequireUnchanged(stop);
  RequireDestinations(std::array{destination});
  ClassArtifactPublication output(destination, s.admission->descriptor_path(), std::move(observed),
                                  stop);
  Prepare(device, stream, stop);
  const auto& info = s.info;
  const auto payload = precision::onnx_parser_path(s.prepared->file);
  // A receipt certifies the named copy. Authenticate it against the private
  // generation once, before publication, including when there is no companion.
  if (installed && !s.prepared->digest) {
    s.prepared->digest =
        common::io::try_sha256_file(payload, [&] { return stop.stop_requested(); });
    if (!s.prepared->digest)
      throw ArtifactPublicationCancelled{};
  }
  fs::copy_file(payload, output.staged_artifact());
  std::optional<ModelClassDescriptor> descriptor;
  if (s.admission->companion_digest() || s.admission->descriptor_digest())
    descriptor = info.descriptor();
  RequireUnchanged(stop);
  output.Publish(
      std::move(descriptor), [&] { return stop.stop_requested(); },
      [&] {
        if (verify)
          verify();
        RequireUnchanged(stop);
      },
      installed, installed ? &*s.prepared->digest : nullptr);
}

std::shared_ptr<runtime::RuntimeBackend> DeploymentGraph::Compile(
    const fs::path& destination, int device, runtime::BorrowedCommandStream stream, int resolution,
    const runtime::TensorRtTimingCache& timing, std::stop_token stop,
    const std::function<void(const fs::path&)>& published,
    const std::function<void(const std::shared_ptr<runtime::RuntimeBackend>&, const ModelInfo&)>&
        accept,
    const std::function<void()>& verify, std::optional<ArtifactDestination> observed,
    std::shared_ptr<const ClassArtifactAdmission>* installed) {
  auto& s = *state_;
  if (!observed && !destination.empty())
    observed = ArtifactDestination::Observe(destination, stop);
  RequireEngineResolution(resolution);
  if (!stream)
    throw std::invalid_argument("RF-DETR build command stream is invalid");
  RequireUnchanged(stop);
  RequireDestinations(std::array{destination}, timing);
  std::optional<ClassArtifactPublication> output;
  if (!destination.empty())
    output.emplace(destination, s.admission->descriptor_path(), std::move(observed), stop);
  runtime::TensorRtEngineOptions options;
  options.device = device;
  options.allow_tf32 = false;
  options.allow_fp16 = false;
  options.workspace_bytes.reset();
  options.profiling_verbosity = runtime::TensorRtProfilingVerbosity::Detailed;
  options.timing_cache = timing;
  options.stop = stop;
  options.continue_build = [&] {
    return !stop.stop_requested();
  };
  common::io::FileHandle pinned;
  if (s.prepared || s.requested || s.options.simplify || s.graph->source_files().size() != 1) {
    Prepare(device, stream, stop);
    if (verify)
      verify();
    RequireUnchanged(stop);
    options.parser_input = precision::onnx_parser_path(s.prepared->file);
  } else {
    pinned = common::io::FileHandle::open_nonblocking(s.admission->artifact_path());
    s.admission->file()->snapshot.RequireUnchanged(pinned.get(), s.admission->artifact_path());
    options.parser_input = precision::onnx_parser_path(pinned);
  }
  const auto& info = s.info;
  if (info.input.shape.front() < 0) {
    auto minimum = info.input.shape, optimum = minimum, maximum = minimum;
    minimum[0] = 1;
    optimum[0] = s.effective.batch_size;
    maximum[0] = s.effective.maximum_batch_size;
    options.optimization_profiles.push_back({info.input.name, minimum, optimum, maximum});
  }
  const auto& selected_path = s.sources.proof->artifact_path();
  auto engine = std::make_shared<runtime::TensorRtEngine>(selected_path, std::move(options));
  if (engine->cancelled())
    throw ArtifactPublicationCancelled{};
  auto lane = runtime::make_runtime_backend({.kind = runtime::RuntimeBackendKind::TensorRt,
                                             .model_path = selected_path,
                                             .device = device,
                                             .command_stream = stream,
                                             .prepared_engine = engine});
  try {
    auto actual = bind_runtime_model(lane->model_info(), "tensorrt", info);
    require_deployment_output_batch(actual, s.effective.maximum_batch_size);
    require_engine_bindings(actual);
    timing.RequireUnchanged();
    if (accept)
      accept(lane, actual);
    if (verify)
      verify();
    RequireUnchanged(stop);
    if (output) {
      engine->Save(output->staged_artifact());
      RequireUnchanged(stop);
      ClassArtifactPublication::InstalledBundle bundle;
      output->Publish(
          actual.descriptor(), [&] { return stop.stop_requested(); },
          [&] {
            timing.RequireUnchanged();
            if (verify)
              verify();
            RequireUnchanged(stop);
          },
          installed ? &bundle : nullptr);
      if (published)
        published(destination);
      if (installed)
        *installed = std::move(bundle).Admit(destination, stop);
    }
  } catch (...) {
    retire_failed_artifact(std::current_exception(), [&] {
      if (const auto status = lane->Close(); status != runtime::kRuntimeSuccess)
        throw runtime::CudaOperationError(status, "retire refused RF-DETR engine");
    });
  }
  return lane;
}

void build_tensorrt_engine(const BuildEngineRequest& request) {
  validate_build_engine_request(request);
  build_tensorrt_engine(request, {ml::cuda::current_torch_cuda_stream(request.device_id), true});
}

void build_tensorrt_engine(const BuildEngineRequest& request, runtime::BorrowedCommandStream stream,
                           std::shared_ptr<const ClassArtifactAdmission> admission,
                           std::stop_token stop,
                           const std::function<void(const fs::path&)>& published) {
  if (stop.stop_requested())
    return;
  validate_build_engine_request(request);
  try {
    auto observed = ArtifactDestination::Observe(request.output_path, stop);
    const runtime::TensorRtTimingCache timing(request.timing_cache);
    ArtifactEvidence selected{std::move(admission)};
    admit(request.onnx_path, request.class_layout_path, selected, stop);
    const std::optional<DeploymentBuild> build =
        request.as_supplied ? std::nullopt : std::optional{request.deployment};
    DeploymentGraph source(request.onnx_path, std::move(selected), build, stop,
                           {.optimum = request.deployment.batch_size,
                            .maximum = request.deployment.maximum_batch_size,
                            .calibration_device = request.device_id,
                            .calibration_stream = stream});
    auto lane =
        source.Compile(fs::absolute(request.output_path), request.device_id, stream,
                       request.resolution, timing, stop, published, {}, {}, std::move(observed));
    const auto status = lane->Close();
    if (status != runtime::kRuntimeSuccess)
      throw runtime::CudaOperationError(status, "RF-DETR TensorRT engine close");
  } catch (const ArtifactPublicationCancelled&) {
    if (!stop.stop_requested())
      throw;
  }
}
}  // namespace mmltk::backend::models::rfdetr

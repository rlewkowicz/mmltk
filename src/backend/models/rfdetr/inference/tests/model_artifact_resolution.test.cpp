#include "backend/models/rfdetr/inference/prediction_delivery.h"
#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <stdexcept>
#include <memory>
#include <type_traits>
#include <utility>
#include "backend/ml/runtime/analysis_provider.h"
#include "backend/models/rfdetr/inference/evaluation.h"
#include "backend/models/rfdetr/inference/validate.h"
import mmltk.backend.models.rfdetr.inference.analysis_provider;
import mmltk.backend.models.rfdetr.inference.prediction;
import mmltk.backend.models.rfdetr.inference.runtime_backend;
namespace rfdetr = mmltk::backend::models::rfdetr;
static_assert(std::is_same_v<decltype(rfdetr::MakeRfdetrAnalysisProvider(
                                 std::declval<const rfdetr::RfdetrRuntimeBackendOptions&>())),
                             std::shared_ptr<mmltk::backend::ml::runtime::AnalysisProvider>>);

TEST_CASE("inference owns ONNX and TensorRT artifact selection",
          "[model][rfdetr][artifact_resolution]") {
  rfdetr::ModelArtifactRequest onnx;
  onnx.onnx_path = "/tmp/rf-detr-nano.onnx";
  const auto resolved_onnx = rfdetr::resolve_inference_artifact(onnx, {});
  REQUIRE(resolved_onnx.kind == rfdetr::InferenceArtifactKind::Onnx);
  REQUIRE(resolved_onnx.backend_name() == "onnx");
  rfdetr::ModelArtifactRequest engine;
  engine.tensorrt_path = "/tmp/rf-detr-nano.engine";
  const auto resolved_engine = rfdetr::resolve_inference_artifact(engine, {});
  REQUIRE(resolved_engine.kind == rfdetr::InferenceArtifactKind::TensorRt);
  REQUIRE_FALSE(resolved_engine.build_source);
  const auto described = rfdetr::describe_inference_artifact(onnx, resolved_onnx, 384U);
  REQUIRE(described.config.preset_name == "rf-detr-nano");
  REQUIRE(described.automatic_num_queries_cap == described.config.num_queries);
}

TEST_CASE("inference rejects ambiguous model artifact authority",
          "[model][rfdetr][artifact_resolution]") {
  rfdetr::ModelArtifactRequest ambiguous;
  ambiguous.onnx_path = "/tmp/rf-detr-nano.onnx";
  ambiguous.tensorrt_path = "/tmp/rf-detr-nano.engine";
  const auto onnx =
      rfdetr::resolve_inference_artifact(ambiguous, rfdetr::InferenceArtifactKind::Onnx);
  REQUIRE(onnx.kind == rfdetr::InferenceArtifactKind::Onnx);
  REQUIRE(onnx.path.filename() == "rf-detr-nano.onnx");
  const auto tensorrt =
      rfdetr::resolve_inference_artifact(ambiguous, rfdetr::InferenceArtifactKind::TensorRt);
  REQUIRE(tensorrt.kind == rfdetr::InferenceArtifactKind::TensorRt);
  REQUIRE(tensorrt.path.filename() == "rf-detr-nano.engine");
  REQUIRE_FALSE(tensorrt.build_source);
  ambiguous.weights_path = "/tmp/rf-detr-nano.pt";
  const auto graph = rfdetr::resolve_inference_artifact(
      ambiguous, rfdetr::InferenceArtifactKind::Onnx, rfdetr::DeploymentBuild{});
  CHECK(graph.input_kind() == rfdetr::InferenceArtifactKind::Onnx);
  CHECK(graph.path == ambiguous.onnx_path);
  const auto engine = rfdetr::resolve_inference_artifact(
      ambiguous, rfdetr::InferenceArtifactKind::TensorRt, rfdetr::DeploymentBuild{});
  CHECK(engine.input_kind() == rfdetr::InferenceArtifactKind::TensorRt);
  CHECK(engine.path == ambiguous.tensorrt_path);
  ambiguous.tensorrt_path.clear();
  const auto compiled =
      rfdetr::resolve_inference_artifact(ambiguous, rfdetr::InferenceArtifactKind::TensorRt);
  REQUIRE(compiled.build_source == rfdetr::InferenceArtifactKind::Onnx);
  CHECK(compiled.path == ambiguous.onnx_path);
  REQUIRE_THROWS_AS(rfdetr::resolve_inference_artifact(ambiguous, {}), std::invalid_argument);
}

TEST_CASE(
    "Explicit floating graph execution distinguishes selected weights from the installed backend",
    "[rfdetr][inference][deployment]") {
  namespace rf = mmltk::backend::models::rfdetr;
  rf::ModelArtifactRequest request;
  request.weights_path = "fixture.pt";
  for (const auto backend : {"onnx", "trt", "auto"}) {
    const auto selected = rf::resolve_inference_artifact(
        request, rf::parse_inference_backend(backend), rf::DeploymentBuild{});
    CHECK(selected.input_kind() == rf::InferenceArtifactKind::Weights);
    CHECK(selected.kind == (std::string_view(backend) == "onnx"
                                ? rf::InferenceArtifactKind::Onnx
                                : rf::InferenceArtifactKind::TensorRt));
    CHECK(rf::select_inference_artifact(request, selected).weights_path == selected.path);
  }
  CHECK_THROWS(rf::resolve_inference_artifact(request, rf::parse_inference_backend("native"),
                                              rf::DeploymentBuild{}));
}

TEST_CASE("Validation order preserves its canonical spellings independently of inference aliases",
          "[rfdetr][inference][artifact_resolution]") {
  using enum rfdetr::InferenceArtifactKind;
  CHECK(rfdetr::parse_evaluation_order("tensorrt,weights,onnx") ==
        std::vector{TensorRt, Weights, Onnx});
  CHECK(rfdetr::parse_evaluation_order("onnx,") == std::vector{Onnx});
  for (const auto spelling :
       {"", ",", "onnx,,weights", "onnx, onnx", "onnx,onnx", "native", "trt", "auto", "ONNX"})
    CHECK_THROWS_AS(rfdetr::parse_evaluation_order(spelling), std::invalid_argument);
  CHECK(rfdetr::parse_inference_backend("NATIVE") == Weights);
  CHECK(rfdetr::parse_inference_backend("TrT") == TensorRt);
  CHECK_FALSE(rfdetr::parse_inference_backend("AUTO"));
}

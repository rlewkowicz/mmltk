#pragma once
#include "precision/quantization_plan.h"
#include <cuda_runtime_api.h>
#include <onnx/onnx_pb.h>
#include <cstddef>
#include <functional>
#include <map>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

namespace mmltk::backend::models::rfdetr::precision {
class AdmittedGraph;
class CalibrationReader;
/// Ordered target names paired with measured per-channel values.
using ChannelStatistics = std::vector<std::pair<std::string, std::vector<double>>>;

/// Collects all numerical measurements needed to reproduce a mixed-precision graph.
struct CalibrationStatistics {
  /// Accepted channel scales in normalization target order.
  ChannelStatistics smoothing;
  /// Peak magnitude indexed by measured activation name.
  std::map<std::string, double> ranges;
  /// Output-channel corrections in bias addition order.
  ChannelStatistics bias_shifts;
};

/// Returns the deployment graph together with its calibration evidence.
struct MixedGraph {
  /// Checked mixed INT8 and FP16 model ready for deployment.
  mmltk_onnx::ModelProto model;
  /// Measurements used to derive the emitted graph.
  CalibrationStatistics statistics;
};
/// Identifies the active measurement stage for progress reporting.
enum class CalibrationPass {
  /// Balances normalization outputs against projection weights.
  Smoothing,
  /// Measures the activation peaks used for INT8 steps.
  Ranges,
  /// Measures quantization error for selected bias corrections.
  Biases
};
/// Receives the pass, processed real images and selected image count.
using CalibrationProgress = std::function<void(CalibrationPass, std::size_t, std::size_t)>;

/// Couples the measurement graph to its structural quantization decisions.
struct MixedGraphPlan {
  /// Floating graph prepared for probe insertion.
  mmltk_onnx::ModelProto calibration;
  /// Selected activations, weight axes, smoothing targets and bias additions.
  Int8Plan plan;
};

/// Prepares calibration geometry and selects INT8 targets after verifying admitted sources.
MixedGraphPlan plan_mixed_graph(const AdmittedGraph&, std::stop_token = {});
/// Replays measured statistics on a fresh deployment graph and validates the resulting model
/// independently of the measurement provider.
mmltk_onnx::ModelProto apply_mixed_calibration(const AdmittedGraph&, const Int8Plan&,
                                               const CalibrationStatistics&, std::stop_token = {});
/// Checks reader agreement, measures on the borrowed device stream and returns a validated mixed
/// graph with statistics.
MixedGraph prepare_mixed_graph(const AdmittedGraph& source, MixedGraphPlan working,
                               CalibrationReader& reader, int device, cudaStream_t stream,
                               std::stop_token stop = {}, const CalibrationProgress& progress = {});
}  // namespace mmltk::backend::models::rfdetr::precision

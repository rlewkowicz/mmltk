#pragma once
#include "quantization_plan.h"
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
using ChannelStatistics = std::vector<std::pair<std::string, std::vector<double>>>;
struct CalibrationStatistics {
 // Measured norms and bias Adds retain the order of their structural targets.
 ChannelStatistics smoothing;
 std::map<std::string, double> ranges;
 ChannelStatistics bias_shifts;
};
struct MixedGraph {
 mmltk_onnx::ModelProto model;
 CalibrationStatistics statistics;
};
enum class CalibrationPass { Smoothing, Ranges, Biases };
using CalibrationProgress = std::function<void(CalibrationPass, std::size_t, std::size_t)>;
struct MixedGraphPlan {
 mmltk_onnx::ModelProto calibration;
 Int8Plan plan;
};
MixedGraphPlan plan_mixed_graph(const AdmittedGraph&, std::stop_token = {});
// Deterministic graph emission from a measured calibration, independent of
// which numerical execution provider produced those floating statistics.
mmltk_onnx::ModelProto apply_mixed_calibration(const AdmittedGraph&, const Int8Plan&, const CalibrationStatistics&, std::stop_token = {});
// A worker borrows the selected device's stream through completion.
MixedGraph prepare_mixed_graph(
 const AdmittedGraph& source, MixedGraphPlan working, CalibrationReader& reader, int device, cudaStream_t stream, std::stop_token stop = {}, const CalibrationProgress& progress = {});
}  // namespace mmltk::backend::models::rfdetr::precision

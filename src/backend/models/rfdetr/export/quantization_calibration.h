#pragma once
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
using ChannelStatistics = std::vector<std::pair<std::string,std::vector<double>>>;
struct CalibrationStatistics {
 // Measured norms and bias Adds retain the order of their structural targets.
 ChannelStatistics smoothing;
 std::map<std::string,double> ranges;
 ChannelStatistics bias_shifts;
};
struct MixedGraph {
 mmltk_onnx::ModelProto model;
 CalibrationStatistics statistics;
};
enum class CalibrationPass { Smoothing, Ranges, Biases };
using CalibrationProgress = std::function<void(CalibrationPass,std::size_t,std::size_t)>;
// A worker borrows the selected device's stream through completion.
MixedGraph prepare_mixed_graph(const AdmittedGraph& source, CalibrationReader& reader, int device, cudaStream_t stream, std::stop_token stop = {}, const CalibrationProgress& progress = {});
}

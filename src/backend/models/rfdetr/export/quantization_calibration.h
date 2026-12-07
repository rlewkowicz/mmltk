#pragma once
#include "calibration_reader.h"
#include "onnx_graph.h"
#include "precision_graph_io.h"
#include <cuda_runtime_api.h>
#include <map>
#include <functional>
#include <stop_token>

namespace mmltk::backend::models::rfdetr::precision {
struct CalibrationStatistics {
 std::map<std::string,std::vector<double>> smoothing, bias_shifts;
 std::map<std::string,double> ranges;
};
struct MixedGraph {
 Model model;
 CalibrationStatistics statistics;
};
enum class CalibrationPass { Smoothing, Ranges, Biases };
using CalibrationProgress = std::function<void(CalibrationPass,std::size_t,std::size_t)>;
// A worker borrows the selected device's stream through completion.
MixedGraph prepare_mixed_graph(const AdmittedGraph& source, CalibrationReader& reader, int device, cudaStream_t stream, std::stop_token stop = {}, const CalibrationProgress& progress = {});
}

#pragma once
#include "src/backend/models/rfdetr/contract/model_topology.h"
#include <cstdint>
#include <span>
#include <string>
#include <vector>
namespace mmltk_onnx {
class ModelProto;
}
namespace mmltk::backend::models::rfdetr::precision {
// All identities are serialized names, in original graph order.
struct PlannedWeight {
 std::string node, tensor;
 int axis;
};
struct ActivationSlot {
 std::string node;
 int slot;
 std::string tensor;
};
struct SmoothingReader {
 std::string node;
 std::int64_t columns;
};
struct SmoothingNorm {
 std::string node, output;
 std::int64_t channels;
 std::vector<SmoothingReader> readers;
};
struct MlpBias {
 std::string add;
 int slot;
 std::string projection;
 std::int64_t input_channels, output_channels;
};
class Int8Plan final {
public:
 [[nodiscard]] std::span<const PlannedWeight> weighted() const noexcept { return weights_; }
 [[nodiscard]] std::span<const ActivationSlot> activations() const noexcept { return slots_; }
 [[nodiscard]] std::span<const SmoothingNorm> smoothing() const noexcept { return smoothing_; }
 [[nodiscard]] std::span<const MlpBias> biases() const noexcept { return biases_; }

private:
 Int8Plan() = default;
 friend Int8Plan plan_int8(const mmltk_onnx::ModelProto&, ModelTask);
 std::vector<PlannedWeight> weights_;
 std::vector<ActivationSlot> slots_;
 std::vector<SmoothingNorm> smoothing_;
 std::vector<MlpBias> biases_;
};
Int8Plan plan_int8(const mmltk_onnx::ModelProto& calibration, ModelTask task);
}  // namespace mmltk::backend::models::rfdetr::precision

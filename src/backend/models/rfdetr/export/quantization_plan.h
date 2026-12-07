#pragma once
#include <span>
#include <string>
#include <vector>

namespace mmltk_onnx { class ModelProto; }

namespace mmltk::backend::models::rfdetr::precision {
// All identities are serialized names, in original graph order.
struct PlannedWeight { std::string node, tensor; int axis; };
struct ActivationSlot { std::string node; int slot; std::string tensor; };
class Int8Plan final {
public:
 [[nodiscard]] std::span<const PlannedWeight> weighted() const noexcept { return weights_; }
 [[nodiscard]] std::span<const ActivationSlot> activations() const noexcept { return slots_; }
private:
 Int8Plan() = default;
 friend Int8Plan plan_int8(const mmltk_onnx::ModelProto&);
 std::vector<PlannedWeight> weights_;
 std::vector<ActivationSlot> slots_;
};
Int8Plan plan_int8(const mmltk_onnx::ModelProto& calibration);
}  // namespace mmltk::backend::models::rfdetr::precision

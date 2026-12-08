module;
#include <ATen/core/jit_type.h>
#include <ATen/core/grad_mode.h>
#include <ATen/Context.h>
#include <ATen/ops/_upsample_bicubic2d_aa.h>
#include <ATen/ops/scalar_tensor.h>
#include <ATen/ops/tensor.h>
#include <c10/core/SymInt.h>
#include <torch/csrc/jit/ir/constants.h>
#include <torch/csrc/jit/ir/ir.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <format>
#include <limits>
#include <map>
#include <numbers>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "src/backend/ml/cuda/tensor_readback.h"
module mmltk.backend.models.rfdetr.model_export.onnx_lowering;
namespace mmltk::backend::models::rfdetr {
int native_onnx_tensor_data_type(at::ScalarType scalar_type);
namespace {
struct LoweringContext {
 torch::jit::Graph* graph = nullptr;
 const void* initializer_context = nullptr;
 OnnxInitializerLookup find_initializer = nullptr;
 const std::unordered_map<const torch::jit::Value*, at::Tensor>* staged_initializers = nullptr;
};
thread_local const LoweringContext* g_current_lowering_context = nullptr;
class LoweringContextScope {
public:
 explicit LoweringContextScope(const LoweringContext& context) : previous_(g_current_lowering_context) { g_current_lowering_context = &context; }
 ~LoweringContextScope() { g_current_lowering_context = previous_; }

private:
 const LoweringContext* previous_ = nullptr;
};
constexpr int kOnnxTensorProtoFloat = 1;
constexpr int kOnnxTensorProtoUint8 = 2;
constexpr int kOnnxTensorProtoInt8 = 3;
constexpr int kOnnxTensorProtoInt16 = 5;
constexpr int kOnnxTensorProtoInt32 = 6;
constexpr int kOnnxTensorProtoInt64 = 7;
constexpr int kOnnxTensorProtoBool = 9;
constexpr int kOnnxTensorProtoFloat16 = 10;
constexpr int kOnnxTensorProtoDouble = 11;
constexpr int kOnnxTensorProtoBfloat16 = 16;
// c10 interns symbols process-wide. These literal-only registrations intentionally
// initialize the immutable lowering vocabulary before any export can run.
// NOLINTBEGIN(bugprone-throwing-static-initialization)
const c10::Symbol kAtenTo = c10::Symbol::fromQualString("aten::to");
const c10::Symbol kAtenTypeAs = c10::Symbol::fromQualString("aten::type_as");
const c10::Symbol kSegmentationDepthwise = c10::Symbol::fromQualString("mmltk::segmentation_depthwise");
const c10::Symbol kLinearRelu = c10::Symbol::fromQualString("mmltk::linear_relu");
const c10::Symbol kMathAttention = c10::Symbol::fromQualString("aten::_scaled_dot_product_attention_math");
const c10::Symbol kAtenConvolution = c10::Symbol::fromQualString("aten::_convolution");
const c10::Symbol kAtenFlatten = c10::Symbol::fromQualString("aten::flatten");
const c10::Symbol kAtenT = c10::Symbol::fromQualString("aten::t");
const c10::Symbol kAtenTranspose = c10::Symbol::fromQualString("aten::transpose");
const c10::Symbol kAtenPermute = c10::Symbol::fromQualString("aten::permute");
const c10::Symbol kAtenView = c10::Symbol::fromQualString("aten::view");
const c10::Symbol kAtenReshapeAs = c10::Symbol::fromQualString("aten::reshape_as");
const c10::Symbol kAtenViewAs = c10::Symbol::fromQualString("aten::view_as");
const c10::Symbol kAtenExpandAs = c10::Symbol::fromQualString("aten::expand_as");
const c10::Symbol kAtenRepeatInterleave = c10::Symbol::fromQualString("aten::repeat_interleave");
const c10::Symbol kAtenNanToNum = c10::Symbol::fromQualString("aten::nan_to_num");
const c10::Symbol kAtenReshape = c10::Symbol::fromQualString("aten::reshape");
const c10::Symbol kAtenUnsqueeze = c10::Symbol::fromQualString("aten::unsqueeze");
const c10::Symbol kAtenSqueeze = c10::Symbol::fromQualString("aten::squeeze");
const c10::Symbol kAtenContiguous = c10::Symbol::fromQualString("aten::contiguous");
const c10::Symbol kAtenAlias = c10::Symbol::fromQualString("aten::alias");
const c10::Symbol kAtenCat = c10::Symbol::fromQualString("aten::cat");
const c10::Symbol kAtenStack = c10::Symbol::fromQualString("aten::stack");
const c10::Symbol kAtenExpand = c10::Symbol::fromQualString("aten::expand");
const c10::Symbol kAtenRepeat = c10::Symbol::fromQualString("aten::repeat");
const c10::Symbol kAtenSoftmax = c10::Symbol::fromQualString("aten::softmax");
const c10::Symbol kAtenSigmoid = c10::Symbol::fromQualString("aten::sigmoid");
const c10::Symbol kAtenSilu = c10::Symbol::fromQualString("aten::silu");
const c10::Symbol kAtenRelu = c10::Symbol::fromQualString("aten::relu");
const c10::Symbol kAtenTanh = c10::Symbol::fromQualString("aten::tanh");
const c10::Symbol kAtenSin = c10::Symbol::fromQualString("aten::sin");
const c10::Symbol kAtenCos = c10::Symbol::fromQualString("aten::cos");
const c10::Symbol kAtenReciprocal = c10::Symbol::fromQualString("aten::reciprocal");
const c10::Symbol kAtenExp = c10::Symbol::fromQualString("aten::exp");
const c10::Symbol kAtenLog = c10::Symbol::fromQualString("aten::log");
const c10::Symbol kAtenAbs = c10::Symbol::fromQualString("aten::abs");
const c10::Symbol kAtenFloor = c10::Symbol::fromQualString("aten::floor");
const c10::Symbol kAtenGelu = c10::Symbol::fromQualString("aten::gelu");
const c10::Symbol kAtenClampMin = c10::Symbol::fromQualString("aten::clamp_min");
const c10::Symbol kAtenClampMax = c10::Symbol::fromQualString("aten::clamp_max");
const c10::Symbol kAtenClamp = c10::Symbol::fromQualString("aten::clamp");
const c10::Symbol kAtenDropout = c10::Symbol::fromQualString("aten::dropout");
const c10::Symbol kAtenLayerNorm = c10::Symbol::fromQualString("aten::layer_norm");
const c10::Symbol kAtenNativeLayerNorm = c10::Symbol::fromQualString("aten::native_layer_norm");
const c10::Symbol kAtenSize = c10::Symbol::fromQualString("aten::size");
const c10::Symbol kAtenDetach = c10::Symbol::fromQualString("aten::detach");
const c10::Symbol kAtenInt = c10::Symbol::fromQualString("aten::Int");
const c10::Symbol kAtenFloat = c10::Symbol::fromQualString("aten::Float");
const c10::Symbol kAtenScalarImplicit = c10::Symbol::fromQualString("aten::ScalarImplicit");
const c10::Symbol kAtenNeg = c10::Symbol::fromQualString("aten::neg");
const c10::Symbol kAtenAdd = c10::Symbol::fromQualString("aten::add");
const c10::Symbol kAtenAddInplace = c10::Symbol::fromQualString("aten::add_");
const c10::Symbol kAtenSub = c10::Symbol::fromQualString("aten::sub");
const c10::Symbol kAtenRsub = c10::Symbol::fromQualString("aten::rsub");
const c10::Symbol kAtenMul = c10::Symbol::fromQualString("aten::mul");
const c10::Symbol kAtenDiv = c10::Symbol::fromQualString("aten::div");
const c10::Symbol kAtenPow = c10::Symbol::fromQualString("aten::pow");
const c10::Symbol kAtenGt = c10::Symbol::fromQualString("aten::gt");
const c10::Symbol kAtenLt = c10::Symbol::fromQualString("aten::lt");
const c10::Symbol kAtenGe = c10::Symbol::fromQualString("aten::ge");
const c10::Symbol kAtenLe = c10::Symbol::fromQualString("aten::le");
const c10::Symbol kAtenEq = c10::Symbol::fromQualString("aten::eq");
const c10::Symbol kAtenNe = c10::Symbol::fromQualString("aten::ne");
const c10::Symbol kAtenAnd = c10::Symbol::fromQualString("aten::__and__");
const c10::Symbol kAtenBitwiseAnd = c10::Symbol::fromQualString("aten::bitwise_and");
const c10::Symbol kAtenBitwiseAndInplace = c10::Symbol::fromQualString("aten::bitwise_and_");
const c10::Symbol kAtenLogicalNot = c10::Symbol::fromQualString("aten::logical_not");
const c10::Symbol kAtenBitwiseNot = c10::Symbol::fromQualString("aten::bitwise_not");
const c10::Symbol kAtenSlice = c10::Symbol::fromQualString("aten::slice");
const c10::Symbol kAtenSelect = c10::Symbol::fromQualString("aten::select");
const c10::Symbol kAtenNarrow = c10::Symbol::fromQualString("aten::narrow");
const c10::Symbol kAtenGather = c10::Symbol::fromQualString("aten::gather");
const c10::Symbol kAtenIndexSelect = c10::Symbol::fromQualString("aten::index_select");
const c10::Symbol kAtenMaskedFill = c10::Symbol::fromQualString("aten::masked_fill");
const c10::Symbol kAtenArange = c10::Symbol::fromQualString("aten::arange");
const c10::Symbol kAtenSum = c10::Symbol::fromQualString("aten::sum");
const c10::Symbol kAtenMean = c10::Symbol::fromQualString("aten::mean");
const c10::Symbol kAtenProd = c10::Symbol::fromQualString("aten::prod");
const c10::Symbol kAtenAll = c10::Symbol::fromQualString("aten::all");
const c10::Symbol kAtenCumsum = c10::Symbol::fromQualString("aten::cumsum");
const c10::Symbol kAtenArgmax = c10::Symbol::fromQualString("aten::argmax");
const c10::Symbol kAtenTopk = c10::Symbol::fromQualString("aten::topk");
const c10::Symbol kAtenMax = c10::Symbol::fromQualString("aten::max");
const c10::Symbol kAtenMatmul = c10::Symbol::fromQualString("aten::matmul");
const c10::Symbol kAtenLinear = c10::Symbol::fromQualString("aten::linear");
const c10::Symbol kAtenBmm = c10::Symbol::fromQualString("aten::bmm");
const c10::Symbol kAtenEinsum = c10::Symbol::fromQualString("aten::einsum");
const c10::Symbol kAtenSplit = c10::Symbol::fromQualString("aten::split");
const c10::Symbol kAtenChunk = c10::Symbol::fromQualString("aten::chunk");
const c10::Symbol kAtenUnbind = c10::Symbol::fromQualString("aten::unbind");
const c10::Symbol kAtenOnesLike = c10::Symbol::fromQualString("aten::ones_like");
const c10::Symbol kAtenZerosLike = c10::Symbol::fromQualString("aten::zeros_like");
const c10::Symbol kAtenFullLike = c10::Symbol::fromQualString("aten::full_like");
const c10::Symbol kAtenZeros = c10::Symbol::fromQualString("aten::zeros");
const c10::Symbol kAtenOnes = c10::Symbol::fromQualString("aten::ones");
const c10::Symbol kAtenFull = c10::Symbol::fromQualString("aten::full");
const c10::Symbol kAtenNewZeros = c10::Symbol::fromQualString("aten::new_zeros");
const c10::Symbol kAtenNewOnes = c10::Symbol::fromQualString("aten::new_ones");
const c10::Symbol kAtenUpsampleNearest2d = c10::Symbol::fromQualString("aten::upsample_nearest2d");
const c10::Symbol kAtenUpsampleBilinear2d = c10::Symbol::fromQualString("aten::upsample_bilinear2d");
const c10::Symbol kAtenUpsampleBicubic2dAa = c10::Symbol::fromQualString("aten::_upsample_bicubic2d_aa");
const c10::Symbol kAtenGridSampler = c10::Symbol::fromQualString("aten::grid_sampler");
const c10::Symbol kAtenScaledDotProductAttention = c10::Symbol::fromQualString("aten::scaled_dot_product_attention");
const c10::Symbol kPrimNumToTensor = c10::Symbol::fromQualString("prim::NumToTensor");
const c10::Symbol kOnnxConstant = c10::Symbol::fromQualString("onnx::Constant");
const c10::Symbol kOnnxConstantOfShape = c10::Symbol::fromQualString("onnx::ConstantOfShape");
const c10::Symbol kOnnxCast = c10::Symbol::fromQualString("onnx::Cast");
const c10::Symbol kOnnxConv = c10::Symbol::fromQualString("onnx::Conv");
const c10::Symbol kOnnxAdd = c10::Symbol::fromQualString("onnx::Add");
const c10::Symbol kOnnxSub = c10::Symbol::fromQualString("onnx::Sub");
const c10::Symbol kOnnxMul = c10::Symbol::fromQualString("onnx::Mul");
const c10::Symbol kOnnxDiv = c10::Symbol::fromQualString("onnx::Div");
const c10::Symbol kOnnxPow = c10::Symbol::fromQualString("onnx::Pow");
const c10::Symbol kOnnxReshape = c10::Symbol::fromQualString("onnx::Reshape");
const c10::Symbol kOnnxTranspose = c10::Symbol::fromQualString("onnx::Transpose");
const c10::Symbol kOnnxConcat = c10::Symbol::fromQualString("onnx::Concat");
const c10::Symbol kOnnxExpand = c10::Symbol::fromQualString("onnx::Expand");
const c10::Symbol kOnnxTile = c10::Symbol::fromQualString("onnx::Tile");
const c10::Symbol kOnnxSigmoid = c10::Symbol::fromQualString("onnx::Sigmoid");
const c10::Symbol kOnnxRelu = c10::Symbol::fromQualString("onnx::Relu");
const c10::Symbol kOnnxTanh = c10::Symbol::fromQualString("onnx::Tanh");
const c10::Symbol kOnnxSin = c10::Symbol::fromQualString("onnx::Sin");
const c10::Symbol kOnnxCos = c10::Symbol::fromQualString("onnx::Cos");
const c10::Symbol kOnnxReciprocal = c10::Symbol::fromQualString("onnx::Reciprocal");
const c10::Symbol kOnnxExp = c10::Symbol::fromQualString("onnx::Exp");
const c10::Symbol kOnnxLog = c10::Symbol::fromQualString("onnx::Log");
const c10::Symbol kOnnxAbs = c10::Symbol::fromQualString("onnx::Abs");
const c10::Symbol kOnnxFloor = c10::Symbol::fromQualString("onnx::Floor");
const c10::Symbol kOnnxErf = c10::Symbol::fromQualString("onnx::Erf");
const c10::Symbol kOnnxClip = c10::Symbol::fromQualString("onnx::Clip");
const c10::Symbol kOnnxSoftmax = c10::Symbol::fromQualString("onnx::Softmax");
const c10::Symbol kOnnxLayerNormalization = c10::Symbol::fromQualString("onnx::LayerNormalization");
const c10::Symbol kOnnxRange = c10::Symbol::fromQualString("onnx::Range");
const c10::Symbol kOnnxMatMul = c10::Symbol::fromQualString("onnx::MatMul");
const c10::Symbol kOnnxSlice = c10::Symbol::fromQualString("onnx::Slice");
const c10::Symbol kOnnxGather = c10::Symbol::fromQualString("onnx::Gather");
const c10::Symbol kOnnxGatherElements = c10::Symbol::fromQualString("onnx::GatherElements");
const c10::Symbol kOnnxWhere = c10::Symbol::fromQualString("onnx::Where");
const c10::Symbol kOnnxNot = c10::Symbol::fromQualString("onnx::Not");
const c10::Symbol kOnnxAnd = c10::Symbol::fromQualString("onnx::And");
const c10::Symbol kOnnxGreater = c10::Symbol::fromQualString("onnx::Greater");
const c10::Symbol kOnnxLess = c10::Symbol::fromQualString("onnx::Less");
const c10::Symbol kOnnxGreaterOrEqual = c10::Symbol::fromQualString("onnx::GreaterOrEqual");
const c10::Symbol kOnnxLessOrEqual = c10::Symbol::fromQualString("onnx::LessOrEqual");
const c10::Symbol kOnnxEqual = c10::Symbol::fromQualString("onnx::Equal");
const c10::Symbol kOnnxReduceSum = c10::Symbol::fromQualString("onnx::ReduceSum");
const c10::Symbol kOnnxReduceProd = c10::Symbol::fromQualString("onnx::ReduceProd");
const c10::Symbol kOnnxReduceMean = c10::Symbol::fromQualString("onnx::ReduceMean");
const c10::Symbol kOnnxReduceMin = c10::Symbol::fromQualString("onnx::ReduceMin");
const c10::Symbol kOnnxCumSum = c10::Symbol::fromQualString("onnx::CumSum");
const c10::Symbol kOnnxArgMax = c10::Symbol::fromQualString("onnx::ArgMax");
const c10::Symbol kOnnxTopK = c10::Symbol::fromQualString("onnx::TopK");
const c10::Symbol kOnnxSplit = c10::Symbol::fromQualString("onnx::Split");
const c10::Symbol kOnnxMax = c10::Symbol::fromQualString("onnx::Max");
const c10::Symbol kOnnxMin = c10::Symbol::fromQualString("onnx::Min");
const c10::Symbol kOnnxResize = c10::Symbol::fromQualString("onnx::Resize");
const c10::Symbol kOnnxGridSample = c10::Symbol::fromQualString("onnx::GridSample");
const c10::Symbol kAttrTo = c10::Symbol::attr("to");
const c10::Symbol kAttrKernelShape = c10::Symbol::attr("kernel_shape");
const c10::Symbol kAttrStrides = c10::Symbol::attr("strides");
const c10::Symbol kAttrPads = c10::Symbol::attr("pads");
const c10::Symbol kAttrDilations = c10::Symbol::attr("dilations");
const c10::Symbol kAttrGroup = c10::Symbol::attr("group");
const c10::Symbol kAttrPerm = c10::Symbol::attr("perm");
const c10::Symbol kAttrAxis = c10::Symbol::attr("axis");
const c10::Symbol kAttrAxes = c10::Symbol::attr("axes");
const c10::Symbol kAttrKeepdims = c10::Symbol::attr("keepdims");
const c10::Symbol kAttrLargest = c10::Symbol::attr("largest");
const c10::Symbol kAttrSorted = c10::Symbol::attr("sorted");
const c10::Symbol kAttrValue = c10::attr::value;
const c10::Symbol kAttrMode = c10::Symbol::attr("mode");
const c10::Symbol kAttrPaddingMode = c10::Symbol::attr("padding_mode");
const c10::Symbol kAttrCoordinateTransformationMode = c10::Symbol::attr("coordinate_transformation_mode");
const c10::Symbol kAttrNearestMode = c10::Symbol::attr("nearest_mode");
const c10::Symbol kAttrAntialias = c10::Symbol::attr("antialias");
const c10::Symbol kAttrCubicCoeffA = c10::Symbol::attr("cubic_coeff_a");
const c10::Symbol kAttrExcludeOutside = c10::Symbol::attr("exclude_outside");
const c10::Symbol kAttrAlignCorners = c10::Symbol::attr("align_corners");
const c10::Symbol kAttrEpsilon = c10::Symbol::attr("epsilon");
// NOLINTEND(bugprone-throwing-static-initialization)
[[noreturn]] void throw_lowering_error(const torch::jit::Node* node, const std::string& message) {
 throw std::runtime_error(std::format("RF-DETR ONNX export cannot lower {}: {}", node->kind().toQualString(), message));
}
void require_input_count(const torch::jit::Node* node, const size_t expected) {
 if (node->inputs().size() != expected) { throw_lowering_error(node, std::format("expected {} inputs", expected)); }
}
std::string format_missing_parameters(std::string_view prefix, const std::vector<std::string>& missing) {
 if (missing.empty()) { return std::string(prefix); }
 std::string message(prefix);
 message += " (missing: ";
 for (size_t i = 0; i < missing.size(); ++i) {
  if (i != 0) message += ", ";
  message += missing[i];
 }
 message += ")";
 return message;
}
constexpr const char* kIntegerBitwiseAndUnsupportedMessage = "integer bitwise_and is not supported by the native exporter";
[[noreturn]] void throw_integer_bitwise_and_unsupported(torch::jit::Node* node) { throw_lowering_error(node, kIntegerBitwiseAndUnsupportedMessage); }
[[nodiscard]] bool is_bool_tensor(const at::Tensor& tensor) { return tensor.defined() && tensor.numel() == 1 && tensor.scalar_type() == at::kBool; }
[[nodiscard]] bool is_bool_literal_value(const c10::IValue& value) {
 if (value.isBool() || value.isSymBool()) { return true; }
 return value.isTensor() && is_bool_tensor(value.toTensor());
}
void replace_node_with(torch::jit::Node* node, torch::jit::Node* replacement, bool inplace = false) {
 replacement->copyMetadata(node);
 replacement->insertBefore(node);
 replacement->output()->copyMetadata(node->output());
 if (inplace) node->input(0)->replaceAllUsesAfterNodeWith(node, replacement->output());
 node->output()->replaceAllUsesWith(replacement->output());
 node->destroy();
}
void replace_node_with(torch::jit::Node* node, torch::jit::Value* replacement) {
 replacement->copyMetadata(node->output());
 node->output()->replaceAllUsesWith(replacement);
 node->destroy();
}
std::optional<at::Tensor> lookup_initializer_tensor(const torch::jit::Value* value, const LoweringContext& context);
template <typename ReadProperty>
auto value_tensor_property(const torch::jit::Value* value, ReadProperty&& read_property) -> decltype(read_property(std::declval<const c10::TensorType&>())) {
 using Result = decltype(read_property(std::declval<const c10::TensorType&>()));
 if (value == nullptr) { return Result{}; }
 const auto tensor_type = value->type()->cast<c10::TensorType>();
 if (!tensor_type) { return Result{}; }
 return read_property(*tensor_type);
}
// CLEANUP-IGNORE -- scalar and rank adapters already route through value_tensor_property.
std::optional<at::ScalarType> value_scalar_type(const torch::jit::Value* value) {
 return value_tensor_property(value, [](const c10::TensorType& type) { return type.scalarType(); });
}
std::optional<at::ScalarType> resolved_scalar_type(const torch::jit::Value* value) {
 if (const auto scalar_type = value_scalar_type(value)) { return scalar_type; }
 if (g_current_lowering_context != nullptr) {
  if (const auto initializer = lookup_initializer_tensor(value, *g_current_lowering_context)) { return initializer->scalar_type(); }
 }
 const auto ivalue = torch::jit::toIValue(value);
 if (ivalue.has_value() && ivalue->isTensor()) { return ivalue->toTensor().scalar_type(); }
 return std::nullopt;
}
bool is_tensor_value(const torch::jit::Value* value) {
 if (value == nullptr) { return false; }
 return static_cast<bool>(value->type()->cast<c10::TensorType>());
}
std::optional<size_t> value_tensor_rank(const torch::jit::Value* value) {
 return value_tensor_property(value, [](const c10::TensorType& type) { return type.dim(); });
}
std::optional<std::vector<int64_t>> value_tensor_sizes(const torch::jit::Value* value) {
 return value_tensor_property(value, [](const c10::TensorType& type) { return type.sizes().concrete_sizes(); });
}
int64_t normalize_axis(int64_t axis, size_t rank, const torch::jit::Node* node, const char* what = "axis") {
 const auto rank_i = static_cast<int64_t>(rank);
 if (axis < 0) { axis += rank_i; }
 if (axis < 0 || axis >= rank_i) { throw_lowering_error(node, std::format("{} {} is out of range for rank {}", what, axis, rank_i)); }
 return axis;
}
std::vector<int64_t> normalize_axes(const std::vector<int64_t>& axes, size_t rank, const torch::jit::Node* node, const char* what = "axes") {
 std::vector<int64_t> normalized;
 normalized.reserve(axes.size());
 for (const int64_t axis : axes) { normalized.push_back(normalize_axis(axis, rank, node, what)); }
 return normalized;
}
bool is_none_value(const torch::jit::Value* value) { return value == nullptr || value->mustBeNone(); }
template <typename Value>
std::optional<Value> tensor_item(const at::Tensor& tensor) {
 if (!tensor.defined() || tensor.numel() != 1) { return std::nullopt; }
 if (!tensor.is_cpu()) throw std::runtime_error("ONNX scalar reader requires completed CPU staging");
 return tensor.item<Value>();
}
std::optional<int64_t> tensor_item_int64(const at::Tensor& tensor) { return tensor_item<int64_t>(tensor); }
std::optional<double> tensor_item_double(const at::Tensor& tensor) { return tensor_item<double>(tensor); }
std::optional<bool> tensor_item_bool(const at::Tensor& tensor) { return tensor_item<bool>(tensor); }
std::optional<std::string> full_attribute_name(const torch::jit::Value* value, const torch::jit::Graph* graph) {
 if (value == nullptr || graph == nullptr || graph->inputs().empty()) { return std::nullopt; }
 std::vector<std::string> names;
 const torch::jit::Value* current = value;
 while (current != nullptr && current != graph->inputs().at(0)) {
  const auto* node = current->node();
  if (node->kind() != c10::prim::GetAttr || !node->hasAttributeS("name")) { return std::nullopt; }
  names.push_back(node->s(c10::attr::name));
  current = node->inputs().empty() ? nullptr : node->input(0);
 }
 if (names.empty() || current != graph->inputs().at(0)) { return std::nullopt; }
 std::string full_name;
 for (size_t index = names.size(); index-- > 0;) {
  if (!full_name.empty()) { full_name.push_back('.'); }
  full_name += names[index];
 }
 return full_name;
}
std::optional<at::Tensor> lookup_initializer_tensor(const torch::jit::Value* value, const LoweringContext& context) {
 if (value == nullptr) { return std::nullopt; }
 if (context.staged_initializers) {
  const auto found = context.staged_initializers->find(value);
  if (found != context.staged_initializers->end()) return found->second;
 }
 const auto ivalue = torch::jit::toIValue(value);
 if (ivalue.has_value() && ivalue->isTensor()) {
  if (context.staged_initializers && !ivalue->toTensor().is_cpu()) throw std::runtime_error("unstaged ONNX tensor constant");
  return ivalue->toTensor();
 }
 if (context.staged_initializers) return std::nullopt;
 if (context.find_initializer == nullptr) { return std::nullopt; }
 if (const auto* by_debug_name = static_cast<const at::Tensor*>(context.find_initializer(context.initializer_context, value->debugName())); by_debug_name != nullptr) { return *by_debug_name; }
 const auto attr_name = full_attribute_name(value, context.graph);
 if (!attr_name.has_value()) { return std::nullopt; }
 if (const auto* by_attribute_name = static_cast<const at::Tensor*>(context.find_initializer(context.initializer_context, *attr_name)); by_attribute_name != nullptr) { return *by_attribute_name; }
 return std::nullopt;
}
torch::jit::Node* create_onnx_constant_tensor(torch::jit::Graph* graph, const at::Tensor& value, torch::jit::Node* insert_before) {
 auto* constant = graph->create(kOnnxConstant, {}, 1);
 constant->t_(kAttrValue, value);
 constant->insertBefore(insert_before);
 constant->output()->inferTypeFrom(value);
 return constant;
}
void replace_with_constant_tensor(torch::jit::Node* node, const at::Tensor& value) {
 auto* constant = create_onnx_constant_tensor(node->owningGraph(), value, node);
 constant->copyMetadata(node);
 replace_node_with(node, constant->output());
}
at::Tensor make_int64_tensor(const std::vector<int64_t>& values) { return at::tensor(values, at::TensorOptions().dtype(at::kLong)); }
torch::jit::Value* create_scalar_constant(torch::jit::Node* node, double value, at::ScalarType scalar_type);
torch::jit::Value* create_constant_value(torch::jit::Node* insert_before, const at::Tensor& value);
std::optional<double> constant_double_value(const torch::jit::Value* value);
torch::jit::Value* materialize_tensor_input(torch::jit::Node* node, torch::jit::Value* value, at::ScalarType target_scalar_type);
struct MaterializedBinaryInputs {
 at::ScalarType preferred_scalar_type = at::kFloat;
 torch::jit::Value* lhs = nullptr;
 torch::jit::Value* rhs = nullptr;
};
MaterializedBinaryInputs materialize_binary_inputs(torch::jit::Node* node, torch::jit::Value* scalar_type_fallback) {
 const auto preferred_scalar_type = value_scalar_type(node->input(0)).value_or(value_scalar_type(scalar_type_fallback).value_or(at::kFloat));
 return MaterializedBinaryInputs{
  preferred_scalar_type,
  materialize_tensor_input(node, node->input(0), preferred_scalar_type),
  materialize_tensor_input(node, node->input(1), preferred_scalar_type),
 };
}
torch::jit::Value* scale_tensor_input_by_alpha(torch::jit::Node* node, torch::jit::Value* input, double alpha, at::ScalarType scalar_type) {
 if (alpha == 1.0) { return input; }
 auto* scaled = node->owningGraph()->create(kOnnxMul, {input, create_scalar_constant(node, alpha, scalar_type)}, 1);
 scaled->copyMetadata(node);
 scaled->insertBefore(node);
 return scaled->output();
}
torch::jit::Value* scale_tensor_input_by_alpha(torch::jit::Node* node, torch::jit::Value* input, torch::jit::Value* alpha_input, at::ScalarType scalar_type) {
 const auto alpha = constant_double_value(alpha_input);
 if (!alpha.has_value()) { throw_lowering_error(node, "alpha must be a compile-time constant"); }
 return scale_tensor_input_by_alpha(node, input, *alpha, scalar_type);
}
torch::jit::Node* create_binary_onnx_node(torch::jit::Node* node, c10::Symbol onnx_kind, torch::jit::Value* lhs, torch::jit::Value* rhs) {
 return node->owningGraph()->create(onnx_kind, {lhs, rhs}, 1);
}
// Builds the straight-line chain of single-output ONNX nodes that replaces one aten node. Every
// appended node inherits the lowered node's metadata and is linked directly after its predecessor,
// with the first landing immediately before the node being replaced. Owning the create/metadata/
// insert triple here keeps each lowering to the operators it actually cares about.
class LoweredNodeChain {
public:
 explicit LoweredNodeChain(torch::jit::Node* node) : node_(node) {}
 torch::jit::Node* append(const c10::Symbol onnx_kind, const c10::ArrayRef<torch::jit::Value*> inputs) {
  torch::jit::Node* created = node_->owningGraph()->create(onnx_kind, inputs, 1);
  created->copyMetadata(node_);
  if (last_ == nullptr) {
   created->insertBefore(node_);
  } else {
   created->insertAfter(last_);
  }
  last_ = created;
  return created;
 }
 torch::jit::Node* append_transpose(torch::jit::Value* input, std::vector<int64_t> permutation) {
  torch::jit::Node* transpose = append(kOnnxTranspose, {input});
  transpose->is_(kAttrPerm, std::move(permutation));
  return transpose;
 }

private:
 torch::jit::Node* node_ = nullptr;
 torch::jit::Node* last_ = nullptr;
};
void replace_with_binary_onnx_node(torch::jit::Node* node, c10::Symbol onnx_kind, torch::jit::Value* lhs, torch::jit::Value* rhs) {
 replace_node_with(node, create_binary_onnx_node(node, onnx_kind, lhs, rhs));
}
void replace_inplace_with_binary_onnx_node(torch::jit::Node* node, c10::Symbol onnx_kind, torch::jit::Value* lhs, torch::jit::Value* rhs) {
 replace_node_with(node, create_binary_onnx_node(node, onnx_kind, lhs, rhs), true);
}
std::array<torch::jit::Value*, 2> materialize_clamp_bound_inputs(torch::jit::Node* node, const size_t bound_input_index, const at::ScalarType scalar_type) {
 return {
  materialize_tensor_input(node, node->input(0), scalar_type),
  materialize_tensor_input(node, node->input(bound_input_index), scalar_type),
 };
}
void append_materialized_clip_bound(std::vector<torch::jit::Value*>& inputs, torch::jit::Node* node, const size_t bound_input_index, const at::ScalarType scalar_type) {
 if (is_none_value(node->input(bound_input_index))) { return; }
 if (bound_input_index == 2 && inputs.size() == 1) { inputs.push_back(create_constant_value(node, at::tensor(std::vector<float>{}, at::TensorOptions().dtype(at::kFloat)))); }
 inputs.push_back(materialize_tensor_input(node, node->input(bound_input_index), scalar_type));
}
std::vector<torch::jit::Value*> materialize_clip_inputs(torch::jit::Node* node, at::ScalarType scalar_type) {
 std::vector<torch::jit::Value*> inputs{
  materialize_tensor_input(node, node->input(0), scalar_type),
 };
 append_materialized_clip_bound(inputs, node, 1, scalar_type);
 append_materialized_clip_bound(inputs, node, 2, scalar_type);
 return inputs;
}
torch::jit::Value* create_negated_binary_comparison(torch::jit::Node* node, c10::Symbol compare_kind, torch::jit::Value* lhs, torch::jit::Value* rhs) {
 auto* compare = create_binary_onnx_node(node, compare_kind, lhs, rhs);
 compare->copyMetadata(node);
 compare->insertBefore(node);
 auto* not_node = node->owningGraph()->create(kOnnxNot, {compare->output()}, 1);
 not_node->copyMetadata(node);
 not_node->insertAfter(compare);
 return not_node->output();
}
template <typename T, typename ExtractFn>
std::optional<T> fold_add_sub_with_alpha(const torch::jit::Node* node, ExtractFn extract) {
 if (node->inputs().size() < 2) { return std::nullopt; }
 const auto lhs = extract(node->input(0));
 const auto rhs = extract(node->input(1));
 if (!lhs.has_value() || !rhs.has_value()) { return std::nullopt; }
 const bool reverse = node->kind() == kAtenRsub;
 T scaled = reverse ? *lhs : *rhs;
 if (node->inputs().size() == 3) {
  const auto alpha = extract(node->input(2));
  if (!alpha.has_value()) { return std::nullopt; }
  scaled *= *alpha;
 }
 if (reverse) return *rhs - scaled;
 return (node->kind() == kAtenAdd) ? *lhs + scaled : *lhs - scaled;
}
template <typename T, typename ExtractFn, typename CombineFn>
std::optional<T> fold_binary_constant_node(const torch::jit::Node* node, const c10::Symbol kind, ExtractFn extract, CombineFn combine) {
 if (node->kind() != kind || node->inputs().size() != 2) { return std::nullopt; }
 const auto lhs = extract(node->input(0));
 const auto rhs = extract(node->input(1));
 return lhs.has_value() && rhs.has_value() ? std::optional<T>(combine(*lhs, *rhs)) : std::nullopt;
}
std::optional<int64_t> constant_int_value(const torch::jit::Value* value);
std::optional<double> constant_double_value(const torch::jit::Value* value);
std::optional<bool> constant_bool_value(const torch::jit::Value* value);
std::optional<int64_t> exact_int_from_double(double value) {
 if (!std::isfinite(value)) { return std::nullopt; }
 const double rounded = std::nearbyint(value);
 if (std::fabs(value - rounded) > 1e-9) { return std::nullopt; }
 return static_cast<int64_t>(rounded);
}
at::Tensor make_scalar_tensor(double value, at::ScalarType scalar_type) {
 const auto options = at::TensorOptions().dtype(scalar_type);
 if (scalar_type == at::kBool) { return at::scalar_tensor(value != 0.0, options); }
 if (scalar_type == at::kByte || scalar_type == at::kChar || scalar_type == at::kShort || scalar_type == at::kInt || scalar_type == at::kLong) {
  return at::scalar_tensor(static_cast<int64_t>(value), options);
 }
 return at::scalar_tensor(value, options);
}
std::optional<int64_t> static_size_value(const torch::jit::Value* value) {
 // CLEANUP-IGNORE: A null guard and node lookup precede unrelated size and tensor-list extraction semantics.
 if (value == nullptr) { return std::nullopt; }
 const auto* node = value->node();
 if (node->kind() != kAtenSize || node->inputs().size() != 2) { return std::nullopt; }
 const auto sizes = value_tensor_sizes(node->input(0));
 const auto dim = constant_int_value(node->input(1));
 if (!sizes.has_value() || !dim.has_value()) { return std::nullopt; }
 const int64_t axis = normalize_axis(*dim, sizes->size(), node, "size dim");
 return sizes->at(static_cast<size_t>(axis));
}
// True when the IValue holds one of the payload categories the scalar folder understands for T. The categories
// mirror ivalue_to_scalar<T>: a matching category with an unextractable payload (e.g. a non-scalar tensor) must
// terminate folding rather than fall through to producer-node analysis.
template <typename T>
bool ivalue_holds_scalar(const c10::IValue& ivalue) {
 if constexpr (std::is_same_v<T, double>) {
  if (ivalue.isDouble()) { return true; }
 }
 return ivalue.isInt() || ivalue.isSymInt() || ivalue.isBool() || ivalue.isSymBool() || ivalue.isTensor();
}
template <typename T>
std::optional<T> ivalue_to_scalar(const c10::IValue& ivalue) {
 if constexpr (std::is_same_v<T, double>) {
  if (ivalue.isDouble()) { return ivalue.toDouble(); }
 }
 if (ivalue.isInt() || ivalue.isSymInt()) {
  if constexpr (std::is_same_v<T, bool>) {
   return ivalue.toInt() != 0;
  } else {
   return static_cast<T>(ivalue.toInt());
  }
 }
 if (ivalue.isBool() || ivalue.isSymBool()) { return static_cast<T>(ivalue.toBool()); }
 if (ivalue.isTensor()) {
  if constexpr (std::is_same_v<T, int64_t>) {
   return tensor_item_int64(ivalue.toTensor());
  } else if constexpr (std::is_same_v<T, double>) {
   return tensor_item_double(ivalue.toTensor());
  } else {
   return tensor_item_bool(ivalue.toTensor());
  }
 }
 return std::nullopt;
}
const c10::IValue* constant_attribute_ivalue(const torch::jit::Node* node) {
 if (node->kind() == c10::prim::Constant && node->hasAttribute(kAttrValue) && node->kindOf(kAttrValue) == torch::jit::AttributeKind::ival) { return &node->ival(kAttrValue); }
 return nullptr;
}
template <typename T>
std::optional<T> constant_attribute_scalar(const torch::jit::Node* node) {
 if (node->kind() != c10::prim::Constant || !node->hasAttribute(kAttrValue)) { return std::nullopt; }
 const auto attribute_kind = node->kindOf(kAttrValue);
 if constexpr (std::is_same_v<T, double>) {
  if (attribute_kind == torch::jit::AttributeKind::f) { return node->f(kAttrValue); }
 }
 if (attribute_kind == torch::jit::AttributeKind::i) {
  if constexpr (std::is_same_v<T, bool>) {
   return node->i(kAttrValue) != 0;
  } else {
   return static_cast<T>(node->i(kAttrValue));
  }
 }
 if (attribute_kind == torch::jit::AttributeKind::ival) { return ivalue_to_scalar<T>(node->ival(kAttrValue)); }
 return std::nullopt;
}
// Shared int64/double constant folder. The two instantiations differ only in the same-type versus cross-type
// cast symbols and in whether double intermediates must round-trip exactly through exact_int_from_double.
template <typename T>
std::optional<T> constant_scalar_value(const torch::jit::Value* value) {
 static_assert(std::is_same_v<T, int64_t> || std::is_same_v<T, double>);
 constexpr bool kFoldToInt = std::is_same_v<T, int64_t>;
 const auto ivalue = torch::jit::toIValue(value);
 if (ivalue.has_value() && ivalue_holds_scalar<T>(*ivalue)) { return ivalue_to_scalar<T>(*ivalue); }
 if (value == nullptr) { return std::nullopt; }
 const auto* node = value->node();
 if (const auto size_value = static_size_value(value)) { return static_cast<T>(*size_value); }
 const c10::Symbol same_type_cast = kFoldToInt ? kAtenInt : kAtenFloat;
 const c10::Symbol cross_type_cast = kFoldToInt ? kAtenFloat : kAtenInt;
 if ((node->kind() == kPrimNumToTensor || node->kind() == same_type_cast || node->kind() == kAtenDetach || node->kind() == kAtenScalarImplicit) && node->inputs().size() == 1) {
  return constant_scalar_value<T>(node->input(0));
 }
 if (node->kind() == kAtenTo && !node->inputs().empty()) { return constant_scalar_value<T>(node->input(0)); }
 if (node->kind() == cross_type_cast && node->inputs().size() == 1) {
  if constexpr (kFoldToInt) {
   if (const auto double_value = constant_scalar_value<double>(node->input(0))) { return exact_int_from_double(*double_value); }
  } else {
   if (const auto int_value = constant_scalar_value<int64_t>(node->input(0))) { return static_cast<double>(*int_value); }
  }
 }
 if (node->kind() == kAtenNeg && node->inputs().size() == 1) {
  if (const auto inner = constant_scalar_value<T>(node->input(0))) { return -*inner; }
 }
 if ((node->kind() == kAtenAdd || node->kind() == kAtenSub || node->kind() == kAtenRsub) && node->inputs().size() >= 2) {
  if (const auto result = fold_add_sub_with_alpha<T>(node, constant_scalar_value<T>)) { return result; }
 }
 if (const auto product = fold_binary_constant_node<T>(node, kAtenMul, constant_scalar_value<T>, [](const T lhs, const T rhs) { return lhs * rhs; })) { return product; }
 if (node->kind() == kAtenDiv && node->inputs().size() >= 2 && (node->inputs().size() == 2 || is_none_value(node->input(2)))) {
  // CLEANUP-IGNORE: Operand reads precede different division and exponentiation evaluation, including distinct zero and integer-result rules.
  const auto lhs = constant_scalar_value<double>(node->input(0));
  const auto rhs = constant_scalar_value<double>(node->input(1));
  if (lhs.has_value() && rhs.has_value() && *rhs != 0.0) {
   if constexpr (kFoldToInt) {
    return exact_int_from_double(*lhs / *rhs);
   } else {
    return *lhs / *rhs;
   }
  }
 }
 if (node->kind() == kAtenPow && node->inputs().size() == 2) {
  // CLEANUP-IGNORE: Operand reads precede different division and exponentiation evaluation, including distinct zero and integer-result rules.
  const auto lhs = constant_scalar_value<double>(node->input(0));
  const auto rhs = constant_scalar_value<double>(node->input(1));
  if (lhs.has_value() && rhs.has_value()) {
   if constexpr (kFoldToInt) {
    return exact_int_from_double(std::pow(*lhs, *rhs));
   } else {
    return std::pow(*lhs, *rhs);
   }
  }
 }
 return constant_attribute_scalar<T>(node);
}
std::optional<int64_t> constant_int_value(const torch::jit::Value* value) { return constant_scalar_value<int64_t>(value); }
std::optional<double> constant_double_value(const torch::jit::Value* value) { return constant_scalar_value<double>(value); }
std::optional<bool> constant_bool_value(const torch::jit::Value* value) {
 const auto ivalue = torch::jit::toIValue(value);
 if (ivalue.has_value() && ivalue_holds_scalar<bool>(*ivalue)) { return ivalue_to_scalar<bool>(*ivalue); }
 if (value == nullptr) { return std::nullopt; }
 const auto* node = value->node();
 if ((node->kind() == kAtenDetach || node->kind() == kAtenScalarImplicit) && node->inputs().size() == 1) { return constant_bool_value(node->input(0)); }
 if (node->kind() == kAtenTo && !node->inputs().empty()) { return constant_bool_value(node->input(0)); }
 return constant_attribute_scalar<bool>(node);
}
std::optional<std::string> constant_string_value(const torch::jit::Value* value) {
 const auto ivalue = torch::jit::toIValue(value);
 if (ivalue.has_value() && ivalue->isString()) { return ivalue->toStringRef(); }
 if (value == nullptr) { return std::nullopt; }
 const auto* node = value->node();
 if (node->kind() == c10::prim::Constant && node->hasAttribute(kAttrValue) && node->kindOf(kAttrValue) == torch::jit::AttributeKind::s) { return node->s(kAttrValue); }
 if (const auto* attr_value = constant_attribute_ivalue(node); attr_value != nullptr && attr_value->isString()) { return attr_value->toStringRef(); }
 return std::nullopt;
}
std::optional<std::vector<int64_t>> ivalue_to_int_list(const c10::IValue& ivalue) {
 if (ivalue.isIntList()) { return ivalue.toIntVector(); }
 if (ivalue.isSymIntList()) {
  std::vector<int64_t> ints;
  for (const auto& sym_int : ivalue.toSymIntVector()) { ints.push_back(sym_int.expect_int()); }
  return ints;
 }
 return std::nullopt;
}
std::optional<std::vector<int64_t>> constant_int_list_value(const torch::jit::Value* value) {
 const auto ivalue = torch::jit::toIValue(value);
 if (ivalue.has_value()) {
  if (auto list = ivalue_to_int_list(*ivalue)) { return list; }
 }
 if (value == nullptr) { return std::nullopt; }
 const auto* node = value->node();
 if (node->kind() == c10::prim::ListConstruct) {
  std::vector<int64_t> ints;
  ints.reserve(node->inputs().size());
  for (const auto* input : node->inputs()) {
   const auto elem = constant_int_value(input);
   if (!elem.has_value()) { return std::nullopt; }
   ints.push_back(*elem);
  }
  return ints;
 }
 if (node->kind() == c10::prim::Constant && node->hasAttribute(kAttrValue) && node->kindOf(kAttrValue) == torch::jit::AttributeKind::is) { return node->is(kAttrValue); }
 if (const auto* attr_value = constant_attribute_ivalue(node)) { return ivalue_to_int_list(*attr_value); }
 return std::nullopt;
}
std::optional<std::vector<torch::jit::Value*>> tensor_list_inputs(const torch::jit::Value* value) {
 // CLEANUP-IGNORE: A null guard and node lookup precede unrelated size and tensor-list extraction semantics.
 if (value == nullptr) { return std::nullopt; }
 const auto* node = value->node();
 if (node->kind() != c10::prim::ListConstruct) { return std::nullopt; }
 std::vector<torch::jit::Value*> values;
 values.reserve(node->inputs().size());
 for (auto* input : node->inputs()) { values.push_back(const_cast<torch::jit::Value*>(input)); }
 return values;
}
std::optional<at::ScalarType> extract_target_scalar_type(const torch::jit::Node* node) {
 if (node->outputs().size() == 1) {
  if (const auto output_type = value_scalar_type(node->output())) { return output_type; }
 }
 if (node->kind() == kAtenTo) {
  size_t dtype_index = 0;
  if (node->inputs().size() == 5) {
   dtype_index = 1;
  } else if (node->inputs().size() == 6) {
   dtype_index = 2;
  } else {
   return std::nullopt;
  }
  const auto dtype_value = constant_int_value(node->input(dtype_index));
  if (!dtype_value.has_value()) { return std::nullopt; }
  if (*dtype_value < 0 || *dtype_value >= static_cast<int64_t>(at::ScalarType::NumOptions)) { return std::nullopt; }
  return static_cast<at::ScalarType>(*dtype_value);
 }
 if (node->kind() == kAtenTypeAs && node->inputs().size() == 2) { return value_scalar_type(node->input(1)); }
 return std::nullopt;
}
torch::jit::Value* create_constant_value(torch::jit::Node* insert_before, const at::Tensor& value) { return create_onnx_constant_tensor(insert_before->owningGraph(), value, insert_before)->output(); }
torch::jit::Value* create_int64s_constant(torch::jit::Node* insert_before, const std::vector<int64_t>& values) { return create_constant_value(insert_before, make_int64_tensor(values)); }
torch::jit::Value* create_scalar_constant(torch::jit::Node* insert_before, double value, at::ScalarType scalar_type) {
 return create_constant_value(insert_before, make_scalar_tensor(value, scalar_type));
}
torch::jit::Value* create_output_shape_constant(torch::jit::Node* node, const torch::jit::Value* value) {
 const auto output_sizes = value_tensor_sizes(value);
 if (!output_sizes.has_value()) { throw_lowering_error(node, "output tensor shape must be statically known"); }
 return create_int64s_constant(node, *output_sizes);
}
torch::jit::Value* create_onnx_cast(torch::jit::Node* insert_before, torch::jit::Value* input, at::ScalarType scalar_type);
torch::jit::Value* materialize_tensor_input(torch::jit::Node* node, torch::jit::Value* value, at::ScalarType target_scalar_type) {
 if (value == nullptr) { throw_lowering_error(node, "encountered a null tensor input"); }
 if (const auto scalar_type = value_scalar_type(value)) {
  if (*scalar_type == target_scalar_type) { return value; }
  return create_onnx_cast(node, value, target_scalar_type);
 }
 if (g_current_lowering_context != nullptr) {
  if (const auto initializer = lookup_initializer_tensor(value, *g_current_lowering_context)) {
   if (initializer->scalar_type() == target_scalar_type) { return value; }
   return create_onnx_cast(node, value, target_scalar_type);
  }
 }
 if (is_tensor_value(value)) { return value; }
 if (const auto int_value = constant_int_value(value)) { return create_scalar_constant(node, static_cast<double>(*int_value), target_scalar_type); }
 if (const auto double_value = constant_double_value(value)) { return create_scalar_constant(node, *double_value, target_scalar_type); }
 if (const auto bool_value = constant_bool_value(value)) { return create_scalar_constant(node, *bool_value ? 1.0 : 0.0, target_scalar_type); }
 if ((value->node()->kind() == kPrimNumToTensor || value->node()->kind() == kAtenDetach || value->node()->kind() == kAtenInt || value->node()->kind() == kAtenFloat) &&
     value->node()->inputs().size() == 1) {
  return materialize_tensor_input(node, value->node()->input(0), target_scalar_type);
 }
 if (value->node()->kind() == kAtenTo && !value->node()->inputs().empty()) { return materialize_tensor_input(node, value->node()->input(0), target_scalar_type); }
 std::ostringstream message;
 message << "expected a tensor or scalar constant input";
 if (value != nullptr && value->node() != nullptr) {
  message << " (input producer: " << value->node()->kind().toQualString();
  if (value->type() != nullptr) { message << ", type: " << value->type()->str(); }
  message << ")";
 }
 throw_lowering_error(node, message.str());
}
torch::jit::Value* create_onnx_cast(torch::jit::Node* insert_before, torch::jit::Value* input, at::ScalarType scalar_type) {
 auto* cast = insert_before->owningGraph()->create(kOnnxCast, {input}, 1);
 cast->copyMetadata(insert_before);
 cast->i_(kAttrTo, native_onnx_tensor_data_type(scalar_type));
 cast->insertBefore(insert_before);
 return cast->output();
}
// Normalized axis for lowerings shaped as op(input, dim, ...): requires a statically known input rank and a
// compile-time constant dim, and reports failures as "<what> axis and input rank must be statically known".
int64_t require_normalized_axis(torch::jit::Node* node, const char* what) {
 const auto input_rank = value_tensor_rank(node->input(0));
 const auto dim = constant_int_value(node->input(1));
 if (!input_rank.has_value() || !dim.has_value()) { throw_lowering_error(node, std::format("{} axis and input rank must be statically known", what)); }
 return normalize_axis(*dim, *input_rank, node);
}
// Inserts an ONNX Cast to the lowered node's output scalar type when it is known and differs from the scalar
// type of input_type_source; otherwise returns value unchanged.
torch::jit::Value* cast_value_to_output_type(torch::jit::Node* node, torch::jit::Value* value, const torch::jit::Value* input_type_source) {
 const auto output_scalar_type = value_scalar_type(node->output());
 const auto input_scalar_type = value_scalar_type(input_type_source);
 if (output_scalar_type.has_value() && input_scalar_type.has_value() && *output_scalar_type != *input_scalar_type) { return create_onnx_cast(node, value, *output_scalar_type); }
 return value;
}
torch::jit::Value* cast_value_to_output_type(torch::jit::Node* node, torch::jit::Value* value) { return cast_value_to_output_type(node, value, value); }
torch::jit::Value* reshape_value_to_output(torch::jit::Node* node, torch::jit::Value* input, torch::jit::Value* output_template) {
 auto* reshape = node->owningGraph()->create(kOnnxReshape, {input, create_output_shape_constant(node, output_template)}, 1);
 reshape->copyMetadata(node);
 reshape->insertBefore(node);
 reshape->output()->copyMetadata(output_template);
 return reshape->output();
}
torch::jit::Value* create_constant_of_shape(torch::jit::Node* node, const at::Tensor& fill_value) {
 const auto output_sizes = value_tensor_sizes(node->output());
 if (!output_sizes.has_value()) { throw_lowering_error(node, "output tensor shape must be statically known"); }
 auto* constant_of_shape = node->owningGraph()->create(kOnnxConstantOfShape, {create_int64s_constant(node, *output_sizes)}, 1);
 constant_of_shape->copyMetadata(node);
 constant_of_shape->t_(kAttrValue, fill_value.reshape({1}));
 constant_of_shape->insertBefore(node);
 constant_of_shape->output()->copyMetadata(node->output());
 return constant_of_shape->output();
}
void lower_passthrough_node(torch::jit::Node* node);
bool is_onnx_node(const torch::jit::Node* node) {
 if (node == nullptr) { return false; }
 const std::string qual_name = node->kind().toQualString();
 return qual_name.starts_with("onnx::");
}
bool is_trivially_removable_prim_node(const torch::jit::Node* node) {
 if (node == nullptr) { return false; }
 switch (node->kind()) {
  case c10::prim::Constant:
  case c10::prim::ListConstruct:
  case c10::prim::ListUnpack:
  case c10::prim::TupleConstruct:
  case c10::prim::TupleUnpack:
  case c10::prim::DictConstruct:
  case c10::prim::GetAttr:
  case c10::prim::NumToTensor: return true;
  default: return false;
 }
}
bool is_safe_to_erase_if_unused(const torch::jit::Node* node) {
 if (node == nullptr || !node->blocks().empty() || node->kind() == c10::prim::Return) { return false; }
 // A graph-valued container is removable only when its entire nested body
 // obeys the same safe policy; unused outer outputs do not erase effects.
 for (const auto attribute : node->attributeNames()) {
  const auto safe_graph = [](const std::shared_ptr<torch::jit::Graph>& graph) {
   for (const auto* child : graph->nodes())
    if (!is_safe_to_erase_if_unused(child)) return false;
   return true;
  };
  if (node->kindOf(attribute) == torch::jit::AttributeKind::g && !safe_graph(node->g(attribute))) return false;
  if (node->kindOf(attribute) == torch::jit::AttributeKind::gs)
   for (const auto& graph : node->gs(attribute))
    if (!safe_graph(graph)) return false;
 }
 if (is_onnx_node(node) || is_trivially_removable_prim_node(node)) { return true; }
 const auto* op = node->maybeOperator();
 if (op == nullptr || node->hasSideEffects() || op->schema().is_mutable()) { return false; }
 switch (op->aliasAnalysisKind()) {
  case c10::AliasAnalysisKind::PURE_FUNCTION:
  case c10::AliasAnalysisKind::FROM_SCHEMA:
  case c10::AliasAnalysisKind::INTERNAL_SPECIAL_CASE: return true;
  case c10::AliasAnalysisKind::CONSERVATIVE: return false;
 }
 return false;
}
void materialize_initializer_getattrs(torch::jit::Block* block, const LoweringContext& context) {
 if (block == nullptr) { return; }
 for (auto it = block->nodes().begin(); it != block->nodes().end();) {
  auto* node = *it;
  ++it;
  for (auto* child : node->blocks()) { materialize_initializer_getattrs(child, context); }
  if (node->kind() != c10::prim::GetAttr || node->outputs().size() != 1) { continue; }
  const auto initializer = lookup_initializer_tensor(node->output(), context);
  if (!initializer.has_value()) { continue; }
  replace_with_constant_tensor(node, *initializer);
 }
}
std::optional<at::Tensor> tensor_from_supported_constant_value(const torch::jit::Value* value) {
 if (value == nullptr) { return std::nullopt; }
 const auto ivalue = torch::jit::toIValue(value);
 if (!ivalue.has_value()) { return std::nullopt; }
 if (ivalue->isTensor()) { return ivalue->toTensor(); }
 if (ivalue->isBool() || ivalue->isSymBool()) { return make_scalar_tensor(ivalue->toBool() ? 1.0 : 0.0, at::kBool); }
 if (ivalue->isInt() || ivalue->isSymInt()) { return make_scalar_tensor(static_cast<double>(ivalue->toInt()), at::kLong); }
 if (ivalue->isDouble()) { return make_scalar_tensor(ivalue->toDouble(), at::kDouble); }
 if (ivalue->isIntList()) { return make_int64_tensor(ivalue->toIntVector()); }
 if (ivalue->isSymIntList()) {
  std::vector<int64_t> ints;
  for (const auto& sym_int : ivalue->toSymIntVector()) { ints.push_back(sym_int.expect_int()); }
  return make_int64_tensor(ints);
 }
 return std::nullopt;
}
void materialize_remaining_prim_constants(torch::jit::Block* block) {
 if (block == nullptr) { return; }
 for (auto it = block->nodes().begin(); it != block->nodes().end();) {
  auto* node = *it;
  ++it;
  for (auto* child : node->blocks()) { materialize_remaining_prim_constants(child); }
  if (node->kind() != c10::prim::Constant || node->mustBeNone() || node->outputs().size() != 1) { continue; }
  const auto tensor = tensor_from_supported_constant_value(node->output());
  if (!tensor.has_value()) { continue; }
  replace_with_constant_tensor(node, *tensor);
 }
}
void erase_trivially_dead_nodes(torch::jit::Block* block) {
 if (block == nullptr) { return; }
 bool changed = true;
 while (changed) {
  changed = false;
  for (auto it = block->nodes().rbegin(); it != block->nodes().rend();) {
   auto* node = *it;
   ++it;
   for (auto* child : node->blocks()) { erase_trivially_dead_nodes(child); }
   for (const auto attribute : node->attributeNames()) {
    if (node->kindOf(attribute) == torch::jit::AttributeKind::g)
     erase_trivially_dead_nodes(node->g(attribute)->block());
    else if (node->kindOf(attribute) == torch::jit::AttributeKind::gs)
     for (const auto& graph : node->gs(attribute)) erase_trivially_dead_nodes(graph->block());
   }
   bool has_uses = false;
   for (const auto* output : node->outputs()) {
    if (output->hasUses()) {
     has_uses = true;
     break;
    }
   }
   if (!has_uses && is_safe_to_erase_if_unused(node)) {
    node->destroy();
    changed = true;
   }
  }
 }
}
void topologically_sort_block(torch::jit::Block* block) {
 if (block == nullptr) { return; }
 for (auto* node : block->nodes()) {
  for (auto* child : node->blocks()) { topologically_sort_block(child); }
 }
 std::vector<torch::jit::Node*> nodes;
 std::unordered_map<torch::jit::Node*, size_t> original_index;
 size_t index = 0;
 for (auto* node : block->nodes()) {
  nodes.push_back(node);
  original_index.emplace(node, index++);
 }
 if (nodes.size() < 2) { return; }
 std::unordered_map<torch::jit::Node*, size_t> indegree;
 std::unordered_map<torch::jit::Node*, std::vector<torch::jit::Node*>> edges;
 indegree.reserve(nodes.size());
 edges.reserve(nodes.size());
 for (auto* node : nodes) { indegree.emplace(node, 0); }
 for (auto* node : nodes) {
  std::unordered_set<torch::jit::Node*> dependencies;
  for (auto* input : node->inputs()) {
   auto* producer = input->node();
   if (producer == nullptr || producer == node || producer->kind() == c10::prim::Param || producer->owningBlock() != block) { continue; }
   if (!dependencies.insert(producer).second) { continue; }
   edges[producer].push_back(node);
   ++indegree[node];
  }
 }
 std::vector<size_t> ready;
 ready.reserve(nodes.size());
 for (size_t ordinal = 0; ordinal < nodes.size(); ++ordinal) {
  if (indegree.at(nodes[ordinal]) == 0) ready.push_back(ordinal);
 }
 std::make_heap(ready.begin(), ready.end(), std::greater<>{});
 std::vector<torch::jit::Node*> sorted;
 sorted.reserve(nodes.size());
 while (!ready.empty()) {
  std::pop_heap(ready.begin(), ready.end(), std::greater<>{});
  auto* node = nodes[ready.back()];
  ready.pop_back();
  sorted.push_back(node);
  const auto edge_it = edges.find(node);
  if (edge_it == edges.end()) { continue; }
  for (auto* user : edge_it->second) {
   auto& degree = indegree.at(user);
   TORCH_INTERNAL_ASSERT(degree > 0);
   --degree;
   if (degree == 0) {
    ready.push_back(original_index.at(user));
    std::push_heap(ready.begin(), ready.end(), std::greater<>{});
   }
  }
 }
 if (sorted.size() != nodes.size()) { throw std::runtime_error("RF-DETR ONNX export produced a cyclic or unsortable lowered graph"); }
 for (auto* node : sorted) { node->moveBefore(block->return_node()); }
}
void collect_non_onnx_node_kinds(const torch::jit::Block* block, std::map<std::string, size_t>* counts) {
 if (block == nullptr || counts == nullptr) { return; }
 for (const auto* node : block->nodes()) {
  for (const auto* child : node->blocks()) { collect_non_onnx_node_kinds(child, counts); }
  if (node->mustBeNone() || node->kind() == c10::Symbol::onnx("LocalFunctionDef")) { continue; }
  if (node->kind().is_onnx()) { continue; }
  ++(*counts)[node->kind().toQualString()];
 }
}
void validate_graph_is_onnx_only(const torch::jit::Graph* graph) {
 std::map<std::string, size_t> counts;
 collect_non_onnx_node_kinds(graph->block(), &counts);
 if (counts.empty()) { return; }
 std::ostringstream message;
 message << "native ONNX lowering left non-ONNX nodes:";
 bool first = true;
 for (const auto& [kind, count] : counts) {
  message << (first ? " " : ", ") << kind << " x" << count;
  first = false;
 }
 throw std::runtime_error(message.str());
}
void lower_cast_like_node(torch::jit::Node* node) {
 const auto target_scalar_type = extract_target_scalar_type(node);
 if (!target_scalar_type.has_value()) { throw std::runtime_error(std::string("RF-DETR ONNX export requires a statically known target dtype for ") + node->kind().toQualString()); }
 const auto input_scalar_type = value_scalar_type(node->input(0));
 if (input_scalar_type.has_value() && *input_scalar_type == *target_scalar_type) {
  node->output()->replaceAllUsesWith(node->input(0));
  node->destroy();
  return;
 }
 auto* cast = node->owningGraph()->create(kOnnxCast, {node->input(0)}, 1);
 cast->i_(kAttrTo, native_onnx_tensor_data_type(*target_scalar_type));
 replace_node_with(node, cast);
}
void lower_convolution_node(torch::jit::Node* node, const LoweringContext& context) {
 const bool depthwise = node->kind() == kSegmentationDepthwise;
 if (depthwise) require_input_count(node, 4);
 if (!depthwise && node->inputs().size() < 9) { throw_lowering_error(node, "expected at least 9 inputs, got " + std::to_string(node->inputs().size())); }
 auto weight_sizes = value_tensor_sizes(node->input(1));
 if (!weight_sizes.has_value()) {
  if (const auto weight_tensor = lookup_initializer_tensor(node->input(1), context)) { weight_sizes = weight_tensor->sizes().vec(); }
 }
 if (!weight_sizes.has_value() || weight_sizes->size() < 3) {
  const auto* weight = node->input(1);
  const auto attribute_name = full_attribute_name(weight, context.graph);
  throw_lowering_error(node,
   std::format("weight tensor shape must be statically known (value={}, producer={}, attribute={})", weight->debugName(), weight->node()->kind().toQualString(), attribute_name.value_or("<none>")));
 }
 if (depthwise && (weight_sizes->size() != 4 || weight_sizes->at(1) != 1 || weight_sizes->at(2) != 3 || weight_sizes->at(3) != 3)) {
  throw_lowering_error(node, "segmentation depthwise requires a [channels,1,3,3] kernel");
 }
 const auto unit = std::optional<std::vector<int64_t>>{{1, 1}};
 const auto stride = depthwise ? unit : constant_int_list_value(node->input(3));
 const auto padding = depthwise ? unit : constant_int_list_value(node->input(4));
 const auto dilation = depthwise ? unit : constant_int_list_value(node->input(5));
 const auto transposed = depthwise ? std::optional<bool>{false} : constant_bool_value(node->input(6));
 const auto output_padding = depthwise ? std::optional<std::vector<int64_t>>{{0, 0}} : constant_int_list_value(node->input(7));
 const auto groups = depthwise ? std::optional<int64_t>{weight_sizes->front()} : constant_int_value(node->input(8));
 if (!stride.has_value() || !padding.has_value() || !dilation.has_value() || !transposed.has_value() || !output_padding.has_value() || !groups.has_value()) {
  std::vector<std::string> missing;
  if (!stride.has_value()) { missing.emplace_back("stride"); }
  if (!padding.has_value()) { missing.emplace_back("padding"); }
  if (!dilation.has_value()) { missing.emplace_back("dilation"); }
  if (!transposed.has_value()) { missing.emplace_back("transposed"); }
  if (!output_padding.has_value()) { missing.emplace_back("output_padding"); }
  if (!groups.has_value()) { missing.emplace_back("groups"); }
  throw_lowering_error(node, format_missing_parameters("convolution parameters must be compile-time constants", missing));
 }
 if (*transposed) { throw_lowering_error(node, "transposed convolutions are not supported by the native exporter"); }
 for (const int64_t value : *output_padding) {
  if (value != 0) { throw_lowering_error(node, "non-zero output_padding requires ConvTranspose lowering"); }
 }
 std::vector<int64_t> kernel_shape(weight_sizes->begin() + 2, weight_sizes->end());
 if (kernel_shape.empty()) { throw_lowering_error(node, "kernel shape must have at least one spatial dimension"); }
 if (stride->size() != kernel_shape.size() || padding->size() != kernel_shape.size() || dilation->size() != kernel_shape.size()) {
  throw_lowering_error(node, "convolution parameter rank does not match kernel rank");
 }
 std::vector<torch::jit::Value*> conv_inputs{node->input(0), node->input(1)};
 const bool has_bias = !node->input(2)->mustBeNone();
 auto bias_rank = value_tensor_rank(node->input(2));
 if (!bias_rank.has_value()) {
  if (const auto bias_tensor = lookup_initializer_tensor(node->input(2), context)) { bias_rank = static_cast<size_t>(bias_tensor->dim()); }
 }
 const bool bias_is_onnx_compatible = has_bias && bias_rank.has_value() && *bias_rank == 1;
 if (bias_is_onnx_compatible) { conv_inputs.push_back(node->input(2)); }
 if (depthwise && !node->input(3)->mustBeNone()) {
  const auto dtype = constant_int_value(node->input(3));
  if (!dtype) throw_lowering_error(node, "depthwise autocast dtype must be constant");
  for (auto*& input : conv_inputs) {
   const auto scalar = value_scalar_type(input);
   if (!scalar) throw_lowering_error(node, "depthwise autocast operand dtype must be known");
   if (*scalar == at::kDouble || *scalar == static_cast<at::ScalarType>(*dtype)) continue;
   auto* cast = node->owningGraph()->create(kOnnxCast, {input}, 1);
   cast->i_(kAttrTo, native_onnx_tensor_data_type(static_cast<at::ScalarType>(*dtype)));
   cast->insertBefore(node);
   input = cast->output();
  }
 }
 auto* conv = node->owningGraph()->create(kOnnxConv, conv_inputs, 1);
 conv->copyMetadata(node);
 conv->is_(kAttrKernelShape, kernel_shape);
 conv->is_(kAttrStrides, *stride);
 conv->is_(kAttrDilations, *dilation);
 conv->i_(kAttrGroup, *groups);
 std::vector<int64_t> pads;
 pads.reserve(padding->size() * 2);
 pads.insert(pads.end(), padding->begin(), padding->end());
 pads.insert(pads.end(), padding->begin(), padding->end());
 conv->is_(kAttrPads, pads);
 conv->insertBefore(node);
 conv->output()->copyMetadata(node->output());
 torch::jit::Value* replacement = conv->output();
 if (has_bias && !bias_is_onnx_compatible) {
  auto* add = node->owningGraph()->create(kOnnxAdd, {conv->output(), node->input(2)}, 1);
  add->copyMetadata(node);
  add->insertAfter(conv);
  add->output()->copyMetadata(node->output());
  replacement = add->output();
 }
 node->output()->replaceAllUsesWith(replacement);
 node->destroy();
}
void lower_static_reshape_node(torch::jit::Node* node) {
 if (node->outputs().size() != 1) { throw_lowering_error(node, "expected a single output"); }
 auto* reshape = node->owningGraph()->create(kOnnxReshape, {node->input(0), create_output_shape_constant(node, node->output())}, 1);
 replace_node_with(node, reshape);
}
void lower_transpose_node(torch::jit::Node* node) {
 require_input_count(node, 3);
 const auto input_rank = value_tensor_rank(node->input(0));
 if (!input_rank.has_value()) { throw_lowering_error(node, "input tensor rank must be statically known"); }
 const auto dim0 = constant_int_value(node->input(1));
 const auto dim1 = constant_int_value(node->input(2));
 if (!dim0.has_value() || !dim1.has_value()) { throw_lowering_error(node, "transpose dims must be compile-time constants"); }
 std::vector<int64_t> perm;
 perm.reserve(*input_rank);
 for (size_t i = 0; i < *input_rank; ++i) { perm.push_back(static_cast<int64_t>(i)); }
 const int64_t axis0 = normalize_axis(*dim0, *input_rank, node, "dim0");
 const int64_t axis1 = normalize_axis(*dim1, *input_rank, node, "dim1");
 std::swap(perm[static_cast<size_t>(axis0)], perm[static_cast<size_t>(axis1)]);
 // CLEANUP-IGNORE: Transpose construction and node replacement already use the shared lowering owner; the callers derive different permutation semantics.
 LoweredNodeChain chain(node);
 replace_node_with(node, chain.append_transpose(node->input(0), perm)->output());
}
void lower_t_node(torch::jit::Node* node) {
 if (node->inputs().size() != 1 || node->outputs().size() != 1) { throw_lowering_error(node, "expected t(self) -> Tensor"); }
 auto input_rank = value_tensor_rank(node->input(0));
 if (!input_rank.has_value()) {
  if (const auto output_sizes = value_tensor_sizes(node->output())) { input_rank = output_sizes->size(); }
 }
 if (!input_rank.has_value()) { throw_lowering_error(node, "input tensor rank must be statically known"); }
 if (*input_rank <= 1) {
  lower_passthrough_node(node);
  return;
 }
 if (*input_rank != 2) { throw_lowering_error(node, "t only supports tensors with rank <= 2"); }
 LoweredNodeChain chain(node);
 replace_node_with(node, chain.append_transpose(node->input(0), std::vector<int64_t>{1, 0})->output());
}
void lower_permute_node(torch::jit::Node* node) {
 require_input_count(node, 2);
 const auto input_rank = value_tensor_rank(node->input(0));
 const auto dims = constant_int_list_value(node->input(1));
 if (!input_rank.has_value() || !dims.has_value()) { throw_lowering_error(node, "permute dims and input rank must be statically known"); }
 if (dims->size() != *input_rank) { throw_lowering_error(node, "permute rank does not match input rank"); }
 auto perm = normalize_axes(*dims, *input_rank, node, "permute dim");
 // CLEANUP-IGNORE: Transpose construction and node replacement already use the shared lowering owner; the callers derive different permutation semantics.
 LoweredNodeChain chain(node);
 replace_node_with(node, chain.append_transpose(node->input(0), perm)->output());
}
void lower_passthrough_node(torch::jit::Node* node) {
 if (node->inputs().empty() || node->outputs().size() != 1) { throw_lowering_error(node, "expected a single-input passthrough node"); }
 node->output()->replaceAllUsesWith(node->input(0));
 node->destroy();
}
void lower_dropout_node(torch::jit::Node* node) {
 if (node->inputs().size() != 3 || node->outputs().size() != 1) { throw_lowering_error(node, "expected dropout(input, p, train) -> Tensor"); }
 const auto train = constant_bool_value(node->input(2));
 const auto p = constant_double_value(node->input(1));
 if (!train.has_value()) { throw_lowering_error(node, "dropout train flag must be a compile-time constant"); }
 if (!p.has_value()) { throw_lowering_error(node, "dropout probability must be a compile-time constant"); }
 if (*train && *p != 0.0) { throw_lowering_error(node, "training dropout is not supported by the native exporter"); }
 lower_passthrough_node(node);
}
torch::jit::Value* materialize_layer_norm_affine_input(torch::jit::Node* node, torch::jit::Value* value, const std::vector<int64_t>& normalized_shape, at::ScalarType scalar_type, double fill_value) {
 if (!is_none_value(value)) { return materialize_tensor_input(node, value, scalar_type); }
 int64_t numel = 1;
 for (const int64_t dim : normalized_shape) {
  if (dim < 0) { throw_lowering_error(node, "layer_norm affine shape must be statically known"); }
  numel *= dim;
 }
 at::Tensor tensor;
 if (scalar_type == at::kBool || scalar_type == at::kByte || scalar_type == at::kChar || scalar_type == at::kShort || scalar_type == at::kInt || scalar_type == at::kLong) {
  tensor = at::tensor(std::vector<int64_t>(static_cast<size_t>(numel), static_cast<int64_t>(fill_value)), at::TensorOptions().dtype(scalar_type));
 } else {
  tensor = at::tensor(std::vector<double>(static_cast<size_t>(numel), fill_value), at::TensorOptions().dtype(scalar_type));
 }
 return create_constant_value(node, tensor.reshape(normalized_shape));
}
void lower_layer_norm_node(torch::jit::Node* node) {
 if (node->inputs().size() != 6 || (node->outputs().size() != 1 && node->outputs().size() != 3)) { throw_lowering_error(node, "expected layer_norm/native_layer_norm inputs and outputs"); }
 const auto normalized_shape = constant_int_list_value(node->input(1));
 if (!normalized_shape.has_value() || normalized_shape->empty()) { throw_lowering_error(node, "normalized_shape must be a compile-time constant list"); }
 auto input_rank = value_tensor_rank(node->input(0));
 const auto output_sizes = value_tensor_sizes(node->output(0));
 if (!input_rank.has_value() && output_sizes.has_value()) { input_rank = output_sizes->size(); }
 if (!input_rank.has_value()) { throw_lowering_error(node, "input rank must be statically known"); }
 if (normalized_shape->size() > *input_rank) { throw_lowering_error(node, "normalized_shape rank exceeds input rank"); }
 const auto epsilon = constant_double_value(node->input(4));
 if (!epsilon.has_value()) { throw_lowering_error(node, "epsilon must be a compile-time constant"); }
 const auto scalar_type = value_scalar_type(node->input(0)).value_or(value_scalar_type(node->output(0)).value_or(at::kFloat));
 const auto axis = normalized_shape->size() == 1 ? std::int64_t{-1} : static_cast<int64_t>(*input_rank - normalized_shape->size());
 std::vector<torch::jit::Value*> inputs{
  node->input(0), materialize_layer_norm_affine_input(node, node->input(2), *normalized_shape, scalar_type, 1.0),
  materialize_layer_norm_affine_input(node, node->input(3), *normalized_shape, scalar_type, 0.0)
 };
 auto* layer_norm = node->owningGraph()->create(kOnnxLayerNormalization, inputs, node->outputs().size());
 layer_norm->copyMetadata(node);
 layer_norm->i_(kAttrAxis, axis);
 layer_norm->f_(kAttrEpsilon, static_cast<float>(*epsilon));
 layer_norm->insertBefore(node);
 for (size_t i = 0; i < node->outputs().size(); ++i) {
  layer_norm->output(i)->copyMetadata(node->output(i));
  node->output(i)->replaceAllUsesWith(layer_norm->output(i));
 }
 node->destroy();
}
void lower_cat_node(torch::jit::Node* node) {
 require_input_count(node, 2);
 const auto tensors = tensor_list_inputs(node->input(0));
 if (!tensors.has_value() || tensors->empty()) { throw_lowering_error(node, "cat requires a statically known tensor list"); }
 const auto input_rank = value_tensor_rank(tensors->front());
 const auto dim = constant_int_value(node->input(1));
 if (!input_rank.has_value() || !dim.has_value()) { throw_lowering_error(node, "cat axis and input rank must be statically known"); }
 auto* concat = node->owningGraph()->create(kOnnxConcat, *tensors, 1);
 concat->i_(kAttrAxis, normalize_axis(*dim, *input_rank, node));
 replace_node_with(node, concat);
}
void lower_stack_node(torch::jit::Node* node) {
 require_input_count(node, 2);
 const auto tensors = tensor_list_inputs(node->input(0));
 if (!tensors.has_value() || tensors->empty()) { throw_lowering_error(node, "stack requires a statically known tensor list"); }
 const auto output_sizes = value_tensor_sizes(node->output());
 const auto output_rank = value_tensor_rank(node->output());
 const auto dim = constant_int_value(node->input(1));
 if (!output_sizes.has_value() || !output_rank.has_value() || !dim.has_value()) { throw_lowering_error(node, "stack output shape and axis must be statically known"); }
 const int64_t axis = normalize_axis(*dim, *output_rank, node);
 std::vector<torch::jit::Value*> unsqueezed;
 unsqueezed.reserve(tensors->size());
 std::vector<int64_t> unsqueezed_shape = *output_sizes;
 unsqueezed_shape[static_cast<size_t>(axis)] = 1;
 for (auto* tensor : *tensors) {
  auto* reshape = node->owningGraph()->create(kOnnxReshape, {tensor, create_int64s_constant(node, unsqueezed_shape)}, 1);
  reshape->copyMetadata(node);
  reshape->insertBefore(node);
  unsqueezed.push_back(reshape->output());
 }
 auto* concat = node->owningGraph()->create(kOnnxConcat, unsqueezed, 1);
 concat->i_(kAttrAxis, axis);
 replace_node_with(node, concat);
}
void lower_expand_node(torch::jit::Node* node) {
 auto* expand = node->owningGraph()->create(kOnnxExpand, {node->input(0), create_output_shape_constant(node, node->output())}, 1);
 replace_node_with(node, expand);
}
void lower_repeat_node(torch::jit::Node* node) {
 require_input_count(node, 2);
 const auto repeats = constant_int_list_value(node->input(1));
 if (!repeats.has_value()) { throw_lowering_error(node, "repeat factors must be compile-time constants"); }
 const auto input_sizes = value_tensor_sizes(node->input(0));
 if (!input_sizes.has_value()) { throw_lowering_error(node, "repeat input shape must be statically known"); }
 torch::jit::Value* repeated_input = node->input(0);
 const std::vector<int64_t>& normalized_repeats = *repeats;
 if (normalized_repeats.size() < input_sizes->size()) { throw_lowering_error(node, "repeat rank smaller than input rank is not supported"); }
 if (normalized_repeats.size() > input_sizes->size()) {
  std::vector<int64_t> reshape_sizes(normalized_repeats.size() - input_sizes->size(), 1);
  reshape_sizes.insert(reshape_sizes.end(), input_sizes->begin(), input_sizes->end());
  auto* reshape = node->owningGraph()->create(kOnnxReshape, {node->input(0), create_int64s_constant(node, reshape_sizes)}, 1);
  reshape->copyMetadata(node);
  reshape->insertBefore(node);
  repeated_input = reshape->output();
 }
 auto* tile = node->owningGraph()->create(kOnnxTile, {repeated_input, create_int64s_constant(node, normalized_repeats)}, 1);
 replace_node_with(node, tile);
}
void lower_repeat_interleave_node(torch::jit::Node* node) {
 if (node->inputs().size() < 3) throw_lowering_error(node, "repeat_interleave requires scalar repeats and an axis");
 // CLEANUP-OFF: Repeat count and repetition axis are distinct operator operands; constant decoding already has a shared owner.
 const auto repeats = constant_int_value(node->input(1));
 const auto dimension = constant_int_value(node->input(2));
 // CLEANUP-ON
 const auto sizes = value_tensor_sizes(node->input(0));
 if (!repeats || *repeats <= 0 || !dimension || !sizes) throw_lowering_error(node, "repeat_interleave requires static positive repeats and shape");
 const auto axis = normalize_axis(*dimension, sizes->size(), node);
 std::vector<int64_t> indices;
 if (sizes->at(axis) > std::numeric_limits<int64_t>::max() / *repeats) throw_lowering_error(node, "repeat_interleave extent overflows");
 indices.reserve(sizes->at(axis) * *repeats);
 for (int64_t index = 0; index < sizes->at(axis); ++index)
  for (int64_t repeat = 0; repeat < *repeats; ++repeat) indices.push_back(index);
 auto* gather = node->owningGraph()->create(kOnnxGather, {node->input(0), create_int64s_constant(node, indices)}, 1);
 gather->i_(kAttrAxis, axis);
 replace_node_with(node, gather);
}
void lower_expand_as_node(torch::jit::Node* node) {
 const auto sizes = value_tensor_sizes(node->output());
 if (!sizes) throw_lowering_error(node, "expand_as requires the fixed export shape");
 auto* expanded = node->owningGraph()->create(kOnnxExpand, {node->input(0), create_int64s_constant(node, *sizes)}, 1);
 replace_node_with(node, expanded);
}
void lower_nan_to_num_node(torch::jit::Node* node) {
 require_input_count(node, 4);
 const auto type = value_scalar_type(node->input(0)).value_or(at::kFloat);
 const double maximum = type == at::kHalf ? 65504.0 : type == at::kDouble ? std::numeric_limits<double>::max() : type == at::kBFloat16 ? std::ldexp(255.0, 120) : std::numeric_limits<float>::max();
 const auto replacement = [&](size_t index, double fallback) {
  const auto scalar = is_none_value(node->input(index)) ? std::optional<double>(fallback) : constant_double_value(node->input(index));
  if (!scalar) throw_lowering_error(node, "nan_to_num requires constant replacements");
  return create_constant_value(node, make_scalar_tensor(*scalar, type));
 };
 LoweredNodeChain chain(node);
 auto* input = node->input(0);
 auto* nan = chain.append(c10::Symbol::fromQualString("onnx::IsNaN"), {input});
 auto* positive = chain.append(kOnnxEqual, {input, create_constant_value(node, make_scalar_tensor(std::numeric_limits<double>::infinity(), type))});
 auto* negative = chain.append(kOnnxEqual, {input, create_constant_value(node, make_scalar_tensor(-std::numeric_limits<double>::infinity(), type))});
 auto* selected = chain.append(kOnnxWhere, {nan->output(), replacement(1, 0), input});
 selected = chain.append(kOnnxWhere, {positive->output(), replacement(2, maximum), selected->output()});
 selected = chain.append(kOnnxWhere, {negative->output(), replacement(3, -maximum), selected->output()});
 replace_node_with(node, selected->output());
}
void lower_softmax_node(torch::jit::Node* node) {
 require_input_count(node, 3);
 const int64_t axis = require_normalized_axis(node, "softmax");
 auto* softmax = node->owningGraph()->create(kOnnxSoftmax, {node->input(0)}, 1);
 softmax->copyMetadata(node);
 softmax->i_(kAttrAxis, axis);
 softmax->insertBefore(node);
 replace_node_with(node, cast_value_to_output_type(node, softmax->output(), node->input(0)));
}
void lower_unary_node(torch::jit::Node* node, c10::Symbol onnx_kind) {
 auto* unary = node->owningGraph()->create(onnx_kind, {node->input(0)}, 1);
 replace_node_with(node, unary);
}
void lower_silu_node(torch::jit::Node* node) {
 require_input_count(node, 1);
 LoweredNodeChain chain(node);
 auto* sigmoid = chain.append(kOnnxSigmoid, {node->input(0)});
 replace_node_with(node, chain.append(kOnnxMul, {node->input(0), sigmoid->output()})->output());
}
void lower_gelu_node(torch::jit::Node* node) {
 require_input_count(node, 2);
 const auto approximate = constant_string_value(node->input(1));
 if (!approximate.has_value() || *approximate != "none") { throw_lowering_error(node, "only approximate='none' is supported"); }
 const auto scalar_type = value_scalar_type(node->input(0)).value_or(at::kFloat);
 LoweredNodeChain chain(node);
 auto* div = chain.append(kOnnxDiv, {node->input(0), create_scalar_constant(node, std::numbers::sqrt2, scalar_type)});
 auto* erf = chain.append(kOnnxErf, {div->output()});
 auto* add = chain.append(kOnnxAdd, {erf->output(), create_scalar_constant(node, 1.0, scalar_type)});
 auto* half_mul = chain.append(kOnnxMul, {node->input(0), create_scalar_constant(node, 0.5, scalar_type)});
 auto* output = chain.append(kOnnxMul, {half_mul->output(), add->output()});
 replace_node_with(node, output->output());
}
void lower_one_sided_clamp_node(torch::jit::Node* node, const c10::Symbol onnx_kind) {
 const auto scalar_type = value_scalar_type(node->input(0)).value_or(at::kFloat);
 const auto inputs = materialize_clamp_bound_inputs(node, 1, scalar_type);
 replace_with_binary_onnx_node(node, onnx_kind, inputs[0], inputs[1]);
}
void lower_clamp_min_node(torch::jit::Node* node) { lower_one_sided_clamp_node(node, kOnnxMax); }
void lower_clamp_max_node(torch::jit::Node* node) { lower_one_sided_clamp_node(node, kOnnxMin); }
void lower_clamp_node(torch::jit::Node* node) {
 const auto scalar_type = value_scalar_type(node->input(0)).value_or(at::kFloat);
 auto* clip = node->owningGraph()->create(kOnnxClip, materialize_clip_inputs(node, scalar_type), 1);
 replace_node_with(node, clip);
}
void lower_binary_arithmetic_node(torch::jit::Node* node, c10::Symbol onnx_kind) {
 auto inputs = materialize_binary_inputs(node, node->output());
 torch::jit::Value* lhs = inputs.lhs;
 torch::jit::Value* rhs = inputs.rhs;
 if ((node->kind() == kAtenAdd || node->kind() == kAtenSub) && node->inputs().size() == 3) {
  rhs = scale_tensor_input_by_alpha(node, rhs, node->input(2), inputs.preferred_scalar_type);
 } else if (node->kind() == kAtenRsub && node->inputs().size() == 3) {
  lhs = scale_tensor_input_by_alpha(node, lhs, node->input(2), inputs.preferred_scalar_type);
 } else if (node->kind() == kAtenDiv && node->inputs().size() == 3) {
  if (!is_none_value(node->input(2))) { throw_lowering_error(node, "rounding_mode is not supported"); }
 }
 if (node->kind() == kAtenRsub) { std::swap(lhs, rhs); }
 replace_with_binary_onnx_node(node, onnx_kind, lhs, rhs);
}
void lower_inplace_add_node(torch::jit::Node* node) {
 if (node->inputs().size() < 2 || node->inputs().size() > 3 || node->outputs().size() != 1) { throw_lowering_error(node, "expected add_(self, other[, alpha]) -> Tensor"); }
 auto inputs = materialize_binary_inputs(node, node->output());
 torch::jit::Value* rhs = inputs.rhs;
 if (node->inputs().size() == 3) { rhs = scale_tensor_input_by_alpha(node, rhs, node->input(2), inputs.preferred_scalar_type); }
 replace_inplace_with_binary_onnx_node(node, kOnnxAdd, inputs.lhs, rhs);
}
void lower_arange_node(torch::jit::Node* node) {
 if (node->outputs().size() != 1) { throw_lowering_error(node, "expected a single arange output"); }
 torch::jit::Value* start_value = nullptr;
 torch::jit::Value* end_value = nullptr;
 torch::jit::Value* step_value = nullptr;
 if (node->inputs().size() == 5) {
  end_value = node->input(0);
 } else if (node->inputs().size() == 6) {
  start_value = node->input(0);
  end_value = node->input(1);
 } else if (node->inputs().size() == 7) {
  start_value = node->input(0);
  end_value = node->input(1);
  step_value = node->input(2);
 } else {
  throw_lowering_error(node, "unsupported arange overload");
 }
 const auto scalar_type = value_scalar_type(node->output()).value_or(at::kFloat);
 torch::jit::Value* start = start_value != nullptr ? materialize_tensor_input(node, start_value, scalar_type) : create_scalar_constant(node, 0.0, scalar_type);
 torch::jit::Value* limit = materialize_tensor_input(node, end_value, scalar_type);
 torch::jit::Value* delta = step_value != nullptr ? materialize_tensor_input(node, step_value, scalar_type) : create_scalar_constant(node, 1.0, scalar_type);
 if (step_value != nullptr) {
  const auto step_const = constant_double_value(step_value);
  if (step_const.has_value() && *step_const == 0.0) { throw_lowering_error(node, "arange step must be non-zero"); }
 }
 auto* range = node->owningGraph()->create(kOnnxRange, {start, limit, delta}, 1);
 replace_node_with(node, range);
}
void lower_einsum_bchw_bnc_to_bnhw_node(torch::jit::Node* node, torch::jit::Value* spatial_features, torch::jit::Value* query_features) {
 const auto spatial_sizes = value_tensor_sizes(spatial_features);
 const auto query_sizes = value_tensor_sizes(query_features);
 const auto output_sizes = value_tensor_sizes(node->output());
 if (!spatial_sizes.has_value() || !query_sizes.has_value() || !output_sizes.has_value() || spatial_sizes->size() != 4 || query_sizes->size() != 3 || output_sizes->size() != 4) {
  throw_lowering_error(node, "einsum bchw,bnc->bnhw requires statically known 4D/3D/4D tensor shapes");
 }
 const int64_t batch = spatial_sizes->at(0);
 const int64_t channels = spatial_sizes->at(1);
 const int64_t height = spatial_sizes->at(2);
 const int64_t width = spatial_sizes->at(3);
 const int64_t query_batch = query_sizes->at(0);
 const int64_t num_queries = query_sizes->at(1);
 const int64_t query_channels = query_sizes->at(2);
 if (batch != query_batch || channels != query_channels) { throw_lowering_error(node, "einsum bchw,bnc->bnhw requires matching batch and channel dimensions"); }
 if (output_sizes->at(0) != batch || output_sizes->at(1) != num_queries || output_sizes->at(2) != height || output_sizes->at(3) != width) {
  throw_lowering_error(node, "einsum output shape does not match statically inferred bnhw dimensions");
 }
 LoweredNodeChain chain(node);
 auto* spatial_transpose = chain.append_transpose(spatial_features, {0, 2, 3, 1});
 auto* spatial_flatten = chain.append(kOnnxReshape, {spatial_transpose->output(), create_int64s_constant(node, {batch, height * width, channels})});
 auto* query_transpose = chain.append_transpose(query_features, {0, 2, 1});
 auto* matmul = chain.append(kOnnxMatMul, {spatial_flatten->output(), query_transpose->output()});
 auto* logits_transpose = chain.append_transpose(matmul->output(), {0, 2, 1});
 auto* reshape = chain.append(kOnnxReshape, {logits_transpose->output(), create_output_shape_constant(node, node->output())});
 replace_node_with(node, reshape->output());
}
void lower_einsum_node(torch::jit::Node* node) {
 if (node->inputs().size() < 2 || node->outputs().size() != 1) { throw_lowering_error(node, "expected einsum(equation, tensors[, path]) -> Tensor"); }
 const auto equation = constant_string_value(node->input(0));
 if (!equation.has_value() || equation->empty()) { throw_lowering_error(node, "einsum equation must be a compile-time constant string"); }
 const auto tensors = tensor_list_inputs(node->input(1));
 if (!tensors.has_value() || tensors->empty()) { throw_lowering_error(node, "einsum tensor list must be statically known"); }
 if (tensors->size() > 2) { throw_lowering_error(node, "einsum with more than two inputs is not supported by the native exporter"); }
 if (equation->find("...") != std::string::npos) { throw_lowering_error(node, "einsum with ellipsis is not supported by the native exporter"); }
 if (*equation == "bchw,bnc->bnhw") {
  lower_einsum_bchw_bnc_to_bnhw_node(node, tensors->at(0), tensors->at(1));
  return;
 }
 throw_lowering_error(node, "unsupported einsum equation " + *equation);
}
void lower_binary_comparison_node(torch::jit::Node* node, c10::Symbol onnx_kind) {
 const auto inputs = materialize_binary_inputs(node, node->input(1));
 replace_with_binary_onnx_node(node, onnx_kind, inputs.lhs, inputs.rhs);
}
void lower_not_equal_node(torch::jit::Node* node) {
 const auto inputs = materialize_binary_inputs(node, node->input(1));
 replace_node_with(node, create_negated_binary_comparison(node, kOnnxEqual, inputs.lhs, inputs.rhs));
}
bool is_explicit_bool_literal(const torch::jit::Value* value) {
 if (value != nullptr && value->type() != nullptr && value->type()->kind() == c10::TypeKind::BoolType) { return true; }
 const auto ivalue = torch::jit::toIValue(value);
 if (ivalue.has_value()) { return is_bool_literal_value(*ivalue); }
 if (value == nullptr) { return false; }
 const auto* node = value->node();
 if (node->kind() != c10::prim::Constant || !node->hasAttribute(kAttrValue)) { return false; }
 if (node->kindOf(kAttrValue) == torch::jit::AttributeKind::ival) { return is_bool_literal_value(node->ival(kAttrValue)); }
 return false;
}
void ensure_bool_bitwise_operand(torch::jit::Node* node, torch::jit::Value* value, bool output_is_bool) {
 if (const auto scalar_type = resolved_scalar_type(value)) {
  if (*scalar_type != at::kBool) { throw_integer_bitwise_and_unsupported(node); }
  return;
 }
 if (is_explicit_bool_literal(value)) { return; }
 if (constant_int_value(value).has_value() || constant_double_value(value).has_value()) { throw_integer_bitwise_and_unsupported(node); }
 if ((is_tensor_value(value) || constant_bool_value(value).has_value()) && output_is_bool) { return; }
 throw_lowering_error(node, "bitwise_and operand types must resolve to bool");
}
bool resolved_bool_bitwise_output_is_bool(torch::jit::Node* node) {
 const auto output_scalar_type = resolved_scalar_type(node->output());
 if (output_scalar_type.has_value() && *output_scalar_type != at::kBool) { throw_integer_bitwise_and_unsupported(node); }
 return !output_scalar_type.has_value() || *output_scalar_type == at::kBool;
}
std::array<torch::jit::Value*, 2> materialize_bool_bitwise_inputs(torch::jit::Node* node, const bool output_is_bool) {
 std::array<torch::jit::Value*, 2> inputs{
  node->input(0),
  node->input(1),
 };
 for (auto*& input : inputs) {
  ensure_bool_bitwise_operand(node, input, output_is_bool);
  input = materialize_tensor_input(node, input, at::kBool);
 }
 return inputs;
}
torch::jit::Node* create_lowered_bool_and_node(torch::jit::Node* node) {
 if (node->inputs().size() != 2 || node->outputs().size() != 1) { throw_lowering_error(node, "expected bitwise/logical and with 2 inputs and 1 output"); }
 const auto inputs = materialize_bool_bitwise_inputs(node, resolved_bool_bitwise_output_is_bool(node));
 return node->owningGraph()->create(kOnnxAnd, {inputs[0], inputs[1]}, 1);
}
void lower_bool_and_node(torch::jit::Node* node) { replace_node_with(node, create_lowered_bool_and_node(node)); }
void lower_inplace_bool_and_node(torch::jit::Node* node) {
 if (node->inputs().size() != 2 || node->outputs().size() != 1) { throw_lowering_error(node, "expected bitwise_and_(self, other) -> Tensor"); }
 auto* and_node = create_lowered_bool_and_node(node);
 replace_node_with(node, and_node, true);
}
// input(0)'s rank plus the two compile-time operands the axis-shaped lowerings need. `Second` is
// bool for the reductions and int64_t for indexing.
template <typename Second>
struct RankedAxisArgs {
 size_t input_rank;
 int64_t dim;
 Second second;
};
// Single owner of the "rank plus two static operands" precondition: reads input(0)'s rank, input(1)
// as a constant axis and input(2) through `read_second`, rejecting the node with one diagnostic when
// any of the three is not statically known.
template <typename ReadSecond>
auto extract_ranked_axis_args(torch::jit::Node* node, const char* error_context, ReadSecond&& read_second) {
 // CLEANUP-IGNORE: These operand reads have different meaning: an axis in ranked extraction and a result count in top-k.
 const auto input_rank = value_tensor_rank(node->input(0));
 const auto dim = constant_int_value(node->input(1));
 const auto second = read_second(node->input(2));
 if (!input_rank.has_value() || !dim.has_value() || !second.has_value()) {
  std::vector<std::string> missing;
  if (!input_rank) missing.emplace_back("input rank");
  if (!dim) missing.emplace_back("axis");
  if (!second) missing.emplace_back("operand");
  const auto* input = node->input(0);
  throw_lowering_error(node, std::format("{}; input={}, producer={}, type={}", format_missing_parameters(std::format("{} parameters must be compile-time constants", error_context), missing),
                              input->debugName(), input->node()->kind().toQualString(), input->type()->str()));
 }
 return RankedAxisArgs<std::remove_cvref_t<decltype(*second)>>{*input_rank, *dim, *second};
}
void lower_select_node(torch::jit::Node* node) {
 require_input_count(node, 3);
 const auto [input_rank, dim, index] = extract_ranked_axis_args(node, "select", constant_int_value);
 std::array<torch::jit::Value*, 2> gather_inputs{
  node->input(0),
  create_constant_value(node, make_scalar_tensor(static_cast<double>(index), at::kLong)),
 };
 auto* gather = node->owningGraph()->create(kOnnxGather, gather_inputs, 1);
 gather->copyMetadata(node);
 gather->i_(kAttrAxis, normalize_axis(dim, input_rank, node));
 gather->insertBefore(node);
 torch::jit::Value* replacement = gather->output();
 if (value_tensor_sizes(node->output()).has_value()) { replacement = reshape_value_to_output(node, gather->output(), node->output()); }
 replace_node_with(node, replacement);
}
void lower_slice_like_node(torch::jit::Node* node, int64_t axis, int64_t start, int64_t end, int64_t step) {
 auto* slice = node->owningGraph()->create(
  kOnnxSlice, {node->input(0), create_int64s_constant(node, {start}), create_int64s_constant(node, {end}), create_int64s_constant(node, {axis}), create_int64s_constant(node, {step})}, 1);
 replace_node_with(node, slice);
}
struct TensorAxisResolution {
 std::optional<int64_t> axis;
 std::optional<std::vector<int64_t>> output_sizes;
};
TensorAxisResolution resolve_tensor_axis_from_dim(torch::jit::Node* node, const std::optional<int64_t> dim) {
 auto input_rank = value_tensor_rank(node->input(0));
 auto output_sizes = value_tensor_sizes(node->output());
 if (!input_rank.has_value() && output_sizes.has_value()) { input_rank = output_sizes->size(); }
 std::optional<int64_t> axis;
 if (dim.has_value()) { axis = input_rank.has_value() ? std::optional<int64_t>(normalize_axis(*dim, *input_rank, node)) : (*dim >= 0 ? dim : std::nullopt); }
 return {axis, std::move(output_sizes)};
}
void lower_slice_node(torch::jit::Node* node) {
 require_input_count(node, 5);
 const auto dim = constant_int_value(node->input(1));
 auto step = is_none_value(node->input(4)) ? std::optional<int64_t>(1) : constant_int_value(node->input(4));
 const TensorAxisResolution axis_resolution = resolve_tensor_axis_from_dim(node, dim);
 const std::optional<int64_t>& axis = axis_resolution.axis;
 if (!axis.has_value() || !step.has_value()) {
  std::vector<std::string> missing;
  if (!axis.has_value()) { missing.emplace_back("dim"); }
  if (!step.has_value()) { missing.emplace_back("step"); }
  throw_lowering_error(node, format_missing_parameters("slice axis and step must be compile-time constants", missing));
 }
 const auto start_value = is_none_value(node->input(2)) ? std::optional<int64_t>(0) : constant_int_value(node->input(2));
 const auto end_value = is_none_value(node->input(3)) ? std::optional<int64_t>(std::numeric_limits<int64_t>::max()) : constant_int_value(node->input(3));
 if (!start_value.has_value() || !end_value.has_value()) { throw_lowering_error(node, "slice start and end must be compile-time constants"); }
 lower_slice_like_node(node, *axis, *start_value, *end_value, *step);
}
void lower_narrow_node(torch::jit::Node* node) {
 require_input_count(node, 4);
 const auto dim = constant_int_value(node->input(1));
 const auto start = constant_int_value(node->input(2));
 auto length = constant_int_value(node->input(3));
 const TensorAxisResolution axis_resolution = resolve_tensor_axis_from_dim(node, dim);
 const std::optional<int64_t>& axis = axis_resolution.axis;
 const auto& output_sizes = axis_resolution.output_sizes;
 if (!length.has_value() && axis.has_value() && output_sizes.has_value() && static_cast<size_t>(*axis) < output_sizes->size()) { length = output_sizes->at(static_cast<size_t>(*axis)); }
 if (!axis.has_value() || !start.has_value() || !length.has_value()) {
  std::vector<std::string> missing;
  if (!axis.has_value()) { missing.emplace_back("dim"); }
  if (!start.has_value()) { missing.emplace_back("start"); }
  if (!length.has_value()) { missing.emplace_back("length"); }
  throw_lowering_error(node, format_missing_parameters("narrow parameters must be compile-time constants", missing));
 }
 lower_slice_like_node(node, *axis, *start, *start + *length, 1);
}
void lower_parameterized_gather_node(torch::jit::Node* node, const std::size_t input_count, const char* operation, const c10::Symbol onnx_kind) {
 require_input_count(node, input_count);
 const int64_t axis = require_normalized_axis(node, operation);
 auto* gather = node->owningGraph()->create(onnx_kind, {node->input(0), node->input(2)}, 1);
 gather->i_(kAttrAxis, axis);
 replace_node_with(node, gather);
}
void lower_gather_node(torch::jit::Node* node) { lower_parameterized_gather_node(node, 4, "gather", kOnnxGatherElements); }
void lower_index_select_node(torch::jit::Node* node) { lower_parameterized_gather_node(node, 3, "index_select", kOnnxGather); }
void lower_masked_fill_node(torch::jit::Node* node) {
 const auto data_scalar_type = value_scalar_type(node->input(0)).value_or(at::kFloat);
 torch::jit::Value* mask = node->input(1);
 const auto mask_scalar_type = value_scalar_type(mask);
 if (!mask_scalar_type.has_value() || *mask_scalar_type != at::kBool) { mask = create_onnx_cast(node, mask, at::kBool); }
 auto* where = node->owningGraph()->create(kOnnxWhere, {mask, materialize_tensor_input(node, node->input(2), data_scalar_type), node->input(0)}, 1);
 replace_node_with(node, where);
}
std::optional<std::vector<int64_t>> extract_reduce_axes(const torch::jit::Node* node) {
 if (node->kind() == kAtenProd) {
  if (node->inputs().size() < 2 || is_none_value(node->input(1))) { return std::nullopt; }
  const auto dim = constant_int_value(node->input(1));
  if (!dim.has_value()) { return std::nullopt; }
  return std::vector<int64_t>{*dim};
 }
 if (node->inputs().size() < 2 || is_none_value(node->input(1))) { return std::nullopt; }
 if (const auto dims = constant_int_list_value(node->input(1))) { return dims; }
 if (const auto dim = constant_int_value(node->input(1))) { return std::vector<int64_t>{*dim}; }
 return std::nullopt;
}
bool extract_keepdim(const torch::jit::Node* node, bool default_value = false) {
 if (node->inputs().size() < 3 || is_none_value(node->input(2))) { return default_value; }
 return constant_bool_value(node->input(2)).value_or(default_value);
}
using ReduceArgs = RankedAxisArgs<bool>;
ReduceArgs extract_reduce_args(torch::jit::Node* node, const char* error_context) { return extract_ranked_axis_args(node, error_context, constant_bool_value); }
void lower_reduce_node(torch::jit::Node* node, c10::Symbol onnx_kind) {
 const auto input_rank = value_tensor_rank(node->input(0));
 if (!input_rank.has_value()) { throw_lowering_error(node, "reduce input rank must be statically known"); }
 torch::jit::Value* reduce_input = cast_value_to_output_type(node, node->input(0));
 std::vector<torch::jit::Value*> inputs{reduce_input};
 const auto axes = extract_reduce_axes(node);
 if (axes.has_value()) { inputs.push_back(create_int64s_constant(node, normalize_axes(*axes, *input_rank, node, "reduce axis"))); }
 auto* reduce = node->owningGraph()->create(onnx_kind, inputs, 1);
 reduce->i_(kAttrKeepdims, extract_keepdim(node) ? 1 : 0);
 replace_node_with(node, reduce);
}
void lower_all_node(torch::jit::Node* node) {
 const auto input_rank = value_tensor_rank(node->input(0));
 if (!input_rank.has_value()) { throw_lowering_error(node, "all input rank must be statically known"); }
 std::vector<int64_t> axes;
 if (node->inputs().size() >= 2 && !is_none_value(node->input(1))) {
  const auto dim = constant_int_value(node->input(1));
  if (!dim.has_value()) { throw_lowering_error(node, "all axis must be a compile-time constant"); }
  axes.push_back(normalize_axis(*dim, *input_rank, node));
 }
 auto* cast = node->owningGraph()->create(kOnnxCast, {node->input(0)}, 1);
 cast->copyMetadata(node);
 cast->i_(kAttrTo, native_onnx_tensor_data_type(at::kLong));
 cast->insertBefore(node);
 std::vector<torch::jit::Value*> reduce_inputs{cast->output()};
 if (!axes.empty()) { reduce_inputs.push_back(create_int64s_constant(node, axes)); }
 auto* reduce = node->owningGraph()->create(kOnnxReduceMin, reduce_inputs, 1);
 reduce->copyMetadata(node);
 reduce->i_(kAttrKeepdims, extract_keepdim(node) ? 1 : 0);
 reduce->insertAfter(cast);
 auto* to_bool = node->owningGraph()->create(kOnnxCast, {reduce->output()}, 1);
 to_bool->copyMetadata(node);
 to_bool->i_(kAttrTo, native_onnx_tensor_data_type(at::kBool));
 to_bool->insertAfter(reduce);
 replace_node_with(node, to_bool->output());
}
void lower_cumsum_node(torch::jit::Node* node) {
 require_input_count(node, 3);
 const int64_t axis = require_normalized_axis(node, "cumsum");
 torch::jit::Value* input = cast_value_to_output_type(node, node->input(0));
 std::array<torch::jit::Value*, 2> cumsum_inputs{
  input,
  create_constant_value(node, make_scalar_tensor(static_cast<double>(axis), at::kLong)),
 };
 auto* cumsum = node->owningGraph()->create(kOnnxCumSum, cumsum_inputs, 1);
 replace_node_with(node, cumsum);
}
void lower_argmax_node(torch::jit::Node* node) {
 require_input_count(node, 3);
 const auto [input_rank, dim, keepdim] = extract_reduce_args(node, "argmax");
 auto* argmax = node->owningGraph()->create(kOnnxArgMax, {node->input(0)}, 1);
 argmax->i_(kAttrAxis, normalize_axis(dim, input_rank, node));
 argmax->i_(kAttrKeepdims, keepdim ? 1 : 0);
 replace_node_with(node, argmax);
}
void lower_topk_node(torch::jit::Node* node) {
 if (node->inputs().size() != 5 || node->outputs().size() != 2) { throw_lowering_error(node, "expected 5 inputs and 2 outputs"); }
 // CLEANUP-IGNORE: These operand reads have different meaning: an axis in ranked extraction and a result count in top-k.
 const auto input_rank = value_tensor_rank(node->input(0));
 // CLEANUP-OFF: Top-k count and extraction axis are distinct operator operands; constant decoding already has a shared owner.
 const auto k = constant_int_value(node->input(1));
 const auto dim = constant_int_value(node->input(2));
 // CLEANUP-ON
 const auto largest = constant_bool_value(node->input(3));
 const auto sorted = constant_bool_value(node->input(4));
 if (!input_rank.has_value() || !k.has_value() || !dim.has_value() || !largest.has_value() || !sorted.has_value()) { throw_lowering_error(node, "topk parameters must be compile-time constants"); }
 auto* topk = node->owningGraph()->create(kOnnxTopK, {node->input(0), create_int64s_constant(node, {*k})}, 2);
 topk->copyMetadata(node);
 topk->i_(kAttrAxis, normalize_axis(*dim, *input_rank, node));
 topk->i_(kAttrLargest, *largest ? 1 : 0);
 topk->i_(kAttrSorted, *sorted ? 1 : 0);
 topk->insertBefore(node);
 topk->output(0)->copyMetadata(node->output(0));
 topk->output(1)->copyMetadata(node->output(1));
 node->output(0)->replaceAllUsesWith(topk->output(0));
 node->output(1)->replaceAllUsesWith(topk->output(1));
 node->destroy();
}
void lower_max_reduce_node(torch::jit::Node* node) {
 if (node->inputs().size() != 3 || node->outputs().size() != 2) { throw_lowering_error(node, "expected 3 inputs and 2 outputs"); }
 const auto [input_rank, dim, keepdim] = extract_reduce_args(node, "max reduction");
 auto* topk = node->owningGraph()->create(kOnnxTopK, {node->input(0), create_int64s_constant(node, {1})}, 2);
 topk->copyMetadata(node);
 topk->i_(kAttrAxis, normalize_axis(dim, input_rank, node));
 topk->i_(kAttrLargest, 1);
 topk->i_(kAttrSorted, 1);
 topk->insertBefore(node);
 torch::jit::Value* values = topk->output(0);
 torch::jit::Value* indices = topk->output(1);
 if (!keepdim) {
  values = reshape_value_to_output(node, values, node->output(0));
  indices = reshape_value_to_output(node, indices, node->output(1));
 } else {
  values->copyMetadata(node->output(0));
  indices->copyMetadata(node->output(1));
 }
 node->output(0)->replaceAllUsesWith(values);
 node->output(1)->replaceAllUsesWith(indices);
 node->destroy();
}
void lower_matmul_node(torch::jit::Node* node) {
 auto* matmul = node->owningGraph()->create(kOnnxMatMul, {node->input(0), node->input(1)}, 1);
 replace_node_with(node, matmul);
}
void lower_linear_node(torch::jit::Node* node) {
 require_input_count(node, 3);
 if (value_tensor_rank(node->input(1)) != 2) throw_lowering_error(node, "linear weight must have rank two");
 LoweredNodeChain chain(node);
 auto* weight = chain.append_transpose(node->input(1), {1, 0});
 auto* output = chain.append(kOnnxMatMul, {node->input(0), weight->output()});
 if (!is_none_value(node->input(2))) output = chain.append(kOnnxAdd, {output->output(), node->input(2)});
 if (node->kind() == kLinearRelu) output = chain.append(kOnnxRelu, {output->output()});
 replace_node_with(node, output->output());
}
void lower_creation_node(torch::jit::Node* node, double fill_value) {
 const auto output_scalar_type = value_scalar_type(node->output()).value_or(at::kFloat);
 auto replacement = create_constant_of_shape(node, make_scalar_tensor(fill_value, output_scalar_type));
 replace_node_with(node, replacement);
}
void lower_parameterized_full_node(torch::jit::Node* node, const char* operation) {
 const auto output_scalar_type = value_scalar_type(node->output()).value_or(at::kFloat);
 const auto fill = constant_double_value(node->input(1));
 if (!fill.has_value()) { throw_lowering_error(node, std::format("{} fill value must be a compile-time scalar constant", operation)); }
 auto replacement = create_constant_of_shape(node, make_scalar_tensor(*fill, output_scalar_type));
 replace_node_with(node, replacement);
}
void lower_full_like_node(torch::jit::Node* node) { lower_parameterized_full_node(node, "full_like"); }
void lower_full_node(torch::jit::Node* node) { lower_parameterized_full_node(node, "full"); }
void lower_resize_node(torch::jit::Node* node, std::string_view mode) {
 const auto output_sizes = value_tensor_sizes(node->output());
 if (!output_sizes.has_value()) { throw_lowering_error(node, "resize output tensor shape must be statically known"); }
 bool align_corners = false;
 if (mode != "nearest" && node->inputs().size() >= 3 && !is_none_value(node->input(2))) {
  const auto value = constant_bool_value(node->input(2));
  if (!value.has_value()) { throw_lowering_error(node, "align_corners must be a compile-time constant"); }
  align_corners = *value;
 }
 const bool antialias = node->kind() == kAtenUpsampleBicubic2dAa;
 if (antialias && align_corners) { throw_lowering_error(node, "antialiased bicubic resize requires align_corners=false"); }
 // With explicit sizes, Resize requires the optional scales input to be absent.
 // A named zero-length tensor still counts as a supplied input during inference.
 torch::jit::WithInsertPoint insertion(node);
 auto* absent = node->owningGraph()->insertConstant(c10::IValue{});
 std::array<torch::jit::Value*, 4> resize_inputs{
  node->input(0),
  absent,
  absent,
  create_int64s_constant(node, *output_sizes),
 };
 auto* resize = node->owningGraph()->create(kOnnxResize, resize_inputs, 1);
 resize->copyMetadata(node);
 resize->s_(kAttrMode, std::string(mode));
 resize->s_(kAttrNearestMode, "floor");
 if (mode == "nearest") {
  resize->s_(kAttrCoordinateTransformationMode, "asymmetric");
 } else {
  resize->s_(kAttrCoordinateTransformationMode, align_corners ? "align_corners" : "half_pixel");
  if (antialias) {
   // PyTorch's antialiased cubic kernel renormalizes its in-bounds
   // samples and uses the PIL-compatible coefficient.
   resize->i_(kAttrAntialias, 1);
   resize->f_(kAttrCubicCoeffA, -0.5);
   resize->i_(kAttrExcludeOutside, 1);
  }
 }
 resize->insertBefore(node);
 replace_node_with(node, resize->output());
}
void lower_grid_sampler_node(torch::jit::Node* node) {
 require_input_count(node, 5);
 const auto mode_enum = constant_int_value(node->input(2));
 const auto padding_mode_enum = constant_int_value(node->input(3));
 const auto align_corners = constant_bool_value(node->input(4));
 if (!mode_enum.has_value() || !padding_mode_enum.has_value() || !align_corners.has_value()) { throw_lowering_error(node, "grid_sampler attributes must be compile-time constants"); }
 static const std::vector<std::string> kModeNames = {"bilinear", "nearest", "bicubic"};
 static const std::vector<std::string> kPaddingModeNames = {"zeros", "border", "reflection"};
 if (*mode_enum < 0 || static_cast<size_t>(*mode_enum) >= kModeNames.size()) { throw_lowering_error(node, "unsupported grid_sampler mode enum " + std::to_string(*mode_enum)); }
 if (*padding_mode_enum < 0 || static_cast<size_t>(*padding_mode_enum) >= kPaddingModeNames.size()) {
  throw_lowering_error(node, "unsupported grid_sampler padding mode enum " + std::to_string(*padding_mode_enum));
 }
 auto* grid_sample = node->owningGraph()->create(kOnnxGridSample, {node->input(0), node->input(1)}, 1);
 grid_sample->copyMetadata(node);
 grid_sample->s_(kAttrMode, kModeNames[static_cast<size_t>(*mode_enum)]);
 grid_sample->s_(kAttrPaddingMode, kPaddingModeNames[static_cast<size_t>(*padding_mode_enum)]);
 grid_sample->i_(kAttrAlignCorners, *align_corners ? 1 : 0);
 grid_sample->insertBefore(node);
 replace_node_with(node, grid_sample->output());
}
void lower_scaled_dot_product_attention_node(torch::jit::Node* node) {
 const bool math = node->kind() == kMathAttention;
 require_input_count(node, math ? 9 : 8);
 if (node->outputs().size() != (math ? 2U : 1U)) throw_lowering_error(node, "unexpected attention output inventory");
 if (math && !is_none_value(node->input(6))) throw_lowering_error(node, "dropout mask is not supported for export");
 const auto dropout_p = constant_double_value(node->input(4));
 const auto is_causal = constant_bool_value(node->input(5));
 const auto enable_gqa = constant_bool_value(node->input(math ? 8 : 7));
 if (!dropout_p.has_value() || !is_causal.has_value() || !enable_gqa.has_value()) throw_lowering_error(node, "dropout, is_causal, and enable_gqa must be compile-time constants");
 if (*dropout_p != 0.0) throw_lowering_error(node, "dropout_p must be 0 for export");
 if (*is_causal) throw_lowering_error(node, "causal scaled dot product attention is not supported yet");
 if (*enable_gqa) throw_lowering_error(node, "enable_gqa is not supported yet");
 const auto query_sizes = value_tensor_sizes(node->input(0));
 const auto key_rank = value_tensor_rank(node->input(1));
 if (!query_sizes || !key_rank || query_sizes->size() < 2 || *key_rank < 2) throw_lowering_error(node, "attention input shapes must be statically known");
 double scale = 0.0;
 const auto* scale_input = node->input(math ? 7 : 6);
 if (!is_none_value(scale_input)) {
  const auto value = constant_double_value(scale_input);
  if (!value) throw_lowering_error(node, "attention scale must be a compile-time constant");
  scale = *value;
 } else {
  if (query_sizes->back() <= 0) throw_lowering_error(node, "attention head dimension must be positive");
  scale = 1.0 / std::sqrt(static_cast<double>(query_sizes->back()));
 }
 const auto scalar_type = value_scalar_type(node->input(0)).value_or(at::kFloat);
 const bool promote = (scalar_type == at::kHalf || scalar_type == at::kBFloat16) && !at::globalContext().allowFP16BF16ReductionMathSDP();
 const auto accumulator_type = promote ? at::kFloat : scalar_type;
 LoweredNodeChain chain(node);
 const auto cast = [&](torch::jit::Value* value, at::ScalarType type) {
  auto* converted = chain.append(kOnnxCast, {value});
  converted->i_(kAttrTo, native_onnx_tensor_data_type(type));
  return converted->output();
 };
 auto* query = promote ? cast(node->input(0), accumulator_type) : node->input(0);
 auto* key = promote ? cast(node->input(1), accumulator_type) : node->input(1);
 auto* value = promote ? cast(node->input(2), accumulator_type) : node->input(2);
 // Match pinned ATen math SDPA: split scaling before contraction prevents
 // intermediate overflow and retains the sign of explicit negative scales.
 const double root_scale = std::sqrt(std::abs(scale));
 query = chain.append(kOnnxMul, {query, create_scalar_constant(node, scale < 0.0 ? -root_scale : root_scale, accumulator_type)})->output();
 key = chain.append(kOnnxMul, {key, create_scalar_constant(node, root_scale, accumulator_type)})->output();
 std::vector<int64_t> permutation;
 for (std::size_t index = 0; index < *key_rank; ++index) permutation.push_back(static_cast<int64_t>(index));
 std::swap(permutation[permutation.size() - 2], permutation.back());
 auto* transposed = chain.append_transpose(key, std::move(permutation));
 auto* scores = chain.append(kOnnxMatMul, {query, transposed->output()});
 if (!is_none_value(node->input(3))) {
  auto* mask = node->input(3);
  const auto mask_type = value_scalar_type(mask);
  if (!mask_type) throw_lowering_error(node, "attention mask dtype must be known");
  if (*mask_type == at::kBool) {
   // The public SDPA operator uses true for admitted attention. The math
   // primitive receives its already-converted additive mask.
   if (math) throw_lowering_error(node, "math attention requires an additive mask");
   mask = chain.append(kOnnxWhere, {mask, create_scalar_constant(node, 0.0, accumulator_type), create_scalar_constant(node, -std::numeric_limits<double>::infinity(), accumulator_type)})->output();
  } else if (*mask_type != accumulator_type)
   mask = cast(mask, accumulator_type);
  scores = chain.append(kOnnxAdd, {scores->output(), mask});
 }
 auto* softmax = chain.append(kOnnxSoftmax, {scores->output()});
 softmax->i_(kAttrAxis, -1);
 // ATen's safe softmax maps an entirely -infinity row to zeros while
 // preserving NaNs in all other rows. Plain ONNX Softmax alone yields NaNs.
 auto* excluded = chain.append(kOnnxEqual, {scores->output(), create_scalar_constant(node, -std::numeric_limits<double>::infinity(), accumulator_type)})->output();
 auto* excluded_integer = cast(excluded, at::kLong);
 auto* all_excluded = chain.append(kOnnxReduceMin, {excluded_integer, create_int64s_constant(node, {-1})});
 all_excluded->i_(kAttrKeepdims, 1);
 auto* empty_row = chain.append(kOnnxEqual, {all_excluded->output(), create_scalar_constant(node, 1.0, at::kLong)})->output();
 auto* probabilities = chain.append(kOnnxWhere, {empty_row, create_scalar_constant(node, 0.0, accumulator_type), softmax->output()})->output();
 auto* output = chain.append(kOnnxMatMul, {probabilities, value})->output();
 if (promote) {
  output = cast(output, scalar_type);
  if (math && node->output(1)->hasUses()) probabilities = cast(probabilities, scalar_type);
 }
 output->copyMetadata(node->output(0));
 node->output(0)->replaceAllUsesWith(output);
 if (math && node->output(1)->hasUses()) {
  probabilities->copyMetadata(node->output(1));
  node->output(1)->replaceAllUsesWith(probabilities);
 }
 node->destroy();
}
std::vector<int64_t> compute_split_sizes(torch::jit::Node* producer, size_t num_outputs, int64_t dim_size) {
 if (producer->kind() == kAtenSplit) {
  if (const auto explicit_sizes = constant_int_list_value(producer->input(1))) {
   if (explicit_sizes->size() != num_outputs) { throw_lowering_error(producer, "split sizes do not match list unpack arity"); }
   return *explicit_sizes;
  }
  const auto split_size = constant_int_value(producer->input(1));
  if (!split_size.has_value() || *split_size <= 0) { throw_lowering_error(producer, "split size must be a positive compile-time constant"); }
  std::vector<int64_t> split_sizes;
  split_sizes.reserve(num_outputs);
  int64_t remaining = dim_size;
  while (remaining > 0) {
   const int64_t size = std::min(*split_size, remaining);
   split_sizes.push_back(size);
   remaining -= size;
  }
  if (split_sizes.size() != num_outputs) { throw_lowering_error(producer, "split arity does not match statically inferred output count"); }
  return split_sizes;
 }
 if (producer->kind() == kAtenUnbind) {
  if (dim_size < 0) { throw_lowering_error(producer, "unbind axis size must be statically known"); }
  if (static_cast<size_t>(dim_size) != num_outputs) { throw_lowering_error(producer, "unbind arity does not match statically inferred axis size"); }
  return std::vector<int64_t>(num_outputs, 1);
 }
 const auto chunks = constant_int_value(producer->input(1));
 if (!chunks.has_value() || *chunks <= 0) { throw_lowering_error(producer, "chunk count must be a positive compile-time constant"); }
 if (static_cast<size_t>(*chunks) != num_outputs) { throw_lowering_error(producer, "chunk count does not match list unpack arity"); }
 const int64_t split_size = (dim_size + *chunks - 1) / *chunks;
 std::vector<int64_t> split_sizes;
 split_sizes.reserve(num_outputs);
 int64_t remaining = dim_size;
 for (size_t i = 0; i < num_outputs; ++i) {
  const int64_t current = std::min(split_size, remaining);
  split_sizes.push_back(current);
  remaining = std::max<int64_t>(0, remaining - current);
 }
 return split_sizes;
}
void lower_split_list_unpack_node(torch::jit::Node* unpack_node) {
 if (unpack_node->inputs().size() != 1 || unpack_node->outputs().empty()) { return; }
 auto* producer = unpack_node->input(0)->node();
 if (producer->kind() != kAtenSplit && producer->kind() != kAtenChunk && producer->kind() != kAtenUnbind) { return; }
 if (producer->output()->uses().size() != 1) { throw_lowering_error(producer, "list-producing tensor op must only feed a single prim::ListUnpack"); }
 const size_t num_outputs = unpack_node->outputs().size();
 const auto input_sizes = value_tensor_sizes(producer->input(0));
 const auto input_rank = value_tensor_rank(producer->input(0));
 const size_t dim_input_index = producer->kind() == kAtenUnbind ? 1 : 2;
 const auto dim = constant_int_value(producer->input(dim_input_index));
 if (!input_sizes.has_value() || !input_rank.has_value() || !dim.has_value()) { throw_lowering_error(producer, "list-producing tensor op input shape and axis must be statically known"); }
 const int64_t axis = normalize_axis(*dim, *input_rank, producer);
 const int64_t dim_size = input_sizes->at(static_cast<size_t>(axis));
 const auto split_sizes = compute_split_sizes(producer, num_outputs, dim_size);
 auto* split = unpack_node->owningGraph()->create(kOnnxSplit, {producer->input(0), create_int64s_constant(unpack_node, split_sizes)}, static_cast<size_t>(num_outputs));
 split->copyMetadata(unpack_node);
 split->i_(kAttrAxis, axis);
 split->insertBefore(producer);
 for (size_t i = 0; i < num_outputs; ++i) {
  torch::jit::Value* replacement = split->output(static_cast<size_t>(i));
  if (producer->kind() == kAtenUnbind) { replacement = reshape_value_to_output(unpack_node, split->output(static_cast<size_t>(i)), unpack_node->output(static_cast<size_t>(i))); }
  replacement->copyMetadata(unpack_node->output(static_cast<size_t>(i)));
  unpack_node->output(static_cast<size_t>(i))->replaceAllUsesWith(replacement);
 }
 unpack_node->destroy();
 producer->destroy();
}
using LoweringFactory = void (*)(torch::jit::Node*, const LoweringContext&);
// Single source of truth for the ATen -> ONNX lowering dispatch. Each row names the ATen symbol and
// the strategy that lowers it, so registering an operator touches exactly one place:
//   NODE(sym, fn)          -> fn(node)
//   CTX(sym, fn)           -> fn(node, context)
//   SYMBOL(sym, fn, onnx)  -> fn(node, onnx)
//   CREATE(sym, fill)      -> lower_creation_node(node, fill)
//   RESIZE(sym, mode)      -> lower_resize_node(node, mode)
#define MMLTK_ONNX_LOWERING_TABLE(NODE, CTX, SYMBOL, CREATE, RESIZE)          \
 NODE(kAtenTo, lower_cast_like_node)                                          \
 NODE(kAtenTypeAs, lower_cast_like_node)                                      \
 CTX(kSegmentationDepthwise, lower_convolution_node)                          \
 CTX(kAtenConvolution, lower_convolution_node)                                \
 NODE(kAtenFlatten, lower_static_reshape_node)                                \
 NODE(kAtenView, lower_static_reshape_node)                                   \
 NODE(kAtenReshapeAs, lower_static_reshape_node)                              \
 NODE(kAtenViewAs, lower_static_reshape_node)                                 \
 NODE(kAtenExpandAs, lower_expand_as_node)                                    \
 NODE(kAtenRepeatInterleave, lower_repeat_interleave_node)                    \
 NODE(kAtenNanToNum, lower_nan_to_num_node)                                   \
 NODE(kAtenReshape, lower_static_reshape_node)                                \
 NODE(kAtenUnsqueeze, lower_static_reshape_node)                              \
 NODE(kAtenSqueeze, lower_static_reshape_node)                                \
 NODE(kAtenT, lower_t_node)                                                   \
 NODE(kAtenTranspose, lower_transpose_node)                                   \
 NODE(kAtenPermute, lower_permute_node)                                       \
 NODE(kAtenContiguous, lower_passthrough_node)                                \
 NODE(kAtenDetach, lower_passthrough_node)                                    \
 NODE(kAtenAlias, lower_passthrough_node)                                     \
 NODE(kAtenCat, lower_cat_node)                                               \
 NODE(kAtenStack, lower_stack_node)                                           \
 NODE(kAtenExpand, lower_expand_node)                                         \
 NODE(kAtenRepeat, lower_repeat_node)                                         \
 NODE(kAtenSoftmax, lower_softmax_node)                                       \
 SYMBOL(kAtenSigmoid, lower_unary_node, kOnnxSigmoid)                         \
 NODE(kAtenSilu, lower_silu_node)                                             \
 SYMBOL(kAtenRelu, lower_unary_node, kOnnxRelu)                               \
 SYMBOL(kAtenTanh, lower_unary_node, kOnnxTanh)                               \
 NODE(kAtenDropout, lower_dropout_node)                                       \
 NODE(kAtenLayerNorm, lower_layer_norm_node)                                  \
 NODE(kAtenNativeLayerNorm, lower_layer_norm_node)                            \
 SYMBOL(kAtenNeg, lower_unary_node, c10::Symbol::fromQualString("onnx::Neg")) \
 SYMBOL(kAtenSin, lower_unary_node, kOnnxSin)                                 \
 SYMBOL(kAtenCos, lower_unary_node, kOnnxCos)                                 \
 SYMBOL(kAtenReciprocal, lower_unary_node, kOnnxReciprocal)                   \
 SYMBOL(kAtenExp, lower_unary_node, kOnnxExp)                                 \
 SYMBOL(kAtenLog, lower_unary_node, kOnnxLog)                                 \
 SYMBOL(kAtenAbs, lower_unary_node, kOnnxAbs)                                 \
 SYMBOL(kAtenFloor, lower_unary_node, kOnnxFloor)                             \
 NODE(kAtenGelu, lower_gelu_node)                                             \
 NODE(kAtenClampMin, lower_clamp_min_node)                                    \
 NODE(kAtenClampMax, lower_clamp_max_node)                                    \
 NODE(kAtenClamp, lower_clamp_node)                                           \
 SYMBOL(kAtenAdd, lower_binary_arithmetic_node, kOnnxAdd)                     \
 NODE(kAtenAddInplace, lower_inplace_add_node)                                \
 SYMBOL(kAtenSub, lower_binary_arithmetic_node, kOnnxSub)                     \
 SYMBOL(kAtenRsub, lower_binary_arithmetic_node, kOnnxSub)                    \
 SYMBOL(kAtenMul, lower_binary_arithmetic_node, kOnnxMul)                     \
 SYMBOL(kAtenDiv, lower_binary_arithmetic_node, kOnnxDiv)                     \
 SYMBOL(kAtenPow, lower_binary_arithmetic_node, kOnnxPow)                     \
 SYMBOL(kAtenGt, lower_binary_comparison_node, kOnnxGreater)                  \
 SYMBOL(kAtenLt, lower_binary_comparison_node, kOnnxLess)                     \
 SYMBOL(kAtenGe, lower_binary_comparison_node, kOnnxGreaterOrEqual)           \
 SYMBOL(kAtenLe, lower_binary_comparison_node, kOnnxLessOrEqual)              \
 SYMBOL(kAtenEq, lower_binary_comparison_node, kOnnxEqual)                    \
 NODE(kAtenNe, lower_not_equal_node)                                          \
 NODE(kAtenAnd, lower_bool_and_node)                                          \
 NODE(kAtenBitwiseAnd, lower_bool_and_node)                                   \
 NODE(kAtenBitwiseAndInplace, lower_inplace_bool_and_node)                    \
 SYMBOL(kAtenLogicalNot, lower_unary_node, kOnnxNot)                          \
 SYMBOL(kAtenBitwiseNot, lower_unary_node, kOnnxNot)                          \
 NODE(kAtenSlice, lower_slice_node)                                           \
 NODE(kAtenSelect, lower_select_node)                                         \
 NODE(kAtenNarrow, lower_narrow_node)                                         \
 NODE(kAtenGather, lower_gather_node)                                         \
 NODE(kAtenIndexSelect, lower_index_select_node)                              \
 NODE(kAtenMaskedFill, lower_masked_fill_node)                                \
 NODE(kAtenArange, lower_arange_node)                                         \
 NODE(kAtenEinsum, lower_einsum_node)                                         \
 SYMBOL(kAtenSum, lower_reduce_node, kOnnxReduceSum)                          \
 SYMBOL(kAtenMean, lower_reduce_node, kOnnxReduceMean)                        \
 SYMBOL(kAtenProd, lower_reduce_node, kOnnxReduceProd)                        \
 NODE(kAtenAll, lower_all_node)                                               \
 NODE(kAtenCumsum, lower_cumsum_node)                                         \
 NODE(kAtenArgmax, lower_argmax_node)                                         \
 NODE(kAtenTopk, lower_topk_node)                                             \
 NODE(kAtenMatmul, lower_matmul_node)                                         \
 NODE(kAtenLinear, lower_linear_node)                                         \
 NODE(kLinearRelu, lower_linear_node)                                         \
 NODE(kAtenBmm, lower_matmul_node)                                            \
 CREATE(kAtenOnesLike, 1.0)                                                   \
 CREATE(kAtenNewOnes, 1.0)                                                    \
 CREATE(kAtenOnes, 1.0)                                                       \
 CREATE(kAtenZerosLike, 0.0)                                                  \
 CREATE(kAtenNewZeros, 0.0)                                                   \
 CREATE(kAtenZeros, 0.0)                                                      \
 NODE(kAtenFullLike, lower_full_like_node)                                    \
 NODE(kAtenFull, lower_full_node)                                             \
 RESIZE(kAtenUpsampleNearest2d, "nearest")                                    \
 RESIZE(kAtenUpsampleBilinear2d, "linear")                                    \
 RESIZE(kAtenUpsampleBicubic2dAa, "cubic")                                    \
 NODE(kAtenGridSampler, lower_grid_sampler_node)                              \
 NODE(kMathAttention, lower_scaled_dot_product_attention_node)                \
 NODE(kAtenScaledDotProductAttention, lower_scaled_dot_product_attention_node)
#define MMLTK_LOWER_NODE(key, fn) {key, [](torch::jit::Node* node, const LoweringContext&) { fn(node); }},
#define MMLTK_LOWER_CTX(key, fn) {key, [](torch::jit::Node* node, const LoweringContext& context) { fn(node, context); }},
#define MMLTK_LOWER_SYMBOL(key, fn, symbol) {key, [](torch::jit::Node* node, const LoweringContext&) { fn(node, symbol); }},
#define MMLTK_LOWER_CREATE(key, fill) {key, [](torch::jit::Node* node, const LoweringContext&) { lower_creation_node(node, fill); }},
#define MMLTK_LOWER_RESIZE(key, mode) {key, [](torch::jit::Node* node, const LoweringContext&) { lower_resize_node(node, mode); }},
const std::unordered_map<c10::Symbol, LoweringFactory>& onnx_lowering_factory() {
 static const std::unordered_map<c10::Symbol, LoweringFactory> kFactory{
  MMLTK_ONNX_LOWERING_TABLE(MMLTK_LOWER_NODE, MMLTK_LOWER_CTX, MMLTK_LOWER_SYMBOL, MMLTK_LOWER_CREATE, MMLTK_LOWER_RESIZE)
  // aten::max only lowers in its two-output reduce form, so it cannot use a table row.
  {kAtenMax, [](torch::jit::Node* node, const LoweringContext&) {
  if (node->outputs().size() == 2) { lower_max_reduce_node(node); }
 }},
 };
 return kFactory;
}
#undef MMLTK_LOWER_RESIZE
#undef MMLTK_LOWER_CREATE
#undef MMLTK_LOWER_SYMBOL
#undef MMLTK_LOWER_CTX
#undef MMLTK_LOWER_NODE
#undef MMLTK_ONNX_LOWERING_TABLE
void lower_block_for_onnx_export(torch::jit::Block* block, const LoweringContext& context) {
 const auto& factory = onnx_lowering_factory();
 for (auto it = block->nodes().begin(); it != block->nodes().end();) {
  torch::jit::Node* node = *it;
  ++it;
  for (torch::jit::Block* child : node->blocks()) { lower_block_for_onnx_export(child, context); }
  // Every node produced for one traced primitive inherits the same precise
  // callsite, including intermediate casts, score/context products and guards.
  torch::jit::WithCurrentScope source(*node->owningGraph(), node->scope());
  if (node->kind() == c10::prim::ListUnpack) {
   lower_split_list_unpack_node(node);
   continue;
  }
  if (const auto factory_it = factory.find(node->kind()); factory_it != factory.end()) { factory_it->second(node, context); }
 }
}
}  // namespace
int native_onnx_tensor_data_type(const at::ScalarType scalar_type) {
 switch (scalar_type) {
  case at::kFloat: return onnx_tensor_data_type(OnnxTensorElementType::Float32);
  case at::kHalf: return onnx_tensor_data_type(OnnxTensorElementType::Float16);
  case at::kBFloat16: return onnx_tensor_data_type(OnnxTensorElementType::BFloat16);
  case at::kDouble: return onnx_tensor_data_type(OnnxTensorElementType::Float64);
  case at::kBool: return onnx_tensor_data_type(OnnxTensorElementType::Bool);
  case at::kByte: return onnx_tensor_data_type(OnnxTensorElementType::UInt8);
  case at::kChar: return onnx_tensor_data_type(OnnxTensorElementType::Int8);
  case at::kShort: return onnx_tensor_data_type(OnnxTensorElementType::Int16);
  case at::kInt: return onnx_tensor_data_type(OnnxTensorElementType::Int32);
  case at::kLong: return onnx_tensor_data_type(OnnxTensorElementType::Int64);
  default: throw std::runtime_error("RF-DETR ONNX export does not support dtype " + std::to_string(static_cast<int>(scalar_type)));
 }
}
int onnx_tensor_data_type(const OnnxTensorElementType element_type) {
 switch (element_type) {
  case OnnxTensorElementType::Float32: return kOnnxTensorProtoFloat;
  case OnnxTensorElementType::Float16: return kOnnxTensorProtoFloat16;
  case OnnxTensorElementType::BFloat16: return kOnnxTensorProtoBfloat16;
  case OnnxTensorElementType::Float64: return kOnnxTensorProtoDouble;
  case OnnxTensorElementType::Bool: return kOnnxTensorProtoBool;
  case OnnxTensorElementType::UInt8: return kOnnxTensorProtoUint8;
  case OnnxTensorElementType::Int8: return kOnnxTensorProtoInt8;
  case OnnxTensorElementType::Int16: return kOnnxTensorProtoInt16;
  case OnnxTensorElementType::Int32: return kOnnxTensorProtoInt32;
  case OnnxTensorElementType::Int64: return kOnnxTensorProtoInt64;
 }
 throw std::invalid_argument("invalid ONNX tensor element type");
}
void validate_supported_onnx_export_opset(int opset_version) {
 if (opset_version != kSupportedOnnxExportOpsetVersion) {
  throw std::runtime_error(std::string("RF-DETR native ONNX export only supports opset ") + std::to_string(kSupportedOnnxExportOpsetVersion) + ", got " + std::to_string(opset_version));
 }
}
namespace {
template <class Visitor>
void visit_export_nodes(torch::jit::Block* block, Visitor& visit) {
 for (auto* node : block->nodes()) {
  visit(node);
  for (auto* child : node->blocks()) visit_export_nodes(child, visit);
  for (const auto attribute : node->attributeNames()) {
   if (node->kindOf(attribute) == torch::jit::AttributeKind::g)
    visit_export_nodes(node->g(attribute)->block(), visit);
   else if (node->kindOf(attribute) == torch::jit::AttributeKind::gs)
    for (const auto& graph : node->gs(attribute)) visit_export_nodes(graph->block(), visit);
  }
 }
}
template <bool Replace, class Map>
c10::IValue map_export_tensors(const c10::IValue& value, Map& map) {
 if (value.isTensor()) return map(value.toTensor());
 if (value.isTuple()) {
  if constexpr (Replace) {
   std::vector<c10::IValue> elements;
   elements.reserve(value.toTupleRef().elements().size());
   for (const auto& element : value.toTupleRef().elements()) elements.push_back(map_export_tensors<true>(element, map));
   return c10::ivalue::Tuple::createNamed(std::move(elements), value.toTuple()->type());
  } else {
   for (const auto& element : value.toTupleRef().elements()) (void)map_export_tensors<false>(element, map);
  }
 } else if (value.isList()) {
  if constexpr (Replace) {
   auto copy = value.toList().copy();
   for (std::size_t index = 0; index < copy.size(); ++index) copy.set(index, map_export_tensors<true>(copy.get(index), map));
   return copy;
  } else {
   for (const auto& element : value.toList()) (void)map_export_tensors<false>(element, map);
  }
 } else if (value.isGenericDict()) {
  const auto original = value.toGenericDict();
  if constexpr (Replace) {
   c10::impl::GenericDict copy(original.keyType(), original.valueType());
   for (const auto& item : original) copy.insert(map_export_tensors<true>(item.key(), map), map_export_tensors<true>(item.value(), map));
   return copy;
  } else {
   for (const auto& item : original) {
    (void)map_export_tensors<false>(item.key(), map);
    (void)map_export_tensors<false>(item.value(), map);
   }
  }
 }
 return value;
}
// One structural tensor-attribute inventory for admission, replacement and the
// final CPU invariant. Read-only visits do not clone IValue containers.
template <bool Replace, class Map>
void map_export_attributes(torch::jit::Node* node, Map& map) {
 for (const auto attribute : node->attributeNames()) {
  if (node->kindOf(attribute) == torch::jit::AttributeKind::t) {
   auto value = map(node->t(attribute));
   if constexpr (Replace) node->t_(attribute, std::move(value));
  } else if (node->kindOf(attribute) == torch::jit::AttributeKind::ts) {
   if constexpr (Replace) {
    std::vector<at::Tensor> tensors;
    tensors.reserve(node->ts(attribute).size());
    for (const auto& tensor : node->ts(attribute)) tensors.push_back(map(tensor));
    node->ts_(attribute, std::move(tensors));
   } else {
    for (const auto& tensor : node->ts(attribute)) (void)map(tensor);
   }
  } else if (node->kindOf(attribute) == torch::jit::AttributeKind::ival) {
   auto value = map_export_tensors<Replace>(node->ival(attribute), map);
   if constexpr (Replace) node->ival_(attribute, std::move(value));
  }
 }
}
class ExportTensorStaging final {
public:
 ExportTensorStaging(torch::jit::Graph& graph, const LoweringContext& source, mmltk::backend::ml::cuda::TensorReadbackBuffers& readback) {
  auto collect = [&](torch::jit::Node* node) {
   if (node->kind() == c10::prim::GetAttr && node->outputs().size() == 1 && !node->output()->uses().empty()) {
    auto local = source;
    local.graph = node->owningGraph();
    if (auto tensor = lookup_initializer_tensor(node->output(), local)) {
     // Traced module attributes can retain only generic Tensor
     // types. Their admitted tensor already owns exact metadata.
     node->output()->inferTypeFrom(*tensor);
     initializers.emplace_back(node->output(), Admit(*tensor));
    }
   }
   auto admit = [&](const at::Tensor& tensor) {
    Admit(tensor);
    return tensor;
   };
   map_export_attributes<false>(node, admit);
  };
  visit_export_nodes(graph.block(), collect);
  readback.Begin();
  readback.Reserve(sources);
  views.reserve(sources.size());
  for (std::size_t index = 0; index < sources.size(); ++index) views.push_back(readback.Stage(index));
  readback.Complete();
  for (const auto& [value, index] : initializers) completed.emplace(value, views[index]);
  auto replace = [&](torch::jit::Node* node) {
   auto staged = [&](const at::Tensor& tensor) { return views.at(indices.at(tensor.unsafeGetTensorImpl())); };
   map_export_attributes<true>(node, staged);
  };
  visit_export_nodes(graph.block(), replace);
 }
 std::unordered_map<const torch::jit::Value*, at::Tensor> completed;

private:
 std::size_t Admit(const at::Tensor& tensor) {
  const auto [found, inserted] = indices.try_emplace(tensor.unsafeGetTensorImpl(), sources.size());
  if (inserted) sources.push_back(tensor);
  return found->second;
 }
 std::unordered_map<const c10::TensorImpl*, std::size_t> indices;
 std::vector<at::Tensor> sources;
 std::vector<at::Tensor> views;
 std::vector<std::pair<const torch::jit::Value*, std::size_t>> initializers;
};
using InitializerViewCache = std::unordered_map<const torch::jit::Value*, std::optional<at::Tensor>>;
std::optional<at::Tensor> initializer_view(const torch::jit::Value* value, const LoweringContext& context, InitializerViewCache& cache, std::size_t depth = 0U) {
 if (!value || depth == 64U) return std::nullopt;
 if (const auto tensor = lookup_initializer_tensor(value, context)) return tensor;
 if (const auto found = cache.find(value); found != cache.end()) return found->second;
 auto* node = value->node();
 const auto kind = node->kind();
 const bool reshape = kind == kAtenView || kind == kAtenReshape;
 const bool cast = kind == kAtenTo || kind == kAtenTypeAs;
 const bool identity = kind == kAtenAlias || kind == kAtenDetach || kind == kAtenContiguous;
 if (!reshape && !cast && !identity && kind != kAtenPermute && kind != kAtenTranspose && kind != kAtenSlice && kind != kAtenNarrow && kind != kAtenSelect && kind != kAtenUnsqueeze &&
     kind != kAtenSqueeze)
  return std::nullopt;
 if (node->inputs().empty()) return std::nullopt;
 const auto input = initializer_view(node->input(0), context, cache, depth + 1U);
 if (!input) return std::nullopt;
 std::optional<at::Tensor> result;
 if (reshape || kind == kAtenPermute) {
  if (const auto dimensions = constant_int_list_value(node->input(1))) result = reshape ? input->reshape(*dimensions) : input->permute(*dimensions);
 } else if (cast) {
  // Staging already owns CPU values. A traced device transfer changes no
  // initializer data; retain only its admitted output dtype here.
  if (const auto dtype = extract_target_scalar_type(node)) result = input->to(*dtype);
 } else if (identity) {
  result = kind == kAtenContiguous ? input->contiguous() : *input;
 } else if (kind == kAtenSlice) {
  const auto dimension = constant_int_value(node->input(1)), step = constant_int_value(node->input(4));
  const auto start = is_none_value(node->input(2)) ? std::optional<std::int64_t>{0} : constant_int_value(node->input(2));
  const auto end = is_none_value(node->input(3)) ? std::optional<std::int64_t>{std::numeric_limits<std::int64_t>::max()} : constant_int_value(node->input(3));
  if (dimension && start && end && step) result = input->slice(*dimension, *start, *end, *step);
 } else if (kind == kAtenNarrow) {
  const auto dimension = constant_int_value(node->input(1)), start = constant_int_value(node->input(2)), length = constant_int_value(node->input(3));
  if (dimension && start && length) result = input->narrow(*dimension, *start, *length);
 } else if (kind == kAtenTranspose || kind == kAtenSelect) {
  const auto first = constant_int_value(node->input(1)), second = constant_int_value(node->input(2));
  if (first && second) result = kind == kAtenTranspose ? input->transpose(*first, *second) : input->select(*first, *second);
 } else if (node->inputs().size() == 1U) {
  result = input->squeeze();
 } else if (const auto dimension = constant_int_value(node->input(1))) {
  result = kind == kAtenUnsqueeze ? input->unsqueeze(*dimension) : input->squeeze(*dimension);
 }
 cache.emplace(value, result);
 return result;
}
void fold_initializer_resizes(torch::jit::Block* block, const LoweringContext& context, InitializerViewCache& cache) {
 for (auto it = block->nodes().begin(); it != block->nodes().end();) {
  auto* node = *it;
  ++it;
  for (auto* child : node->blocks()) fold_initializer_resizes(child, context, cache);
  if (node->kind() != kAtenUpsampleBicubic2dAa || node->inputs().size() != 5U) continue;
  const auto size = constant_int_list_value(node->input(1));
  const auto align_corners = constant_bool_value(node->input(2));
  if (!size || size->size() != 2U || !align_corners || *align_corners || !is_none_value(node->input(3)) || !is_none_value(node->input(4))) continue;
  const auto input = initializer_view(node->input(0), context, cache);
  if (!input || (input->scalar_type() != at::kFloat && input->scalar_type() != at::kDouble)) continue;
  // Learned positional grids are immutable export inputs. Materialize their
  // exact antialiased interpolation once, so runtimes need no antialias Resize
  // support. Dynamic image resizes retain their ordinary ONNX lowering.
  replace_with_constant_tensor(node, at::_upsample_bicubic2d_aa(*input, *size, false, std::nullopt, std::nullopt));
 }
}
}  // namespace
void lower_graph_for_onnx_export(const OnnxLoweringRequest& request) {
 auto* const graph = static_cast<torch::jit::Graph*>(request.graph);
 if (graph == nullptr) { throw std::runtime_error("RF-DETR ONNX export requires a valid TorchScript graph"); }
 if (!request.readback) throw std::invalid_argument("ONNX lowering requires its serialization readback owner");
 LoweringContext context{
  .graph = graph,
  .initializer_context = request.initializer_context,
  .find_initializer = request.find_initializer,
 };
 // Remove safely unused nodes before any pinned reserve or transfer. The
 // same use-edge policy retains mutations, side effects and lowering inputs.
 erase_trivially_dead_nodes(graph->block());
 auto capture_origin = [](torch::jit::Node* node) {
  const auto scope = node->scope();
  if (scope && !scope->isBlank()) node->setScope(scope->push(c10::Symbol::scope(node->kind().toQualString())));
 };
 visit_export_nodes(graph->block(), capture_origin);
 ExportTensorStaging staging(*graph, context, *request.readback);
 context.staged_initializers = &staging.completed;
 const LoweringContextScope scope(context);
 at::NoGradGuard no_grad;
 InitializerViewCache initializer_views;
 fold_initializer_resizes(graph->block(), context, initializer_views);
 lower_block_for_onnx_export(graph->block(), context);
 materialize_initializer_getattrs(graph->block(), context);
 materialize_remaining_prim_constants(graph->block());
 erase_trivially_dead_nodes(graph->block());
 topologically_sort_block(graph->block());
 validate_graph_is_onnx_only(graph);
 auto validate_cpu = [](torch::jit::Node* node) {
  auto require_cpu = [](const at::Tensor& tensor) {
   if (!tensor.is_cpu()) throw std::runtime_error("ONNX graph retains an unstaged tensor attribute");
   return tensor;
  };
  map_export_attributes<false>(node, require_cpu);
 };
 visit_export_nodes(graph->block(), validate_cpu);
 std::unordered_map<std::string, std::size_t> occurrences;
 const auto name_origin = [&](torch::jit::Node* node) {
  const auto origin_scope = node->scope();
  if (!origin_scope || origin_scope->getDepth() < 3) return;
  auto stem = "/native/" + std::string(origin_scope->parent()->name().toUnqualString()) + "/" + origin_scope->name().toUnqualString() + "/" + node->kind().toUnqualString();
  const auto occurrence = occurrences[stem]++;
  node->s_(c10::Symbol::attr("onnx_name"), stem + "_" + std::to_string(occurrence));
 };
 visit_export_nodes(graph->block(), name_origin);
}
}  // namespace mmltk::backend::models::rfdetr

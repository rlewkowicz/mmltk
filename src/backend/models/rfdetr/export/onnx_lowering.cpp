module;
#include <ATen/core/interned_strings.h>
/// Selects the project protobuf namespace for ONNX type codes.
#define ONNX_NAMESPACE mmltk_onnx
#include <onnx/onnx_pb.h>
#undef ONNX_NAMESPACE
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
#include <concepts>
#include <functional>
#include <format>
#include <limits>
#include <map>
#include <memory>
#include <numbers>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "backend/ml/cuda/tensor_readback.h"
module mmltk.backend.models.rfdetr.model_export.onnx_lowering;

namespace mmltk::backend::models::rfdetr {
namespace {
/// Groups graph access and initializer resolution for one native lowering pass.
struct LoweringContext {
  /// Borrowed TorchScript graph being rewritten.
  torch::jit::Graph* graph = nullptr;
  /// Opaque receiver supplied to the native parameter lookup.
  const void* initializer_context = nullptr;
  /// Resolves a qualified parameter name in the supplied context.
  OnnxInitializerLookup find_initializer = nullptr;
  /// Optional map from traced values to completed host tensor views.
  const std::unordered_map<const torch::jit::Value*, at::Tensor>* staged_initializers = nullptr;
};

/// Thread-local context used when constant folding requires parameter data.
thread_local const LoweringContext* g_current_lowering_context = nullptr;

/// Temporarily installs the current graph's initializer context.
class LoweringContextScope {
public:
  /// Saves the enclosing lowering state and activates the borrowed context.
  explicit LoweringContextScope(const LoweringContext& context)
      : previous_(g_current_lowering_context) {
    g_current_lowering_context = &context;
  }

  /// Restores the enclosing context even when lowering throws.
  ~LoweringContextScope() { g_current_lowering_context = previous_; }

private:
  /// Context to restore on leaving this scope.
  const LoweringContext* previous_ = nullptr;
};

/// Maps a supported native scalar type to its ONNX tensor code and rejects unsupported types.
int native_onnx_tensor_data_type(const at::ScalarType scalar_type) {
  /// Protobuf tensor type defining export element codes.
  using Tensor = mmltk_onnx::TensorProto;
  switch (scalar_type) {
    case at::kFloat:
      return Tensor::FLOAT;
    case at::kHalf:
      return Tensor::FLOAT16;
    case at::kBFloat16:
      return Tensor::BFLOAT16;
    case at::kDouble:
      return Tensor::DOUBLE;
    case at::kBool:
      return Tensor::BOOL;
    case at::kByte:
      return Tensor::UINT8;
    case at::kChar:
      return Tensor::INT8;
    case at::kShort:
      return Tensor::INT16;
    case at::kInt:
      return Tensor::INT32;
    case at::kLong:
      return Tensor::INT64;
    default:
      throw std::runtime_error("RF-DETR ONNX export does not support dtype " +
                               std::to_string(static_cast<int>(scalar_type)));
  }
}

// c10 interns symbols process-wide. These literal-only registrations intentionally
// initialize the immutable lowering vocabulary before any export can run.
// NOLINTBEGIN(bugprone-throwing-static-initialization)
/// Identifies the traced segmentation depthwise primitive for grouped convolution lowering.
const c10::Symbol kSegmentationDepthwise =
    c10::Symbol::fromQualString("mmltk::segmentation_depthwise");
/// Recognizes a fused projection followed by rectification.
const c10::Symbol kLinearRelu = c10::Symbol::fromQualString("mmltk::linear_relu");
/// Torch integer conversion recognized by numeric folding.
const c10::Symbol kAtenInt = c10::Symbol::fromQualString("aten::Int");
/// Torch floating conversion recognized by numeric folding.
const c10::Symbol kAtenFloat = c10::Symbol::fromQualString("aten::Float");
/// Implicit scalar extraction considered when resolving static operands.
const c10::Symbol kAtenScalarImplicit = c10::Symbol::fromQualString("aten::ScalarImplicit");
/// Traced conjunction requiring boolean operand validation.
const c10::Symbol kAtenAnd = c10::Symbol::fromQualString("aten::__and__");
/// Emits a literal tensor without a runtime input.
const c10::Symbol kOnnxConstant = c10::Symbol::fromQualString("onnx::Constant");
/// Fills the requested shape from a scalar tensor attribute.
const c10::Symbol kOnnxConstantOfShape = c10::Symbol::fromQualString("onnx::ConstantOfShape");
/// Converts tensor elements to the requested export type.
const c10::Symbol kOnnxCast = c10::Symbol::fromQualString("onnx::Cast");
/// Applies spatial filters using the traced stride, dilation and group geometry.
const c10::Symbol kOnnxConv = c10::Symbol::fromQualString("onnx::Conv");
/// Adds broadcast-compatible operands or projection bias.
const c10::Symbol kOnnxAdd = c10::Symbol::fromQualString("onnx::Add");
/// Subtracts the scaled right operand in an arithmetic rewrite.
const c10::Symbol kOnnxSub = c10::Symbol::fromQualString("onnx::Sub");
/// Scales values or combines elementwise factors in a decomposed operation.
const c10::Symbol kOnnxMul = c10::Symbol::fromQualString("onnx::Mul");
/// Divides tensor operands using ONNX element type semantics.
const c10::Symbol kOnnxDiv = c10::Symbol::fromQualString("onnx::Div");
/// Raises each base to its corresponding broadcast exponent.
const c10::Symbol kOnnxPow = c10::Symbol::fromQualString("onnx::Pow");
/// Reinterprets values using an explicit shape tensor.
const c10::Symbol kOnnxReshape = c10::Symbol::fromQualString("onnx::Reshape");
/// Reorders axes according to a permutation attribute.
const c10::Symbol kOnnxTranspose = c10::Symbol::fromQualString("onnx::Transpose");
/// Joins tensor inputs along the selected dimension.
const c10::Symbol kOnnxConcat = c10::Symbol::fromQualString("onnx::Concat");
/// Broadcasts values to an explicit output extent.
const c10::Symbol kOnnxExpand = c10::Symbol::fromQualString("onnx::Expand");
/// Repeats tensor blocks by static per-axis factors.
const c10::Symbol kOnnxTile = c10::Symbol::fromQualString("onnx::Tile");
/// Computes the logistic gate used by SiLU.
const c10::Symbol kOnnxSigmoid = c10::Symbol::fromQualString("onnx::Sigmoid");
/// Clamps negative projection outputs to zero.
const c10::Symbol kOnnxRelu = c10::Symbol::fromQualString("onnx::Relu");
/// Applies hyperbolic tangent elementwise.
const c10::Symbol kOnnxTanh = c10::Symbol::fromQualString("onnx::Tanh");
/// Changes the sign of each input element.
const c10::Symbol kOnnxNeg = c10::Symbol::fromQualString("onnx::Neg");
/// Evaluates the sine of input angles in radians.
const c10::Symbol kOnnxSin = c10::Symbol::fromQualString("onnx::Sin");
/// Evaluates the cosine of input angles in radians.
const c10::Symbol kOnnxCos = c10::Symbol::fromQualString("onnx::Cos");
/// Divides one by each input element.
const c10::Symbol kOnnxReciprocal = c10::Symbol::fromQualString("onnx::Reciprocal");
/// Computes the natural exponential elementwise.
const c10::Symbol kOnnxExp = c10::Symbol::fromQualString("onnx::Exp");
/// Computes the natural logarithm elementwise.
const c10::Symbol kOnnxLog = c10::Symbol::fromQualString("onnx::Log");
/// Returns the magnitude of each signed element.
const c10::Symbol kOnnxAbs = c10::Symbol::fromQualString("onnx::Abs");
/// Rounds input elements toward negative infinity.
const c10::Symbol kOnnxFloor = c10::Symbol::fromQualString("onnx::Floor");
/// Provides the error function needed by exact GELU.
const c10::Symbol kOnnxErf = c10::Symbol::fromQualString("onnx::Erf");
/// Bounds tensor values with optional lower and upper inputs.
const c10::Symbol kOnnxClip = c10::Symbol::fromQualString("onnx::Clip");
/// Normalizes exponentials across the selected axis.
const c10::Symbol kOnnxSoftmax = c10::Symbol::fromQualString("onnx::Softmax");
/// Normalizes trailing dimensions and applies affine parameters.
const c10::Symbol kOnnxLayerNormalization = c10::Symbol::fromQualString("onnx::LayerNormalization");
/// Produces a sequence from scalar start, exclusive limit and delta.
const c10::Symbol kOnnxRange = c10::Symbol::fromQualString("onnx::Range");
/// Multiplies matrices with batch broadcasting for projection and attention.
const c10::Symbol kOnnxMatMul = c10::Symbol::fromQualString("onnx::MatMul");
/// Selects strided regions using explicit index tensors.
const c10::Symbol kOnnxSlice = c10::Symbol::fromQualString("onnx::Slice");
/// Selects slices using indices along a single axis.
const c10::Symbol kOnnxGather = c10::Symbol::fromQualString("onnx::Gather");
/// Reads indexed elements with one index per output position.
const c10::Symbol kOnnxGatherElements = c10::Symbol::fromQualString("onnx::GatherElements");
/// Selects between values using a boolean mask.
const c10::Symbol kOnnxWhere = c10::Symbol::fromQualString("onnx::Where");
/// Inverts boolean results for negated comparisons.
const c10::Symbol kOnnxNot = c10::Symbol::fromQualString("onnx::Not");
/// Combines two boolean tensor operands elementwise.
const c10::Symbol kOnnxAnd = c10::Symbol::fromQualString("onnx::And");
/// Tests strict greater-than ordering across broadcast operands.
const c10::Symbol kOnnxGreater = c10::Symbol::fromQualString("onnx::Greater");
/// Tests strict less-than ordering across broadcast operands.
const c10::Symbol kOnnxLess = c10::Symbol::fromQualString("onnx::Less");
/// Tests inclusive lower bounds elementwise.
const c10::Symbol kOnnxGreaterOrEqual = c10::Symbol::fromQualString("onnx::GreaterOrEqual");
/// Tests inclusive upper bounds elementwise.
const c10::Symbol kOnnxLessOrEqual = c10::Symbol::fromQualString("onnx::LessOrEqual");
/// Compares broadcast values for equality.
const c10::Symbol kOnnxEqual = c10::Symbol::fromQualString("onnx::Equal");
/// Sums elements over specified reduction axes.
const c10::Symbol kOnnxReduceSum = c10::Symbol::fromQualString("onnx::ReduceSum");
/// Multiplies elements over specified reduction axes.
const c10::Symbol kOnnxReduceProd = c10::Symbol::fromQualString("onnx::ReduceProd");
/// Averages elements across the requested dimensions.
const c10::Symbol kOnnxReduceMean = c10::Symbol::fromQualString("onnx::ReduceMean");
/// Selects the smallest element in each reduction group.
const c10::Symbol kOnnxReduceMin = c10::Symbol::fromQualString("onnx::ReduceMin");
/// Accumulates prefix sums along one axis.
const c10::Symbol kOnnxCumSum = c10::Symbol::fromQualString("onnx::CumSum");
/// Returns the position of a maximum along a dimension.
const c10::Symbol kOnnxArgMax = c10::Symbol::fromQualString("onnx::ArgMax");
/// Returns selected values and indices, also supporting single-maximum reductions.
const c10::Symbol kOnnxTopK = c10::Symbol::fromQualString("onnx::TopK");
/// Partitions one tensor into multiple statically sized outputs.
const c10::Symbol kOnnxSplit = c10::Symbol::fromQualString("onnx::Split");
/// Selects the larger operand for a lower clamp.
const c10::Symbol kOnnxMax = c10::Symbol::fromQualString("onnx::Max");
/// Selects the smaller operand for an upper clamp.
const c10::Symbol kOnnxMin = c10::Symbol::fromQualString("onnx::Min");
/// Interpolates a tensor to the traced output dimensions.
const c10::Symbol kOnnxResize = c10::Symbol::fromQualString("onnx::Resize");
/// Samples spatial values at coordinates supplied by a grid.
const c10::Symbol kOnnxGridSample = c10::Symbol::fromQualString("onnx::GridSample");
/// Destination element type code attached to Cast.
const c10::Symbol kAttrTo = c10::Symbol::attr("to");
/// Convolution filter extents in spatial axis order.
const c10::Symbol kAttrKernelShape = c10::Symbol::attr("kernel_shape");
/// Convolution step sizes between neighboring output positions.
const c10::Symbol kAttrStrides = c10::Symbol::attr("strides");
/// Padding extents at the beginning and end of spatial axes.
const c10::Symbol kAttrPads = c10::Symbol::attr("pads");
/// Sample spacing inside a dilated convolution filter.
const c10::Symbol kAttrDilations = c10::Symbol::attr("dilations");
/// Number of independent convolution channel groups.
const c10::Symbol kAttrGroup = c10::Symbol::attr("group");
/// Axis order assigned to a transpose.
const c10::Symbol kAttrPerm = c10::Symbol::attr("perm");
/// Single dimension selected for an axis-sensitive operation.
const c10::Symbol kAttrAxis = c10::Symbol::attr("axis");
/// Dimension list for operators that take axes as an attribute.
const c10::Symbol kAttrAxes = c10::Symbol::attr("axes");
/// Controls whether reduction axes survive as singleton dimensions.
const c10::Symbol kAttrKeepdims = c10::Symbol::attr("keepdims");
/// Selects highest or lowest values for TopK.
const c10::Symbol kAttrLargest = c10::Symbol::attr("largest");
/// Requests ordered output from TopK.
const c10::Symbol kAttrSorted = c10::Symbol::attr("sorted");
/// Stores a literal tensor on a constant or fill operation.
const c10::Symbol kAttrValue = c10::attr::value;
/// Interpolation method for resize or grid sampling.
const c10::Symbol kAttrMode = c10::Symbol::attr("mode");
/// Out-of-bounds coordinate behavior for grid sampling.
const c10::Symbol kAttrPaddingMode = c10::Symbol::attr("padding_mode");
/// Rule mapping resized coordinates back onto the input grid.
const c10::Symbol kAttrCoordinateTransformationMode =
    c10::Symbol::attr("coordinate_transformation_mode");
/// Rounding policy used for nearest-neighbor interpolation.
const c10::Symbol kAttrNearestMode = c10::Symbol::attr("nearest_mode");
/// Controls low-pass filtering during resize.
const c10::Symbol kAttrAntialias = c10::Symbol::attr("antialias");
/// Cubic interpolation kernel coefficient.
const c10::Symbol kAttrCubicCoeffA = c10::Symbol::attr("cubic_coeff_a");
/// Controls contributions from samples outside source bounds.
const c10::Symbol kAttrExcludeOutside = c10::Symbol::attr("exclude_outside");
/// Specifies how normalized grid endpoints map to corner pixels.
const c10::Symbol kAttrAlignCorners = c10::Symbol::attr("align_corners");
/// Stabilizer added during layer normalization.
const c10::Symbol kAttrEpsilon = c10::Symbol::attr("epsilon");

// NOLINTEND(bugprone-throwing-static-initialization)
/// Raises an export diagnostic identifying the offending traced operation.
[[noreturn]] void throw_lowering_error(const torch::jit::Node* node, const std::string& message) {
  throw std::runtime_error(
      std::format("RF-DETR ONNX export cannot lower {}: {}", node->kind().toQualString(), message));
}

/// Rejects a traced operation whose input arity differs from the expected signature.
void require_input_count(const torch::jit::Node* node, const size_t expected) {
  if (node->inputs().size() != expected) {
    throw_lowering_error(node, std::format("expected {} inputs", expected));
  }
}

/// Collects unresolved parameter names into one export diagnostic.
std::string format_missing_parameters(std::string_view prefix,
                                      const std::vector<std::string>& missing) {
  if (missing.empty()) {
    return std::string(prefix);
  }
  std::string message(prefix);
  message += " (missing: ";
  for (size_t i = 0; i < missing.size(); ++i) {
    if (i != 0)
      message += ", ";
    message += missing[i];
  }
  message += ")";
  return message;
}

/// Shared diagnostic for bitwise integer operations outside the supported boolean path.
constexpr const char* kIntegerBitwiseAndUnsupportedMessage =
    "integer bitwise_and is not supported by the native exporter";

/// Rejects an integer conjunction that cannot be expressed by logical And.
[[noreturn]] void throw_integer_bitwise_and_unsupported(torch::jit::Node* node) {
  throw_lowering_error(node, kIntegerBitwiseAndUnsupportedMessage);
}

/// Tests whether tensor type information identifies boolean elements.
[[nodiscard]] bool is_bool_tensor(const at::Tensor& tensor) {
  return tensor.defined() && tensor.numel() == 1 && tensor.scalar_type() == at::kBool;
}

/// Recognizes a constant with boolean value semantics.
[[nodiscard]] bool is_bool_literal_value(const c10::IValue& value) {
  if (value.isBool() || value.isSymBool()) {
    return true;
  }
  return value.isTensor() && is_bool_tensor(value.toTensor());
}

/// Redirects uses of the original output to an already materialized graph value.
void replace_node_with(torch::jit::Node* node, torch::jit::Node* replacement,
                       bool inplace = false) {
  replacement->copyMetadata(node);
  replacement->insertBefore(node);
  replacement->output()->copyMetadata(node->output());
  if (inplace)
    node->input(0)->replaceAllUsesAfterNodeWith(node, replacement->output());
  node->output()->replaceAllUsesWith(replacement->output());
  node->destroy();
}

/// Installs a replacement operation and redirects the original result.
void replace_node_with(torch::jit::Node* node, torch::jit::Value* replacement) {
  replacement->copyMetadata(node->output());
  node->output()->replaceAllUsesWith(replacement);
  node->destroy();
}

/// Resolves a traced parameter through staged views or the native initializer lookup.
std::optional<at::Tensor> lookup_initializer_tensor(const torch::jit::Value* value,
                                                    const LoweringContext& context);

/// Applies a type property reader only to values carrying tensor type information.
template <typename ReadProperty>
auto value_tensor_property(const torch::jit::Value* value, ReadProperty&& read_property)
    -> decltype(read_property(std::declval<const c10::TensorType&>())) {
  /// Property result type whose default represents unavailable tensor metadata.
  using Result = decltype(read_property(std::declval<const c10::TensorType&>()));
  if (value == nullptr) {
    return Result{};
  }
  const auto tensor_type = value->type()->cast<c10::TensorType>();
  if (!tensor_type) {
    return Result{};
  }
  return read_property(*tensor_type);
}

// CLEANUP-IGNORE -- scalar and rank adapters already route through value_tensor_property.
/// Returns the known tensor element type when available.
std::optional<at::ScalarType> value_scalar_type(const torch::jit::Value* value) {
  return value_tensor_property(value,
                               [](const c10::TensorType& type) { return type.scalarType(); });
}

/// Combines traced type information and available constant evidence to determine scalar type.
std::optional<at::ScalarType> resolved_scalar_type(const torch::jit::Value* value) {
  if (const auto scalar_type = value_scalar_type(value)) {
    return scalar_type;
  }
  if (g_current_lowering_context != nullptr) {
    if (const auto initializer = lookup_initializer_tensor(value, *g_current_lowering_context)) {
      return initializer->scalar_type();
    }
  }
  const auto ivalue = torch::jit::toIValue(value);
  if (ivalue.has_value() && ivalue->isTensor()) {
    return ivalue->toTensor().scalar_type();
  }
  return std::nullopt;
}

/// Checks whether a graph value represents a tensor.
bool is_tensor_value(const torch::jit::Value* value) {
  if (value == nullptr) {
    return false;
  }
  return static_cast<bool>(value->type()->cast<c10::TensorType>());
}

/// Returns the tensor rank when known to the tracer.
std::optional<size_t> value_tensor_rank(const torch::jit::Value* value) {
  return value_tensor_property(value, [](const c10::TensorType& type) { return type.dim(); });
}

/// Extracts concrete tensor extents when the type is sufficiently specific.
std::optional<std::vector<int64_t>> value_tensor_sizes(const torch::jit::Value* value) {
  return value_tensor_property(
      value, [](const c10::TensorType& type) { return type.sizes().concrete_sizes(); });
}

/// Resolves negative axis numbering against rank and rejects invalid dimensions.
int64_t normalize_axis(int64_t axis, size_t rank, const torch::jit::Node* node,
                       const char* what = "axis") {
  const auto rank_i = static_cast<int64_t>(rank);
  if (axis < 0) {
    axis += rank_i;
  }
  if (axis < 0 || axis >= rank_i) {
    throw_lowering_error(node,
                         std::format("{} {} is out of range for rank {}", what, axis, rank_i));
  }
  return axis;
}

/// Normalizes a collection of reduction dimensions against the input rank.
std::vector<int64_t> normalize_axes(const std::vector<int64_t>& axes, size_t rank,
                                    const torch::jit::Node* node, const char* what = "axes") {
  std::vector<int64_t> normalized;
  normalized.reserve(axes.size());
  for (const int64_t axis : axes) {
    normalized.push_back(normalize_axis(axis, rank, node, what));
  }
  return normalized;
}

/// Recognizes a missing optional operand encoded as None.
bool is_none_value(const torch::jit::Value* value) {
  return value == nullptr || value->mustBeNone();
}

/// Extracts a single CPU tensor element, returning no value for undefined or non-singleton storage
/// and rejecting unstaged device data.
template <typename Value>
std::optional<Value> tensor_item(const at::Tensor& tensor) {
  if (!tensor.defined() || tensor.numel() != 1) {
    return std::nullopt;
  }
  if (!tensor.is_cpu())
    throw std::runtime_error("ONNX scalar reader requires completed CPU staging");
  return tensor.item<Value>();
}

/// Reconstructs the qualified module path for a traced attribute access.
std::optional<std::string> full_attribute_name(const torch::jit::Value* value,
                                               const torch::jit::Graph* graph) {
  if (value == nullptr || graph == nullptr || graph->inputs().empty()) {
    return std::nullopt;
  }
  std::vector<std::string> names;
  const torch::jit::Value* current = value;
  while (current != nullptr && current != graph->inputs().at(0)) {
    const auto* node = current->node();
    if (node->kind() != c10::prim::GetAttr || !node->hasAttributeS("name")) {
      return std::nullopt;
    }
    names.push_back(node->s(c10::attr::name));
    current = node->inputs().empty() ? nullptr : node->input(0);
  }
  if (names.empty() || current != graph->inputs().at(0)) {
    return std::nullopt;
  }
  std::string full_name;
  for (size_t index = names.size(); index-- > 0;) {
    if (!full_name.empty()) {
      full_name.push_back('.');
    }
    full_name += names[index];
  }
  return full_name;
}

std::optional<at::Tensor> lookup_initializer_tensor(const torch::jit::Value* value,
                                                    const LoweringContext& context) {
  if (value == nullptr) {
    return std::nullopt;
  }
  if (context.staged_initializers) {
    const auto found = context.staged_initializers->find(value);
    if (found != context.staged_initializers->end())
      return found->second;
  }
  const auto ivalue = torch::jit::toIValue(value);
  if (ivalue.has_value() && ivalue->isTensor()) {
    if (context.staged_initializers && !ivalue->toTensor().is_cpu())
      throw std::runtime_error("unstaged ONNX tensor constant");
    return ivalue->toTensor();
  }
  if (context.staged_initializers)
    return std::nullopt;
  if (context.find_initializer == nullptr) {
    return std::nullopt;
  }
  if (const auto* by_debug_name = static_cast<const at::Tensor*>(
          context.find_initializer(context.initializer_context, value->debugName()));
      by_debug_name != nullptr) {
    return *by_debug_name;
  }
  const auto attr_name = full_attribute_name(value, context.graph);
  if (!attr_name.has_value()) {
    return std::nullopt;
  }
  if (const auto* by_attribute_name = static_cast<const at::Tensor*>(
          context.find_initializer(context.initializer_context, *attr_name));
      by_attribute_name != nullptr) {
    return *by_attribute_name;
  }
  return std::nullopt;
}

/// Inserts a tensor-valued ONNX constant at the source operation.
torch::jit::Node* create_onnx_constant_tensor(torch::jit::Graph* graph, const at::Tensor& value,
                                              torch::jit::Node* insert_before) {
  auto* constant = graph->create(kOnnxConstant, {}, 1);
  constant->t_(kAttrValue, value);
  constant->insertBefore(insert_before);
  constant->output()->inferTypeFrom(value);
  return constant;
}

/// Replaces a foldable operation with its materialized tensor result.
void replace_with_constant_tensor(torch::jit::Node* node, const at::Tensor& value) {
  auto* constant = create_onnx_constant_tensor(node->owningGraph(), value, node);
  constant->copyMetadata(node);
  replace_node_with(node, constant->output());
}

/// Builds a signed 64-bit tensor for integer graph operands.
at::Tensor make_int64_tensor(const std::vector<int64_t>& values) {
  return at::tensor(values, at::TensorOptions().dtype(at::kLong));
}

/// Creates a scalar constant at the requested element precision.
torch::jit::Value* create_scalar_constant(torch::jit::Node* node, double value,
                                          at::ScalarType scalar_type);
/// Constructs a graph constant for a supported static value.
torch::jit::Value* create_constant_value(torch::jit::Node* insert_before, const at::Tensor& value);
/// Returns a numeric constant as double when it can be resolved.
std::optional<double> constant_double_value(const torch::jit::Value* value);
/// Converts a supported scalar operand into a typed tensor value for ONNX.
torch::jit::Value* materialize_tensor_input(torch::jit::Node* node, torch::jit::Value* value,
                                            at::ScalarType target_scalar_type);

/// Pairs graph-ready tensor operands with the preferred arithmetic type.
struct MaterializedBinaryInputs {
  /// Element type selected for scalar materialization.
  at::ScalarType preferred_scalar_type = at::kFloat;
  /// Left tensor passed to the emitted operation.
  torch::jit::Value* lhs = nullptr;
  /// Right tensor after any required scalar conversion.
  torch::jit::Value* rhs = nullptr;
};

/// Resolves and materializes both operands for a binary operation.
MaterializedBinaryInputs materialize_binary_inputs(torch::jit::Node* node,
                                                   torch::jit::Value* scalar_type_fallback) {
  const auto preferred_scalar_type =
      value_scalar_type(node->input(0))
          .value_or(value_scalar_type(scalar_type_fallback).value_or(at::kFloat));
  return MaterializedBinaryInputs{
    preferred_scalar_type,
    materialize_tensor_input(node, node->input(0), preferred_scalar_type),
    materialize_tensor_input(node, node->input(1), preferred_scalar_type),
  };
}

/// Applies a supplied alpha multiplier to a tensor operand.
torch::jit::Value* scale_tensor_input_by_alpha(torch::jit::Node* node, torch::jit::Value* input,
                                               double alpha, at::ScalarType scalar_type) {
  if (alpha == 1.0) {
    return input;
  }
  auto* scaled = node->owningGraph()->create(
      kOnnxMul, {input, create_scalar_constant(node, alpha, scalar_type)}, 1);
  scaled->copyMetadata(node);
  scaled->insertBefore(node);
  return scaled->output();
}

/// Resolves an alpha operand and scales the tensor before arithmetic lowering.
torch::jit::Value* scale_tensor_input_by_alpha(torch::jit::Node* node, torch::jit::Value* input,
                                               torch::jit::Value* alpha_input,
                                               at::ScalarType scalar_type) {
  const auto alpha = constant_double_value(alpha_input);
  if (!alpha.has_value()) {
    throw_lowering_error(node, "alpha must be a compile-time constant");
  }
  return scale_tensor_input_by_alpha(node, input, *alpha, scalar_type);
}

/// Creates a binary ONNX operation using compatible materialized inputs.
torch::jit::Node* create_binary_onnx_node(torch::jit::Node* node, c10::Symbol onnx_kind,
                                          torch::jit::Value* lhs, torch::jit::Value* rhs) {
  return node->owningGraph()->create(onnx_kind, {lhs, rhs}, 1);
}

/// Maintains insertion order for a sequence replacing one traced operation. Single-output
/// operations inherit the original metadata and form a contiguous chain immediately before the
/// replaced node.
class LoweredNodeChain {
public:
  /// Anchors a sequence to the original node and its graph.
  explicit LoweredNodeChain(torch::jit::Node* node) : node_(node) {}

  /// Inserts the first operation before the source and every subsequent one after the previous
  /// replacement, copying source metadata.
  torch::jit::Node* append(const c10::Symbol onnx_kind,
                           const c10::ArrayRef<torch::jit::Value*> inputs) {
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

  /// Adds a transpose to the chain with an explicit axis order.
  torch::jit::Node* append_transpose(torch::jit::Value* input, std::vector<int64_t> permutation) {
    torch::jit::Node* transpose = append(kOnnxTranspose, {input});
    transpose->is_(kAttrPerm, std::move(permutation));
    return transpose;
  }

private:
  /// Source node whose graph and metadata govern the replacement.
  torch::jit::Node* node_ = nullptr;
  /// Most recently emitted operation in insertion order.
  torch::jit::Node* last_ = nullptr;
};

/// Lowers a binary operation and redirects result uses.
void replace_with_binary_onnx_node(torch::jit::Node* node, c10::Symbol onnx_kind,
                                   torch::jit::Value* lhs, torch::jit::Value* rhs) {
  replace_node_with(node, create_binary_onnx_node(node, onnx_kind, lhs, rhs));
}

/// Redirects an in-place binary update to its functional ONNX result.
void replace_inplace_with_binary_onnx_node(torch::jit::Node* node, c10::Symbol onnx_kind,
                                           torch::jit::Value* lhs, torch::jit::Value* rhs) {
  replace_node_with(node, create_binary_onnx_node(node, onnx_kind, lhs, rhs), true);
}

/// Prepares clamp operands using the input's scalar type.
std::array<torch::jit::Value*, 2> materialize_clamp_bound_inputs(torch::jit::Node* node,
                                                                 const size_t bound_input_index,
                                                                 const at::ScalarType scalar_type) {
  return {
    materialize_tensor_input(node, node->input(0), scalar_type),
    materialize_tensor_input(node, node->input(bound_input_index), scalar_type),
  };
}

/// Appends a typed bound while preserving optional Clip operand positions.
void append_materialized_clip_bound(std::vector<torch::jit::Value*>& inputs, torch::jit::Node* node,
                                    const size_t bound_input_index,
                                    const at::ScalarType scalar_type) {
  if (is_none_value(node->input(bound_input_index))) {
    return;
  }
  if (bound_input_index == 2 && inputs.size() == 1) {
    inputs.push_back(create_constant_value(
        node, at::tensor(std::vector<float>{}, at::TensorOptions().dtype(at::kFloat))));
  }
  inputs.push_back(materialize_tensor_input(node, node->input(bound_input_index), scalar_type));
}

/// Constructs the input list for bounds that may be omitted independently.
std::vector<torch::jit::Value*> materialize_clip_inputs(torch::jit::Node* node,
                                                        at::ScalarType scalar_type) {
  std::vector<torch::jit::Value*> inputs{
    materialize_tensor_input(node, node->input(0), scalar_type),
  };
  append_materialized_clip_bound(inputs, node, 1, scalar_type);
  append_materialized_clip_bound(inputs, node, 2, scalar_type);
  return inputs;
}

/// Emits a comparison followed by logical negation.
torch::jit::Value* create_negated_binary_comparison(torch::jit::Node* node,
                                                    c10::Symbol compare_kind,
                                                    torch::jit::Value* lhs,
                                                    torch::jit::Value* rhs) {
  auto* compare = create_binary_onnx_node(node, compare_kind, lhs, rhs);
  compare->copyMetadata(node);
  compare->insertBefore(node);
  auto* not_node = node->owningGraph()->create(kOnnxNot, {compare->output()}, 1);
  not_node->copyMetadata(node);
  not_node->insertAfter(compare);
  return not_node->output();
}

/// Evaluates constant addition or subtraction with the traced right-hand scale.
template <typename T, typename ExtractFn>
std::optional<T> fold_add_sub_with_alpha(const torch::jit::Node* node, ExtractFn extract) {
  if (node->inputs().size() < 2) {
    return std::nullopt;
  }
  const auto lhs = extract(node->input(0));
  const auto rhs = extract(node->input(1));
  if (!lhs.has_value() || !rhs.has_value()) {
    return std::nullopt;
  }
  const bool reverse = node->kind() == c10::aten::rsub;
  T scaled = reverse ? *lhs : *rhs;
  if (node->inputs().size() == 3) {
    const auto alpha = extract(node->input(2));
    if (!alpha.has_value()) {
      return std::nullopt;
    }
    scaled *= *alpha;
  }
  if (reverse)
    return *rhs - scaled;
  return (node->kind() == c10::aten::add) ? *lhs + scaled : *lhs - scaled;
}

/// Combines two resolved constant operands using the selected arithmetic rule.
template <typename T, typename ExtractFn, typename CombineFn>
std::optional<T> fold_binary_constant_node(const torch::jit::Node* node, const c10::Symbol kind,
                                           ExtractFn extract, CombineFn combine) {
  if (node->kind() != kind || node->inputs().size() != 2) {
    return std::nullopt;
  }
  const auto lhs = extract(node->input(0));
  const auto rhs = extract(node->input(1));
  return lhs.has_value() && rhs.has_value() ? std::optional<T>(combine(*lhs, *rhs)) : std::nullopt;
}

/// Resolves a static signed integer for shape or operator parameters.
std::optional<int64_t> constant_int_value(const torch::jit::Value* value);
std::optional<double> constant_double_value(const torch::jit::Value* value);
/// Resolves a boolean option when its value is statically available.
std::optional<bool> constant_bool_value(const torch::jit::Value* value);

/// Rounds finite values within 1e-9 of an integer for conversion to int64, returning no value
/// outside that tolerance.
std::optional<int64_t> exact_int_from_double(double value) {
  if (!std::isfinite(value)) {
    return std::nullopt;
  }
  const double rounded = std::nearbyint(value);
  if (std::fabs(value - rounded) > 1e-9) {
    return std::nullopt;
  }
  return static_cast<int64_t>(rounded);
}

/// Creates a scalar tensor with a specified native dtype.
at::Tensor make_scalar_tensor(double value, at::ScalarType scalar_type) {
  const auto options = at::TensorOptions().dtype(scalar_type);
  if (scalar_type == at::kBool) {
    return at::scalar_tensor(value != 0.0, options);
  }
  if (scalar_type == at::kByte || scalar_type == at::kChar || scalar_type == at::kShort ||
      scalar_type == at::kInt || scalar_type == at::kLong) {
    return at::scalar_tensor(static_cast<int64_t>(value), options);
  }
  return at::scalar_tensor(value, options);
}

/// Obtains a statically known extent from a size query.
std::optional<int64_t> static_size_value(const torch::jit::Value* value) {
  // CLEANUP-IGNORE: A null guard and node lookup precede unrelated size and tensor-list extraction semantics.
  if (value == nullptr) {
    return std::nullopt;
  }
  const auto* node = value->node();
  if (node->kind() != c10::aten::size || node->inputs().size() != 2) {
    return std::nullopt;
  }
  const auto sizes = value_tensor_sizes(node->input(0));
  const auto dim = constant_int_value(node->input(1));
  if (!sizes.has_value() || !dim.has_value()) {
    return std::nullopt;
  }
  const int64_t axis = normalize_axis(*dim, sizes->size(), node, "size dim");
  return sizes->at(static_cast<size_t>(axis));
}

/// Extracts a supported scalar representation from a TorchScript constant.
template <typename T>
std::optional<T> ivalue_to_scalar(const c10::IValue& ivalue) {
  if constexpr (std::is_same_v<T, double>) {
    if (ivalue.isDouble()) {
      return ivalue.toDouble();
    }
  }
  if (ivalue.isInt() || ivalue.isSymInt()) {
    return static_cast<T>(ivalue.toInt());
  }
  if (ivalue.isBool() || ivalue.isSymBool()) {
    return static_cast<T>(ivalue.toBool());
  }
  if (ivalue.isTensor()) {
    return tensor_item<T>(ivalue.toTensor());
  }
  return std::nullopt;
}

/// Locates a constant attribute value through the lowering context.
const c10::IValue* constant_attribute_ivalue(const torch::jit::Node* node) {
  if (node->kind() == c10::prim::Constant && node->hasAttribute(kAttrValue) &&
      node->kindOf(kAttrValue) == torch::jit::AttributeKind::ival) {
    return &node->ival(kAttrValue);
  }
  return nullptr;
}

/// Converts an attribute to the requested scalar form when possible.
template <typename T>
std::optional<T> constant_attribute_scalar(const torch::jit::Node* node) {
  if (node->kind() != c10::prim::Constant || !node->hasAttribute(kAttrValue)) {
    return std::nullopt;
  }
  const auto attribute_kind = node->kindOf(kAttrValue);
  if constexpr (std::is_same_v<T, double>) {
    if (attribute_kind == torch::jit::AttributeKind::f) {
      return node->f(kAttrValue);
    }
  }
  if (attribute_kind == torch::jit::AttributeKind::i) {
    return static_cast<T>(node->i(kAttrValue));
  }
  if (attribute_kind == torch::jit::AttributeKind::ival) {
    return ivalue_to_scalar<T>(node->ival(kAttrValue));
  }
  return std::nullopt;
}

/// Identifies operations that forward their tensor input.
bool passes_tensor_input(const torch::jit::Node* node) {
  return (node->kind() == c10::aten::to && !node->inputs().empty()) ||
         (node->kind() == c10::aten::detach && node->inputs().size() == 1);
}

/// Attempts to evaluate a graph value as a scalar of the requested type.
template <typename T>
std::optional<T> constant_scalar_value(const torch::jit::Value* value);

/// Folds supported numeric casts, scalar extractions and arithmetic into static options.
template <typename T>
std::optional<T> fold_numeric_node(const torch::jit::Node* node) {
  constexpr bool kFoldToInt = std::is_same_v<T, int64_t>;
  const c10::Symbol same_type_cast = kFoldToInt ? kAtenInt : kAtenFloat;
  const c10::Symbol cross_type_cast = kFoldToInt ? kAtenFloat : kAtenInt;
  if ((node->kind() == c10::prim::NumToTensor || node->kind() == same_type_cast) &&
      node->inputs().size() == 1) {
    return constant_scalar_value<T>(node->input(0));
  }
  if (node->kind() == cross_type_cast && node->inputs().size() == 1) {
    if constexpr (kFoldToInt) {
      if (const auto double_value = constant_scalar_value<double>(node->input(0))) {
        return exact_int_from_double(*double_value);
      }
    } else {
      if (const auto int_value = constant_scalar_value<int64_t>(node->input(0))) {
        return static_cast<double>(*int_value);
      }
    }
  }
  if (node->kind() == c10::aten::neg && node->inputs().size() == 1) {
    if (const auto inner = constant_scalar_value<T>(node->input(0))) {
      return -*inner;
    }
  }
  if ((node->kind() == c10::aten::add || node->kind() == c10::aten::sub ||
       node->kind() == c10::aten::rsub) &&
      node->inputs().size() >= 2) {
    if (const auto result = fold_add_sub_with_alpha<T>(node, constant_scalar_value<T>)) {
      return result;
    }
  }
  if (const auto product =
          fold_binary_constant_node<T>(node, c10::aten::mul, constant_scalar_value<T>,
                                       [](const T lhs, const T rhs) { return lhs * rhs; })) {
    return product;
  }
  const bool divide = node->kind() == c10::aten::div && node->inputs().size() >= 2 &&
                      (node->inputs().size() == 2 || is_none_value(node->input(2)));
  if (divide || (node->kind() == c10::aten::pow && node->inputs().size() == 2)) {
    const auto lhs = constant_scalar_value<double>(node->input(0));
    const auto rhs = constant_scalar_value<double>(node->input(1));
    if (lhs && rhs && (!divide || *rhs != 0.0)) {
      const double result = divide ? *lhs / *rhs : std::pow(*lhs, *rhs);
      if constexpr (kFoldToInt) {
        return exact_int_from_double(result);
      } else {
        return result;
      }
    }
  }
  return constant_attribute_scalar<T>(node);
}

template <typename T>
std::optional<T> constant_scalar_value(const torch::jit::Value* value) {
  static_assert(std::is_same_v<T, int64_t> || std::is_same_v<T, double> || std::is_same_v<T, bool>);
  if (!value) {
    return std::nullopt;
  }
  if (const auto literal = torch::jit::toIValue(value)) {
    // A tensor literal terminates folding even when it is not scalar.
    if (const auto scalar = ivalue_to_scalar<T>(*literal); scalar || literal->isTensor()) {
      return scalar;
    }
  }
  const auto* node = value->node();
  if constexpr (!std::is_same_v<T, bool>) {
    if (const auto size_value = static_size_value(value)) {
      return static_cast<T>(*size_value);
    }
  }
  if (passes_tensor_input(node) ||
      (node->kind() == kAtenScalarImplicit && node->inputs().size() == 1)) {
    return constant_scalar_value<T>(node->input(0));
  }
  if constexpr (std::is_same_v<T, bool>) {
    return constant_attribute_scalar<T>(node);
  } else {
    return fold_numeric_node<T>(node);
  }
}

std::optional<int64_t> constant_int_value(const torch::jit::Value* value) {
  return constant_scalar_value<int64_t>(value);
}

std::optional<double> constant_double_value(const torch::jit::Value* value) {
  return constant_scalar_value<double>(value);
}

std::optional<bool> constant_bool_value(const torch::jit::Value* value) {
  return constant_scalar_value<bool>(value);
}

/// Reads a static string for options such as approximation mode or contraction equation.
std::optional<std::string> constant_string_value(const torch::jit::Value* value) {
  const auto ivalue = torch::jit::toIValue(value);
  if (ivalue.has_value() && ivalue->isString()) {
    return ivalue->toStringRef();
  }
  if (value == nullptr) {
    return std::nullopt;
  }
  const auto* node = value->node();
  if (node->kind() == c10::prim::Constant && node->hasAttribute(kAttrValue) &&
      node->kindOf(kAttrValue) == torch::jit::AttributeKind::s) {
    return node->s(kAttrValue);
  }
  if (const auto* attr_value = constant_attribute_ivalue(node);
      attr_value != nullptr && attr_value->isString()) {
    return attr_value->toStringRef();
  }
  return std::nullopt;
}

/// Converts a supported TorchScript constant into an integer sequence.
std::optional<std::vector<int64_t>> ivalue_to_int_list(const c10::IValue& ivalue) {
  if (ivalue.isIntList()) {
    return ivalue.toIntVector();
  }
  if (ivalue.isSymIntList()) {
    std::vector<int64_t> ints;
    for (const auto& sym_int : ivalue.toSymIntVector()) {
      ints.push_back(sym_int.expect_int());
    }
    return ints;
  }
  return std::nullopt;
}

/// Resolves static integer lists from constants or list construction.
std::optional<std::vector<int64_t>> constant_int_list_value(const torch::jit::Value* value) {
  const auto ivalue = torch::jit::toIValue(value);
  if (ivalue.has_value()) {
    if (auto list = ivalue_to_int_list(*ivalue)) {
      return list;
    }
  }
  if (value == nullptr) {
    return std::nullopt;
  }
  const auto* node = value->node();
  if (node->kind() == c10::prim::ListConstruct) {
    std::vector<int64_t> ints;
    ints.reserve(node->inputs().size());
    for (const auto* input : node->inputs()) {
      const auto elem = constant_int_value(input);
      if (!elem.has_value()) {
        return std::nullopt;
      }
      ints.push_back(*elem);
    }
    return ints;
  }
  if (node->kind() == c10::prim::Constant && node->hasAttribute(kAttrValue) &&
      node->kindOf(kAttrValue) == torch::jit::AttributeKind::is) {
    return node->is(kAttrValue);
  }
  if (const auto* attr_value = constant_attribute_ivalue(node)) {
    return ivalue_to_int_list(*attr_value);
  }
  return std::nullopt;
}

/// Extracts statically identifiable tensor operands from a traced list.
std::optional<std::vector<torch::jit::Value*>> tensor_list_inputs(const torch::jit::Value* value) {
  // CLEANUP-IGNORE: A null guard and node lookup precede unrelated size and tensor-list extraction semantics.
  if (value == nullptr) {
    return std::nullopt;
  }
  const auto* node = value->node();
  if (node->kind() != c10::prim::ListConstruct) {
    return std::nullopt;
  }
  std::vector<torch::jit::Value*> values;
  values.reserve(node->inputs().size());
  for (auto* input : node->inputs()) {
    values.push_back(const_cast<torch::jit::Value*>(input));
  }
  return values;
}

/// Determines the destination dtype of a traced conversion.
std::optional<at::ScalarType> extract_target_scalar_type(const torch::jit::Node* node) {
  if (node->outputs().size() == 1) {
    if (const auto output_type = value_scalar_type(node->output())) {
      return output_type;
    }
  }
  if (node->kind() == c10::aten::to) {
    size_t dtype_index = 0;
    if (node->inputs().size() == 5) {
      dtype_index = 1;
    } else if (node->inputs().size() == 6) {
      dtype_index = 2;
    } else {
      return std::nullopt;
    }
    const auto dtype_value = constant_int_value(node->input(dtype_index));
    if (!dtype_value.has_value()) {
      return std::nullopt;
    }
    if (*dtype_value < 0 || *dtype_value >= static_cast<int64_t>(at::ScalarType::NumOptions)) {
      return std::nullopt;
    }
    return static_cast<at::ScalarType>(*dtype_value);
  }
  if (node->kind() == c10::aten::type_as && node->inputs().size() == 2) {
    return value_scalar_type(node->input(1));
  }
  return std::nullopt;
}

torch::jit::Value* create_constant_value(torch::jit::Node* insert_before, const at::Tensor& value) {
  return create_onnx_constant_tensor(insert_before->owningGraph(), value, insert_before)->output();
}

/// Emits a signed 64-bit vector constant for shape or indexing operations.
torch::jit::Value* create_int64s_constant(torch::jit::Node* insert_before,
                                          const std::vector<int64_t>& values) {
  return create_constant_value(insert_before, make_int64_tensor(values));
}

torch::jit::Value* create_scalar_constant(torch::jit::Node* insert_before, double value,
                                          at::ScalarType scalar_type) {
  return create_constant_value(insert_before, make_scalar_tensor(value, scalar_type));
}

/// Requires concrete output extents and encodes them as a shape operand.
torch::jit::Value* create_output_shape_constant(torch::jit::Node* node,
                                                const torch::jit::Value* value) {
  const auto output_sizes = value_tensor_sizes(value);
  if (!output_sizes.has_value()) {
    throw_lowering_error(node, "output tensor shape must be statically known");
  }
  return create_int64s_constant(node, *output_sizes);
}

/// Inserts an ONNX Cast using the native-to-export element type mapping.
torch::jit::Value* create_onnx_cast(torch::jit::Node* insert_before, torch::jit::Value* input,
                                    at::ScalarType scalar_type);

torch::jit::Value* materialize_tensor_input(torch::jit::Node* node, torch::jit::Value* value,
                                            at::ScalarType target_scalar_type) {
  if (value == nullptr) {
    throw_lowering_error(node, "encountered a null tensor input");
  }
  if (const auto scalar_type = value_scalar_type(value)) {
    if (*scalar_type == target_scalar_type) {
      return value;
    }
    return create_onnx_cast(node, value, target_scalar_type);
  }
  if (g_current_lowering_context != nullptr) {
    if (const auto initializer = lookup_initializer_tensor(value, *g_current_lowering_context)) {
      if (initializer->scalar_type() == target_scalar_type) {
        return value;
      }
      return create_onnx_cast(node, value, target_scalar_type);
    }
  }
  if (is_tensor_value(value)) {
    return value;
  }
  if (const auto int_value = constant_int_value(value)) {
    return create_scalar_constant(node, static_cast<double>(*int_value), target_scalar_type);
  }
  if (const auto double_value = constant_double_value(value)) {
    return create_scalar_constant(node, *double_value, target_scalar_type);
  }
  if (const auto bool_value = constant_bool_value(value)) {
    return create_scalar_constant(node, *bool_value ? 1.0 : 0.0, target_scalar_type);
  }
  const auto* producer = value->node();
  if (passes_tensor_input(producer) ||
      ((producer->kind() == c10::prim::NumToTensor || producer->kind() == kAtenInt ||
        producer->kind() == kAtenFloat) &&
       producer->inputs().size() == 1)) {
    return materialize_tensor_input(node, value->node()->input(0), target_scalar_type);
  }
  std::ostringstream message;
  message << "expected a tensor or scalar constant input";
  if (value != nullptr && value->node() != nullptr) {
    message << " (input producer: " << value->node()->kind().toQualString();
    if (value->type() != nullptr) {
      message << ", type: " << value->type()->str();
    }
    message << ")";
  }
  throw_lowering_error(node, message.str());
}

torch::jit::Value* create_onnx_cast(torch::jit::Node* insert_before, torch::jit::Value* input,
                                    at::ScalarType scalar_type) {
  auto* cast = insert_before->owningGraph()->create(kOnnxCast, {input}, 1);
  cast->copyMetadata(insert_before);
  cast->i_(kAttrTo, native_onnx_tensor_data_type(scalar_type));
  cast->insertBefore(insert_before);
  return cast->output();
}

/// Resolves the axis operand relative to a tensor's available shape information.
std::optional<int64_t> tensor_axis(
    torch::jit::Node* node, const std::optional<std::vector<int64_t>>* slice_sizes = nullptr) {
  auto rank = value_tensor_rank(node->input(0));
  const auto dim = constant_int_value(node->input(1));
  if (!dim)
    return std::nullopt;
  if (!rank && slice_sizes) {
    if (!*slice_sizes)
      return *dim >= 0 ? dim : std::nullopt;
    rank = (*slice_sizes)->size();
  }
  if (!rank)
    return std::nullopt;
  return normalize_axis(*dim, *rank, node);
}

/// Requires a known axis and rank and returns the normalized dimension.
int64_t require_normalized_axis(torch::jit::Node* node, const char* what) {
  if (const auto axis = tensor_axis(node))
    return *axis;
  throw_lowering_error(node, std::format("{} axis and input rank must be statically known", what));
}

/// Converts a value to the scalar type expected by the supplied output. Return the original value
/// when the type is unknown or already matches.
torch::jit::Value* cast_value_to_output_type(torch::jit::Node* node, torch::jit::Value* value,
                                             const torch::jit::Value* input_type_source) {
  const auto output_scalar_type = value_scalar_type(node->output());
  const auto input_scalar_type = value_scalar_type(input_type_source);
  if (output_scalar_type.has_value() && input_scalar_type.has_value() &&
      *output_scalar_type != *input_scalar_type) {
    return create_onnx_cast(node, value, *output_scalar_type);
  }
  return value;
}

/// Uses the original node's result type to select any required cast.
torch::jit::Value* cast_value_to_output_type(torch::jit::Node* node, torch::jit::Value* value) {
  return cast_value_to_output_type(node, value, value);
}

/// Reshapes a value to match the static shape of the traced output.
torch::jit::Value* reshape_value_to_output(torch::jit::Node* node, torch::jit::Value* input,
                                           torch::jit::Value* output_template) {
  auto* reshape = node->owningGraph()->create(
      kOnnxReshape, {input, create_output_shape_constant(node, output_template)}, 1);
  reshape->copyMetadata(node);
  reshape->insertBefore(node);
  reshape->output()->copyMetadata(output_template);
  return reshape->output();
}

/// Creates a filled tensor from an explicit shape and typed scalar value.
torch::jit::Value* create_constant_of_shape(torch::jit::Node* node, const at::Tensor& fill_value) {
  const auto output_sizes = value_tensor_sizes(node->output());
  if (!output_sizes.has_value()) {
    throw_lowering_error(node, "output tensor shape must be statically known");
  }
  auto* constant_of_shape = node->owningGraph()->create(
      kOnnxConstantOfShape, {create_int64s_constant(node, *output_sizes)}, 1);
  constant_of_shape->copyMetadata(node);
  constant_of_shape->t_(kAttrValue, fill_value.reshape({1}));
  constant_of_shape->insertBefore(node);
  constant_of_shape->output()->copyMetadata(node->output());
  return constant_of_shape->output();
}

/// Eliminates a pass-through operation by forwarding its input.
void lower_passthrough_node(torch::jit::Node* node);

/// Recognizes nodes already in the target operator namespace.
bool is_onnx_node(const torch::jit::Node* node) {
  if (node == nullptr) {
    return false;
  }
  const std::string qual_name = node->kind().toQualString();
  return qual_name.starts_with("onnx::");
}

/// Identifies primitive bookkeeping that can be discarded when unused.
bool is_trivially_removable_prim_node(const torch::jit::Node* node) {
  if (node == nullptr) {
    return false;
  }
  switch (node->kind()) {
    case c10::prim::Constant:
    case c10::prim::ListConstruct:
    case c10::prim::ListUnpack:
    case c10::prim::TupleConstruct:
    case c10::prim::TupleUnpack:
    case c10::prim::DictConstruct:
    case c10::prim::GetAttr:
    case c10::prim::NumToTensor:
      return true;
    default:
      return false;
  }
}

/// Checks whether an unread operation may be removed without losing effects.
bool is_safe_to_erase_if_unused(const torch::jit::Node* node) {
  if (node == nullptr || !node->blocks().empty() || node->kind() == c10::prim::Return) {
    return false;
  }
  // A graph-valued container is removable only when its entire nested body
  // obeys the same safe policy; unused outer outputs do not erase effects.
  for (const auto attribute : node->attributeNames()) {
    const auto safe_graph = [](const std::shared_ptr<torch::jit::Graph>& graph) {
      for (const auto* child : graph->nodes())
        if (!is_safe_to_erase_if_unused(child))
          return false;
      return true;
    };
    if (node->kindOf(attribute) == torch::jit::AttributeKind::g && !safe_graph(node->g(attribute)))
      return false;
    if (node->kindOf(attribute) == torch::jit::AttributeKind::gs)
      for (const auto& graph : node->gs(attribute))
        if (!safe_graph(graph))
          return false;
  }
  if (is_onnx_node(node) || is_trivially_removable_prim_node(node)) {
    return true;
  }
  const auto* op = node->maybeOperator();
  if (op == nullptr || node->hasSideEffects() || op->schema().is_mutable()) {
    return false;
  }
  switch (op->aliasAnalysisKind()) {
    case c10::AliasAnalysisKind::PURE_FUNCTION:
    case c10::AliasAnalysisKind::FROM_SCHEMA:
    case c10::AliasAnalysisKind::INTERNAL_SPECIAL_CASE:
      return true;
    case c10::AliasAnalysisKind::CONSERVATIVE:
      return false;
  }
  return false;
}

/// Rewrites child blocks before their owner and skips inserted nodes even when the current
/// operation is destroyed.
template <class Rewrite>
  requires std::invocable<const Rewrite&, torch::jit::Node*>
void rewrite_block_nodes(torch::jit::Block* block, const Rewrite& rewrite) {
  if (block == nullptr) {
    return;
  }
  for (auto it = block->nodes().begin(); it != block->nodes().end();) {
    auto* node = *it;
    ++it;
    for (auto* child : node->blocks())
      rewrite_block_nodes(child, rewrite);
    rewrite(node);
  }
}

/// Resolves parameter access chains into constants and diagnoses missing initializers.
void materialize_initializer_getattrs(torch::jit::Block* block, const LoweringContext& context) {
  rewrite_block_nodes(block, [&](torch::jit::Node* node) {
    if (node->kind() != c10::prim::GetAttr || node->outputs().size() != 1)
      return;
    if (const auto initializer = lookup_initializer_tensor(node->output(), context))
      replace_with_constant_tensor(node, *initializer);
  });
}

/// Attempts to encode a supported literal as tensor data.
std::optional<at::Tensor> tensor_from_supported_constant_value(const torch::jit::Value* value) {
  if (value == nullptr) {
    return std::nullopt;
  }
  const auto ivalue = torch::jit::toIValue(value);
  if (!ivalue.has_value()) {
    return std::nullopt;
  }
  if (ivalue->isTensor()) {
    return ivalue->toTensor();
  }
  if (ivalue->isBool() || ivalue->isSymBool()) {
    return make_scalar_tensor(ivalue->toBool() ? 1.0 : 0.0, at::kBool);
  }
  if (ivalue->isInt() || ivalue->isSymInt()) {
    return make_scalar_tensor(static_cast<double>(ivalue->toInt()), at::kLong);
  }
  if (ivalue->isDouble()) {
    return make_scalar_tensor(ivalue->toDouble(), at::kDouble);
  }
  if (ivalue->isIntList()) {
    return make_int64_tensor(ivalue->toIntVector());
  }
  if (ivalue->isSymIntList()) {
    std::vector<int64_t> ints;
    for (const auto& sym_int : ivalue->toSymIntVector()) {
      ints.push_back(sym_int.expect_int());
    }
    return make_int64_tensor(ints);
  }
  return std::nullopt;
}

/// Converts remaining supported primitive constants into ONNX constants.
void materialize_remaining_prim_constants(torch::jit::Block* block) {
  rewrite_block_nodes(block, [](torch::jit::Node* node) {
    if (node->kind() != c10::prim::Constant || node->mustBeNone() || node->outputs().size() != 1)
      return;
    if (const auto tensor = tensor_from_supported_constant_value(node->output()))
      replace_with_constant_tensor(node, *tensor);
  });
}

/// Removes unused safe operations until no more become redundant.
void erase_trivially_dead_nodes(torch::jit::Block* block) {
  if (block == nullptr) {
    return;
  }
  bool changed = true;
  while (changed) {
    changed = false;
    for (auto it = block->nodes().rbegin(); it != block->nodes().rend();) {
      auto* node = *it;
      ++it;
      for (auto* child : node->blocks()) {
        erase_trivially_dead_nodes(child);
      }
      for (const auto attribute : node->attributeNames()) {
        if (node->kindOf(attribute) == torch::jit::AttributeKind::g)
          erase_trivially_dead_nodes(node->g(attribute)->block());
        else if (node->kindOf(attribute) == torch::jit::AttributeKind::gs)
          for (const auto& graph : node->gs(attribute))
            erase_trivially_dead_nodes(graph->block());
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

/// Orders block operations by dependencies before export and rejects unsortable graphs.
void topologically_sort_block(torch::jit::Block* block) {
  if (block == nullptr) {
    return;
  }
  for (auto* node : block->nodes()) {
    for (auto* child : node->blocks()) {
      topologically_sort_block(child);
    }
  }
  std::vector<torch::jit::Node*> nodes;
  std::unordered_map<torch::jit::Node*, size_t> original_index;
  size_t index = 0;
  for (auto* node : block->nodes()) {
    nodes.push_back(node);
    original_index.emplace(node, index++);
  }
  if (nodes.size() < 2) {
    return;
  }
  std::unordered_map<torch::jit::Node*, size_t> indegree;
  std::unordered_map<torch::jit::Node*, std::vector<torch::jit::Node*>> edges;
  indegree.reserve(nodes.size());
  edges.reserve(nodes.size());
  for (auto* node : nodes) {
    indegree.emplace(node, 0);
  }
  for (auto* node : nodes) {
    std::unordered_set<torch::jit::Node*> dependencies;
    for (auto* input : node->inputs()) {
      auto* producer = input->node();
      if (producer == nullptr || producer == node || producer->kind() == c10::prim::Param ||
          producer->owningBlock() != block) {
        continue;
      }
      if (!dependencies.insert(producer).second) {
        continue;
      }
      edges[producer].push_back(node);
      ++indegree[node];
    }
  }
  std::vector<size_t> ready;
  ready.reserve(nodes.size());
  for (size_t ordinal = 0; ordinal < nodes.size(); ++ordinal) {
    if (indegree.at(nodes[ordinal]) == 0)
      ready.push_back(ordinal);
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
    if (edge_it == edges.end()) {
      continue;
    }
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
  if (sorted.size() != nodes.size()) {
    throw std::runtime_error("RF-DETR ONNX export produced a cyclic or unsortable lowered graph");
  }
  for (auto* node : sorted) {
    node->moveBefore(block->return_node());
  }
}

/// Collects residual operator kinds that did not lower to ONNX.
void collect_non_onnx_node_kinds(const torch::jit::Block* block,
                                 std::map<std::string, size_t>* counts) {
  if (block == nullptr || counts == nullptr) {
    return;
  }
  for (const auto* node : block->nodes()) {
    for (const auto* child : node->blocks()) {
      collect_non_onnx_node_kinds(child, counts);
    }
    if (node->mustBeNone() || node->kind() == c10::Symbol::onnx("LocalFunctionDef")) {
      continue;
    }
    if (node->kind().is_onnx()) {
      continue;
    }
    ++(*counts)[node->kind().toQualString()];
  }
}

/// Rejects an export graph containing unsupported residual operations.
void validate_graph_is_onnx_only(const torch::jit::Graph* graph) {
  std::map<std::string, size_t> counts;
  collect_non_onnx_node_kinds(graph->block(), &counts);
  if (counts.empty()) {
    return;
  }
  std::ostringstream message;
  message << "native ONNX lowering left non-ONNX nodes:";
  bool first = true;
  for (const auto& [kind, count] : counts) {
    message << (first ? " " : ", ") << kind << " x" << count;
    first = false;
  }
  throw std::runtime_error(message.str());
}

/// Converts traced dtype changes into casts or equivalent forwarding.
void lower_cast_like_node(torch::jit::Node* node) {
  const auto target_scalar_type = extract_target_scalar_type(node);
  if (!target_scalar_type.has_value()) {
    throw std::runtime_error(
        std::string("RF-DETR ONNX export requires a statically known target dtype for ") +
        node->kind().toQualString());
  }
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

/// Lowers ordinary and segmentation depthwise filters, rejecting transposed convolutions and
/// nonzero output padding.
void lower_convolution_node(torch::jit::Node* node, const LoweringContext& context) {
  const bool depthwise = node->kind() == kSegmentationDepthwise;
  if (depthwise)
    require_input_count(node, 4);
  if (!depthwise && node->inputs().size() < 9) {
    throw_lowering_error(
        node, "expected at least 9 inputs, got " + std::to_string(node->inputs().size()));
  }
  auto weight_sizes = value_tensor_sizes(node->input(1));
  if (!weight_sizes.has_value()) {
    if (const auto weight_tensor = lookup_initializer_tensor(node->input(1), context)) {
      weight_sizes = weight_tensor->sizes().vec();
    }
  }
  if (!weight_sizes.has_value() || weight_sizes->size() < 3) {
    const auto* weight = node->input(1);
    const auto attribute_name = full_attribute_name(weight, context.graph);
    throw_lowering_error(
        node,
        std::format(
            "weight tensor shape must be statically known (value={}, producer={}, attribute={})",
            weight->debugName(), weight->node()->kind().toQualString(),
            attribute_name.value_or("<none>")));
  }
  if (depthwise && (weight_sizes->size() != 4 || weight_sizes->at(1) != 1 ||
                    weight_sizes->at(2) != 3 || weight_sizes->at(3) != 3)) {
    throw_lowering_error(node, "segmentation depthwise requires a [channels,1,3,3] kernel");
  }
  const auto unit = std::optional<std::vector<int64_t>>{{1, 1}};
  const auto stride = depthwise ? unit : constant_int_list_value(node->input(3));
  const auto padding = depthwise ? unit : constant_int_list_value(node->input(4));
  const auto dilation = depthwise ? unit : constant_int_list_value(node->input(5));
  const auto transposed =
      depthwise ? std::optional<bool>{false} : constant_bool_value(node->input(6));
  const auto output_padding = depthwise ? std::optional<std::vector<int64_t>>{{0, 0}}
                                        : constant_int_list_value(node->input(7));
  const auto groups = depthwise ? std::optional<int64_t>{weight_sizes->front()}
                                : constant_int_value(node->input(8));
  if (!stride.has_value() || !padding.has_value() || !dilation.has_value() ||
      !transposed.has_value() || !output_padding.has_value() || !groups.has_value()) {
    std::vector<std::string> missing;
    if (!stride.has_value()) {
      missing.emplace_back("stride");
    }
    if (!padding.has_value()) {
      missing.emplace_back("padding");
    }
    if (!dilation.has_value()) {
      missing.emplace_back("dilation");
    }
    if (!transposed.has_value()) {
      missing.emplace_back("transposed");
    }
    if (!output_padding.has_value()) {
      missing.emplace_back("output_padding");
    }
    if (!groups.has_value()) {
      missing.emplace_back("groups");
    }
    throw_lowering_error(
        node, format_missing_parameters("convolution parameters must be compile-time constants",
                                        missing));
  }
  if (*transposed) {
    throw_lowering_error(node, "transposed convolutions are not supported by the native exporter");
  }
  for (const int64_t value : *output_padding) {
    if (value != 0) {
      throw_lowering_error(node, "non-zero output_padding requires ConvTranspose lowering");
    }
  }
  std::vector<int64_t> kernel_shape(weight_sizes->begin() + 2, weight_sizes->end());
  if (kernel_shape.empty()) {
    throw_lowering_error(node, "kernel shape must have at least one spatial dimension");
  }
  if (stride->size() != kernel_shape.size() || padding->size() != kernel_shape.size() ||
      dilation->size() != kernel_shape.size()) {
    throw_lowering_error(node, "convolution parameter rank does not match kernel rank");
  }
  std::vector<torch::jit::Value*> conv_inputs{node->input(0), node->input(1)};
  const bool has_bias = !node->input(2)->mustBeNone();
  auto bias_rank = value_tensor_rank(node->input(2));
  if (!bias_rank.has_value()) {
    if (const auto bias_tensor = lookup_initializer_tensor(node->input(2), context)) {
      bias_rank = static_cast<size_t>(bias_tensor->dim());
    }
  }
  const bool bias_is_onnx_compatible = has_bias && bias_rank.has_value() && *bias_rank == 1;
  if (bias_is_onnx_compatible) {
    conv_inputs.push_back(node->input(2));
  }
  if (depthwise && !node->input(3)->mustBeNone()) {
    const auto dtype = constant_int_value(node->input(3));
    if (!dtype)
      throw_lowering_error(node, "depthwise autocast dtype must be constant");
    for (auto*& input : conv_inputs) {
      const auto scalar = value_scalar_type(input);
      if (!scalar)
        throw_lowering_error(node, "depthwise autocast operand dtype must be known");
      if (*scalar == at::kDouble || *scalar == static_cast<at::ScalarType>(*dtype))
        continue;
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

/// Replaces a view-like transformation with an explicit output shape.
void lower_static_reshape_node(torch::jit::Node* node) {
  if (node->outputs().size() != 1) {
    throw_lowering_error(node, "expected a single output");
  }
  auto* reshape = node->owningGraph()->create(
      kOnnxReshape, {node->input(0), create_output_shape_constant(node, node->output())}, 1);
  replace_node_with(node, reshape);
}

/// Builds a permutation exchanging two known tensor dimensions.
void lower_transpose_node(torch::jit::Node* node) {
  require_input_count(node, 3);
  const auto input_rank = value_tensor_rank(node->input(0));
  if (!input_rank.has_value()) {
    throw_lowering_error(node, "input tensor rank must be statically known");
  }
  const auto dim0 = constant_int_value(node->input(1));
  const auto dim1 = constant_int_value(node->input(2));
  if (!dim0.has_value() || !dim1.has_value()) {
    throw_lowering_error(node, "transpose dims must be compile-time constants");
  }
  std::vector<int64_t> perm;
  perm.reserve(*input_rank);
  for (size_t i = 0; i < *input_rank; ++i) {
    perm.push_back(static_cast<int64_t>(i));
  }
  const int64_t axis0 = normalize_axis(*dim0, *input_rank, node, "dim0");
  const int64_t axis1 = normalize_axis(*dim1, *input_rank, node, "dim1");
  std::swap(perm[static_cast<size_t>(axis0)], perm[static_cast<size_t>(axis1)]);
  // CLEANUP-IGNORE: Transpose construction and node replacement already use the shared lowering owner; the callers derive different permutation semantics.
  LoweredNodeChain chain(node);
  replace_node_with(node, chain.append_transpose(node->input(0), perm)->output());
}

/// Implements the rank-limited matrix transpose operation.
void lower_t_node(torch::jit::Node* node) {
  if (node->inputs().size() != 1 || node->outputs().size() != 1) {
    throw_lowering_error(node, "expected t(self) -> Tensor");
  }
  auto input_rank = value_tensor_rank(node->input(0));
  if (!input_rank.has_value()) {
    if (const auto output_sizes = value_tensor_sizes(node->output())) {
      input_rank = output_sizes->size();
    }
  }
  if (!input_rank.has_value()) {
    throw_lowering_error(node, "input tensor rank must be statically known");
  }
  if (*input_rank <= 1) {
    lower_passthrough_node(node);
    return;
  }
  if (*input_rank != 2) {
    throw_lowering_error(node, "t only supports tensors with rank <= 2");
  }
  LoweredNodeChain chain(node);
  replace_node_with(node,
                    chain.append_transpose(node->input(0), std::vector<int64_t>{1, 0})->output());
}

/// Requires one constant in-range axis per input dimension and emits the normalized permutation.
void lower_permute_node(torch::jit::Node* node) {
  require_input_count(node, 2);
  const auto input_rank = value_tensor_rank(node->input(0));
  const auto dims = constant_int_list_value(node->input(1));
  if (!input_rank.has_value() || !dims.has_value()) {
    throw_lowering_error(node, "permute dims and input rank must be statically known");
  }
  if (dims->size() != *input_rank) {
    throw_lowering_error(node, "permute rank does not match input rank");
  }
  auto perm = normalize_axes(*dims, *input_rank, node, "permute dim");
  // CLEANUP-IGNORE: Transpose construction and node replacement already use the shared lowering owner; the callers derive different permutation semantics.
  LoweredNodeChain chain(node);
  replace_node_with(node, chain.append_transpose(node->input(0), perm)->output());
}

void lower_passthrough_node(torch::jit::Node* node) {
  if (node->inputs().empty() || node->outputs().size() != 1) {
    throw_lowering_error(node, "expected a single-input passthrough node");
  }
  node->output()->replaceAllUsesWith(node->input(0));
  node->destroy();
}

/// Forwards input when dropout is inactive, rejecting dynamic options and nonzero training dropout.
void lower_dropout_node(torch::jit::Node* node) {
  if (node->inputs().size() != 3 || node->outputs().size() != 1) {
    throw_lowering_error(node, "expected dropout(input, p, train) -> Tensor");
  }
  const auto train = constant_bool_value(node->input(2));
  const auto p = constant_double_value(node->input(1));
  if (!train.has_value()) {
    throw_lowering_error(node, "dropout train flag must be a compile-time constant");
  }
  if (!p.has_value()) {
    throw_lowering_error(node, "dropout probability must be a compile-time constant");
  }
  if (*train && *p != 0.0) {
    throw_lowering_error(node, "training dropout is not supported by the native exporter");
  }
  lower_passthrough_node(node);
}

/// Supplies a layer normalization affine parameter or a shaped default when absent.
torch::jit::Value* materialize_layer_norm_affine_input(torch::jit::Node* node,
                                                       torch::jit::Value* value,
                                                       const std::vector<int64_t>& normalized_shape,
                                                       at::ScalarType scalar_type,
                                                       double fill_value) {
  if (!is_none_value(value)) {
    return materialize_tensor_input(node, value, scalar_type);
  }
  int64_t numel = 1;
  for (const int64_t dim : normalized_shape) {
    if (dim < 0) {
      throw_lowering_error(node, "layer_norm affine shape must be statically known");
    }
    numel *= dim;
  }
  at::Tensor tensor;
  if (scalar_type == at::kBool || scalar_type == at::kByte || scalar_type == at::kChar ||
      scalar_type == at::kShort || scalar_type == at::kInt || scalar_type == at::kLong) {
    tensor = at::tensor(
        std::vector<int64_t>(static_cast<size_t>(numel), static_cast<int64_t>(fill_value)),
        at::TensorOptions().dtype(scalar_type));
  } else {
    tensor = at::tensor(std::vector<double>(static_cast<size_t>(numel), fill_value),
                        at::TensorOptions().dtype(scalar_type));
  }
  return create_constant_value(node, tensor.reshape(normalized_shape));
}

/// Lowers normalization over known trailing axes with explicit affine inputs and epsilon.
void lower_layer_norm_node(torch::jit::Node* node) {
  if (node->inputs().size() != 6 || (node->outputs().size() != 1 && node->outputs().size() != 3)) {
    throw_lowering_error(node, "expected layer_norm/native_layer_norm inputs and outputs");
  }
  const auto normalized_shape = constant_int_list_value(node->input(1));
  if (!normalized_shape.has_value() || normalized_shape->empty()) {
    throw_lowering_error(node, "normalized_shape must be a compile-time constant list");
  }
  auto input_rank = value_tensor_rank(node->input(0));
  const auto output_sizes = value_tensor_sizes(node->output(0));
  if (!input_rank.has_value() && output_sizes.has_value()) {
    input_rank = output_sizes->size();
  }
  if (!input_rank.has_value()) {
    throw_lowering_error(node, "input rank must be statically known");
  }
  if (normalized_shape->size() > *input_rank) {
    throw_lowering_error(node, "normalized_shape rank exceeds input rank");
  }
  const auto epsilon = constant_double_value(node->input(4));
  if (!epsilon.has_value()) {
    throw_lowering_error(node, "epsilon must be a compile-time constant");
  }
  const auto scalar_type = value_scalar_type(node->input(0))
                               .value_or(value_scalar_type(node->output(0)).value_or(at::kFloat));
  const auto axis = normalized_shape->size() == 1
                        ? std::int64_t{-1}
                        : static_cast<int64_t>(*input_rank - normalized_shape->size());
  std::vector<torch::jit::Value*> inputs{
    node->input(0),
    materialize_layer_norm_affine_input(node, node->input(2), *normalized_shape, scalar_type, 1.0),
    materialize_layer_norm_affine_input(node, node->input(3), *normalized_shape, scalar_type, 0.0)};
  auto* layer_norm =
      node->owningGraph()->create(kOnnxLayerNormalization, inputs, node->outputs().size());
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

/// Concatenates a statically known tensor list along the selected axis.
void lower_cat_node(torch::jit::Node* node) {
  require_input_count(node, 2);
  const auto tensors = tensor_list_inputs(node->input(0));
  if (!tensors.has_value() || tensors->empty()) {
    throw_lowering_error(node, "cat requires a statically known tensor list");
  }
  const auto input_rank = value_tensor_rank(tensors->front());
  const auto dim = constant_int_value(node->input(1));
  if (!input_rank.has_value() || !dim.has_value()) {
    throw_lowering_error(node, "cat axis and input rank must be statically known");
  }
  auto* concat = node->owningGraph()->create(kOnnxConcat, *tensors, 1);
  concat->i_(kAttrAxis, normalize_axis(*dim, *input_rank, node));
  replace_node_with(node, concat);
}

/// Adds singleton dimensions and concatenates tensors to form a stack.
void lower_stack_node(torch::jit::Node* node) {
  require_input_count(node, 2);
  const auto tensors = tensor_list_inputs(node->input(0));
  if (!tensors.has_value() || tensors->empty()) {
    throw_lowering_error(node, "stack requires a statically known tensor list");
  }
  const auto output_sizes = value_tensor_sizes(node->output());
  const auto output_rank = value_tensor_rank(node->output());
  const auto dim = constant_int_value(node->input(1));
  if (!output_sizes.has_value() || !output_rank.has_value() || !dim.has_value()) {
    throw_lowering_error(node, "stack output shape and axis must be statically known");
  }
  const int64_t axis = normalize_axis(*dim, *output_rank, node);
  std::vector<torch::jit::Value*> unsqueezed;
  unsqueezed.reserve(tensors->size());
  std::vector<int64_t> unsqueezed_shape = *output_sizes;
  unsqueezed_shape[static_cast<size_t>(axis)] = 1;
  for (auto* tensor : *tensors) {
    auto* reshape = node->owningGraph()->create(
        kOnnxReshape, {tensor, create_int64s_constant(node, unsqueezed_shape)}, 1);
    reshape->copyMetadata(node);
    reshape->insertBefore(node);
    unsqueezed.push_back(reshape->output());
  }
  auto* concat = node->owningGraph()->create(kOnnxConcat, unsqueezed, 1);
  concat->i_(kAttrAxis, axis);
  replace_node_with(node, concat);
}

/// Broadcasts the source tensor to the traced output shape.
void lower_expand_node(torch::jit::Node* node) {
  auto* expand = node->owningGraph()->create(
      kOnnxExpand, {node->input(0), create_output_shape_constant(node, node->output())}, 1);
  replace_node_with(node, expand);
}

/// Validates constant repetition factors, adding leading singleton axes before tiling when
/// necessary.
void lower_repeat_node(torch::jit::Node* node) {
  require_input_count(node, 2);
  const auto repeats = constant_int_list_value(node->input(1));
  if (!repeats.has_value()) {
    throw_lowering_error(node, "repeat factors must be compile-time constants");
  }
  const auto input_sizes = value_tensor_sizes(node->input(0));
  if (!input_sizes.has_value()) {
    throw_lowering_error(node, "repeat input shape must be statically known");
  }
  torch::jit::Value* repeated_input = node->input(0);
  const std::vector<int64_t>& normalized_repeats = *repeats;
  if (normalized_repeats.size() < input_sizes->size()) {
    throw_lowering_error(node, "repeat rank smaller than input rank is not supported");
  }
  if (normalized_repeats.size() > input_sizes->size()) {
    std::vector<int64_t> reshape_sizes(normalized_repeats.size() - input_sizes->size(), 1);
    reshape_sizes.insert(reshape_sizes.end(), input_sizes->begin(), input_sizes->end());
    auto* reshape = node->owningGraph()->create(
        kOnnxReshape, {node->input(0), create_int64s_constant(node, reshape_sizes)}, 1);
    reshape->copyMetadata(node);
    reshape->insertBefore(node);
    repeated_input = reshape->output();
  }
  auto* tile = node->owningGraph()->create(
      kOnnxTile, {repeated_input, create_int64s_constant(node, normalized_repeats)}, 1);
  replace_node_with(node, tile);
}

/// Generates gather indices for a positive constant repeat count along an explicit axis of a
/// statically shaped tensor.
void lower_repeat_interleave_node(torch::jit::Node* node) {
  if (node->inputs().size() < 3)
    throw_lowering_error(node, "repeat_interleave requires scalar repeats and an axis");
  // CLEANUP-OFF: Repeat count and repetition axis are distinct operator operands; constant decoding already has a shared owner.
  const auto repeats = constant_int_value(node->input(1));
  const auto dimension = constant_int_value(node->input(2));
  // CLEANUP-ON
  const auto sizes = value_tensor_sizes(node->input(0));
  if (!repeats || *repeats <= 0 || !dimension || !sizes)
    throw_lowering_error(node, "repeat_interleave requires static positive repeats and shape");
  const auto axis = normalize_axis(*dimension, sizes->size(), node);
  std::vector<int64_t> indices;
  if (sizes->at(axis) > std::numeric_limits<int64_t>::max() / *repeats)
    throw_lowering_error(node, "repeat_interleave extent overflows");
  indices.reserve(sizes->at(axis) * *repeats);
  for (int64_t index = 0; index < sizes->at(axis); ++index)
    for (int64_t repeat = 0; repeat < *repeats; ++repeat)
      indices.push_back(index);
  auto* gather = node->owningGraph()->create(
      kOnnxGather, {node->input(0), create_int64s_constant(node, indices)}, 1);
  gather->i_(kAttrAxis, axis);
  replace_node_with(node, gather);
}

/// Expands input to the known target geometry of another tensor.
void lower_expand_as_node(torch::jit::Node* node) {
  const auto sizes = value_tensor_sizes(node->output());
  if (!sizes)
    throw_lowering_error(node, "expand_as requires the fixed export shape");
  auto* expanded = node->owningGraph()->create(
      kOnnxExpand, {node->input(0), create_int64s_constant(node, *sizes)}, 1);
  replace_node_with(node, expanded);
}

/// Replaces nonfinite values according to traced numeric replacement options.
void lower_nan_to_num_node(torch::jit::Node* node) {
  require_input_count(node, 4);
  const auto type = value_scalar_type(node->input(0)).value_or(at::kFloat);
  const double maximum = type == at::kHalf       ? 65504.0
                         : type == at::kDouble   ? std::numeric_limits<double>::max()
                         : type == at::kBFloat16 ? std::ldexp(255.0, 120)
                                                 : std::numeric_limits<float>::max();
  const auto replacement = [&](size_t index, double fallback) {
    const auto scalar = is_none_value(node->input(index))
                            ? std::optional<double>(fallback)
                            : constant_double_value(node->input(index));
    if (!scalar)
      throw_lowering_error(node, "nan_to_num requires constant replacements");
    return create_constant_value(node, make_scalar_tensor(*scalar, type));
  };
  LoweredNodeChain chain(node);
  auto* input = node->input(0);
  auto* nan = chain.append(c10::Symbol::fromQualString("onnx::IsNaN"), {input});
  auto* positive = chain.append(
      kOnnxEqual,
      {input, create_constant_value(
                  node, make_scalar_tensor(std::numeric_limits<double>::infinity(), type))});
  auto* negative = chain.append(
      kOnnxEqual,
      {input, create_constant_value(
                  node, make_scalar_tensor(-std::numeric_limits<double>::infinity(), type))});
  auto* selected = chain.append(kOnnxWhere, {nan->output(), replacement(1, 0), input});
  selected =
      chain.append(kOnnxWhere, {positive->output(), replacement(2, maximum), selected->output()});
  selected =
      chain.append(kOnnxWhere, {negative->output(), replacement(3, -maximum), selected->output()});
  replace_node_with(node, selected->output());
}

/// Emits softmax along the selected axis with the required output type.
void lower_softmax_node(torch::jit::Node* node) {
  require_input_count(node, 3);
  const int64_t axis = require_normalized_axis(node, "softmax");
  auto* softmax = node->owningGraph()->create(kOnnxSoftmax, {node->input(0)}, 1);
  softmax->copyMetadata(node);
  softmax->i_(kAttrAxis, axis);
  softmax->insertBefore(node);
  replace_node_with(node, cast_value_to_output_type(node, softmax->output(), node->input(0)));
}

/// Substitutes a single-input elementwise ONNX operation.
void lower_unary_node(torch::jit::Node* node, c10::Symbol onnx_kind) {
  auto* unary = node->owningGraph()->create(onnx_kind, {node->input(0)}, 1);
  replace_node_with(node, unary);
}

/// Multiplies input by its sigmoid gate to implement SiLU.
void lower_silu_node(torch::jit::Node* node) {
  require_input_count(node, 1);
  LoweredNodeChain chain(node);
  auto* sigmoid = chain.append(kOnnxSigmoid, {node->input(0)});
  replace_node_with(node, chain.append(kOnnxMul, {node->input(0), sigmoid->output()})->output());
}

/// Expands exact GELU through the error function and rejects approximation modes.
void lower_gelu_node(torch::jit::Node* node) {
  require_input_count(node, 2);
  const auto approximate = constant_string_value(node->input(1));
  if (!approximate.has_value() || *approximate != "none") {
    throw_lowering_error(node, "only approximate='none' is supported");
  }
  const auto scalar_type = value_scalar_type(node->input(0)).value_or(at::kFloat);
  LoweredNodeChain chain(node);
  auto* div = chain.append(
      kOnnxDiv, {node->input(0), create_scalar_constant(node, std::numbers::sqrt2, scalar_type)});
  auto* erf = chain.append(kOnnxErf, {div->output()});
  auto* add =
      chain.append(kOnnxAdd, {erf->output(), create_scalar_constant(node, 1.0, scalar_type)});
  auto* half_mul =
      chain.append(kOnnxMul, {node->input(0), create_scalar_constant(node, 0.5, scalar_type)});
  auto* output = chain.append(kOnnxMul, {half_mul->output(), add->output()});
  replace_node_with(node, output->output());
}

/// Converts a single clamp bound into a broadcast minimum or maximum.
void lower_one_sided_clamp_node(torch::jit::Node* node, const c10::Symbol onnx_kind) {
  const auto scalar_type = value_scalar_type(node->input(0)).value_or(at::kFloat);
  const auto inputs = materialize_clamp_bound_inputs(node, 1, scalar_type);
  replace_with_binary_onnx_node(node, onnx_kind, inputs[0], inputs[1]);
}

/// Enforces a lower bound with elementwise maximum.
void lower_clamp_min_node(torch::jit::Node* node) {
  lower_one_sided_clamp_node(node, kOnnxMax);
}

/// Enforces an upper bound with elementwise minimum.
void lower_clamp_max_node(torch::jit::Node* node) {
  lower_one_sided_clamp_node(node, kOnnxMin);
}

/// Materializes optional bounds and emits Clip.
void lower_clamp_node(torch::jit::Node* node) {
  const auto scalar_type = value_scalar_type(node->input(0)).value_or(at::kFloat);
  auto* clip =
      node->owningGraph()->create(kOnnxClip, materialize_clip_inputs(node, scalar_type), 1);
  replace_node_with(node, clip);
}

/// Lowers a binary arithmetic operation after applying supported operand scaling.
void lower_binary_arithmetic_node(torch::jit::Node* node, c10::Symbol onnx_kind) {
  auto inputs = materialize_binary_inputs(node, node->output());
  torch::jit::Value* lhs = inputs.lhs;
  torch::jit::Value* rhs = inputs.rhs;
  if ((node->kind() == c10::aten::add || node->kind() == c10::aten::sub) &&
      node->inputs().size() == 3) {
    rhs = scale_tensor_input_by_alpha(node, rhs, node->input(2), inputs.preferred_scalar_type);
  } else if (node->kind() == c10::aten::rsub && node->inputs().size() == 3) {
    lhs = scale_tensor_input_by_alpha(node, lhs, node->input(2), inputs.preferred_scalar_type);
  } else if (node->kind() == c10::aten::div && node->inputs().size() == 3) {
    if (!is_none_value(node->input(2))) {
      throw_lowering_error(node, "rounding_mode is not supported");
    }
  }
  if (node->kind() == c10::aten::rsub) {
    std::swap(lhs, rhs);
  }
  replace_with_binary_onnx_node(node, onnx_kind, lhs, rhs);
}

/// Turns an in-place scaled addition into a functional result.
void lower_inplace_add_node(torch::jit::Node* node) {
  if (node->inputs().size() < 2 || node->inputs().size() > 3 || node->outputs().size() != 1) {
    throw_lowering_error(node, "expected add_(self, other[, alpha]) -> Tensor");
  }
  auto inputs = materialize_binary_inputs(node, node->output());
  torch::jit::Value* rhs = inputs.rhs;
  if (node->inputs().size() == 3) {
    rhs = scale_tensor_input_by_alpha(node, rhs, node->input(2), inputs.preferred_scalar_type);
  }
  replace_inplace_with_binary_onnx_node(node, kOnnxAdd, inputs.lhs, rhs);
}

/// Materializes range operands at the output precision, defaulting start and step to zero and one
/// and rejecting a known zero step.
void lower_arange_node(torch::jit::Node* node) {
  if (node->outputs().size() != 1) {
    throw_lowering_error(node, "expected a single arange output");
  }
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
  torch::jit::Value* start = start_value != nullptr
                                 ? materialize_tensor_input(node, start_value, scalar_type)
                                 : create_scalar_constant(node, 0.0, scalar_type);
  torch::jit::Value* limit = materialize_tensor_input(node, end_value, scalar_type);
  torch::jit::Value* delta = step_value != nullptr
                                 ? materialize_tensor_input(node, step_value, scalar_type)
                                 : create_scalar_constant(node, 1.0, scalar_type);
  if (step_value != nullptr) {
    const auto step_const = constant_double_value(step_value);
    if (step_const.has_value() && *step_const == 0.0) {
      throw_lowering_error(node, "arange step must be non-zero");
    }
  }
  auto* range = node->owningGraph()->create(kOnnxRange, {start, limit, delta}, 1);
  replace_node_with(node, range);
}

/// Transforms the spatial feature and query contraction into matrix products and spatial output
/// planes.
void lower_einsum_bchw_bnc_to_bnhw_node(torch::jit::Node* node, torch::jit::Value* spatial_features,
                                        torch::jit::Value* query_features) {
  const auto spatial_sizes = value_tensor_sizes(spatial_features);
  const auto query_sizes = value_tensor_sizes(query_features);
  const auto output_sizes = value_tensor_sizes(node->output());
  if (!spatial_sizes.has_value() || !query_sizes.has_value() || !output_sizes.has_value() ||
      spatial_sizes->size() != 4 || query_sizes->size() != 3 || output_sizes->size() != 4) {
    throw_lowering_error(node,
                         "einsum bchw,bnc->bnhw requires statically known 4D/3D/4D tensor shapes");
  }
  const int64_t batch = spatial_sizes->at(0);
  const int64_t channels = spatial_sizes->at(1);
  const int64_t height = spatial_sizes->at(2);
  const int64_t width = spatial_sizes->at(3);
  const int64_t query_batch = query_sizes->at(0);
  const int64_t num_queries = query_sizes->at(1);
  const int64_t query_channels = query_sizes->at(2);
  if (batch != query_batch || channels != query_channels) {
    throw_lowering_error(node,
                         "einsum bchw,bnc->bnhw requires matching batch and channel dimensions");
  }
  if (output_sizes->at(0) != batch || output_sizes->at(1) != num_queries ||
      output_sizes->at(2) != height || output_sizes->at(3) != width) {
    throw_lowering_error(node,
                         "einsum output shape does not match statically inferred bnhw dimensions");
  }
  LoweredNodeChain chain(node);
  auto* spatial_transpose = chain.append_transpose(spatial_features, {0, 2, 3, 1});
  auto* spatial_flatten =
      chain.append(kOnnxReshape, {spatial_transpose->output(),
                                  create_int64s_constant(node, {batch, height * width, channels})});
  auto* query_transpose = chain.append_transpose(query_features, {0, 2, 1});
  auto* matmul = chain.append(kOnnxMatMul, {spatial_flatten->output(), query_transpose->output()});
  auto* logits_transpose = chain.append_transpose(matmul->output(), {0, 2, 1});
  auto* reshape = chain.append(kOnnxReshape, {logits_transpose->output(),
                                              create_output_shape_constant(node, node->output())});
  replace_node_with(node, reshape->output());
}

/// Accepts the supported two-input segmentation equation and rejects unsupported contraction forms.
void lower_einsum_node(torch::jit::Node* node) {
  if (node->inputs().size() < 2 || node->outputs().size() != 1) {
    throw_lowering_error(node, "expected einsum(equation, tensors[, path]) -> Tensor");
  }
  const auto equation = constant_string_value(node->input(0));
  if (!equation.has_value() || equation->empty()) {
    throw_lowering_error(node, "einsum equation must be a compile-time constant string");
  }
  const auto tensors = tensor_list_inputs(node->input(1));
  if (!tensors.has_value() || tensors->empty()) {
    throw_lowering_error(node, "einsum tensor list must be statically known");
  }
  if (tensors->size() > 2) {
    throw_lowering_error(
        node, "einsum with more than two inputs is not supported by the native exporter");
  }
  if (equation->find("...") != std::string::npos) {
    throw_lowering_error(node, "einsum with ellipsis is not supported by the native exporter");
  }
  if (*equation == "bchw,bnc->bnhw") {
    lower_einsum_bchw_bnc_to_bnhw_node(node, tensors->at(0), tensors->at(1));
    return;
  }
  throw_lowering_error(node, "unsupported einsum equation " + *equation);
}

/// Emits the selected boolean comparison over two tensor operands.
void lower_binary_comparison_node(torch::jit::Node* node, c10::Symbol onnx_kind) {
  const auto inputs = materialize_binary_inputs(node, node->input(1));
  replace_with_binary_onnx_node(node, onnx_kind, inputs.lhs, inputs.rhs);
}

/// Implements inequality by negating an equality result.
void lower_not_equal_node(torch::jit::Node* node) {
  const auto inputs = materialize_binary_inputs(node, node->input(1));
  replace_node_with(node,
                    create_negated_binary_comparison(node, kOnnxEqual, inputs.lhs, inputs.rhs));
}

/// Distinguishes explicit boolean literals from integer operands during conjunction lowering.
bool is_explicit_bool_literal(const torch::jit::Value* value) {
  if (value != nullptr && value->type() != nullptr &&
      value->type()->kind() == c10::TypeKind::BoolType) {
    return true;
  }
  const auto ivalue = torch::jit::toIValue(value);
  if (ivalue.has_value()) {
    return is_bool_literal_value(*ivalue);
  }
  if (value == nullptr) {
    return false;
  }
  const auto* node = value->node();
  if (node->kind() != c10::prim::Constant || !node->hasAttribute(kAttrValue)) {
    return false;
  }
  if (node->kindOf(kAttrValue) == torch::jit::AttributeKind::ival) {
    return is_bool_literal_value(node->ival(kAttrValue));
  }
  return false;
}

/// Checks that an operand can participate in a boolean conjunction.
void ensure_bool_bitwise_operand(torch::jit::Node* node, torch::jit::Value* value,
                                 bool output_is_bool) {
  if (const auto scalar_type = resolved_scalar_type(value)) {
    if (*scalar_type != at::kBool) {
      throw_integer_bitwise_and_unsupported(node);
    }
    return;
  }
  if (is_explicit_bool_literal(value)) {
    return;
  }
  if (constant_int_value(value).has_value() || constant_double_value(value).has_value()) {
    throw_integer_bitwise_and_unsupported(node);
  }
  if ((is_tensor_value(value) || constant_bool_value(value).has_value()) && output_is_bool) {
    return;
  }
  throw_lowering_error(node, "bitwise_and operand types must resolve to bool");
}

/// Determines whether the traced result supplies boolean output evidence.
bool resolved_bool_bitwise_output_is_bool(torch::jit::Node* node) {
  const auto output_scalar_type = resolved_scalar_type(node->output());
  if (output_scalar_type.has_value() && *output_scalar_type != at::kBool) {
    throw_integer_bitwise_and_unsupported(node);
  }
  return !output_scalar_type.has_value() || *output_scalar_type == at::kBool;
}

/// Validates both operands before converting them to boolean tensors.
std::array<torch::jit::Value*, 2> materialize_bool_bitwise_inputs(torch::jit::Node* node,
                                                                  const bool output_is_bool) {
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

/// Constructs logical And only for a two-input, single-result boolean operation.
torch::jit::Node* create_lowered_bool_and_node(torch::jit::Node* node) {
  if (node->inputs().size() != 2 || node->outputs().size() != 1) {
    throw_lowering_error(node, "expected bitwise/logical and with 2 inputs and 1 output");
  }
  const auto inputs =
      materialize_bool_bitwise_inputs(node, resolved_bool_bitwise_output_is_bool(node));
  return node->owningGraph()->create(kOnnxAnd, {inputs[0], inputs[1]}, 1);
}

/// Replaces a supported conjunction with functional ONNX And.
void lower_bool_and_node(torch::jit::Node* node) {
  replace_node_with(node, create_lowered_bool_and_node(node));
}

/// Rewrites a boolean update while preserving downstream uses of the changed value.
void lower_inplace_bool_and_node(torch::jit::Node* node) {
  if (node->inputs().size() != 2 || node->outputs().size() != 1) {
    throw_lowering_error(node, "expected bitwise_and_(self, other) -> Tensor");
  }
  auto* and_node = create_lowered_bool_and_node(node);
  replace_node_with(node, and_node, true);
}

/// Captures a statically known tensor rank, axis and operation-specific argument.
template <typename Second>
struct RankedAxisArgs {
  /// Input dimensionality used for axis validation.
  size_t input_rank;
  /// Static dimension supplied by the traced operation.
  int64_t dim;
  /// Additional operand decoded with the caller's selected reader.
  Second second;
};

/// Requires known input rank, constant axis and a decodable third operand, reporting one contextual
/// error otherwise.
template <typename ReadSecond>
auto extract_ranked_axis_args(torch::jit::Node* node, const char* error_context,
                              ReadSecond&& read_second) {
  // CLEANUP-IGNORE: These operand reads have different meaning: an axis in ranked extraction and a result count in top-k.
  const auto input_rank = value_tensor_rank(node->input(0));
  const auto dim = constant_int_value(node->input(1));
  const auto second = read_second(node->input(2));
  if (!input_rank.has_value() || !dim.has_value() || !second.has_value()) {
    std::vector<std::string> missing;
    if (!input_rank)
      missing.emplace_back("input rank");
    if (!dim)
      missing.emplace_back("axis");
    if (!second)
      missing.emplace_back("operand");
    const auto* input = node->input(0);
    throw_lowering_error(
        node, std::format(
                  "{}; input={}, producer={}, type={}",
                  format_missing_parameters(
                      std::format("{} parameters must be compile-time constants", error_context),
                      missing),
                  input->debugName(), input->node()->kind().toQualString(), input->type()->str()));
  }
  return RankedAxisArgs<std::remove_cvref_t<decltype(*second)>>{*input_rank, *dim, *second};
}

/// Maps a single indexed selection onto a gather along the resolved dimension.
void lower_select_node(torch::jit::Node* node) {
  require_input_count(node, 3);
  const auto [input_rank, dim, index] =
      extract_ranked_axis_args(node, "select", constant_int_value);
  std::array<torch::jit::Value*, 2> gather_inputs{
    node->input(0),
    create_constant_value(node, make_scalar_tensor(static_cast<double>(index), at::kLong)),
  };
  auto* gather = node->owningGraph()->create(kOnnxGather, gather_inputs, 1);
  gather->copyMetadata(node);
  gather->i_(kAttrAxis, normalize_axis(dim, input_rank, node));
  gather->insertBefore(node);
  torch::jit::Value* replacement = gather->output();
  if (value_tensor_sizes(node->output()).has_value()) {
    replacement = reshape_value_to_output(node, gather->output(), node->output());
  }
  replace_node_with(node, replacement);
}

/// Builds a slice using explicit start, stop, axis and step tensors.
void lower_slice_like_node(torch::jit::Node* node, int64_t axis, int64_t start, int64_t end,
                           int64_t step) {
  auto* slice = node->owningGraph()->create(
      kOnnxSlice,
      {node->input(0), create_int64s_constant(node, {start}), create_int64s_constant(node, {end}),
       create_int64s_constant(node, {axis}), create_int64s_constant(node, {step})},
      1);
  replace_node_with(node, slice);
}

/// Translates supported slice bounds into ONNX slicing operands.
void lower_slice_node(torch::jit::Node* node) {
  require_input_count(node, 5);
  auto step = is_none_value(node->input(4)) ? std::optional<int64_t>(1)
                                            : constant_int_value(node->input(4));
  const auto sizes = value_tensor_sizes(node->output());
  const auto axis = tensor_axis(node, &sizes);
  if (!axis.has_value() || !step.has_value()) {
    std::vector<std::string> missing;
    if (!axis.has_value()) {
      missing.emplace_back("dim");
    }
    if (!step.has_value()) {
      missing.emplace_back("step");
    }
    throw_lowering_error(node, format_missing_parameters(
                                   "slice axis and step must be compile-time constants", missing));
  }
  const auto start_value = is_none_value(node->input(2)) ? std::optional<int64_t>(0)
                                                         : constant_int_value(node->input(2));
  const auto end_value = is_none_value(node->input(3))
                             ? std::optional<int64_t>(std::numeric_limits<int64_t>::max())
                             : constant_int_value(node->input(3));
  if (!start_value.has_value() || !end_value.has_value()) {
    throw_lowering_error(node, "slice start and end must be compile-time constants");
  }
  lower_slice_like_node(node, *axis, *start_value, *end_value, *step);
}

/// Converts a start and length into a contiguous slice.
void lower_narrow_node(torch::jit::Node* node) {
  require_input_count(node, 4);
  const auto start = constant_int_value(node->input(2));
  auto length = constant_int_value(node->input(3));
  const auto output_sizes = value_tensor_sizes(node->output());
  const auto axis = tensor_axis(node, &output_sizes);
  if (!length.has_value() && axis.has_value() && output_sizes.has_value() &&
      static_cast<size_t>(*axis) < output_sizes->size()) {
    length = output_sizes->at(static_cast<size_t>(*axis));
  }
  if (!axis.has_value() || !start.has_value() || !length.has_value()) {
    std::vector<std::string> missing;
    if (!axis.has_value()) {
      missing.emplace_back("dim");
    }
    if (!start.has_value()) {
      missing.emplace_back("start");
    }
    if (!length.has_value()) {
      missing.emplace_back("length");
    }
    throw_lowering_error(node, format_missing_parameters(
                                   "narrow parameters must be compile-time constants", missing));
  }
  lower_slice_like_node(node, *axis, *start, *start + *length, 1);
}

/// Builds an indexed read with the operation-specific gather semantics.
void lower_parameterized_gather_node(torch::jit::Node* node, const std::size_t input_count,
                                     const char* operation, const c10::Symbol onnx_kind) {
  require_input_count(node, input_count);
  const int64_t axis = require_normalized_axis(node, operation);
  auto* gather = node->owningGraph()->create(onnx_kind, {node->input(0), node->input(2)}, 1);
  gather->i_(kAttrAxis, axis);
  replace_node_with(node, gather);
}

/// Selects individual elements along the supplied dimension.
void lower_gather_node(torch::jit::Node* node) {
  lower_parameterized_gather_node(node, 4, "gather", kOnnxGatherElements);
}

/// Selects slices from an input using an index vector.
void lower_index_select_node(torch::jit::Node* node) {
  lower_parameterized_gather_node(node, 3, "index_select", kOnnxGather);
}

/// Replaces masked positions through a typed conditional selection.
void lower_masked_fill_node(torch::jit::Node* node) {
  const auto data_scalar_type = value_scalar_type(node->input(0)).value_or(at::kFloat);
  torch::jit::Value* mask = node->input(1);
  const auto mask_scalar_type = value_scalar_type(mask);
  if (!mask_scalar_type.has_value() || *mask_scalar_type != at::kBool) {
    mask = create_onnx_cast(node, mask, at::kBool);
  }
  auto* where = node->owningGraph()->create(
      kOnnxWhere,
      {mask, materialize_tensor_input(node, node->input(2), data_scalar_type), node->input(0)}, 1);
  replace_node_with(node, where);
}

/// Resolves constant reduction dimensions against the tensor rank.
std::optional<std::vector<int64_t>> extract_reduce_axes(const torch::jit::Node* node, size_t rank) {
  if (node->inputs().size() < 2 || is_none_value(node->input(1)))
    return std::nullopt;
  const bool all = node->kind() == c10::aten::all;
  if (!all && node->kind() != c10::aten::prod) {
    if (const auto dims = constant_int_list_value(node->input(1)))
      return normalize_axes(*dims, rank, node, "reduce axis");
  }
  if (const auto dim = constant_int_value(node->input(1)))
    return std::vector<int64_t>{normalize_axis(*dim, rank, node, all ? "axis" : "reduce axis")};
  if (all)
    throw_lowering_error(node, "all axis must be a compile-time constant");
  return std::nullopt;
}

/// Carries input rank, dimension and the keep-dimension flag together.
using ReduceArgs = RankedAxisArgs<bool>;

/// Requires static dimension and retention settings for a ranked reduction.
ReduceArgs extract_reduce_args(torch::jit::Node* node, const char* error_context) {
  return extract_ranked_axis_args(node, error_context, constant_bool_value);
}

/// Emits a reduction with normalized axes and the required output shape and type.
void lower_reduce_node(torch::jit::Node* node, c10::Symbol onnx_kind) {
  const bool all = node->kind() == c10::aten::all;
  const auto rank = value_tensor_rank(node->input(0));
  if (!rank)
    throw_lowering_error(node, all ? "all input rank must be statically known"
                                   : "reduce input rank must be statically known");
  const auto axes = extract_reduce_axes(node, *rank);
  std::vector<torch::jit::Value*> inputs{all ? create_onnx_cast(node, node->input(0), at::kLong)
                                             : cast_value_to_output_type(node, node->input(0))};
  if (axes)
    inputs.push_back(create_int64s_constant(node, *axes));
  auto* reduce = node->owningGraph()->create(onnx_kind, inputs, 1);
  const bool keepdim = node->inputs().size() >= 3 && !is_none_value(node->input(2)) &&
                       constant_bool_value(node->input(2)).value_or(false);
  reduce->i_(kAttrKeepdims, keepdim ? 1 : 0);
  if (!all) {
    return replace_node_with(node, reduce);
  }
  reduce->copyMetadata(node);
  reduce->insertBefore(node);
  replace_node_with(node, create_onnx_cast(node, reduce->output(), at::kBool));
}

/// Creates a cumulative sum over the supplied dimension.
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

/// Selects maximum indices with the traced dimension retention behavior.
void lower_argmax_node(torch::jit::Node* node) {
  require_input_count(node, 3);
  const auto [input_rank, dim, keepdim] = extract_reduce_args(node, "argmax");
  auto* argmax = node->owningGraph()->create(kOnnxArgMax, {node->input(0)}, 1);
  argmax->i_(kAttrAxis, normalize_axis(dim, input_rank, node));
  argmax->i_(kAttrKeepdims, keepdim ? 1 : 0);
  replace_node_with(node, argmax);
}

/// Uses TopK to return values and indices, restoring requested dimensionality.
void replace_with_topk(torch::jit::Node* node, int64_t k, int64_t dim, size_t input_rank,
                       bool largest, bool sorted, bool keepdim) {
  auto* topk = node->owningGraph()->create(kOnnxTopK,
                                           {node->input(0), create_int64s_constant(node, {k})}, 2);
  topk->copyMetadata(node);
  topk->i_(kAttrAxis, normalize_axis(dim, input_rank, node));
  topk->i_(kAttrLargest, largest ? 1 : 0);
  topk->i_(kAttrSorted, sorted ? 1 : 0);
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

/// Requires static selection count, dimension, order and sorting options for TopK.
void lower_topk_node(torch::jit::Node* node) {
  if (node->inputs().size() != 5 || node->outputs().size() != 2) {
    throw_lowering_error(node, "expected 5 inputs and 2 outputs");
  }
  // CLEANUP-IGNORE: These operand reads have different meaning: an axis in ranked extraction and a result count in top-k.
  const auto input_rank = value_tensor_rank(node->input(0));
  // CLEANUP-OFF: Top-k count and extraction axis are distinct operator operands; constant decoding already has a shared owner.
  const auto k = constant_int_value(node->input(1));
  const auto dim = constant_int_value(node->input(2));
  // CLEANUP-ON
  const auto largest = constant_bool_value(node->input(3));
  const auto sorted = constant_bool_value(node->input(4));
  if (!input_rank.has_value() || !k.has_value() || !dim.has_value() || !largest.has_value() ||
      !sorted.has_value()) {
    throw_lowering_error(node, "topk parameters must be compile-time constants");
  }
  replace_with_topk(node, *k, *dim, *input_rank, *largest, *sorted, true);
}

/// Uses a one-element TopK selection to return maximum values and their positions.
void lower_max_reduce_node(torch::jit::Node* node) {
  if (node->inputs().size() != 3 || node->outputs().size() != 2) {
    throw_lowering_error(node, "expected 3 inputs and 2 outputs");
  }
  const auto [input_rank, dim, keepdim] = extract_reduce_args(node, "max reduction");
  replace_with_topk(node, 1, dim, input_rank, true, true, keepdim);
}

/// Replaces a traced matrix product with MatMul.
void lower_matmul_node(torch::jit::Node* node) {
  auto* matmul = node->owningGraph()->create(kOnnxMatMul, {node->input(0), node->input(1)}, 1);
  replace_node_with(node, matmul);
}

/// Transposes projection weights and applies matrix multiplication, optional bias and any fused
/// rectification.
void lower_linear_node(torch::jit::Node* node) {
  require_input_count(node, 3);
  if (value_tensor_rank(node->input(1)) != 2)
    throw_lowering_error(node, "linear weight must have rank two");
  LoweredNodeChain chain(node);
  auto* weight = chain.append_transpose(node->input(1), {1, 0});
  auto* output = chain.append(kOnnxMatMul, {node->input(0), weight->output()});
  if (!is_none_value(node->input(2)))
    output = chain.append(kOnnxAdd, {output->output(), node->input(2)});
  if (node->kind() == kLinearRelu)
    output = chain.append(kOnnxRelu, {output->output()});
  replace_node_with(node, output->output());
}

/// Builds a fixed-shape tensor initialized to the requested constant.
void lower_creation_node(torch::jit::Node* node, double fill_value) {
  const auto output_scalar_type = value_scalar_type(node->output()).value_or(at::kFloat);
  auto replacement =
      create_constant_of_shape(node, make_scalar_tensor(fill_value, output_scalar_type));
  replace_node_with(node, replacement);
}

/// Constructs a fill operation with the selected shape and scalar operand.
void lower_parameterized_full_node(torch::jit::Node* node, const char* operation) {
  const auto output_scalar_type = value_scalar_type(node->output()).value_or(at::kFloat);
  const auto fill = constant_double_value(node->input(1));
  if (!fill.has_value()) {
    throw_lowering_error(
        node, std::format("{} fill value must be a compile-time scalar constant", operation));
  }
  auto replacement = create_constant_of_shape(node, make_scalar_tensor(*fill, output_scalar_type));
  replace_node_with(node, replacement);
}

/// Fills the traced reference geometry with the requested value.
void lower_full_like_node(torch::jit::Node* node) {
  lower_parameterized_full_node(node, "full_like");
}

/// Fills the explicitly requested tensor geometry.
void lower_full_node(torch::jit::Node* node) {
  lower_parameterized_full_node(node, "full");
}

/// Maps supported spatial interpolation options to ONNX resize attributes and dimensions.
void lower_resize_node(torch::jit::Node* node, std::string_view mode) {
  const auto output_sizes = value_tensor_sizes(node->output());
  if (!output_sizes.has_value()) {
    throw_lowering_error(node, "resize output tensor shape must be statically known");
  }
  bool align_corners = false;
  if (mode != "nearest" && node->inputs().size() >= 3 && !is_none_value(node->input(2))) {
    const auto value = constant_bool_value(node->input(2));
    if (!value.has_value()) {
      throw_lowering_error(node, "align_corners must be a compile-time constant");
    }
    align_corners = *value;
  }
  const bool antialias = node->kind() == c10::aten::_upsample_bicubic2d_aa;
  if (antialias && align_corners) {
    throw_lowering_error(node, "antialiased bicubic resize requires align_corners=false");
  }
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

/// Validates constant interpolation, padding and corner options before emitting GridSample.
void lower_grid_sampler_node(torch::jit::Node* node) {
  require_input_count(node, 5);
  const auto mode_enum = constant_int_value(node->input(2));
  const auto padding_mode_enum = constant_int_value(node->input(3));
  const auto align_corners = constant_bool_value(node->input(4));
  if (!mode_enum.has_value() || !padding_mode_enum.has_value() || !align_corners.has_value()) {
    throw_lowering_error(node, "grid_sampler attributes must be compile-time constants");
  }
  static const std::vector<std::string> kModeNames = {"bilinear", "nearest", "bicubic"};
  static const std::vector<std::string> kPaddingModeNames = {"zeros", "border", "reflection"};
  if (*mode_enum < 0 || static_cast<size_t>(*mode_enum) >= kModeNames.size()) {
    throw_lowering_error(node, "unsupported grid_sampler mode enum " + std::to_string(*mode_enum));
  }
  if (*padding_mode_enum < 0 ||
      static_cast<size_t>(*padding_mode_enum) >= kPaddingModeNames.size()) {
    throw_lowering_error(
        node, "unsupported grid_sampler padding mode enum " + std::to_string(*padding_mode_enum));
  }
  auto* grid_sample =
      node->owningGraph()->create(kOnnxGridSample, {node->input(0), node->input(1)}, 1);
  grid_sample->copyMetadata(node);
  grid_sample->s_(kAttrMode, kModeNames[static_cast<size_t>(*mode_enum)]);
  grid_sample->s_(kAttrPaddingMode, kPaddingModeNames[static_cast<size_t>(*padding_mode_enum)]);
  grid_sample->i_(kAttrAlignCorners, *align_corners ? 1 : 0);
  grid_sample->insertBefore(node);
  replace_node_with(node, grid_sample->output());
}

/// Expands noncausal attention with static shape information, rejecting active dropout and
/// grouped-query mode.
void lower_scaled_dot_product_attention_node(torch::jit::Node* node) {
  const bool math = node->kind() == c10::aten::_scaled_dot_product_attention_math;
  require_input_count(node, math ? 9 : 8);
  if (node->outputs().size() != (math ? 2U : 1U))
    throw_lowering_error(node, "unexpected attention output inventory");
  if (math && !is_none_value(node->input(6)))
    throw_lowering_error(node, "dropout mask is not supported for export");
  const auto dropout_p = constant_double_value(node->input(4));
  const auto is_causal = constant_bool_value(node->input(5));
  const auto enable_gqa = constant_bool_value(node->input(math ? 8 : 7));
  if (!dropout_p.has_value() || !is_causal.has_value() || !enable_gqa.has_value())
    throw_lowering_error(node, "dropout, is_causal, and enable_gqa must be compile-time constants");
  if (*dropout_p != 0.0)
    throw_lowering_error(node, "dropout_p must be 0 for export");
  if (*is_causal)
    throw_lowering_error(node, "causal scaled dot product attention is not supported yet");
  if (*enable_gqa)
    throw_lowering_error(node, "enable_gqa is not supported yet");
  const auto query_sizes = value_tensor_sizes(node->input(0));
  const auto key_rank = value_tensor_rank(node->input(1));
  if (!query_sizes || !key_rank || query_sizes->size() < 2 || *key_rank < 2)
    throw_lowering_error(node, "attention input shapes must be statically known");
  double scale = 0.0;
  const auto* scale_input = node->input(math ? 7 : 6);
  if (!is_none_value(scale_input)) {
    const auto value = constant_double_value(scale_input);
    if (!value)
      throw_lowering_error(node, "attention scale must be a compile-time constant");
    scale = *value;
  } else {
    if (query_sizes->back() <= 0)
      throw_lowering_error(node, "attention head dimension must be positive");
    scale = 1.0 / std::sqrt(static_cast<double>(query_sizes->back()));
  }
  const auto scalar_type = value_scalar_type(node->input(0)).value_or(at::kFloat);
  const bool promote = (scalar_type == at::kHalf || scalar_type == at::kBFloat16) &&
                       !at::globalContext().allowFP16BF16ReductionMathSDP();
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
  query = chain
              .append(kOnnxMul,
                      {query, create_scalar_constant(node, scale < 0.0 ? -root_scale : root_scale,
                                                     accumulator_type)})
              ->output();
  key = chain.append(kOnnxMul, {key, create_scalar_constant(node, root_scale, accumulator_type)})
            ->output();
  std::vector<int64_t> permutation;
  for (std::size_t index = 0; index < *key_rank; ++index)
    permutation.push_back(static_cast<int64_t>(index));
  std::swap(permutation[permutation.size() - 2], permutation.back());
  auto* transposed = chain.append_transpose(key, std::move(permutation));
  auto* scores = chain.append(kOnnxMatMul, {query, transposed->output()});
  if (!is_none_value(node->input(3))) {
    auto* mask = node->input(3);
    const auto mask_type = value_scalar_type(mask);
    if (!mask_type)
      throw_lowering_error(node, "attention mask dtype must be known");
    if (*mask_type == at::kBool) {
      // The public SDPA operator uses true for admitted attention. The math
      // primitive receives its already-converted additive mask.
      if (math)
        throw_lowering_error(node, "math attention requires an additive mask");
      mask = chain
                 .append(kOnnxWhere,
                         {mask, create_scalar_constant(node, 0.0, accumulator_type),
                          create_scalar_constant(node, -std::numeric_limits<double>::infinity(),
                                                 accumulator_type)})
                 ->output();
    } else if (*mask_type != accumulator_type)
      mask = cast(mask, accumulator_type);
    scores = chain.append(kOnnxAdd, {scores->output(), mask});
  }
  auto* softmax = chain.append(kOnnxSoftmax, {scores->output()});
  softmax->i_(kAttrAxis, -1);
  // ATen's safe softmax maps an entirely -infinity row to zeros while
  // preserving NaNs in all other rows. Plain ONNX Softmax alone yields NaNs.
  auto* excluded =
      chain
          .append(kOnnxEqual, {scores->output(), create_scalar_constant(
                                                     node, -std::numeric_limits<double>::infinity(),
                                                     accumulator_type)})
          ->output();
  auto* excluded_integer = cast(excluded, at::kLong);
  auto* all_excluded =
      chain.append(kOnnxReduceMin, {excluded_integer, create_int64s_constant(node, {-1})});
  all_excluded->i_(kAttrKeepdims, 1);
  auto* empty_row = chain
                        .append(kOnnxEqual, {all_excluded->output(),
                                             create_scalar_constant(node, 1.0, at::kLong)})
                        ->output();
  auto* probabilities =
      chain
          .append(kOnnxWhere, {empty_row, create_scalar_constant(node, 0.0, accumulator_type),
                               softmax->output()})
          ->output();
  auto* output = chain.append(kOnnxMatMul, {probabilities, value})->output();
  if (promote) {
    output = cast(output, scalar_type);
    if (math && node->output(1)->hasUses())
      probabilities = cast(probabilities, scalar_type);
  }
  output->copyMetadata(node->output(0));
  node->output(0)->replaceAllUsesWith(output);
  if (math && node->output(1)->hasUses()) {
    probabilities->copyMetadata(node->output(1));
    node->output(1)->replaceAllUsesWith(probabilities);
  }
  node->destroy();
}

/// Computes explicit partition lengths and verifies agreement with list unpack arity.
std::vector<int64_t> compute_split_sizes(torch::jit::Node* producer, size_t num_outputs,
                                         int64_t dim_size) {
  if (producer->kind() == c10::aten::split) {
    if (const auto explicit_sizes = constant_int_list_value(producer->input(1))) {
      if (explicit_sizes->size() != num_outputs) {
        throw_lowering_error(producer, "split sizes do not match list unpack arity");
      }
      return *explicit_sizes;
    }
    const auto split_size = constant_int_value(producer->input(1));
    if (!split_size.has_value() || *split_size <= 0) {
      throw_lowering_error(producer, "split size must be a positive compile-time constant");
    }
    std::vector<int64_t> split_sizes;
    split_sizes.reserve(num_outputs);
    int64_t remaining = dim_size;
    while (remaining > 0) {
      const int64_t size = std::min(*split_size, remaining);
      split_sizes.push_back(size);
      remaining -= size;
    }
    if (split_sizes.size() != num_outputs) {
      throw_lowering_error(producer, "split arity does not match statically inferred output count");
    }
    return split_sizes;
  }
  if (producer->kind() == c10::aten::unbind) {
    if (dim_size < 0) {
      throw_lowering_error(producer, "unbind axis size must be statically known");
    }
    if (static_cast<size_t>(dim_size) != num_outputs) {
      throw_lowering_error(producer, "unbind arity does not match statically inferred axis size");
    }
    return std::vector<int64_t>(num_outputs, 1);
  }
  const auto chunks = constant_int_value(producer->input(1));
  if (!chunks.has_value() || *chunks <= 0) {
    throw_lowering_error(producer, "chunk count must be a positive compile-time constant");
  }
  if (static_cast<size_t>(*chunks) != num_outputs) {
    throw_lowering_error(producer, "chunk count does not match list unpack arity");
  }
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

/// Replaces a partition producer and list unpack with one multi-output split.
void lower_split_list_unpack_node(torch::jit::Node* unpack_node) {
  if (unpack_node->inputs().size() != 1 || unpack_node->outputs().empty()) {
    return;
  }
  auto* producer = unpack_node->input(0)->node();
  if (producer->kind() != c10::aten::split && producer->kind() != c10::aten::chunk &&
      producer->kind() != c10::aten::unbind) {
    return;
  }
  if (producer->output()->uses().size() != 1) {
    throw_lowering_error(producer,
                         "list-producing tensor op must only feed a single prim::ListUnpack");
  }
  const size_t num_outputs = unpack_node->outputs().size();
  const auto input_sizes = value_tensor_sizes(producer->input(0));
  const auto input_rank = value_tensor_rank(producer->input(0));
  const size_t dim_input_index = producer->kind() == c10::aten::unbind ? 1 : 2;
  const auto dim = constant_int_value(producer->input(dim_input_index));
  if (!input_sizes.has_value() || !input_rank.has_value() || !dim.has_value()) {
    throw_lowering_error(producer,
                         "list-producing tensor op input shape and axis must be statically known");
  }
  const int64_t axis = normalize_axis(*dim, *input_rank, producer);
  const int64_t dim_size = input_sizes->at(static_cast<size_t>(axis));
  const auto split_sizes = compute_split_sizes(producer, num_outputs, dim_size);
  auto* split = unpack_node->owningGraph()->create(
      kOnnxSplit, {producer->input(0), create_int64s_constant(unpack_node, split_sizes)},
      static_cast<size_t>(num_outputs));
  split->copyMetadata(unpack_node);
  split->i_(kAttrAxis, axis);
  split->insertBefore(producer);
  for (size_t i = 0; i < num_outputs; ++i) {
    torch::jit::Value* replacement = split->output(static_cast<size_t>(i));
    if (producer->kind() == c10::aten::unbind) {
      replacement = reshape_value_to_output(unpack_node, split->output(static_cast<size_t>(i)),
                                            unpack_node->output(static_cast<size_t>(i)));
    }
    replacement->copyMetadata(unpack_node->output(static_cast<size_t>(i)));
    unpack_node->output(static_cast<size_t>(i))->replaceAllUsesWith(replacement);
  }
  unpack_node->destroy();
  producer->destroy();
}

/// Dispatches supported traced primitives to their operation-specific rewrites.
void lower_node(torch::jit::Node* node, const LoweringContext& context) {
  const auto kind = node->kind();
  if (kind == kSegmentationDepthwise) {
    return lower_convolution_node(node, context);
  }
  if (kind == kAtenAnd) {
    return lower_bool_and_node(node);
  }
  if (kind == kLinearRelu) {
    return lower_linear_node(node);
  }
  switch (kind) {
    case c10::prim::ListUnpack:
      return lower_split_list_unpack_node(node);
    case c10::aten::max:
      if (node->outputs().size() == 2) {
        lower_max_reduce_node(node);
      }
      return;
    case c10::aten::to:
    case c10::aten::type_as:
      return lower_cast_like_node(node);
    case c10::aten::_convolution:
      return lower_convolution_node(node, context);
    case c10::aten::flatten:
    case c10::aten::view:
    case c10::aten::reshape_as:
    case c10::aten::view_as:
    case c10::aten::reshape:
    case c10::aten::unsqueeze:
    case c10::aten::squeeze:
      return lower_static_reshape_node(node);
    case c10::aten::expand_as:
      return lower_expand_as_node(node);
    case c10::aten::repeat_interleave:
      return lower_repeat_interleave_node(node);
    case c10::aten::nan_to_num:
      return lower_nan_to_num_node(node);
    case c10::aten::t:
      return lower_t_node(node);
    case c10::aten::transpose:
      return lower_transpose_node(node);
    case c10::aten::permute:
      return lower_permute_node(node);
    case c10::aten::contiguous:
    case c10::aten::detach:
    case c10::aten::alias:
      return lower_passthrough_node(node);
    case c10::aten::cat:
      return lower_cat_node(node);
    case c10::aten::stack:
      return lower_stack_node(node);
    case c10::aten::expand:
      return lower_expand_node(node);
    case c10::aten::repeat:
      return lower_repeat_node(node);
    case c10::aten::softmax:
      return lower_softmax_node(node);
    case c10::aten::sigmoid:
      return lower_unary_node(node, kOnnxSigmoid);
    case c10::aten::silu:
      return lower_silu_node(node);
    case c10::aten::relu:
      return lower_unary_node(node, kOnnxRelu);
    case c10::aten::tanh:
      return lower_unary_node(node, kOnnxTanh);
    case c10::aten::dropout:
      return lower_dropout_node(node);
    case c10::aten::layer_norm:
    case c10::aten::native_layer_norm:
      return lower_layer_norm_node(node);
    case c10::aten::neg:
      return lower_unary_node(node, kOnnxNeg);
    case c10::aten::sin:
      return lower_unary_node(node, kOnnxSin);
    case c10::aten::cos:
      return lower_unary_node(node, kOnnxCos);
    case c10::aten::reciprocal:
      return lower_unary_node(node, kOnnxReciprocal);
    case c10::aten::exp:
      return lower_unary_node(node, kOnnxExp);
    case c10::aten::log:
      return lower_unary_node(node, kOnnxLog);
    case c10::aten::abs:
      return lower_unary_node(node, kOnnxAbs);
    case c10::aten::floor:
      return lower_unary_node(node, kOnnxFloor);
    case c10::aten::gelu:
      return lower_gelu_node(node);
    case c10::aten::clamp_min:
      return lower_clamp_min_node(node);
    case c10::aten::clamp_max:
      return lower_clamp_max_node(node);
    case c10::aten::clamp:
      return lower_clamp_node(node);
    case c10::aten::add:
      return lower_binary_arithmetic_node(node, kOnnxAdd);
    case c10::aten::add_:
      return lower_inplace_add_node(node);
    case c10::aten::sub:
    case c10::aten::rsub:
      return lower_binary_arithmetic_node(node, kOnnxSub);
    case c10::aten::mul:
      return lower_binary_arithmetic_node(node, kOnnxMul);
    case c10::aten::div:
      return lower_binary_arithmetic_node(node, kOnnxDiv);
    case c10::aten::pow:
      return lower_binary_arithmetic_node(node, kOnnxPow);
    case c10::aten::gt:
      return lower_binary_comparison_node(node, kOnnxGreater);
    case c10::aten::lt:
      return lower_binary_comparison_node(node, kOnnxLess);
    case c10::aten::ge:
      return lower_binary_comparison_node(node, kOnnxGreaterOrEqual);
    case c10::aten::le:
      return lower_binary_comparison_node(node, kOnnxLessOrEqual);
    case c10::aten::eq:
      return lower_binary_comparison_node(node, kOnnxEqual);
    case c10::aten::ne:
      return lower_not_equal_node(node);
    case c10::aten::bitwise_and:
      return lower_bool_and_node(node);
    case c10::aten::bitwise_and_:
      return lower_inplace_bool_and_node(node);
    case c10::aten::logical_not:
    case c10::aten::bitwise_not:
      return lower_unary_node(node, kOnnxNot);
    case c10::aten::slice:
      return lower_slice_node(node);
    case c10::aten::select:
      return lower_select_node(node);
    case c10::aten::narrow:
      return lower_narrow_node(node);
    case c10::aten::gather:
      return lower_gather_node(node);
    case c10::aten::index_select:
      return lower_index_select_node(node);
    case c10::aten::masked_fill:
      return lower_masked_fill_node(node);
    case c10::aten::arange:
      return lower_arange_node(node);
    case c10::aten::einsum:
      return lower_einsum_node(node);
    case c10::aten::sum:
      return lower_reduce_node(node, kOnnxReduceSum);
    case c10::aten::mean:
      return lower_reduce_node(node, kOnnxReduceMean);
    case c10::aten::prod:
      return lower_reduce_node(node, kOnnxReduceProd);
    case c10::aten::all:
      return lower_reduce_node(node, kOnnxReduceMin);
    case c10::aten::cumsum:
      return lower_cumsum_node(node);
    case c10::aten::argmax:
      return lower_argmax_node(node);
    case c10::aten::topk:
      return lower_topk_node(node);
    case c10::aten::matmul:
    case c10::aten::bmm:
      return lower_matmul_node(node);
    case c10::aten::linear:
      return lower_linear_node(node);
    case c10::aten::ones_like:
    case c10::aten::new_ones:
    case c10::aten::ones:
      return lower_creation_node(node, 1.0);
    case c10::aten::zeros_like:
    case c10::aten::new_zeros:
    case c10::aten::zeros:
      return lower_creation_node(node, 0.0);
    case c10::aten::full_like:
      return lower_full_like_node(node);
    case c10::aten::full:
      return lower_full_node(node);
    case c10::aten::upsample_nearest2d:
      return lower_resize_node(node, "nearest");
    case c10::aten::upsample_bilinear2d:
      return lower_resize_node(node, "linear");
    case c10::aten::_upsample_bicubic2d_aa:
      return lower_resize_node(node, "cubic");
    case c10::aten::grid_sampler:
      return lower_grid_sampler_node(node);
    case c10::aten::_scaled_dot_product_attention_math:
    case c10::aten::scaled_dot_product_attention:
      return lower_scaled_dot_product_attention_node(node);
    default:
      return;
  }
}

/// Lowers a block while preserving the traced call site on intermediate operations.
void lower_block_for_onnx_export(torch::jit::Block* block, const LoweringContext& context) {
  rewrite_block_nodes(block, [&](torch::jit::Node* node) {
    // Every node produced for one traced primitive inherits the same precise
    // callsite, including intermediate casts, score/context products and guards.
    torch::jit::WithCurrentScope source(*node->owningGraph(), node->scope());
    lower_node(node, context);
  });
}
}  // namespace

void validate_supported_onnx_export_opset(int opset_version) {
  if (opset_version != kSupportedOnnxExportOpsetVersion) {
    throw std::runtime_error(std::string("RF-DETR native ONNX export only supports opset ") +
                             std::to_string(kSupportedOnnxExportOpsetVersion) + ", got " +
                             std::to_string(opset_version));
  }
}

namespace {
/// Visits nested blocks and graph-valued attributes as well as top-level operations.
template <class Visitor>
void visit_export_nodes(torch::jit::Block* block, Visitor& visit) {
  for (auto* node : block->nodes()) {
    visit(node);
    for (auto* child : node->blocks())
      visit_export_nodes(child, visit);
    for (const auto attribute : node->attributeNames()) {
      if (node->kindOf(attribute) == torch::jit::AttributeKind::g)
        visit_export_nodes(node->g(attribute)->block(), visit);
      else if (node->kindOf(attribute) == torch::jit::AttributeKind::gs)
        for (const auto& graph : node->gs(attribute))
          visit_export_nodes(graph->block(), visit);
    }
  }
}

/// Traverses supported tensor-bearing values during export collection or replacement.
template <bool Replace, class Map>
c10::IValue map_export_tensors(const c10::IValue& value, Map& map) {
  if (value.isTensor())
    return map(value.toTensor());
  if (value.isTuple()) {
    if constexpr (Replace) {
      std::vector<c10::IValue> elements;
      elements.reserve(value.toTupleRef().elements().size());
      for (const auto& element : value.toTupleRef().elements())
        elements.push_back(map_export_tensors<true>(element, map));
      return c10::ivalue::Tuple::createNamed(std::move(elements), value.toTuple()->type());
    } else {
      for (const auto& element : value.toTupleRef().elements())
        (void)map_export_tensors<false>(element, map);
    }
  } else if (value.isList()) {
    if constexpr (Replace) {
      auto copy = value.toList().copy();
      for (std::size_t index = 0; index < copy.size(); ++index)
        copy.set(index, map_export_tensors<true>(copy.get(index), map));
      return copy;
    } else {
      for (const auto& element : value.toList())
        (void)map_export_tensors<false>(element, map);
    }
  } else if (value.isGenericDict()) {
    const auto original = value.toGenericDict();
    if constexpr (Replace) {
      c10::impl::GenericDict copy(original.keyType(), original.valueType());
      for (const auto& item : original)
        copy.insert(map_export_tensors<true>(item.key(), map),
                    map_export_tensors<true>(item.value(), map));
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

/// Applies tensor mapping to attributes during collection and staged substitution. Read-only visits
/// preserve the original containers. The same traversal checks final host placement.
template <bool Replace, class Map>
void map_export_attributes(torch::jit::Node* node, Map& map) {
  for (const auto attribute : node->attributeNames()) {
    if (node->kindOf(attribute) == torch::jit::AttributeKind::t) {
      auto value = map(node->t(attribute));
      if constexpr (Replace)
        node->t_(attribute, std::move(value));
    } else if (node->kindOf(attribute) == torch::jit::AttributeKind::ts) {
      if constexpr (Replace) {
        std::vector<at::Tensor> tensors;
        tensors.reserve(node->ts(attribute).size());
        for (const auto& tensor : node->ts(attribute))
          tensors.push_back(map(tensor));
        node->ts_(attribute, std::move(tensors));
      } else {
        for (const auto& tensor : node->ts(attribute))
          (void)map(tensor);
      }
    } else if (node->kindOf(attribute) == torch::jit::AttributeKind::ival) {
      auto value = map_export_tensors<Replace>(node->ival(attribute), map);
      if constexpr (Replace)
        node->ival_(attribute, std::move(value));
    }
  }
}

/// Stages parameter and attribute tensors in one readback sequence before graph rewriting.
class ExportTensorStaging final {
public:
  /// Stages each distinct tensor implementation once, completes host readback and replaces traced
  /// attribute data with staged views.
  ExportTensorStaging(torch::jit::Graph& graph, const LoweringContext& source,
                      mmltk::backend::ml::cuda::TensorReadbackBuffers& readback) {
    auto collect = [&](torch::jit::Node* node) {
      if (node->kind() == c10::prim::GetAttr && node->outputs().size() == 1 &&
          !node->output()->uses().empty()) {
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
    for (std::size_t index = 0; index < sources.size(); ++index)
      views.push_back(readback.Stage(index));
    readback.Complete();
    for (const auto& [value, index] : initializers)
      completed.emplace(value, views[index]);
    auto replace = [&](torch::jit::Node* node) {
      auto staged = [&](const at::Tensor& tensor) {
        return views.at(indices.at(tensor.unsafeGetTensorImpl()));
      };
      map_export_attributes<true>(node, staged);
    };
    visit_export_nodes(graph.block(), replace);
  }

  /// Resolved parameter values mapped to completed host tensor views.
  std::unordered_map<const torch::jit::Value*, at::Tensor> completed;

private:
  /// Reuses a source slot by tensor implementation identity and returns its index.
  std::size_t Admit(const at::Tensor& tensor) {
    const auto [found, inserted] =
        indices.try_emplace(tensor.unsafeGetTensorImpl(), sources.size());
    if (inserted)
      sources.push_back(tensor);
    return found->second;
  }

  /// Readback slot per distinct tensor implementation.
  std::unordered_map<const c10::TensorImpl*, std::size_t> indices;
  /// Native tensor references kept alive throughout staging.
  std::vector<at::Tensor> sources;
  /// Host views corresponding to the reserved source slots.
  std::vector<at::Tensor> views;
  /// Parameter access values paired with the readback slots they reference.
  std::vector<std::pair<const torch::jit::Value*, std::size_t>> initializers;
};

/// Memoizes both available initializer views and unsuccessful resolutions.
using InitializerViewCache =
    std::unordered_map<const torch::jit::Value*, std::optional<at::Tensor>>;

/// Attempts to reconstruct an immutable tensor view through supported static graph operations.
std::optional<at::Tensor> initializer_view(const torch::jit::Value* value,
                                           const LoweringContext& context,
                                           InitializerViewCache& cache, std::size_t depth = 0U) {
  if (!value || depth == 64U)
    return std::nullopt;
  if (const auto tensor = lookup_initializer_tensor(value, context))
    return tensor;
  if (const auto found = cache.find(value); found != cache.end())
    return found->second;
  auto* node = value->node();
  const auto kind = node->kind();
  const bool reshape = kind == c10::aten::view || kind == c10::aten::reshape;
  const bool cast = kind == c10::aten::to || kind == c10::aten::type_as;
  const bool identity =
      kind == c10::aten::alias || kind == c10::aten::detach || kind == c10::aten::contiguous;
  if (!reshape && !cast && !identity && kind != c10::aten::permute &&
      kind != c10::aten::transpose && kind != c10::aten::slice && kind != c10::aten::narrow &&
      kind != c10::aten::select && kind != c10::aten::unsqueeze && kind != c10::aten::squeeze)
    return std::nullopt;
  if (node->inputs().empty())
    return std::nullopt;
  const auto input = initializer_view(node->input(0), context, cache, depth + 1U);
  if (!input)
    return std::nullopt;
  std::optional<at::Tensor> result;
  if (reshape || kind == c10::aten::permute) {
    if (const auto dimensions = constant_int_list_value(node->input(1)))
      result = reshape ? input->reshape(*dimensions) : input->permute(*dimensions);
  } else if (cast) {
    // Staging already owns CPU values. A traced device transfer changes no
    // initializer data; retain only its admitted output dtype here.
    if (const auto dtype = extract_target_scalar_type(node))
      result = input->to(*dtype);
  } else if (identity) {
    result = kind == c10::aten::contiguous ? input->contiguous() : *input;
  } else if (kind == c10::aten::slice) {
    const auto dimension = constant_int_value(node->input(1)),
               step = constant_int_value(node->input(4));
    const auto start = is_none_value(node->input(2)) ? std::optional<std::int64_t>{0}
                                                     : constant_int_value(node->input(2));
    const auto end = is_none_value(node->input(3))
                         ? std::optional<std::int64_t>{std::numeric_limits<std::int64_t>::max()}
                         : constant_int_value(node->input(3));
    if (dimension && start && end && step)
      result = input->slice(*dimension, *start, *end, *step);
  } else if (kind == c10::aten::narrow) {
    const auto dimension = constant_int_value(node->input(1)),
               start = constant_int_value(node->input(2)),
               length = constant_int_value(node->input(3));
    if (dimension && start && length)
      result = input->narrow(*dimension, *start, *length);
  } else if (kind == c10::aten::transpose || kind == c10::aten::select) {
    const auto first = constant_int_value(node->input(1)),
               second = constant_int_value(node->input(2));
    if (first && second)
      result = kind == c10::aten::transpose ? input->transpose(*first, *second)
                                            : input->select(*first, *second);
  } else if (node->inputs().size() == 1U) {
    result = input->squeeze();
  } else if (const auto dimension = constant_int_value(node->input(1))) {
    result =
        kind == c10::aten::unsqueeze ? input->unsqueeze(*dimension) : input->squeeze(*dimension);
  }
  cache.emplace(value, result);
  return result;
}

/// Precomputes eligible antialiased bicubic resizes of constant grids while leaving dynamic image
/// work to ordinary lowering.
void fold_initializer_resizes(torch::jit::Block* block, const LoweringContext& context,
                              InitializerViewCache& cache) {
  rewrite_block_nodes(block, [&](torch::jit::Node* node) {
    if (node->kind() != c10::aten::_upsample_bicubic2d_aa || node->inputs().size() != 5U)
      return;
    const auto size = constant_int_list_value(node->input(1));
    const auto align_corners = constant_bool_value(node->input(2));
    if (!size || size->size() != 2U || !align_corners || *align_corners ||
        !is_none_value(node->input(3)) || !is_none_value(node->input(4)))
      return;
    const auto input = initializer_view(node->input(0), context, cache);
    if (!input || (input->scalar_type() != at::kFloat && input->scalar_type() != at::kDouble))
      return;
    // Learned positional grids are immutable export inputs. Materialize their
    // exact antialiased interpolation once, so runtimes need no antialias Resize
    // support. Dynamic image resizes retain their ordinary ONNX lowering.
    replace_with_constant_tensor(
        node, at::_upsample_bicubic2d_aa(*input, *size, false, std::nullopt, std::nullopt));
  });
}
}  // namespace

void lower_graph_for_onnx_export(const OnnxLoweringRequest& request) {
  auto* const graph = static_cast<torch::jit::Graph*>(request.graph);
  if (graph == nullptr) {
    throw std::runtime_error("RF-DETR ONNX export requires a valid TorchScript graph");
  }
  if (!request.readback)
    throw std::invalid_argument("ONNX lowering requires its serialization readback owner");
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
    if (scope && !scope->isBlank())
      node->setScope(scope->push(c10::Symbol::scope(node->kind().toQualString())));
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
      if (!tensor.is_cpu())
        throw std::runtime_error("ONNX graph retains an unstaged tensor attribute");
      return tensor;
    };
    map_export_attributes<false>(node, require_cpu);
  };
  visit_export_nodes(graph->block(), validate_cpu);
  std::unordered_map<std::string, std::size_t> occurrences;
  const auto name_origin = [&](torch::jit::Node* node) {
    const auto origin_scope = node->scope();
    if (!origin_scope || origin_scope->getDepth() < 3)
      return;
    auto stem = "/native/" + std::string(origin_scope->parent()->name().toUnqualString()) + "/" +
                origin_scope->name().toUnqualString() + "/" + node->kind().toUnqualString();
    const auto occurrence = occurrences[stem]++;
    node->s_(c10::Symbol::attr("onnx_name"), stem + "_" + std::to_string(occurrence));
  };
  visit_export_nodes(graph->block(), name_origin);
}
}  // namespace mmltk::backend::models::rfdetr

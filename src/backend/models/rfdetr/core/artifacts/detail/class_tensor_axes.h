#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/// Torch module declarations needed to identify classifier parameters.
namespace torch::nn {
/// Forward declaration of the Torch parameter owner inspected for class axes.
class Module;
}  // namespace torch::nn

namespace mmltk::backend::models::rfdetr::detail {
/// Describes the index domain used when remapping a learned tensor.
enum class ClassTensorCoordinates {
  /// Index by physical classifier position, including reserved slots.
  OutputSlots,
  /// Index by semantic foreground category.
  Foreground,
  /// Combine foreground label channels with bounding box coordinates.
  ForegroundWithBoxes,
  /// Index by named pose joints within the class mapping.
  NamedJoints
};

/// Identifies a registered parameter axis that depends on class layout.
struct ClassTensorAxis final {
  /// Fully qualified model parameter name.
  std::string name;
  /// Zero-based tensor axis to reorder during class transfer.
  std::int64_t dimension;
  /// Index domain identifying the correct remapping rule.
  ClassTensorCoordinates coordinates;
};

/// Describes the expected rank and class-sensitive dimension of a named tensor.
struct ClassTensorShape final {
  /// Axis whose entries depend on the classifier layout.
  std::int64_t dimension;
  /// Expected tensor rank, one for bias and two for matrix parameters.
  std::int64_t rank;
  /// Class or joint coordinate system for the matched axis.
  ClassTensorCoordinates coordinates;
};

/// Recognizes parameter names sharing a module path and remapping convention. Archive inspection
/// shares registered names without constructing tensor owners.
class ClassTensorFamily final {
public:
  /// Retain borrowed path components and the class axis policy for this family.
  constexpr ClassTensorFamily(std::string_view owner, std::string_view module,
                              std::string_view tensor, bool indexed, std::int64_t dimension,
                              ClassTensorCoordinates coordinates)
      : owner_(owner),
        module_(module),
        tensor_(tensor),
        indexed_(indexed),
        dimension_(dimension),
        coordinates_(coordinates) {}

  /// Append class-axis descriptions for matching parameters of the supplied module.
  void AppendParameters(std::vector<ClassTensorAxis>& axes, const torch::nn::Module& module) const;

  /// Borrow the module component without its enclosing owner.
  [[nodiscard]] constexpr std::string_view module_name() const noexcept { return module_; }

  /// Build the qualified parameter prefix including its trailing separator.
  [[nodiscard]] std::string prefix() const {
    return (owner_.empty() ? std::string{} : std::string(owner_) + ".") + std::string(module_) +
           ".";
  }

  /// Return axis and rank for a complete matching parameter name, requiring decimal indices when
  /// configured.
  [[nodiscard]] constexpr std::optional<ClassTensorShape> Match(
      std::string_view name) const noexcept {
    const auto remove = [&](std::string_view component) {
      if (!name.starts_with(component))
        return false;
      name.remove_prefix(component.size());
      if (name.empty() || name.front() != '.')
        return false;
      name.remove_prefix(1);
      return true;
    };
    if ((!owner_.empty() && !remove(owner_)) || !remove(module_))
      return std::nullopt;
    if (indexed_) {
      const auto end = name.find('.');
      if (end == std::string_view::npos || end == 0)
        return std::nullopt;
      for (std::size_t index = 0; index < end; ++index)
        if (name[index] < '0' || name[index] > '9')
          return std::nullopt;
      name.remove_prefix(end + 1);
    }
    if (!tensor_.empty()) {
      if (name != tensor_)
        return std::nullopt;
    } else if (name != "weight" && name != "bias")
      return std::nullopt;
    return ClassTensorShape{dimension_, name == "bias" ? 1 : 2, coordinates_};
  }

private:
  /// Borrowed parent path, empty for a top-level classifier.
  std::string_view owner_;
  /// Module name immediately preceding the optional numeric index.
  std::string_view module_;
  /// Specific tensor suffix, empty to accept weight and bias.
  std::string_view tensor_;
  /// Require a numeric submodule position in each matched name.
  bool indexed_;
  /// Dimension along which this family maps classes.
  std::int64_t dimension_;
  /// Interpretation shared by every parameter in this family.
  ClassTensorCoordinates coordinates_;
};

/// Owner prefix for transformer classifier and keypoint parameters.
inline constexpr std::string_view kTransformerModule = "transformer";
/// Module prefix shared by denoising and correspondence parameters.
inline constexpr std::string_view kTrainingSupervisionModule = "training_supervision";
/// Map the decoder classifier’s rows by raw output slot.
inline constexpr ClassTensorFamily kDecoderClassAxis{
  "", "class_embed", "", false, 0, ClassTensorCoordinates::OutputSlots};
/// Remap each indexed encoder proposal classifier on its first axis.
inline constexpr ClassTensorFamily kEncoderClassAxis{
  kTransformerModule, "enc_out_class_embed", "", true, 0, ClassTensorCoordinates::OutputSlots};
/// Map denoising label embeddings by foreground identity.
inline constexpr ClassTensorFamily kDenoisingClassAxis{
  kTrainingSupervisionModule,        "denoising_label_embedding", "weight", false, 0,
  ClassTensorCoordinates::Foreground};
/// Input weight suffix carrying the correspondence probe’s class channels.
inline constexpr std::string_view kProbeInputWeight = "linear1.weight";
/// Derive the probe layer name from its registered weight path.
inline constexpr std::string_view kProbeInputLayer =
    kProbeInputWeight.substr(0, kProbeInputWeight.find('.'));
/// Match the probe input matrix’s class and box columns.
inline constexpr ClassTensorFamily kMatchFreeClassAxis{kTrainingSupervisionModule,
                                                       "ground_truth_mlp",
                                                       kProbeInputWeight,
                                                       false,
                                                       1,
                                                       ClassTensorCoordinates::ForegroundWithBoxes};
/// Remap decoder keypoint positions by joint name.
inline constexpr ClassTensorFamily kKeypointPositionAxis{
  "transformer", "decoder", "keypoint_pos_embed", false, 0, ClassTensorCoordinates::NamedJoints};
/// Associate decoder query initializer parameters with named joints.
inline constexpr ClassTensorFamily kKeypointQueryAxis{kTransformerModule,
                                                      "keypoint_query_initializer",
                                                      "queries",
                                                      false,
                                                      0,
                                                      ClassTensorCoordinates::NamedJoints};
/// Identify pose query initializer entries used for encoder proposals.
inline constexpr ClassTensorFamily kEncoderKeypointQueryAxis{kTransformerModule,
                                                             "keypoint_query_initializer_enc",
                                                             "queries",
                                                             false,
                                                             0,
                                                             ClassTensorCoordinates::NamedJoints};

/// Look up the class-dependent axis and rank or return no shape for unrelated parameters.
[[nodiscard]] constexpr std::optional<ClassTensorShape> class_tensor_shape(
    std::string_view name) noexcept {
  for (const auto* family : std::array{&kDecoderClassAxis, &kEncoderClassAxis, &kDenoisingClassAxis,
                                       &kMatchFreeClassAxis, &kKeypointPositionAxis,
                                       &kKeypointQueryAxis, &kEncoderKeypointQueryAxis})
    if (const auto axis = family->Match(name))
      return axis;
  return std::nullopt;
}
}  // namespace mmltk::backend::models::rfdetr::detail

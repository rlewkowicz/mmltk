#pragma once
#include "frameworks/reflection/field_policy.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <meta>
#include <string_view>
#include "mmltk/frameworks/reflection/materializer.h"

namespace mmltk::backend::models::rfdetr {
/// Stores compile-time command metadata without external string ownership.
struct RfdetrCommandText final {
  /// Maximum payload of 64 bytes excluding the literal terminator.
  static constexpr std::size_t kCapacity = 64U;
  /// Inline bytes that need no trailing terminator at capacity.
  char value[kCapacity]{};
  /// Number of payload bytes exposed by the view.
  std::uint8_t size = 0U;
  /// Construct an empty spelling for an absent alias.
  consteval RfdetrCommandText() = default;

  /// Copy a literal at compile time, rejecting payloads over 64 bytes.
  template <std::size_t Size>
  consteval RfdetrCommandText(const char (&text)[Size])
      : size(static_cast<std::uint8_t>(Size - 1U)) {
    static_assert(Size > 0U && Size - 1U <= kCapacity);
    for (std::size_t index = 0U; index + 1U < Size; ++index)
      value[index] = text[index];
  }

  /// Borrow the occupied prefix for the lifetime of this text.
  [[nodiscard]] constexpr std::string_view view() const noexcept { return {value, size}; }
};

/// Declares one command’s accepted spellings and help caption.
struct RfdetrCommandDeclaration final {
  /// Primary spelling displayed in command help.
  RfdetrCommandText name;
  /// First optional alternative accepted by the parser.
  RfdetrCommandText alias_a;
  /// Second optional spelling distinct from the name and first alias.
  RfdetrCommandText alias_b;
  /// Brief help text attached to this command.
  RfdetrCommandText description;
};
/// Selects the RF-DETR operation dispatched from the command line.
enum class RfdetrCommand : std::uint8_t {
  /// Prepare compiled datasets for RF-DETR workflows.
  Compile[
      [= RfdetrCommandDeclaration{"compile", {}, {}, "Compile datasets for RF-DETR workflows"}]],
  /// Inspect a supplied model and report its properties.
  Info[[= RfdetrCommandDeclaration{"info", {}, {}, "Inspect an RF-DETR model artifact"}]],
  /// Convert an ONNX graph into a TensorRT engine.
  BuildEngine[[= RfdetrCommandDeclaration{
    "build-engine", {}, {}, "Build a TensorRT engine from an ONNX model"}]],
  /// Trace RF-DETR weights into an ONNX model.
  ExportOnnx[[= RfdetrCommandDeclaration{"export-onnx", {}, {}, "Export RF-DETR weights to ONNX"}]],
  /// Run inference on the selected prediction source.
  Predict[[= RfdetrCommandDeclaration{"predict", {}, {}, "Run RF-DETR prediction"}]],
  /// Evaluate model metrics, accepting eval and val as aliases.
  Evaluate[[= RfdetrCommandDeclaration{"evaluate", "eval", "val", "Evaluate an RF-DETR model"}]],
  /// Request model validation through the validation command.
  Validate[[= RfdetrCommandDeclaration{"validate", {}, {}, "Validate an RF-DETR model"}]],
  /// Launch an RF-DETR training run.
  Train[[= RfdetrCommandDeclaration{"train", {}, {}, "Train an RF-DETR model"}]],
  /// Convert an upstream checkpoint to the normalized weight format.
  NormalizeWeights[[= RfdetrCommandDeclaration{
    "normalize-weights", {}, {}, "Normalize an upstream RF-DETR checkpoint"}]],
};

/// Exposes a command and borrowed spellings for parsing and help.
struct RfdetrCommandDescriptor final {
  /// Typed dispatch target for matching input.
  RfdetrCommand command;
  /// Canonical command token shown to users.
  std::string_view name;
  /// First accepted alias or an empty view.
  std::string_view alias_a;
  /// Second accepted alias or an empty view.
  std::string_view alias_b;
  /// Static command summary for help rendering.
  std::string_view description;

  /// Accept an exact nonempty spelling of the name or either alias.
  [[nodiscard]] constexpr bool matches(std::string_view spelling) const noexcept {
    return !spelling.empty() && (spelling == name || spelling == alias_a || spelling == alias_b);
  }

  /// Compare command identity, spellings and help text.
  constexpr bool operator==(const RfdetrCommandDescriptor&) const noexcept = default;
};

/// Builds the command table from annotated enumerators.
struct RfdetrCommandMaterializer final {
  /// Require exactly one declaration per command and materialize static text views.
  template <class Enum, class Reflection>
  [[nodiscard]] consteval auto operator()() const {
    std::array<RfdetrCommandDescriptor, Reflection::enumerators.size()> result{};
    std::size_t index = 0U;
    template for (constexpr auto enumerator : Reflection::enumerators) {
      RfdetrCommandDeclaration declaration{};
      std::size_t declaration_count = 0U;
      mmltk::frameworks::reflection::visit_annotations<enumerator>(
          [&]<class Annotation>(const Annotation& annotation) {
            if constexpr (std::same_as<Annotation, RfdetrCommandDeclaration>) {
              declaration = annotation;
              ++declaration_count;
            }
          });
      if (declaration_count != 1U)
        throw "each RF-DETR command requires one declaration";
      result[index++] = {
        .command = [:enumerator:],
                                 .name = std::define_static_string(declaration.name.view()),
                                 .alias_a = std::define_static_string(declaration.alias_a.view()),
                                 .alias_b = std::define_static_string(declaration.alias_b.view()),
                                 .description =
                                     std::define_static_string(declaration.description.view()),
      };
    }
    return result;
  }
};

/// Immutable parser and help entries in command declaration order.
inline constexpr auto kRfdetrCommands =
    mmltk::frameworks::reflection::materialize<RfdetrCommand>(RfdetrCommandMaterializer{});

/// Return the static descriptor for a known command or null.
[[nodiscard]] constexpr const RfdetrCommandDescriptor* rfdetr_command_descriptor(
    const RfdetrCommand command) noexcept {
  for (const auto& descriptor : kRfdetrCommands) {
    if (descriptor.command == command)
      return &descriptor;
  }
  return nullptr;
}

/// Resolve an exact command token to a static descriptor or null.
[[nodiscard]] constexpr const RfdetrCommandDescriptor* parse_rfdetr_command(
    std::string_view spelling) noexcept {
  for (const auto& descriptor : kRfdetrCommands)
    if (descriptor.matches(spelling))
      return &descriptor;
  return nullptr;
}

/// Require unique names and aliases and unambiguous lookup at compile time.
[[nodiscard]] consteval bool rfdetr_command_vocabulary_is_valid() {
  for (std::size_t left = 0U; left < kRfdetrCommands.size(); ++left) {
    const auto& descriptor = kRfdetrCommands[left];
    if (descriptor.name.empty() ||
        (!descriptor.alias_a.empty() && descriptor.alias_a == descriptor.name) ||
        (!descriptor.alias_b.empty() &&
         (descriptor.alias_b == descriptor.name || descriptor.alias_b == descriptor.alias_a)) ||
        rfdetr_command_descriptor(descriptor.command) != &descriptor) {
      return false;
    }
    for (std::size_t right = left + 1U; right < kRfdetrCommands.size(); ++right) {
      const auto& candidate = kRfdetrCommands[right];
      if (candidate.matches(descriptor.name) || candidate.matches(descriptor.alias_a) ||
          candidate.matches(descriptor.alias_b))
        return false;
    }
  }
  return true;
}

static_assert(rfdetr_command_vocabulary_is_valid());
}  // namespace mmltk::backend::models::rfdetr

#pragma once
#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <string>
#include <string_view>
#include <type_traits>
#include "frameworks/reflection/cli_spelling.h"
#include "frameworks/reflection/reflected_field_policy.h"

/// Share the RF-DETR oracle request schema across host and container parsers.
namespace mmltk::tools::oracle {
/// Derive option spellings and field access from declared request members.
namespace reflection = frameworks::reflection;

/// Collect evidence generation controls and wrapper-provided provenance.
struct Arguments {
  /// Write installed donor package versions to this destination.
  std::string payload_snapshot;
  /// Check the dependency environment against the pinned payload.
  bool check_environment = false;
  /// Query available CUDA precision modes on the active device.
  bool capabilities = false;
  /// Specify the clean checkout of the pinned detector source.
  std::string upstream;
  /// Locate pinned extension sources required by additional model families.
  std::string plus_upstream;
  /// Restrict preparation to upstream inventory evidence.
  bool inventory_only = false;
  /// Prepare base encoder initialization references and FP32 controls.
  bool encoder_pretraining_only = false;
  /// Produce calibrated deployment references independently of training cases.
  bool quantization_only = false;
  /// Select the directory that receives generated evidence.
  std::string output;
  /// Locate cached official model weights.
  std::string weights;
  /// Associate products with the wrapper’s build image provenance.
  std::string fingerprint;
  /// Choose default or mathematical scaled dot-product attention.
  std::string sdpa = "default";
  /// Restrict production to one named comparison case.
  std::string selected_case;
  /// Include intermediate gradients for a selected backward execution.
  bool backward_operators = false;
  /// Request upstream export controls for an eligible FP32 case.
  bool export_reference = false;
  /// Print usage without generating evidence.
  bool help = false;
};
MMLTK_REFLECT_FIELDS(Arguments)
/// Derive the external option from a reflected request member.
template <auto Member>
inline constexpr const char* flag =
    reflection::cli_spelling(reflection::materialized_member_name<Member>()).data();
/// Retain the shorter command-line spelling for single-case selection.
template <>
inline constexpr const char* flag<&Arguments::selected_case> = "--case";
/// Validate unique supported option names during compilation.
inline constexpr auto options = [] consteval {
  std::array<std::string_view, reflection::field_declarations<Arguments>().size()> names{};
  std::size_t index = 0;
  reflection::visit_materialized_members<Arguments>([&]<class Declaration>(const auto&) {
    constexpr auto member = Declaration::pointer;
    /// Restrict request values to boolean switches and string arguments.
    using Value = std::remove_cvref_t<decltype(Arguments{}.*member)>;
    static_assert(std::same_as<Value, bool> || std::same_as<Value, std::string>);
    constexpr std::string_view name = flag<member>;
    if (std::ranges::contains(names, name))
      throw "duplicate oracle argument";
    names[index++] = name;
  });
  return names;
}();

/// Identify boolean controls available directly through the host wrapper.
constexpr bool exposed(bool Arguments::* member) {
  return member == &Arguments::inventory_only || member == &Arguments::encoder_pretraining_only ||
         member == &Arguments::quantization_only || member == &Arguments::backward_operators ||
         member == &Arguments::export_reference;
}

/// Identify string parameters that callers may supply to the wrapper.
constexpr bool exposed(std::string Arguments::* member) {
  return member == &Arguments::upstream || member == &Arguments::plus_upstream ||
         member == &Arguments::output || member == &Arguments::sdpa ||
         member == &Arguments::selected_case;
}

/// Assign a recognized option through its typed member and report whether it matched.
template <bool Wrapper, class Assign>
bool bind(Arguments& target, std::string_view option, Assign&& assign) {
  bool matched = false;
  reflection::visit_materialized_members<Arguments>([&]<class Declaration>(const auto&) {
    constexpr auto member = Declaration::pointer;
    if constexpr (!Wrapper || exposed(member)) {
      if (option == flag<member>) {
        assign(target.*member);
        matched = true;
      }
    }
  });
  return matched;
}
}  // namespace mmltk::tools::oracle

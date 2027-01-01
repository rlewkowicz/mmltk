#pragma once
#include <array>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <meta>
#include <type_traits>
#include "mmltk/frameworks/reflection/materializer.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/reflection/reflection_metadata.h"

namespace mmltk::controller {
/// Attach one stable browser session number to each visual source kind.
struct BrowserContentSession final {
  /// Session number reserved for this kind. Only the empty source uses zero.
  std::uint64_t value;
};
/// Subsystem supplying the current workspace image.
enum class PresentationSourceKind : std::uint8_t {
  /// No visual content is associated with the workspace.
  None[[= BrowserContentSession{0U}]],
  /// Dataset gallery or selected sample.
  Explore[[= BrowserContentSession{1U}]],
  /// Image being edited in the annotation workspace.
  Annotation[[= BrowserContentSession{2U}]],
  /// Result of prediction on a selected source.
  Predict[[= BrowserContentSession{3U}]],
  /// Frame from the running capture pipeline.
  Live[[= BrowserContentSession{4U}]],
  /// Image produced by the enlargement workflow.
  Upscale[[= BrowserContentSession{5U}]],
  /// Sample displayed during model evaluation.
  Validation[[= BrowserContentSession{6U}]],
};
MMLTK_REFLECT_ENUM(PresentationSourceKind)
static_assert(frameworks::reflection::enum_values_match_positions<PresentationSourceKind>(),
              "visual source kinds require dense values starting at zero");

/// Pair a visual producer with its browser content session.
struct PresentationSourceMetadata final {
  /// Source category used to index the metadata table.
  PresentationSourceKind kind;
  /// Unique browser session assigned to the category.
  std::uint64_t session;
};

/// Compile-time projection of source annotations into browser session metadata.
struct PresentationSourceMaterializer final {
  /// Require one unique session per kind and reserve zero exclusively for the empty source.
  template <class Owner, class Input>
  [[nodiscard]] consteval auto operator()() const {
    std::array<PresentationSourceMetadata, Input::enumerators.size()> result{};
    std::size_t index = 0U;
    template for (constexpr auto enumerator : Input::enumerators) {
      std::size_t count = 0U;
      std::uint64_t session = 0U;
      template for (constexpr auto annotation :
                    std::define_static_array(std::meta::annotations_of(enumerator))) {
        if constexpr (std::same_as<std::remove_cvref_t<typename[:std::meta::type_of(annotation):]>,
                                   BrowserContentSession>) {
          session = std::meta::extract<BrowserContentSession>(annotation).value;
          ++count;
        }
      }
      if (count != 1U)
        throw "each visual source requires one browser content session";
      const auto kind = std::meta::extract<Owner>(enumerator);
      if ((kind == Owner::None) != (session == 0U))
        throw "only the empty visual source has a zero session";
      for (std::size_t prior = 0U; prior < index; ++prior)
        if (result[prior].session == session)
          throw "visual source sessions must be unique";
      result[index++] = {kind, session};
    }
    return result;
  }
};

/// Dense session table derived from the visual source declarations.
inline constexpr auto presentation_source_metadata =
    mmltk::frameworks::reflection::materialize<PresentationSourceKind>(
        PresentationSourceMaterializer{});

/// Return the assigned session or zero for an empty or unknown source.
[[nodiscard]] constexpr std::uint64_t presentation_source_session(
    const PresentationSourceKind kind) noexcept {
  const auto index = static_cast<std::size_t>(kind);
  return index < presentation_source_metadata.size() ? presentation_source_metadata[index].session
                                                     : 0U;
}

/// Distinguish individual producers within the same visual source category.
struct PresentationSourceIdentity final {
  /// Producer category determining the browser session.
  PresentationSourceKind kind = PresentationSourceKind::None;
  /// Nonzero instance number within that category.
  std::uint32_t instance = 0U;

  /// Require both a recognized nonempty session and an instance.
  [[nodiscard]] constexpr bool valid() const noexcept {
    return presentation_source_session(kind) != 0U && instance != 0U;
  }

  /// Order source identities by category and then instance.
  constexpr auto operator<=>(const PresentationSourceIdentity&) const = default;
};
MMLTK_REFLECT_FIELDS(PresentationSourceIdentity)
}  // namespace mmltk::controller

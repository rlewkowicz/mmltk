#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include "backend/imaging/annotation_color.h"
#include "backend/imaging/image_assist_settings.h"
#include "backend/media/capture/source_rate.h"
#include "backend/media/live/live_capture_geometry.h"
#include "backend/media/live/live_detection_policy.h"
#include "controller/presentation/runtime/visual_diagnostics.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "frameworks/reflection/reflected_declarations.h"

namespace mmltk::controller {
/// Exposes the capture source choice used by Live start requests.
using backend::media::live::LiveSource;

/// Specifies capture origin, requested geometry and rate before source resolution.
struct LiveStart {
  /// Chooses screen capture by default or a camera source.
  LiveSource source = LiveSource::Screen;
  /// Requests camera dimensions in pixels, with empty selecting native size and screen geometry
  /// supplied by its stream.
  VisualExtent extent{};
  /// Limits capture in rational frames per second, leaving source cadence unchanged at zero.
  backend::media::capture::SourceRate rate_cap{};
};

/// Targets a color pick or seed eligibility check at an immutable Live image.
struct LiveAssistClick final {
  /// Identifies the exact displayed frame used to place the click.
  VisualFrame frame{};
  /// Selects the assist layer whose sampling domain applies.
  backend::media::live::LiveLayerId layer{};
  /// Identifies the policy under which the click was submitted.
  std::uint64_t policy_version{};
  /// Correlates the answer with the originating layer edit.
  std::uint64_t edit_revision{};
  /// Measures the horizontal pixel offset within the sampled image.
  std::uint32_t x{};
  /// Measures the vertical pixel offset within the sampled image.
  std::uint32_t y{};
  /// Requests seed validation when present and color sampling otherwise.
  std::optional<backend::imaging::AssistSeedOperation> seed;
  /// Chooses the seed support rule, defaulting to connected support.
  backend::imaging::AssistSeedShape shape = backend::imaging::AssistSeedShape::Connected;
  /// Pins the spatial mapping used to interpret image coordinates. A nonzero selection keeps the
  /// exact held source through preview redraws.
  backend::media::live::LiveSpatialBinding binding{};
  /// Preserves the selected held source across preview redraws when nonzero.
  std::uint64_t held_selection{};
};

/// Returns the original request alongside sampled color or seed validation feedback.
struct LiveAssistClickResult final {
  /// Allows callers to discard answers for superseded images or edits.
  LiveAssistClick request{};
  /// Contains the sampled color for a successful pick.
  std::optional<backend::imaging::AnnotationColor> swatch{};
  /// Reports whether the proposed seed lies in valid support.
  bool eligible{};
  /// Explains refusal within the visual failure byte limit.
  MMLTK_MAX_BYTES(kVisualFailureByteCapacity) std::string detail {};
};
MMLTK_REFLECT_FIELDS(LiveAssistClick)
MMLTK_REFLECT_FIELDS(LiveAssistClickResult)
MMLTK_REFLECT_FIELDS(LiveStart)
}  // namespace mmltk::controller

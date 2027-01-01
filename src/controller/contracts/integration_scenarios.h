#pragma once
#include "frameworks/reflection/reflection_metadata.h"
#include <cstdint>
#include <meta>
#include <optional>
#include <string>
#include <string_view>

namespace mmltk::controller::contracts {
/// Screen acceptance selections named by external scripts without introducing another wire field.
enum class IntegrationScreenScenario : std::uint8_t {
  /// Exercise screen crop, scaling, source replacement and restart.
  Full,
  /// Verify mask overlays and clean frames after disabling masks.
  Masks,
  /// Exercise direct DMA-BUF screen capture on supported hardware.
  Dma,
  /// Exercise screen capture through host memory.
  Host,
  /// Stop capture while consent is pending and check that publication stays closed.
  Permission,
  /// Verify that rejected crops preserve committed history.
  Refused
};
MMLTK_REFLECT_ENUM(IntegrationScreenScenario)

/// Build the static external scenario spelling. The full scenario has no suffix.
[[nodiscard]] consteval std::string_view integration_screen_name(
    const IntegrationScreenScenario screen) {
  std::string name = "live-screen";
  if (screen != IntegrationScreenScenario::Full) {
    name += '-';
    for (const auto c : frameworks::reflection::enum_name(screen))
      name += c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
  }
  return std::define_static_string(name);
}

/// Pair every reflected screen case with its script-facing name at compile time.
[[nodiscard]] consteval auto integration_screen_scenarios() {
  auto entries = frameworks::reflection::enum_entries<IntegrationScreenScenario>();
  for (auto& entry : entries)
    entry.name = integration_screen_name(entry.value);
  return entries;
}

/// Find an exact external scenario name or return no selection.
[[nodiscard]] constexpr std::optional<IntegrationScreenScenario> integration_screen_scenario(
    const std::string_view name) noexcept {
  for (const auto entry : integration_screen_scenarios())
    if (name == entry.name)
      return entry.value;
  return std::nullopt;
}

/// Select the full, mask and DMA exercises that need the fixture model weights.
[[nodiscard]] constexpr bool integration_screen_uses_fixture_weights(
    const IntegrationScreenScenario screen) noexcept {
  /// Use the scenario enumerators directly in the fixture weight policy.
  using enum IntegrationScreenScenario;
  return screen == Full || screen == Masks || screen == Dma;
}
/// Checkpoints coordinating a deliberately held presentation writer.
enum class IntegrationWriterGate : std::uint8_t {
  /// Arrange for the writer to pause at the test checkpoint.
  Arm,
  /// Allow the held writer to proceed.
  Release
};
MMLTK_REFLECT_ENUM(IntegrationWriterGate)
/// Reserve the first artifact ordinal for resuming the mask monitor.
inline constexpr std::uint32_t kIntegrationMaskMonitorResume = 0U;

/// Return the gate's artifact ordinal, leaving room for monitor resume in the mask scenario.
[[nodiscard]] constexpr std::uint32_t integration_writer_ordinal(
    const IntegrationWriterGate gate,
    const std::optional<IntegrationScreenScenario> screen) noexcept {
  const auto first =
      screen == IntegrationScreenScenario::Masks ? kIntegrationMaskMonitorResume + 1U : 0U;
  return first + static_cast<std::uint32_t>(gate);
}

/// First keypoint artifact ordinal after both ordinary writer checkpoints.
inline constexpr auto kIntegrationFirstKeypointArtifact =
    integration_writer_ordinal(IntegrationWriterGate::Release, std::nullopt) + 1U;
}  // namespace mmltk::controller::contracts

#pragma once
#include "common/types/cuda_qualifiers.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace mmltk::backend::imaging::upscale::shiftlut {
/// Custom ONNX domain used by the serialized model and operator registration.
inline constexpr const char* kDomain = "mmltk.upscale";
/// Node type identifying the ShiftLUT S7 lookup implementation.
inline constexpr const char* kOperator = "ShiftLutS7";
/// Custom operator set version required by the native graph and table validator.
inline constexpr int kVersion = 1;
/// Sixteen intermediate feature channels per rotated input component.
inline constexpr int kChannels = 16;
/// Three separate input and output planes in RGB order.
inline constexpr int kRgbChannels = 3;
/// Evaluate the image at all four quarter-turn orientations.
inline constexpr int kRotations = 4;
/// Combine three colors across four orientations into twelve independent branches.
inline constexpr int kRotatedBatch = kRgbChannels * kRotations;
/// Enlarge each input axis by a factor of four.
inline constexpr int kScale = 4;
/// Produce sixteen subpixel phases for each input position.
inline constexpr int kOutputPhases = kScale * kScale;
/// Limit each spatial input axis to 256 pixels for fixed resident scratch.
inline constexpr int kMaximumTileExtent = 256;
/// Sample a three-by-three spatial neighborhood in depthwise lookup.
inline constexpr int kSpatialTaps = 9;
/// Index four possible low-bit codes per spatial tap.
inline constexpr int kLowDomain = 4;
/// Index 64 possible signed feature values after biasing by 32.
inline constexpr int kHighDomain = 64;
/// Store vertical and horizontal displacements separately for every feature channel.
inline constexpr int kShiftAxes = 2;
/// Select a spatial and pointwise table pair and its per-channel offsets.
enum class Stage : std::uint8_t {
  /// Begin with the split high-bit and low-bit spatial pass.
  First,
  /// Feed the first pointwise result to the next spatial lookup.
  Second,
  /// Use the third table pair with offsets from shift row two.
  Third,
  /// Use the fourth table pair with offsets from shift row three.
  Fourth,
  /// Start the second half of the eight spatial and channel-mixing passes.
  Fifth,
  /// Select the sixth pair and its two displacement vectors.
  Sixth,
  /// Produce the penultimate intermediate features for the final spatial pass.
  Seventh,
  /// Supply the final pointwise feature planes to subpixel reconstruction.
  Eighth
};
/// Count all indexed depthwise and pointwise pairs through the final stage.
inline constexpr std::size_t kStages = static_cast<std::size_t>(Stage::Eighth) + 1;
/// Select a packed block family and determine which dimensions and offsets apply.
enum class TableFamily : std::uint8_t {
  /// Initial spatial lookup indexed by the two least significant bits.
  Low,
  /// Per-feature spatial lookup over nine taps and 64 domain values.
  Depthwise,
  /// Per-stage mapping from each input channel to each output channel.
  Pointwise,
  /// Map the last features into the sixteen output subpixel phases.
  Up,
  /// Per-stage and per-axis integer displacements for every feature channel.
  Shifts
};
/// Choose the intermediate signed-byte image captured for verification.
enum class Decision : std::uint8_t {
  /// Record shifted spatial features before cross-channel mixing.
  Shifted,
  /// Record the saturated result of each channel-mixing pass.
  Pointwise
};
/// Capture one input and one output snapshot per pointwise operation.
inline constexpr std::size_t kDecisionsPerStage = 2;
/// Total number of verification snapshots across all stages.
inline constexpr std::size_t kDecisionCheckpoints = kStages * kDecisionsPerStage;

/// Describe three contiguous table dimensions in outer-to-inner storage order.
struct Dimensions {
  /// Output feature or phase count, or the number of stages for offsets.
  std::size_t outer;
  /// Tap or input-channel count, or the number of displacement axes.
  std::size_t inner;
  /// Contiguous lookup codes per entry, or the channel count for offsets.
  std::size_t domain;

  /// Multiply the three dimensions to determine the block's float count.
  MMLTK_HOST_DEVICE constexpr std::size_t elements() const noexcept {
    return outer * inner * domain;
  }
};

/// Derive the canonical dimensions for a lookup family or return zero dimensions for an unknown
/// family.
MMLTK_HOST_DEVICE constexpr Dimensions dimensions(TableFamily family) noexcept {
  switch (family) {
    case TableFamily::Low:
      return {kChannels, kSpatialTaps, kLowDomain};
    case TableFamily::Depthwise:
      return {kChannels, kSpatialTaps, kHighDomain};
    case TableFamily::Pointwise:
      return {kChannels, kChannels, kHighDomain};
    case TableFamily::Up:
      return {kOutputPhases, kChannels, kHighDomain};
    case TableFamily::Shifts:
      return {kStages, kShiftAxes, kChannels};
  }
  return {};
}

/// Return the starting float index of a table or one stage's shift slice in the packed asset.
MMLTK_HOST_DEVICE constexpr std::size_t table_offset(TableFamily family,
                                                     Stage stage = Stage::First) noexcept {
  const auto low = dimensions(TableFamily::Low).elements();
  const auto depthwise = dimensions(TableFamily::Depthwise).elements();
  const auto pair = depthwise + dimensions(TableFamily::Pointwise).elements();
  switch (family) {
    case TableFamily::Low:
      return 0;
    case TableFamily::Depthwise:
      return low + static_cast<std::size_t>(stage) * pair;
    case TableFamily::Pointwise:
      return low + static_cast<std::size_t>(stage) * pair + depthwise;
    case TableFamily::Up:
      return low + kStages * pair;
    case TableFamily::Shifts:
      return low + kStages * pair + dimensions(TableFamily::Up).elements() +
             static_cast<std::size_t>(stage) * kShiftAxes * kChannels;
  }
  return 0;
}

/// Project one ordered external asset entry from the typed table family and stage layout.
struct TableBlock {
  /// Kind of operation that consumes the packed block.
  TableFamily family;
  /// Stage selecting the block for paired lookups, defaulting to the first for shared blocks.
  Stage stage;
  /// Null-terminated upstream asset stem in a fixed eight-character array.
  std::array<char, 8> name{};
  /// Float tensor dimensions expected from the external table.
  Dimensions shape;
  /// Starting index in the flattened float array, measured in elements.
  std::size_t offset;
};

/// Count the initial low table, stage pairs, subpixel table and combined shift block.
inline constexpr std::size_t kTableBlocks = 1 + kStages * 2 + 2;

/// Translate an in-range inventory index to its family, external name, dimensions and packed
/// offset.
constexpr TableBlock table_block(std::size_t index) noexcept {
  TableFamily family = TableFamily::Low;
  Stage stage = Stage::First;
  if (index == kTableBlocks - 1)
    family = TableFamily::Shifts;
  else if (index == kTableBlocks - 2)
    family = TableFamily::Up;
  else if (index != 0) {
    family = (index - 1) % 2 == 0 ? TableFamily::Depthwise : TableFamily::Pointwise;
    stage = static_cast<Stage>((index - 1) / 2);
  }
  TableBlock result{family, stage, {}, dimensions(family), table_offset(family, stage)};
  if (family == TableFamily::Shifts) {
    result.name = {'o', 'f', 'f', 's', 'e', 't'};
  } else if (family == TableFamily::Up) {
    result.name = {'U', 'P', '_', 'M', 'S', 'B'};
  } else {
    result.name = {family == TableFamily::Pointwise ? 'P' : 'D',
                   'W',
                   static_cast<char>('0' + static_cast<char>(stage)),
                   '_',
                   family == TableFamily::Low ? 'L' : 'M',
                   'S',
                   'B'};
  }
  return result;
}

/// Number of floats through the end of the combined shift block.
inline constexpr std::size_t kTableElements =
    table_offset(TableFamily::Shifts) + dimensions(TableFamily::Shifts).elements();
/// Exact byte length of the packed float table payload.
inline constexpr std::size_t kTableBytes = kTableElements * sizeof(float);
/// Maximum number of input pixels in a square supported tile.
inline constexpr std::size_t kMaximumTilePixels =
    static_cast<std::size_t>(kMaximumTileExtent) * static_cast<std::size_t>(kMaximumTileExtent);

/// Count signed-byte features in one scratch image for the specified input pixel count.
constexpr std::size_t scratch_elements(std::size_t pixels) noexcept {
  return static_cast<std::size_t>(kRotatedBatch) * static_cast<std::size_t>(kChannels) * pixels;
}

/// Reserve one complete scratch image at the maximum tile size.
inline constexpr std::size_t kScratchElements = scratch_elements(kMaximumTilePixels);

/// Calculate the signed-byte count for all verification snapshots at a given input pixel count.
constexpr std::size_t decision_elements(std::size_t pixels) noexcept {
  return kDecisionCheckpoints * scratch_elements(pixels);
}

/// Locate a stage's verification snapshot relative to the decision array in signed-byte elements.
constexpr std::size_t decision_offset(Stage stage, Decision decision, std::size_t pixels) noexcept {
  return (static_cast<std::size_t>(stage) * kDecisionsPerStage +
          static_cast<std::size_t>(decision)) *
         scratch_elements(pixels);
}

/// Start optional snapshots after two full scratch images relative to the signed-byte storage base.
inline constexpr std::size_t kDecisionStorageOffset = 2 * kScratchElements;

/// Count device bytes for tables, two full scratch images and optional decisions at the requested
/// pixel capacity.
constexpr std::size_t resident_bytes(std::size_t decision_capacity) noexcept {
  return kTableBytes +
         (kDecisionStorageOffset + decision_elements(decision_capacity)) * sizeof(std::int8_t);
}

/// Check unaligned little-endian float bytes for exact size, finite magnitudes up to 32767 and
/// integral shifts from minus one to one.
void validate_tables(std::span<const std::byte> bytes);
}  // namespace mmltk::backend::imaging::upscale::shiftlut

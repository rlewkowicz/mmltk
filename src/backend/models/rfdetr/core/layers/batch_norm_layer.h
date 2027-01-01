#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace mmltk::backend::models::rfdetr::detail {
class SynchronizedBatchNormImpl;

/// Identifies a synchronized normalization module borrowed from its owning model.
struct BatchNormLayer final {
  /// Stores the module’s qualified registration path for running-buffer ownership checks.
  std::string name;
  /// Borrows the normalization layer and must not outlive the supplying model.
  SynchronizedBatchNormImpl* module;
};
/// Classifies persistent normalization buffers belonging to an admitted layer.
enum class BatchNormBuffer : std::uint8_t {
  /// Indicates that the key does not identify an owned running statistic.
  None,
  /// Identifies the running per-channel average buffer.
  Mean,
  /// Identifies the running per-channel variance buffer.
  Variance,
  /// Identifies the counter of batches used for running-statistic updates.
  Batches
};
/// Resolves a running-state key against the supplied layer inventory or returns no match.
[[nodiscard]] BatchNormBuffer batch_norm_buffer(std::span<const BatchNormLayer>,
                                                std::string_view key);
/// Detects running-field substrings so parallel execution can reject even unrecognized owners.
[[nodiscard]] bool contains_batch_norm_field(std::string_view key);
}  // namespace mmltk::backend::models::rfdetr::detail

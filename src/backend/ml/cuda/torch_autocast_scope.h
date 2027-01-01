#pragma once
#include <ATen/autocast_mode.h>

namespace mmltk::backend::ml::cuda {
/// Temporarily applies CUDA autocast and cache settings to nested LibTorch execution.
class TorchAutocastScope final {
public:
  /// Save current settings, select the requested precision when enabled and enter a nesting level.
  TorchAutocastScope(const bool enabled, const at::ScalarType precision)
      : previous_enabled_(at::autocast::is_autocast_enabled(at::kCUDA)),
        previous_precision_(at::autocast::get_autocast_dtype(at::kCUDA)),
        previous_cache_enabled_(at::autocast::is_autocast_cache_enabled()) {
    at::autocast::set_autocast_enabled(at::kCUDA, enabled);
    if (enabled)
      at::autocast::set_autocast_dtype(at::kCUDA, precision);
    at::autocast::set_autocast_cache_enabled(enabled);
    at::autocast::increment_nesting();
  }

  /// Leave the scope, restore all previous settings and clear cached casts when returning to
  /// disabled autocast.
  ~TorchAutocastScope() {
    at::autocast::decrement_nesting();
    at::autocast::set_autocast_enabled(at::kCUDA, previous_enabled_);
    at::autocast::set_autocast_dtype(at::kCUDA, previous_precision_);
    at::autocast::set_autocast_cache_enabled(previous_cache_enabled_);
    if (!previous_enabled_)
      at::autocast::clear_cache();
  }

  /// Keep autocast nesting balanced by prohibiting copied scopes.
  TorchAutocastScope(const TorchAutocastScope&) = delete;
  /// Prevent assignment from losing the original autocast restoration state.
  TorchAutocastScope& operator=(const TorchAutocastScope&) = delete;

private:
  /// Records whether CUDA autocast was enabled before entry.
  bool previous_enabled_;
  /// Preserves the CUDA cast dtype even when the new scope disables autocast.
  at::ScalarType previous_precision_;
  /// Restores the prior cache policy independently of the autocast flag.
  bool previous_cache_enabled_;
};
}  // namespace mmltk::backend::ml::cuda

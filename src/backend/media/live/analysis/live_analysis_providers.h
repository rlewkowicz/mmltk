#pragma once
#include "backend/media/live/live_capture_geometry.h"
#include "backend/ml/runtime/backend_factory.h"
#include <array>
#include <functional>
#include <memory>
#include <stop_token>

/// Defines the detector provider and borrowed stream contracts consumed by Live.
namespace mmltk::backend::ml::runtime {
class AnalysisProvider;
}

namespace mmltk::backend::media::live {
/// Constructs a shared analysis provider for a borrowed command stream with cooperative
/// cancellation.
using LiveAnalysisProviderFactory = std::function<std::shared_ptr<ml::runtime::AnalysisProvider>(
    ml::runtime::BorrowedCommandStream, std::stop_token)>;

/// Couples one model slot's immutable request identity to its provider factory.
struct LiveAnalysisProvider final {
  /// Allows unchanged requests to retain their provider across edits to unrelated model slots.
  std::shared_ptr<const void> identity;
  /// Creates an execution provider on the assigned stream when an existing provider cannot be
  /// reused.
  LiveAnalysisProviderFactory create;
};

/// Indexes optional provider configurations by the bounded Live model slots.
using LiveAnalysisProviders = std::array<LiveAnalysisProvider, kLiveModelSlots>;
}  // namespace mmltk::backend::media::live

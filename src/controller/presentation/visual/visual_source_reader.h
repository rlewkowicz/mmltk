#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>
#include "controller/contracts/visual_source.h"
#include "visual_system_types.h"
#include "frameworks/gpu/image/image_buffer.h"
#include "frameworks/gpu/image/image_workspace.h"

namespace mmltk::controller {
struct VisualWorkspaceDiagnostics;

/// Display preparation or detachment requested from a visual producer.
struct VisualWorkspaceRequest final {
  /// Expected product owner, required for display preparation.
  std::uint64_t product_owner = 0U;
  /// Exact product version to prepare unless only detaching.
  std::uint64_t product_revision = 0U;
  /// Request separation from the destination without preparing another image.
  bool detach_only = false;
  /// Presentation retains parked storage while an executing attempt holds it through synchronous
  /// GPU completion and the ready response.
  std::weak_ptr<mmltk::frameworks::gpu::ImageWorkspace> destination;
  /// Wake-only response that must avoid producer or graphics work.
  std::function<void()> ready;
  /// Optional immutable observations shared across asynchronous service.
  std::shared_ptr<const VisualWorkspaceDiagnostics> diagnostics{};
};

/// Producer callbacks used to observe and borrow matching visual products.
struct VisualSourceReader final {
  /// Registered identity served by these callbacks.
  PresentationSourceIdentity source{};
  /// Snapshot producer facts without taking image custody.
  std::function<VisualSourceObservation()> observe{};
  /// Acquire a read view retaining product access for its lifetime.
  std::function<mmltk::frameworks::gpu::BorrowedImageProductReadView()> borrow{};
  /// Inspect current product identity and workspace state.
  std::function<mmltk::frameworks::gpu::ImageWorkspaceObservation()> observe_workspace{};
  /// Try to retain access to available presentation storage.
  std::function<mmltk::frameworks::gpu::BorrowedImageWorkspace()> borrow_workspace{};
  /// Dispatch preparation or detachment to the producer’s worker.
  std::function<void(VisualWorkspaceRequest)> request_workspace{};
  /// Fill caller storage for an exact observation or return false if the metadata is no longer
  /// available.
  std::function<bool(const VisualSourceObservation&, std::vector<std::byte>&)> image_metadata{};
};
}  // namespace mmltk::controller

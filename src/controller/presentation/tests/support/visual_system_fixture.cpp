#include "visual_system_fixture.h"
#include "test_support/gpu/cuda_test_utils.hpp"

namespace mmltk::controller::visual_test_support {
[[nodiscard]] bool has_cuda_device() {
  return mmltk::testsupport::checked_cuda_device_count() > 0;
}

[[nodiscard]] VisualDocumentRead test_document(
    mmltk::frameworks::gpu::BorrowedImageProductReadView pixels) {
  static const auto document = [] {
    auto value = std::make_shared<VisualDocument>();
    value->scene.document = contracts::WorkspaceResource::From("test://image", 1U);
    value->scene.categories.push_back({.value = "object"});
    return std::shared_ptr<const VisualDocument>{std::move(value)};
  }();
  return {std::move(pixels), document};
}
}  // namespace mmltk::controller::visual_test_support

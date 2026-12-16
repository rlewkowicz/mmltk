#pragma once
#include "src/common/io/scoped_fd.h"
namespace mmltk::frameworks::gpu::detail {
// The unread notification remains latched for the entire admitted lifetime.
class DmaReceiptWatch final {
public:
 explicit DmaReceiptWatch(const char* path);
 [[nodiscard]] bool changed() const noexcept;
 [[nodiscard]] int descriptor() const noexcept { return changes_.get(); }

private:
 common::io::ScopedFd changes_;
};
}  // namespace mmltk::frameworks::gpu::detail

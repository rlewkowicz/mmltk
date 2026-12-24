#pragma once
#include <filesystem>
#include <stop_token>
#include "src/backend/models/rfdetr/contract/class_layout.h"
#include "src/common/io/file_memory.h"
namespace mmltk::backend::models::rfdetr {
namespace detail {
// Shared file primitives: neither admission nor publication owns the other.
[[nodiscard]] mmltk::common::io::FilePublicationLock class_artifact_lock(const std::filesystem::path& artifact);
[[nodiscard]] mmltk::common::io::ScopedFd lock_class_artifact(const mmltk::common::io::FilePublicationLock&, bool write, std::stop_token stop, bool create = false);
[[nodiscard]] ModelClassDescriptor read_class_descriptor(const std::filesystem::path& path);
}  // namespace detail
}  // namespace mmltk::backend::models::rfdetr

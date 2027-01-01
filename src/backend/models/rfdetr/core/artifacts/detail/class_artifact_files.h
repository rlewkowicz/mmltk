#pragma once
#include <filesystem>
#include <stop_token>
#include "common/io/scoped_fd.h"
#include "common/io/file_memory.h"

namespace mmltk::backend::models::rfdetr {
namespace detail {
/// Select the artifact’s publication lock, permitting an existing regular link target.
[[nodiscard]] mmltk::common::io::FilePublicationLock class_artifact_lock(
    const std::filesystem::path& artifact);
/// Acquire a cancellable lease and verify lock identity, returning an empty handle for an absent
/// lock when creation is disabled.
[[nodiscard]] mmltk::common::io::ScopedFd lock_class_artifact(
    const mmltk::common::io::FilePublicationLock&, bool write, std::stop_token stop,
    bool create = false);
}  // namespace detail
}  // namespace mmltk::backend::models::rfdetr

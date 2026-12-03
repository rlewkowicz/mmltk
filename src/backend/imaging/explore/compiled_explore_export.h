#pragma once
#include "src/frameworks/reflection/reflected_declarations.h"
#include <cstdint>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <stop_token>
#include <string_view>
#include <vector>
namespace mmltk::backend::data {
class CompiledDataset;
}
namespace mmltk::common::system {
struct ExecutionPlacement;
}
namespace mmltk::backend::imaging::explore {
// Both handles identify one committed filter generation. An export can outlive
// gallery retirement or replacement of the compiled path on disk.
struct CompiledExploreSelection final {
 std::shared_ptr<const data::CompiledDataset> dataset;
 std::shared_ptr<const std::vector<std::uint32_t>> order;
};
struct ExploreExportOptions final {
 std::vector<bool> visible_classes;
 bool boxes, masks, skeletons;
};
struct ExploreExportProgress {
 std::uint32_t processed = 0, written = 0;
};
MMLTK_REFLECT_FIELDS(ExploreExportProgress)
using ExportProgressSink = std::function<void(ExploreExportProgress)>;
// Returns true only after atomic publication of a nonempty Directory dataset.
// The admission owner may arbitrate cancellation and entry to the irreversible
// publication step. No filesystem work is done under its admission lock.
// Workers default to max(1, eligible CPUs - 2), bounded by the selection size.
// Pass placement captured before the calling worker narrows its own affinity.
[[nodiscard]] bool export_compiled_selection(const CompiledExploreSelection&, const ExploreExportOptions&, std::string_view split, const std::filesystem::path& destination, std::stop_token,
 const ExportProgressSink& = {}, const std::function<bool()>& begin_publication = {}, const common::system::ExecutionPlacement* = nullptr, std::size_t workers = 0);
}  // namespace mmltk::backend::imaging::explore

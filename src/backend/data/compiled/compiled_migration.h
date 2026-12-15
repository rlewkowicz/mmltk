#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>
#include <optional>
#include <map>
#include <memory>
#include "src/backend/data/compiled/compiled_object_manifest.h"
#include "src/common/io/file_memory.h"
#include "src/backend/data/detail/storage_reservation.h"
#include "src/backend/data/compiled/compiled_block_target.h"
#include <string_view>
#include "src/common/io/path_publication.h"
#include "src/common/io/staging_directory.h"
#include <string>
#include <vector>
#include "src/backend/data/compiler/compile_output_options.h"
#include "src/common/types/cancellation_observation.h"
namespace mmltk::backend::data {
struct TensorPublication;
namespace detail {
struct TensorPixelSource;
class CompileExecution;
class FileWorkQueue;
struct CompilePixelObservation;
struct TensorWorkers {
 CompileExecution& execution;
 FileWorkQueue& files;
 std::function<void(std::uint32_t,const tensor::Selection&,const CompilePixelObservation&)> observe{};
 std::function<void(std::uint32_t,bool)> task{};
 std::function<void()> completed{};
 std::function<void(const TensorPublication&)> admitted{};
 std::function<void()> before_commit{};
};
class PublicationLock final {
public:
 explicit PublicationLock(const std::filesystem::path&);
 void check() const;
 void pin_directory();
 void retire_empty();
 [[nodiscard]] bool present() const noexcept { return directory_.get()>=0; }
 [[nodiscard]] bool owns(const std::filesystem::path&) const noexcept;
private:
 std::filesystem::path output_;
 common::io::FilePublicationLock name_;
 common::io::ScopedFd lock_;
 common::io::FileHandle directory_;
 std::optional<common::io::FileSnapshot> coordinator_;
};
[[nodiscard]] std::filesystem::path publication_path(const std::filesystem::path&);
void protect_compilation_paths(const std::filesystem::path&, const std::filesystem::path&);
}
 // Outer Dataset/benchmark publication owns its complete manifest tree.
// An interrupted tensor attempt must retain its cross-volume intent.
class CompiledPublicationDirectory final {
public:
 CompiledPublicationDirectory(const std::filesystem::path&, CompileFormat, std::string_view prefix, std::string_view suffix, const char* error);
 ~CompiledPublicationDirectory() noexcept;
 [[nodiscard]] const std::filesystem::path& path() const noexcept { return staging_.path(); }
 // Legacy publication returns its cleanup outcome. Tensor exchanges preserve the entire old tree.
 void seal(std::shared_ptr<const tensor::Object> inspected={}, const common::io::FileSnapshot* produced=nullptr);
 [[nodiscard]] std::optional<common::io::PathPublicationResult> publish(bool overwrite, common::concurrency::CancellationObservation = {});
private:
 std::filesystem::path output_;
 detail::PublicationLock lock_;
 bool preserve_;
 common::io::StagingDirectory staging_;
 using Entries=std::map<std::filesystem::path,common::io::FileSnapshot>;
 [[nodiscard]] static Entries entries(const std::filesystem::path&);
 Entries before_, after_;
 std::shared_ptr<const tensor::Object> prior_, next_;
 bool sealed_{};
};
struct CompiledSplitSource final {
 std::string split;
 std::filesystem::path path;
 std::span<const detail::TensorPixelSource> pixels{};
 std::optional<common::io::FileSnapshot> sealed{};
};
struct TensorPublication final {
 std::uint64_t bytes{}, generation{}, slots{}, images{};
 std::vector<std::uint64_t> split_bytes;
 common::io::FileSnapshot coordinator{};
};
struct MigrationProgress {
 using Report=std::function<void(std::uint64_t completed,std::uint64_t slots)>;
 Report copied{},verified{};
};
[[nodiscard]] TensorPublication migrate_compiled_dataset(std::span<const CompiledSplitSource>, const std::filesystem::path& output, const CompileOutputOptions&,
 common::concurrency::CancellationObservation = {}, const MigrationProgress& = {}, detail::StorageReservationPool* ledger=nullptr,
 std::vector<tensor::Destination> destinations={}, detail::PublicationLock* owner=nullptr, detail::TensorWorkers* workers=nullptr);
enum class GenerationState { Pending, Published, Previous, Damaged };
struct GenerationInspection {
 std::filesystem::path path;
 GenerationState state{};
 std::vector<std::filesystem::path> members;
 std::uint64_t generation{};
};
[[nodiscard]] std::vector<GenerationInspection> inspect_tensor_generations(const std::filesystem::path&);
// Explicit recovery inspection. Never part of opening or selecting a sample.
[[nodiscard]] std::vector<std::filesystem::path> pending_tensor_generations(const std::filesystem::path& output);
}  // namespace mmltk::backend::data

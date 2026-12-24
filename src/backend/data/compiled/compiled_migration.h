#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include "src/backend/data/compiler/compile_output_options.h"
#include "src/common/io/file_digest.h"
#include "src/common/io/path_publication.h"
#include "src/common/types/cancellation_observation.h"
namespace mmltk::backend::data {
namespace tensor {
class Destinations;
class Object;
}  // namespace tensor
// Outer Dataset/benchmark publication owns its complete manifest tree.
// An interrupted tensor attempt must retain its cross-volume intent.
class CompiledPublicationDirectory final {
public:
 CompiledPublicationDirectory(const std::filesystem::path& output, const CompileOutputOptions&, const std::filesystem::path& source, bool overwrite);
 CompiledPublicationDirectory(const std::filesystem::path& output, tensor::Destinations, std::string_view prefix, std::string_view suffix, const char* error, const std::filesystem::path& source = {});
 ~CompiledPublicationDirectory() noexcept;
 [[nodiscard]] const std::filesystem::path& path() const noexcept;
 [[nodiscard]] const std::filesystem::path& output() const noexcept;
 // Borrow the original private directory only while producing this tree.
 int check_staging() const;
 [[nodiscard]] tensor::Destinations take_destinations(const std::filesystem::path& staging, const CompileOutputOptions&);
 // Legacy publication returns its cleanup outcome. Tensor exchanges preserve the entire old tree.
 void seal(std::shared_ptr<const tensor::Object> inspected = {}, std::optional<common::io::FileSnapshot> produced = {});
 [[nodiscard]] std::optional<common::io::PathPublicationResult> publish(bool overwrite, common::concurrency::CancellationObservation = {});

private:
 struct State;
 std::unique_ptr<State> state_;
};
struct CompiledSplitSource final {
 std::string split;
 std::filesystem::path path;
};
struct TensorPublication final {
 std::uint64_t bytes{}, generation{}, slots{}, images{};
 std::vector<std::uint64_t> split_bytes;
 common::io::FileSnapshot coordinator{};
};
struct MigrationProgress {
 using Report = std::function<void(std::uint64_t completed, std::uint64_t slots)>;
 Report copied{}, verified{};
};
[[nodiscard]] TensorPublication migrate_compiled_dataset(
 std::span<const CompiledSplitSource>, const std::filesystem::path& output, const CompileOutputOptions&, common::concurrency::CancellationObservation = {}, const MigrationProgress& = {});
enum class GenerationState { Pending, Published, Previous, Damaged };
struct GenerationInspection {
 std::filesystem::path path;
 GenerationState state{};
 std::vector<std::filesystem::path> members{};
 std::uint64_t generation{};
};
[[nodiscard]] std::vector<GenerationInspection> inspect_tensor_generations(const std::filesystem::path&);
// Explicit recovery inspection. Never part of opening or selecting a sample.
[[nodiscard]] std::vector<std::filesystem::path> pending_tensor_generations(const std::filesystem::path& output);
}  // namespace mmltk::backend::data

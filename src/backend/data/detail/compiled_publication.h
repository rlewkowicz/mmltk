#pragma once
#include <cstddef>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include "src/backend/data/compiled/compiled_block_target.h"
#include "src/common/io/file_digest.h"
#include "src/common/io/file_memory.h"
#include "src/common/io/scoped_fd.h"
#include "src/common/types/cancellation_observation.h"
namespace mmltk::backend::data {
namespace tensor {
struct Manifest;
class Object;
}  // namespace tensor
namespace detail {
[[nodiscard]] std::filesystem::path publication_path(const std::filesystem::path&);
void protect_compilation_paths(const std::filesystem::path&, const std::filesystem::path&);
void protect_destinations(const tensor::Destinations&, const std::filesystem::path&);
class PublicationLock final {
public:
 explicit PublicationLock(const std::filesystem::path&, bool cache_preflight = false);
 [[nodiscard]] const std::filesystem::path& output() const noexcept { return output_; }
 void check() const;
 void prepare_directory();
 void retire_empty();
 [[nodiscard]] bool present() const noexcept { return directory_.get() >= 0; }
 [[nodiscard]] int directory() const noexcept { return directory_.get(); }
 [[nodiscard]] bool owns(const std::filesystem::path&) const noexcept;

private:
 void pin_directory();
 std::filesystem::path output_;
 common::io::FilePublicationLock name_;
 common::io::ScopedFd lock_;
 common::io::FileHandle directory_;
 std::optional<common::io::FileSnapshot> coordinator_;
 bool aliased_{};
};
// Holds the coordinator directory lock, independently of the sibling name lock.
// Until commit, all durable records describe recoverable, uncommitted work.
class DirectPublication final {
public:
 explicit DirectPublication(PublicationLock&);
 void check() const;
 [[nodiscard]] const std::filesystem::path& root() const noexcept { return root_; }
 [[nodiscard]] int write_intent(tensor::Manifest&, common::concurrency::CancellationObservation);
 void stage(tensor::Manifest&, const tensor::Object* prior, common::concurrency::CancellationObservation, std::function_ref<void(std::size_t)> check_source);
 [[nodiscard]] common::io::FileSnapshot commit(common::concurrency::CancellationObservation);

private:
 PublicationLock& owner_;
 std::filesystem::path root_, intent_, pending_, transition_;
 std::string token_;
 common::io::FileHandle directory_, journal_, staging_;
 common::io::FileSnapshot journal_snapshot_{}, final_snapshot_{};
 std::optional<common::io::FileSnapshot> proof_;
 std::map<std::filesystem::path, common::io::FileSnapshot> links_;
};
}  // namespace detail
}  // namespace mmltk::backend::data

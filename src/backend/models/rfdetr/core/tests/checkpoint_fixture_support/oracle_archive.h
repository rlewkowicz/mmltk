#pragma once
#include <torch/types.h>
#include <nlohmann/json.hpp>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mmltk::backend::models::rfdetr::testsupport {
struct OracleTensor final {
  bool defined = false;
  std::vector<int64_t> shape, stride;
  at::ScalarType dtype = at::ScalarType::Undefined;
  std::string device;
  int64_t finite_count = 0, elements = 0;
};

struct OracleShardRecord final {
  std::string file, sha256;
  std::uint64_t bytes = 0;
  std::map<std::string, OracleTensor> tensors;
};

struct OracleArchiveRecord final {
  std::filesystem::path directory;
  std::vector<OracleShardRecord> shards;
};

// The upstream manifest and its tensor archives share the same file and index admission.
namespace oracle_evidence {
inline constexpr std::uint64_t kManifestLimit = 32U * 1024U * 1024U;
inline constexpr std::uint64_t kArchiveLimit = 4ULL * 1024U * 1024U * 1024U;
[[noreturn]] void invalid(const std::string& message);
[[nodiscard]] std::filesystem::path child(const std::filesystem::path& parent,
                                          const std::string& name);
void verify_hash(const std::filesystem::path& file, const std::string& hash);
[[nodiscard]] nlohmann::json read_index(const std::filesystem::path& path);
[[nodiscard]] nlohmann::json authenticated_index(const std::filesystem::path& directory,
                                                 const nlohmann::json& reference);
[[nodiscard]] OracleArchiveRecord archive_record(const std::filesystem::path& directory,
                                                 const nlohmann::json& reference);
[[nodiscard]] std::string dtype_name(at::ScalarType dtype);
}  // namespace oracle_evidence

class OracleArchive final {
public:
  // The optional observation belongs to fixture evidence and never controls reads.
  OracleArchive(const std::filesystem::path& directory, const nlohmann::json& reference,
                std::function<void(std::size_t)> physical_load = {});
  // Authenticate the complete index and every retained shard needed by these
  // tensors. Other payloads may have been retired after their consumers passed.
  [[nodiscard]] static OracleArchive select(const std::filesystem::path& directory,
                                            const nlohmann::json& reference,
                                            std::span<const std::string> names);
  // Own only the requested tensor storage, independently of the working shard.
  [[nodiscard]] std::map<std::string, torch::Tensor> read_tensors(
      std::span<const std::string> names, torch::Device device = torch::kCPU) const;
  [[nodiscard]] torch::Tensor tensor(const std::string& name,
                                     torch::Device device = torch::kCPU) const;
  [[nodiscard]] std::set<std::string> names(std::string_view prefix) const;
  [[nodiscard]] std::vector<std::string> ordered_defined_names(std::string_view prefix) const;
  [[nodiscard]] bool contains(const std::string& name) const;

private:
  explicit OracleArchive(OracleArchiveRecord record,
                         std::function<void(std::size_t)> physical_load);
  void load_shard(std::size_t index, bool remember_order = false) const;
  OracleArchiveRecord record_;
  std::map<std::string, std::size_t> locations_;
  mutable std::map<std::string, torch::Tensor> tensors_;
  mutable std::optional<std::size_t> loaded_;
  mutable std::vector<std::string> serialized_order_;
  std::function<void(std::size_t)> physical_load_;
};
}  // namespace mmltk::backend::models::rfdetr::testsupport

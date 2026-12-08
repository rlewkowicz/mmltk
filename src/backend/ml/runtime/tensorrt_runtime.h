#pragma once
#include "src/common/io/file_digest.h"
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>
namespace mmltk::backend::ml::runtime {
[[nodiscard]] std::string tensorrt_engine_compatibility(int device);
class TensorRtCacheIntegrityError final : public std::runtime_error {
public:
 using std::runtime_error::runtime_error;
};
class TensorRtOperationError final : public std::runtime_error {
public:
 TensorRtOperationError(std::int32_t code, std::string_view operation) : std::runtime_error(std::string(operation)), code_(code) {}
 [[nodiscard]] std::int32_t code() const noexcept { return code_; }

private:
 std::int32_t code_;
};
enum class TensorRtProfilingVerbosity : std::uint8_t {
 LayerNames,
 Detailed,
 Disabled,
};
struct TensorRtOptimizationProfile final {
 std::string input_name;
 std::vector<std::int64_t> minimum;
 std::vector<std::int64_t> optimum;
 std::vector<std::int64_t> maximum;
};
// The admitted pathname and its permanent lock name are shared by collision
// checks, key derivation and both locked accesses to the current generation.
class TensorRtTimingCache final {
public:
 TensorRtTimingCache() = default;
 TensorRtTimingCache(const std::filesystem::path& requested);
 [[nodiscard]] std::span<const std::filesystem::path> paths() const noexcept;
 void RequireUnchanged() const;
 void WithLock(std::stop_token stop, std::function_ref<void(const std::filesystem::path&)> operation) const;

private:
 struct State;
 std::shared_ptr<State> state_;
};
struct TensorRtEngineOptions final {
 std::int32_t device = 0;
 // Permission for automatic FP16 lowering; TensorRT 11 preserves model-defined types.
 bool allow_fp16 = true;
 bool allow_tf32 = true;
 std::optional<std::uint64_t> workspace_bytes = 1ULL << 30U;
 TensorRtProfilingVerbosity profiling_verbosity = TensorRtProfilingVerbosity::LayerNames;
 std::filesystem::path save_engine_path{};
 // Optional admitted self-contained ONNX file, retained by the caller throughout construction.
 std::filesystem::path parser_input{};
 std::optional<TensorRtTimingCache> timing_cache{};  // Engaged empty selection uses an in-memory cache.
 std::stop_token stop{};
 std::vector<TensorRtOptimizationProfile> optimization_profiles{};
 std::string context = "TensorRT";
 std::function<void(std::string_view)> log{};
 std::function<bool()> continue_build{};
 std::shared_ptr<const common::io::FileDigests> serialized_engine_file{};
};
namespace detail {
class TensorRtEngineAccess;
}
class TensorRtEngine final {
public:
 TensorRtEngine(const std::filesystem::path& model_path, TensorRtEngineOptions options);
 ~TensorRtEngine();
 TensorRtEngine(const TensorRtEngine&) = delete;
 TensorRtEngine& operator=(const TensorRtEngine&) = delete;
 TensorRtEngine(TensorRtEngine&&) noexcept;
 TensorRtEngine& operator=(TensorRtEngine&&) noexcept;
 [[nodiscard]] std::int32_t device() const noexcept;
 [[nodiscard]] const std::filesystem::path& model_path() const noexcept;
 [[nodiscard]] bool built_from_onnx() const noexcept;
 // A cancelled synchronous construction owns no usable engine. Genuine
 // vendor/CUDA failures still throw, even when cancellation races them.
 [[nodiscard]] bool cancelled() const noexcept;
 [[nodiscard]] std::uintptr_t native_engine_handle() const noexcept;
 [[nodiscard]] std::string InspectLayers() const;
 void Save(const std::filesystem::path& path) const;
 // Preserve native allocation/execution errors without misclassifying a
 // valid serialized engine as corrupt.
 void CheckOperation(bool succeeded, std::string_view operation) const;

private:
 struct Impl;
 std::unique_ptr<Impl> impl_;
 friend class detail::TensorRtEngineAccess;
};
}  // namespace mmltk::backend::ml::runtime

#pragma once
#include "common/io/file_digest.h"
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
/// Combine raw device UUID bytes, compute capability, TensorRT build and CUDA versions into a
/// compatibility key.
[[nodiscard]] std::string tensorrt_engine_compatibility(int device);

/// Identifies unusable cached data that may be discarded independently of execution failures.
class TensorRtCacheIntegrityError final : public std::runtime_error {
public:
  /// Construct the cache diagnostic using the standard runtime error message forms.
  using std::runtime_error::runtime_error;
};

/// Preserves a vendor error code with the operation that encountered it.
class TensorRtOperationError final : public std::runtime_error {
public:
  /// Copy the operation text and retain the corresponding native code.
  TensorRtOperationError(std::int32_t code, std::string_view operation)
      : std::runtime_error(std::string(operation)), code_(code) {}

  /// Read the vendor failure code for programmatic classification.
  [[nodiscard]] std::int32_t code() const noexcept { return code_; }

private:
  /// Keeps typed TensorRT evidence separate from formatted exception text.
  std::int32_t code_;
};
/// Selects how much layer information is retained for inspection.
enum class TensorRtProfilingVerbosity : std::uint8_t {
  /// Include the names of network layers in profiling metadata.
  LayerNames,
  /// Retain detailed layer information for inspection.
  Detailed,
  /// Disable layer profiling metadata in the resulting engine.
  Disabled,
};

/// Supplies equal-rank positive signed 32-bit dimensions ordered from minimum through optimum to
/// maximum, preserving every fixed input axis.
struct TensorRtOptimizationProfile final {
  /// Must match an input in the parsed network.
  std::string input_name;
  /// Bounds each admissible input dimension from below.
  std::vector<std::int64_t> minimum;
  /// Identifies the preferred dimensions within the allowed range.
  std::vector<std::int64_t> optimum;
  /// Bounds each admissible input dimension from above.
  std::vector<std::int64_t> maximum;
};

/// Shares admitted cache and permanent lock paths across collision checks, key derivation and
/// locked generation access.
class TensorRtTimingCache final {
public:
  /// Select an in-memory timing cache without persistent paths.
  TensorRtTimingCache() = default;
  /// Resolve and validate a nonempty cache path, treating an empty selection as memory-only.
  TensorRtTimingCache(const std::filesystem::path& requested);
  /// Borrow the admitted cache and lock paths or an empty span for in-memory operation.
  [[nodiscard]] std::span<const std::filesystem::path> paths() const noexcept;
  /// Verify that the path selection and permanent lock remain valid.
  void RequireUnchanged() const;
  /// Run the callback with an empty path for memory-only use or under a cancellable exclusive lock
  /// with a path anchored in the admitted directory.
  void WithLock(std::stop_token stop,
                std::function_ref<void(const std::filesystem::path&)> operation) const;

private:
  struct State;
  /// Shares path identity and generation observations among copies of the selection.
  std::shared_ptr<State> state_;
};

/// Controls model source, precision, workspace limits, diagnostics and cancellation for engine
/// construction.
struct TensorRtEngineOptions final {
  /// Selects the CUDA ordinal used to load or build the engine.
  std::int32_t device = 0;
  /// Records permission for FP16 lowering while TensorRT 11 preserves model-declared types.
  bool allow_fp16 = true;
  /// Controls the builder's permission to use TensorFloat-32 arithmetic.
  bool allow_tf32 = true;
  /// Optionally limits builder workspace in bytes with a one-GiB default.
  std::optional<std::uint64_t> workspace_bytes = 1ULL << 30U;
  /// Determines the detail retained by the layer inspector.
  TensorRtProfilingVerbosity profiling_verbosity = TensorRtProfilingVerbosity::LayerNames;
  /// Specifies an optional output path for the compiled engine.
  std::filesystem::path save_engine_path{};
  /// Names an admitted self-contained ONNX file retained by its caller through construction.
  std::filesystem::path parser_input{};
  /// Selects timing cache handling with an engaged empty selection requesting an in-memory cache.
  std::optional<TensorRtTimingCache>
      timing_cache{};  // Engaged empty selection uses an in-memory cache.
  /// Allows cancellation of blocking cache access during a build.
  std::stop_token stop{};
  /// Cover every dynamic non-shape input, rejecting duplicate names and value profiles for shape
  /// tensors.
  std::vector<TensorRtOptimizationProfile> optimization_profiles{};
  /// Prefixes operation diagnostics and native log messages.
  std::string context = "TensorRT";
  /// Receives filtered build and runtime diagnostics when configured.
  std::function<void(std::string_view)> log{};
  /// Returns whether synchronous construction should continue at an admission boundary.
  std::function<bool()> continue_build{};
  /// Binds serialized engine loading to optional snapshot and digest evidence.
  std::shared_ptr<const common::io::FileDigests> serialized_engine_file{};
};

namespace detail {
class TensorRtEngineAccess;
}

/// Manages a TensorRT engine loaded from a file or compiled synchronously from ONNX.
class TensorRtEngine final {
public:
  /// Build or deserialize under the supplied policy, distinguishing cancellation from construction
  /// errors.
  TensorRtEngine(const std::filesystem::path& model_path, TensorRtEngineOptions options);
  /// Release the implementation after all dependent execution contexts are gone.
  ~TensorRtEngine();
  /// Disallow copying native engine ownership.
  TensorRtEngine(const TensorRtEngine&) = delete;
  /// Prevent duplicate engine ownership by copy assignment.
  TensorRtEngine& operator=(const TensorRtEngine&) = delete;
  /// Transfer the complete implementation without rebuilding the engine.
  TensorRtEngine(TensorRtEngine&&) noexcept;
  /// Replace this implementation with ownership transferred from another engine.
  TensorRtEngine& operator=(TensorRtEngine&&) noexcept;
  /// Return the CUDA ordinal associated with engine construction.
  [[nodiscard]] std::int32_t device() const noexcept;
  /// Borrow the configured source path for the engine's lifetime.
  [[nodiscard]] const std::filesystem::path& model_path() const noexcept;
  /// Check whether construction selected ONNX compilation, even if cancellation later interrupted
  /// the build.
  [[nodiscard]] bool built_from_onnx() const noexcept;
  /// Check for cancelled construction with no usable engine, preserving exceptions for genuine
  /// vendor or CUDA failures.
  [[nodiscard]] bool cancelled() const noexcept;
  /// Check whether construction produced a native engine that can be inspected or executed.
  [[nodiscard]] bool available() const noexcept;
  /// For an available engine return layer information as JSON at the configured detail level or an
  /// empty string when inspection is unavailable.
  [[nodiscard]] std::string InspectLayers() const;
  /// Overwrite the destination with retained build bytes, throwing if the engine was loaded from a
  /// file or the write fails.
  void Save(const std::filesystem::path& path) const;

private:
  struct Impl;
  /// Hides native runtime and diagnostic lifetimes behind a movable owning pointer.
  std::unique_ptr<Impl> impl_;
  friend class detail::TensorRtEngineAccess;
};
}  // namespace mmltk::backend::ml::runtime

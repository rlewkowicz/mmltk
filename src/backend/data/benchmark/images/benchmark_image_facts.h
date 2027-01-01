#pragma once
#include <span>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <exception>
#include <memory>
#include <optional>
#include <utility>

namespace mmltk::backend::data::benchmark_internal {
class ArtifactLease;
/// Identifies a source lifetime copied by readers and invalidated before replacement independently
/// of diagnostic IDs.
using BenchmarkSourceGeneration = std::uint64_t;

/// Associates admitted source dimensions with a specific physical image generation.
struct BenchmarkImageGeometry {
  /// Names the root under which the pipeline resolves the image.
  std::filesystem::path root;
  /// Identifies the physical image within that root.
  std::uint64_t image_id = 0;
  /// Binds these dimensions to the source revision that admitted them.
  BenchmarkSourceGeneration generation = 0;
  /// Records horizontal source pixels before resizing.
  std::uint32_t width = 0;
  /// Records vertical source pixels before resizing.
  std::uint32_t height = 0;
};
class BenchmarkEncodedImage;

/// Announces admitted cache reuse or completed atomic publication under a captured source ticket.
struct CachedImageReady {
  /// Identifies the cached member for downstream work.
  std::uint64_t image_id = 0;
  /// Optionally supplies admitted width and height in source pixels.
  std::optional<std::pair<std::uint32_t, std::uint32_t>> dimensions{};
  /// Allows publication to return without waiting for pixel completion even with a single worker.
  bool defer_pixels = false;
  /// Retains immutable encoded bytes or their checked file identity when available.
  std::shared_ptr<const BenchmarkEncodedImage> payload{};
  /// Names the actual publishing directory for reopening bytes when several shards share a compile
  /// identity.
  std::filesystem::path input_root{};
};

/// Captures source, attempt, generation and lease without retaining a runnable pipeline or
/// attaching stale results to new registrations.
class BenchmarkSourcePublication final {
public:
  /// Creates an inactive ticket whose notifications have no destination.
  BenchmarkSourcePublication() = default;
  /// Delivers image readiness through the captured attempt while its pipeline is available.
  void operator()(const CachedImageReady&) const;
  /// Transfers repaired payload to a registered writer and waits for pixel success, returning false
  /// without consuming it when absent and throwing on retirement or failure.
  [[nodiscard]] bool consume(CachedImageReady&&) const;
  /// Registers one completion or withdrawal notification outside fact locks and returns false for
  /// unavailable, stale or unsubmitted work.
  [[nodiscard]] bool subscribe(std::uint64_t, std::function<void(std::exception_ptr)>) const;
  /// Publishes source pixel dimensions for the captured generation while its attempt remains
  /// current.
  void geometry_ready(std::uint64_t, std::pair<std::uint32_t, std::uint32_t>) const;

  /// Reports whether a publication snapshot was captured independently of its current validity.
  [[nodiscard]] explicit operator bool() const noexcept { return static_cast<bool>(state_); }

private:
  friend class BenchmarkCompilePipeline;
  struct State;

  /// Shares an immutable snapshot created by the owning pipeline.
  explicit BenchmarkSourcePublication(std::shared_ptr<const State> state)
      : state_(std::move(state)) {}

  /// Retains publication identity and lease custody across ticket copies.
  std::shared_ptr<const State> state_;
};

/// Receives a cached image by value so the consumer can retain payload custody.
using CachedImageReadySink = std::function<void(CachedImageReady)>;
}  // namespace mmltk::backend::data::benchmark_internal

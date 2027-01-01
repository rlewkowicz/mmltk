#pragma once
#include <cstdint>
#include <cstddef>
#include <optional>
#include <random>
#include <unordered_set>

namespace mmltk::controller::contracts {
struct PredictionOutputSettings;
}

namespace mmltk::controller::detail {
/// Uses Floyd’s algorithm to store the smaller selected or excluded set, sampling outputs without
/// limiting inference.
class PredictionSelection final {
public:
  /// Requires a positive sample count no larger than the admitted population.
  PredictionSelection(std::uint64_t population, std::uint64_t count, std::mt19937_64&);
  /// Checks a zero-based processing index and throws outside the admitted population.
  [[nodiscard]] bool Contains(std::uint64_t index) const;

  /// Returns the number of indices actually stored for selection.
  [[nodiscard]] std::size_t retained_indices() const noexcept { return indices_.size(); }

  /// Resolves the configured compiled sample count or rounded percentage.
  [[nodiscard]] static std::uint64_t RequestedCount(std::uint64_t population,
                                                    const contracts::PredictionOutputSettings&);
  /// Rounds a percentage from one through 100 upward against a nonempty population.
  [[nodiscard]] static std::uint64_t Percent(std::uint64_t population, unsigned percent);
  /// Returns the population capped by a nonzero limit and rejects zero requests or counts above
  /// that population.
  [[nodiscard]] static std::uint64_t Eligible(std::uint64_t population, std::uint64_t limit,
                                              std::uint64_t count);

private:
  /// Bounds the zero-based processing indices available for sampling.
  std::uint64_t population_;
  /// Treats stored indices as exclusions when selecting more than half the population.
  bool excluded_;
  /// Retains the compact uniform sample or its complement.
  std::unordered_set<std::uint64_t> indices_;
};

/// Samples an unknown-length video without retaining pixels. The caller owns the disk slots and
/// settles replacements between decisions.
class PredictionReservoir final {
public:
  /// Requires a positive number of retained video sample slots.
  explicit PredictionReservoir(std::uint64_t capacity);
  /// Counts one decoded frame and returns its replacement slot or empty when skipped. Throws if the
  /// frame counter is exhausted.
  [[nodiscard]] std::optional<std::uint64_t> Observe(std::mt19937_64&);

  /// Counts frames observed so far, including those discarded by sampling.
  [[nodiscard]] std::uint64_t observed() const noexcept { return observed_; }

  /// Returns occupied slots capped by the requested reservoir size.
  [[nodiscard]] std::uint64_t selected() const noexcept;

private:
  /// Maximum number of video samples retained.
  std::uint64_t capacity_;
  /// Total observed frames used to weight replacement probability.
  std::uint64_t observed_ = 0;
};
}  // namespace mmltk::controller::detail

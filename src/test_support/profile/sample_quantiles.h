#pragma once
#include <array>
#include <cstddef>
#include <optional>

namespace mmltk::testsupport {
template <class Value>
struct SampleQuantile final {
  unsigned percentile;
  std::optional<Value> value;
};

// Input is sorted in ascending order. Each result retains the input's units.
template <class Ordered>
[[nodiscard]] constexpr auto sample_quantiles(const Ordered& sorted) {
  using Quantile = SampleQuantile<typename Ordered::value_type>;
  std::array result{Quantile{50, {}}, Quantile{95, {}}, Quantile{99, {}}};
  const std::size_t count = sorted.size();
  for (auto& [p, value] : result) {
    if (!count || (p != 50 && count < 100 / (100 - p)))
      continue;
    const auto rank = (count / 100) * p + ((count % 100) * p + 99) / 100;
    value = sorted[rank - 1];
  }
  return result;
}
}  // namespace mmltk::testsupport

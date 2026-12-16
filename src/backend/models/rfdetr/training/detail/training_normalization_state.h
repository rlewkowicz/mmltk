#pragma once
#include "src/backend/models/rfdetr/contract/execution_plan.h"
#include "src/frameworks/reflection/reflected_declarations.h"
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>
namespace mmltk::backend::models::rfdetr::detail {
struct NormalizationLayer final {
 MMLTK_MAX_BYTES(1024U) std::string key;
 std::int64_t channels{};
 bool operator==(const NormalizationLayer&) const = default;
};
MMLTK_REFLECT_FIELDS(NormalizationLayer)
// Scope zero is global. Subsequent banks follow the persisted card order.
// Each ordered layer occupies one counter and mean/variance pair per scope.
struct NormalizationContinuation final {
 std::uint32_t version = 1;
 std::uint64_t epoch{};
 bool card_scope{};
 MMLTK_MAX_ITEMS(kMaximumTrainingDevices) std::vector<int> members;
 MMLTK_MAX_ITEMS(1024U) std::vector<NormalizationLayer> layers;
 MMLTK_MAX_ITEMS(3072U) std::vector<std::int64_t> batches;
 MMLTK_MAX_ITEMS(4194304U) std::vector<double> moments;
 bool operator==(const NormalizationContinuation&) const = default;
};
MMLTK_REFLECT_FIELDS(NormalizationContinuation)
// A transfer row interleaves each age after its mean and variance. The
// archive holds the same layers in separate moment and age arrays.
class NormalizationBankLayout final {
public:
 struct Layer final {
  std::size_t mean, channels, age;
  [[nodiscard]] std::size_t variance() const noexcept { return mean + channels; }
 };
 NormalizationBankLayout(TrainingNormalization, const TrainingWorkerRole&, std::span<const NormalizationLayer>);
 [[nodiscard]] bool enabled() const noexcept { return banks_ > 1 || !layers_.empty(); }
 [[nodiscard]] bool card_scope(std::uint64_t epoch) const noexcept;
 [[nodiscard]] int scopes(bool local) const noexcept;
 [[nodiscard]] std::size_t bank(bool local, int card) const;
 [[nodiscard]] std::int64_t row_width() const noexcept;
 [[nodiscard]] Layer transfer(std::size_t layer) const;
 [[nodiscard]] Layer stored(std::size_t bank, std::size_t layer) const;
 void validate(const NormalizationContinuation&, std::span<const int> members, std::uint64_t epoch) const;
 void capture(NormalizationContinuation&, std::span<const double> rows) const;

private:
 void require_storage(const NormalizationContinuation&) const;
 std::vector<Layer> layers_;
 std::size_t banks_, width_{};
};
}  // namespace mmltk::backend::models::rfdetr::detail

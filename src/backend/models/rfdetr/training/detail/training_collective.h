#pragma once
#include "src/backend/models/rfdetr/contract/execution_plan.h"
#include <cstdint>
#include <stdexcept>
namespace at {
class Tensor;
}
namespace mmltk::backend::models::rfdetr::detail {
class TrainingCollective final {
public:
 enum class Kind : std::uint8_t { Sum, Broadcast, CardSum, HierarchicalMoments };
 [[nodiscard]] static constexpr TrainingCollective sum() { return TrainingCollective(Kind::Sum); }
 [[nodiscard]] static constexpr TrainingCollective broadcast() { return TrainingCollective(Kind::Broadcast); }
 [[nodiscard]] static constexpr TrainingCollective card_sum() { return TrainingCollective(Kind::CardSum); }
 [[nodiscard]] static constexpr TrainingCollective moments(int card) {
  if (card < 0 || card >= kPublicationCards) throw std::invalid_argument("invalid hierarchical BatchNorm card");
  return TrainingCollective(Kind::HierarchicalMoments, card);
 }
 [[nodiscard]] constexpr Kind kind() const noexcept { return kind_; }
 [[nodiscard]] constexpr int card() const {
  if (kind_ != Kind::HierarchicalMoments) throw std::logic_error("collective has no moment card");
  return card_;
 }

private:
 constexpr explicit TrainingCollective(Kind kind, int card = 0) : kind_(kind), card_(card) {}
 Kind kind_;
 int card_;
};
// Local contributions and representative results share one retained tensor.
struct HierarchicalMomentRows final {
 static constexpr int count = kWorkersPerCard + kPublicationCards;
 static void require(const at::Tensor& packet);
 [[nodiscard]] static at::Tensor workers(const at::Tensor& packet);
 [[nodiscard]] static at::Tensor cards(const at::Tensor& packet);
};
// Native socket protocol, also consumed by the fault-injection relay.
enum class CardPhase : std::uint32_t { Contribution, Consumed, Result, Released, Drained, Closed };
struct CardTurn final {
 std::uint64_t epoch{}, bytes{}, offset{};
 CardPhase phase{};
 std::int32_t dtype{};
 bool broadcast{}, card_only{};
 std::int32_t moment_card{-1};
 bool operator==(const CardTurn&) const = default;
};
}  // namespace mmltk::backend::models::rfdetr::detail

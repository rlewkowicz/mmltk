#pragma once
#include "backend/models/rfdetr/contract/execution_plan.h"
#include <cstdint>
#include <stdexcept>

/// Supplies ATen tensor handles used by hierarchical moment exchange.
namespace at {
/// Provides the underlying storage for worker and representative moment rows.
class Tensor;
}  // namespace at

namespace mmltk::backend::models::rfdetr::detail {
/// Describes the communication required for one training packet.
class TrainingCollective final {
public:
  /// Determines which participants exchange values and how their results combine.
  enum class Kind : std::uint8_t {
    /// Adds contributions across the full worker group.
    Sum,
    /// Replicates the root value across participating workers.
    Broadcast,
    /// Adds only the paired workers' contributions on one card.
    CardSum,
    /// Merges per-worker normalization moments locally before sharing representative rows.
    HierarchicalMoments
  };

  /// Requests a global in-place sum of worker contributions.
  [[nodiscard]] static constexpr TrainingCollective sum() { return TrainingCollective(Kind::Sum); }

  /// Requests distribution of the root packet to all workers.
  [[nodiscard]] static constexpr TrainingCollective broadcast() {
    return TrainingCollective(Kind::Broadcast);
  }

  /// Requests local addition without communication between card representatives.
  [[nodiscard]] static constexpr TrainingCollective card_sum() {
    return TrainingCollective(Kind::CardSum);
  }

  /// Requests hierarchical moment exchange and rejects a card outside the publication group.
  [[nodiscard]] static constexpr TrainingCollective moments(int card) {
    if (card < 0 || card >= kPublicationCards)
      throw std::invalid_argument("invalid hierarchical BatchNorm card");
    return TrainingCollective(Kind::HierarchicalMoments, card);
  }

  /// Returns the reduction or broadcast protocol selected at construction.
  [[nodiscard]] constexpr Kind kind() const noexcept { return kind_; }

  /// Returns the moment destination index and throws for operations without a moment row.
  [[nodiscard]] constexpr int card() const {
    if (kind_ != Kind::HierarchicalMoments)
      throw std::logic_error("collective has no moment card");
    return card_;
  }

private:
  /// Binds an operation kind and optional card after factory selection.
  constexpr explicit TrainingCollective(Kind kind, int card = 0) : kind_(kind), card_(card) {}

  /// Controls submission and any required local exchange.
  Kind kind_;
  /// Card row used only by hierarchical normalization.
  int card_;
};

/// Divides one retained tensor into disjoint local contribution and representative result rows.
struct HierarchicalMomentRows final {
  /// Total rows required for local workers and publishing cards.
  static constexpr int count = kWorkersPerCard + kPublicationCards;
  /// Rejects packets incompatible with the expected number and layout of moment rows.
  static void require(const at::Tensor& packet);
  /// Returns a storage-sharing view of the leading per-worker contribution rows.
  [[nodiscard]] static at::Tensor workers(const at::Tensor& packet);
  /// Returns a storage-sharing view of the trailing per-card aggregate rows.
  [[nodiscard]] static at::Tensor cards(const at::Tensor& packet);
};
/// Identifies socket protocol transitions checked by both real peers and the fault-injection relay.
enum class CardPhase : std::uint32_t {
  /// The nonrepresentative has staged a chunk for addition.
  Contribution,
  /// The representative has queued consumption of the contribution.
  Consumed,
  /// The representative has staged a result chunk for its peer.
  Result,
  /// The peer has queued its copy of the result chunk.
  Released,
  /// The sending rank has synchronized its local exchange stream.
  Drained,
  /// Imported handles have been released and exported resources may be reclaimed after mutual
  /// acknowledgment.
  Closed
};

/// Identifies a socket turn precisely enough to reject stale epochs or incompatible chunk
/// operations.
struct CardTurn final {
  /// Monotonic submission number shared by all chunks of one operation.
  std::uint64_t epoch{};
  /// Full transferred tensor extent in bytes before chunking.
  std::uint64_t bytes{};
  /// Starting element index of this chunk in the flattened tensor.
  std::uint64_t offset{};
  /// Expected data, acknowledgment or shutdown transition.
  CardPhase phase{};
  /// Numeric ATen scalar type of the transferred tensor.
  std::int32_t dtype{};
  /// Indicates a root broadcast that skips local contribution addition.
  bool broadcast{};
  /// Indicates local reduction without a representative network operation.
  bool card_only{};
  /// Card index for hierarchical moment rows, or minus one for other operations.
  std::int32_t moment_card{-1};
  /// Requires every identity and layout field to agree with the expected peer turn.
  bool operator==(const CardTurn&) const = default;
};
}  // namespace mmltk::backend::models::rfdetr::detail

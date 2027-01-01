#pragma once
#include "backend/models/rfdetr/contract/execution_plan.h"
#include "frameworks/reflection/reflected_declarations.h"
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace mmltk::backend::models::rfdetr::detail {
/// Identifies a normalization layer and the width of each running-statistics vector.
struct NormalizationLayer final {
  /// Unique nonempty layer name limited to 1024 bytes.
  MMLTK_MAX_BYTES(1024U) std::string key;
  /// Positive mean and variance vector length in channels.
  std::int64_t channels{};
  /// Compares layer name and width for exact restart compatibility.
  bool operator==(const NormalizationLayer&) const = default;
};
MMLTK_REFLECT_FIELDS(NormalizationLayer)

/// Stores one global bank followed by optional card banks, each with per-layer ages, means and
/// variances.
struct NormalizationContinuation final {
  /// Serialization version checked before accepting saved normalization values.
  std::uint32_t version = 1;
  /// Epoch determining which statistics scope was active at capture.
  std::uint64_t epoch{};
  /// Selects per-card banks for an alternating card-scoped epoch.
  bool card_scope{};
  /// Device identifiers in persisted worker order, including paired ranks on one card.
  MMLTK_MAX_ITEMS(kMaximumTrainingDevices) std::vector<int> members;
  /// Up to 1024 ordered layer identities shared by all banks.
  MMLTK_MAX_ITEMS(1024U) std::vector<NormalizationLayer> layers;
  /// One nonnegative batch counter per bank and layer, limited to 3072 entries.
  MMLTK_MAX_ITEMS(3072U) std::vector<std::int64_t> batches;
  /// Flattened mean and variance vectors in bank and layer order, limited to 4194304 doubles.
  MMLTK_MAX_ITEMS(4194304U) std::vector<double> moments;
  /// Compares membership, layout, scope, counters and all running values.
  bool operator==(const NormalizationContinuation&) const = default;
};
MMLTK_REFLECT_FIELDS(NormalizationContinuation)

/// Relates interleaved transfer rows to separate archived moment and age arrays.
class NormalizationBankLayout final {
public:
  /// Locates one layer's means, variances and counter within a transfer row or stored bank.
  struct Layer final {
    /// Element offset of the first channel mean.
    std::size_t mean;
    /// Number of consecutive entries in each of the two moment vectors.
    std::size_t channels;
    /// Counter offset in the transfer row or separate archive age array.
    std::size_t age;

    /// Returns the first variance offset immediately after the means.
    [[nodiscard]] std::size_t variance() const noexcept { return mean + channels; }
  };

  /// Checks policy compatibility, unique names, channel widths and reflected storage bounds before
  /// assigning offsets.
  NormalizationBankLayout(TrainingNormalization, const TrainingWorkerRole&,
                          std::span<const NormalizationLayer>);

  /// Reports whether layers or additional scopes require persisted normalization state.
  [[nodiscard]] bool enabled() const noexcept { return banks_ > 1 || !layers_.empty(); }

  /// Selects card scope on even epochs when alternating card banks exist.
  [[nodiscard]] bool card_scope(std::uint64_t epoch) const noexcept;
  /// Returns one global transfer row or the number of local card rows.
  [[nodiscard]] int scopes(bool local) const noexcept;
  /// Maps global scope to zero and each valid card to its one-based bank, rejecting invalid cards.
  [[nodiscard]] std::size_t bank(bool local, int card) const;
  /// Double elements per transfer row including the interleaved counter for each layer.
  [[nodiscard]] std::int64_t row_width() const noexcept;
  /// Returns checked transfer offsets with each age immediately following its variances.
  [[nodiscard]] Layer transfer(std::size_t layer) const;
  /// Returns moment and counter offsets for a valid bank and ordered layer.
  [[nodiscard]] Layer stored(std::size_t bank, std::size_t layer) const;

  /// Visits every layer in order with its archive and transfer offsets for the supplied bank.
  template <class Visitor>
  void visit_bank(std::size_t bank, Visitor&& visitor) const {
    for (std::size_t i = 0; i < layers_.size(); ++i)
      visitor(i, stored(bank, i), transfer(i));
  }

  /// Checks version, membership, epoch, scope, storage lengths, nonnegative variance and
  /// representable batch ages.
  void validate(const NormalizationContinuation&, std::span<const int> members,
                std::uint64_t epoch) const;
  /// Validates all contributing rows before replacement and seeds every bank from the initial
  /// global row.
  void capture(NormalizationContinuation&, std::span<const double> rows) const;

private:
  /// Requires exact layer, counter and moment lengths for every stored scope.
  void require_storage(const NormalizationContinuation&) const;
  /// Base offsets in the global bank before adding per-bank or interleaved offsets.
  std::vector<Layer> layers_;
  /// Total scopes including the global bank and any alternating card banks.
  std::size_t banks_;
  /// Double elements per stored bank excluding counters.
  std::size_t width_{};
};
}  // namespace mmltk::backend::models::rfdetr::detail

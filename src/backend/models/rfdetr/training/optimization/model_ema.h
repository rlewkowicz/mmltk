#pragma once
#include <stop_token>
#include <span>
#include "backend/models/rfdetr/core/model.h"
#include <cstddef>
#include <cstdint>
#include <vector>
#include <torch/types.h>

namespace mmltk::backend::models::rfdetr {
/// Maintains detached exponential moving averages of live model parameters and supports temporary
/// weight selection.
class ModelEma final {
public:
  /// Carries a complete staged shadow inventory until it can be installed.
  struct ShadowCandidate {
    /// Owns replacement tensors in the averaging inventory's order, including frozen parameters
    /// supplied at construction.
    std::vector<torch::Tensor> tensors;
  };

  /// Retains parameter handles and initializes detached shadow copies with optional positive
  /// time-constant warmup.
  ModelEma(const std::vector<torch::Tensor>& model_params, double decay, double tau);
  /// Transfers averaging and backup storage. Finish any live selection before moving its owner.
  ModelEma(ModelEma&&) noexcept = default;
  /// Replaces the average by moving its state and parameter handles outside active selection.
  ModelEma& operator=(ModelEma&&) noexcept = default;
  /// Copies the first update then blends subsequent values, rejecting selection conflicts and
  /// counter exhaustion.
  void update();
  /// Allocates matching temporary parameter storage once for future weight selection.
  void reserve_selection();

  /// Reports the number of nonempty averaging updates completed, including restored progress.
  [[nodiscard]] int64_t completed_updates() const noexcept { return completed_updates_; }

  /// Checks the full finite floating CPU inventory against model tensors before device copies and
  /// honors cancellation.
  static void validate_cpu_shadow(const std::vector<torch::Tensor>& parameters,
                                  const std::vector<torch::Tensor>& cpu_shadow,
                                  std::stop_token stop = {});
  /// Restores independent device shadows after validating the CPU inventory and an incrementable
  /// update count.
  [[nodiscard]] static ModelEma from_cpu_shadow(const std::vector<torch::Tensor>& model_params,
                                                const std::vector<torch::Tensor>& cpu_shadow,
                                                double decay, double tau,
                                                int64_t completed_updates);

  /// Temporarily substitutes averaged parameters and restores the ordinary model state on exit.
  class Selection final {
  public:
    /// Borrows the owner, module and optional ordinary buffers through restoration and rejects
    /// nested selection.
    Selection(ModelEma&, NativeRfDetrModel&,
              std::span<const NormalizedModelStateEntry> ordinary = {});
    /// Copies supplied values into matching named module buffers without tracking gradients.
    void install_buffers(std::span<const NormalizedModelStateEntry>);
    /// Attempts restoration without throwing and leaves selection locked if restoration fails.
    ~Selection() noexcept;
    /// Prevents duplicate responsibility for restoring the live model.
    Selection(const Selection&) = delete;
    /// Prevents overwriting a pending weight restoration by assignment.
    Selection& operator=(const Selection&) = delete;
    /// Attempts restoration once and propagates the first failure, leaving updates blocked if
    /// buffers, parameters or mode could not be restored.
    void restore();

  private:
    /// Borrows the average owner until restoration starts.
    ModelEma* owner_;
    /// Borrows the module whose buffers and training mode may change during selection.
    NativeRfDetrModel* module_;
    /// Captures the module’s original training mode for restoration.
    bool training_;
    /// Borrows named ordinary buffer values to reinstall before restoring parameters.
    std::span<const NormalizedModelStateEntry> ordinary_;
  };

  /// Borrows the ordered shadow tensor inventory, whose contents can change on updates and
  /// replacement.
  [[nodiscard]] const std::vector<torch::Tensor>& shadow_params() const noexcept;
  /// Validates the complete device inventory and finiteness before cloning a replacement for an
  /// unselected owner.
  [[nodiscard]] ShadowCandidate stage_shadow_params(
      const std::vector<torch::Tensor>& shadow_params) const;
  /// Installs an already validated candidate by swapping tensors and rejects an active selection.
  void commit_shadow_params(ShadowCandidate candidate);
  /// Stages and installs matching finite device shadows without advancing the update count.
  void load_shadow_params(const std::vector<torch::Tensor>& shadow_params);
  /// Copies averaged weights over the common prefix of the supplied parameter list without gradient
  /// tracking.
  void copy_to(std::vector<torch::Tensor>& model_params) const;

private:
  /// Adopts prepared shadows and an already validated progress count for the live parameters.
  ModelEma(const std::vector<torch::Tensor>&, ShadowCandidate, double, double, int64_t);
  /// Sets the limiting coefficient retained from the previous average.
  double decay_;
  /// Controls exponential warmup in updates, with nonpositive values selecting constant decay.
  double tau_;
  /// Counts completed nonempty updates and determines the next blend coefficient.
  int64_t completed_updates_ = 0;
  /// Retains handles to live model weights in averaging order.
  std::vector<torch::Tensor> source_;
  /// Owns detached running parameter averages.
  std::vector<torch::Tensor> shadow_;
  /// Holds reusable copies of live parameters while averaged weights are installed.
  std::vector<torch::Tensor> backup_;
  /// Blocks updates and shadow replacement until selection restores the model successfully.
  bool selected_ = false;
};
}  // namespace mmltk::backend::models::rfdetr

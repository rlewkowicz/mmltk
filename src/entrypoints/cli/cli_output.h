#pragma once
#include <cstddef>
#include <cstdio>
#include "spdmon/spdmon.hpp"
#include "backend/data/compiler/dataset_compiler.h"
#include "backend/data/compiler/dataset_compile_progress.h"
#include <string_view>

/// Native command dispatch, argument binding, progress reporting and process cancellation.
namespace mmltk::entrypoints::cli {

/// Recognize the two standalone help flags before parsing required arguments.
[[nodiscard]] constexpr bool help_token(std::string_view token) noexcept {
  return token == "--help" || token == "-h";
}

/// Translate compiler snapshots into updates on a borrowed progress bar. Tensor13 can share a bar
/// across the training and validation splits.
class CompileProgressOutput final {
public:
  /// Control which track text the bar sees when the completed count advances.
  enum class Order {
    /// Advance the counter before replacing the track text.
    CountsFirst,
    /// Install the current track text before advancing the counter.
    TracksFirst
  };

  /// Start telemetry for the planned image count. The bar must outlive this observer.
  CompileProgressOutput(spdmon::ProgressBar& bar, std::size_t images, Order order)
      : bar_(bar),
        order_(order),
        telemetry_(images, {.context = this,
                            .report = [](void* context,
                                         const backend::data::CompileProgress& progress) noexcept {
                              static_cast<CompileProgressOutput*>(context)->update(progress);
                            }}) {}

  /// Borrow the telemetry instance until compilation finishes.
  [[nodiscard]] backend::data::CompileTelemetry& telemetry() noexcept { return telemetry_; }

private:
  /// Apply total revisions and positive count deltas, refreshing tracks even when progress stalls.
  void update(const backend::data::CompileProgress& progress) {
    if (total_ != progress.total) {
      total_ = progress.total;
      bar_.set_total(total_);
    }
    const auto tracks = [&] {
      bar_.set_postfix(backend::data::format_dataset_compile_tracks(progress.tracks));
    };
    if (order_ == Order::TracksFirst)
      tracks();
    if (progress.done > completed_) {
      bar_.add(progress.done - completed_);
      completed_ = progress.done;
    }
    if (order_ == Order::CountsFirst)
      tracks();
  }

  /// Caller-owned display used by telemetry callbacks.
  spdmon::ProgressBar& bar_;
  /// When to refresh the track text relative to advancing the bar.
  Order order_;
  /// Highest completed count already applied to the bar.
  std::size_t completed_{};
  /// Last reported total used to suppress redundant size changes.
  std::size_t total_{};
  /// Deliver snapshots to this instance while the borrowed bar is still available.
  backend::data::CompileTelemetry telemetry_;
};

/// Append one indented name and summary to the command list on stdout.
inline void print_command_help_line(const std::string_view name,
                                    const std::string_view description) noexcept {
  std::fprintf(stdout, "\n  %.*s  %.*s", static_cast<int>(name.size()), name.data(),
               static_cast<int>(description.size()), description.data());
}
}  // namespace mmltk::entrypoints::cli

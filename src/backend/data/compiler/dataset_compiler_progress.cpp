#include "pch_std.h"
#include "detail/dataset_compiler_internal.h"
#include "dataset_compiler.h"

namespace mmltk::backend::data::compiler_internal {
ProgressCounter::ProgressCounter(CompileTelemetry* telemetry, Stage stage) noexcept
    : telemetry_(telemetry),
      stage_(telemetry ? (stage == Stage::kLabels ? &telemetry->labels_ : &telemetry->pixels_)
                       : nullptr) {
}

void ProgressCounter::add_completed(size_t count) noexcept {
  if (!stage_)
    return;
  const auto done = stage_->done.fetch_add(count, std::memory_order_relaxed) + count;
  telemetry_->publish_counter(done == telemetry_->num_images_.load(std::memory_order_relaxed));
}

ProgressBatch::ProgressBatch(ProgressCounter* counter) noexcept
    : counter_(counter && counter->stage_ ? counter : nullptr) {
  if (counter_)
    counter_->stage_->active_workers.fetch_add(1U, std::memory_order_relaxed);
}

ProgressBatch::~ProgressBatch() {
  if (counter_)
    counter_->stage_->active_workers.fetch_sub(1U, std::memory_order_relaxed);
}

void ProgressBatch::increment() noexcept {
  if (counter_ != nullptr)
    counter_->add_completed(1);
}
}  // namespace mmltk::backend::data::compiler_internal

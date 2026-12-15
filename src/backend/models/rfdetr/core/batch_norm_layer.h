#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace mmltk::backend::models::rfdetr::detail {
class SynchronizedBatchNormImpl;
struct BatchNormLayer final {
 std::string name;
 // Borrowed from the model that supplied this inventory.
 SynchronizedBatchNormImpl* module;
};
enum class BatchNormBuffer : std::uint8_t { None, Mean, Variance, Batches };
[[nodiscard]] BatchNormBuffer batch_norm_buffer(std::span<const BatchNormLayer>, std::string_view key);
// The parallel-lane guard also rejects unrecognized names containing a running field.
[[nodiscard]] bool contains_batch_norm_field(std::string_view key);
}  // namespace mmltk::backend::models::rfdetr::detail

#pragma once
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <type_traits>
#include <vector>

namespace mmltk::backend::models::rfdetr {
/// Distinguishes registered model parameters from persistent state buffers during traversal.
enum class ModelTensorKind : std::uint8_t {
  /// Selects named weights registered as model parameters.
  Parameter,
  /// Selects registered nonparameter tensors such as running statistics.
  Buffer
};

/// Keeps named parameter and buffer collections distinct while supporting joint visitation. Keep
/// both inventories alive throughout paired lookup.
template <class Parameters, class Buffers = Parameters>
struct ModelTensors final {
  /// Contains the model’s named parameter handles in registration order.
  Parameters parameters;
  /// Contains the corresponding named buffers in their own registration order.
  Buffers buffers;

  /// Counts entries across both tensor collections.
  [[nodiscard]] std::size_t size() const { return parameters.size() + buffers.size(); }

  /// Borrows the requested collection when both groups have the same representation.
  template <class Self>
  [[nodiscard]] auto& entries(this Self& self, ModelTensorKind kind)
    requires std::same_as<Parameters, Buffers>
  {
    return kind == ModelTensorKind::Parameter ? self.parameters : self.buffers;
  }

  /// Searches parameters before buffers and returns a borrowed pointer or null on a miss.
  template <class Self, class Key>
  [[nodiscard]] auto* find(this Self&& self, const Key& name)
    requires std::is_lvalue_reference_v<Self> &&
             std::is_pointer_v<decltype(self.parameters.find(name))> &&
             std::same_as<decltype(self.parameters.find(name)), decltype(self.buffers.find(name))>
  {
    if (auto* value = self.parameters.find(name))
      return value;
    return self.buffers.find(name);
  }

  /// Visits each named parameter then each buffer with its registration kind and tensor reference.
  template <class Self, class Visitor>
  void visit(this Self&& self, Visitor&& visitor) {
    const auto visit_group = [&](ModelTensorKind kind, auto& items) {
      for (auto&& item : items) {
        if constexpr (requires { item.key(); })
          visitor(kind, item.key(), item.value());
        else
          visitor(kind, item.name, item.value);
      }
    };
    visit_group(ModelTensorKind::Parameter, self.parameters);
    visit_group(ModelTensorKind::Buffer, self.buffers);
  }

  /// Collects detached named entries with an optional tensor transform, sharing original storage by
  /// default.
  template <class Entry, class Transform = std::identity>
  [[nodiscard]] std::vector<Entry> collect_detached(Transform transform = {}) const {
    std::vector<Entry> result;
    result.reserve(size());
    visit([&](ModelTensorKind, const auto& name, const auto& value) {
      result.push_back({name, transform(value.detach())});
    });
    return result;
  }
};

/// Snapshots recursive named parameter and buffer handles without cloning tensor data.
template <class Model>
[[nodiscard]] auto model_tensors(Model& model) {
  return ModelTensors{model.named_parameters(true), model.named_buffers(true)};
}
}  // namespace mmltk::backend::models::rfdetr

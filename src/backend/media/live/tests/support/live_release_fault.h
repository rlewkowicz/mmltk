#pragma once
#include <cuda_runtime_api.h>
#include <array>
#include <cstddef>

namespace mmltk::backend::media::live::test_support {
// The owner thread releases a particular physical identity. Other handles
// still go through CUDA, and subsequent attempts on the failed handle count.
class LiveReleaseFault final {
public:
  enum class Operation {
    Event,
    Stream,
    Allocation
  };
  static constexpr auto failure = cudaErrorInvalidResourceHandle;

  explicit LiveReleaseFault(Operation selected, void* identity = nullptr)
      : selected_(selected), identity_(identity) {
    active_ = this;
  }

  ~LiveReleaseFault() { active_ = nullptr; }

  LiveReleaseFault(const LiveReleaseFault&) = delete;
  LiveReleaseFault& operator=(const LiveReleaseFault&) = delete;

  static bool refuse(Operation operation, void* identity) {
    auto* fault = active_;
    if (!fault)
      return false;
    ++fault->calls_[static_cast<std::size_t>(operation)];
    if (operation != fault->selected_)
      return false;
    if (!fault->identity_)
      fault->identity_ = identity;
    if (identity != fault->identity_)
      return false;
    ++fault->attempts_;
    return true;
  }

  [[nodiscard]] unsigned calls(Operation operation) const {
    return calls_[static_cast<std::size_t>(operation)];
  }

  [[nodiscard]] unsigned attempts() const { return attempts_; }

  [[nodiscard]] void* identity() const { return identity_; }

private:
  static inline thread_local LiveReleaseFault* active_{};
  Operation selected_;
  std::array<unsigned, 3> calls_{};
  unsigned attempts_{};
  void* identity_{};
};
}  // namespace mmltk::backend::media::live::test_support

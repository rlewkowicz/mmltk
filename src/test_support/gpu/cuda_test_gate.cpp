#include "cuda_test_gate.h"
#include "test_support/async/async_test_utils.hpp"
#include <memory>

namespace mmltk::testsupport {
// Each accepted callback owns a receipt even if its stream fails to drain.
cudaError_t launch_test_gate(cudaStream_t stream, const TestGate& gate) {
  auto receipt = std::make_unique<TestGate::Receipt>(gate.receipt());
  const auto status = cudaLaunchHostFunc(
      stream,
      [](void* value) {
        std::unique_ptr<TestGate::Receipt> hold(static_cast<TestGate::Receipt*>(value));
        hold->ArriveAndWait();
      },
      receipt.get());
  if (status == cudaSuccess)
    static_cast<void>(receipt.release());
  return status;
}
}  // namespace mmltk::testsupport

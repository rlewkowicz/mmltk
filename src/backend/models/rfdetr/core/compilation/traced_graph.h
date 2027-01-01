#pragma once
#include <ATen/core/ivalue.h>
#include <c10/core/DeviceType.h>
#include <memory>
#include <vector>

namespace torch::jit {
struct Graph;
/// Identifies the TorchScript owner of recorded state and the installed forward method.
struct Module;
/// Provides the TorchScript function namespace used to register a captured forward.
struct CompilationUnit;
}  // namespace torch::jit

namespace mmltk::backend::models::rfdetr::detail {
/// Installs a recorded method without a second autocast rewrite and selects simple execution for
/// reduced precision.
void install_recorded_forward(torch::jit::Module& module,
                              torch::jit::CompilationUnit& compilation_unit,
                              const std::shared_ptr<torch::jit::Graph>& graph);
/// Executes recorded conversions with ambient device autocast suppressed for the call.
c10::IValue run_recorded_forward(torch::jit::Module& module, std::vector<c10::IValue> inputs,
                                 c10::DeviceType device);
}  // namespace mmltk::backend::models::rfdetr::detail

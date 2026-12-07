#pragma once
#include <ATen/core/ivalue.h>
#include <c10/core/DeviceType.h>
#include <torch/csrc/jit/ir/scope.h>
#include <memory>
#include <unordered_map>
#include <vector>
namespace torch::nn { class Module; }
namespace torch::jit {
struct Graph;
struct Module;
struct CompilationUnit;
}  // namespace torch::jit
namespace mmltk::backend::models::rfdetr::detail {
// Exists only during the owned export forward. Module addresses resolve to the
// original registered paths, including ModuleList indices and shared heads.
class ExportTraceModules final {
public:
 explicit ExportTraceModules(const torch::nn::Module& root);
 ~ExportTraceModules();
 ExportTraceModules(const ExportTraceModules&) = delete;
 ExportTraceModules& operator=(const ExportTraceModules&) = delete;
private:
 friend class ExportModuleScope;
 static thread_local ExportTraceModules* active_;
 torch::jit::Graph* graph_;
 std::unordered_map<const torch::nn::Module*, torch::jit::ScopePtr> origins_;
 ExportTraceModules* previous_;
};
class ExportModuleScope final {
public:
 explicit ExportModuleScope(const torch::nn::Module& module) : trace_(ExportTraceModules::active_) {
  if (trace_) enter(module);
 }
 ~ExportModuleScope() { if (trace_) leave(); }
 ExportModuleScope(const ExportModuleScope&) = delete;
 ExportModuleScope& operator=(const ExportModuleScope&) = delete;
private:
 void enter(const torch::nn::Module& module);
 void leave() noexcept;
 ExportTraceModules* trace_;
 torch::jit::ScopePtr previous_;
};
void install_recorded_forward(torch::jit::Module& module, torch::jit::CompilationUnit& compilation_unit, const std::shared_ptr<torch::jit::Graph>& graph);
c10::IValue run_recorded_forward(torch::jit::Module& module, std::vector<c10::IValue> inputs, c10::DeviceType device);
}  // namespace mmltk::backend::models::rfdetr::detail

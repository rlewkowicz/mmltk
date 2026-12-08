#pragma once
#include <torch/csrc/jit/ir/scope.h>
#include <unordered_map>
namespace torch::nn {
class Module;
}
namespace torch::jit {
struct Graph;
}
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
 ~ExportModuleScope() {
  if (trace_) leave();
 }
 ExportModuleScope(const ExportModuleScope&) = delete;
 ExportModuleScope& operator=(const ExportModuleScope&) = delete;

private:
 void enter(const torch::nn::Module& module);
 void leave() noexcept;
 ExportTraceModules* trace_;
 torch::jit::ScopePtr previous_;
};
}  // namespace mmltk::backend::models::rfdetr::detail

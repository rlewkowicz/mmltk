#pragma once
#include <torch/csrc/jit/ir/scope.h>
#include <unordered_map>

namespace torch::nn {
class Module;
}

/// Torch graph and scope declarations used during model export.
namespace torch::jit {
/// Borrowed graph receiving the module scope of traced operations.
struct Graph;
}  // namespace torch::jit

namespace mmltk::backend::models::rfdetr::detail {
/// Associates registered Torch modules with graph scopes during one thread’s active export.
class ExportTraceModules final {
public:
  /// Require an active trace and register the root model’s named submodules.
  explicit ExportTraceModules(const torch::nn::Module& root);
  /// Restore the previously active module registry for this thread.
  ~ExportTraceModules();
  /// Prevent copying a registry linked into the active trace.
  ExportTraceModules(const ExportTraceModules&) = delete;
  /// Keep active registry ownership fixed for its lexical lifetime.
  ExportTraceModules& operator=(const ExportTraceModules&) = delete;

private:
  friend class ExportModuleScope;
  /// Current thread’s innermost module-to-scope registry.
  static thread_local ExportTraceModules* active_;
  /// Active tracer graph borrowed until this registry unwinds.
  torch::jit::Graph* graph_;
  /// Graph scopes indexed by the original module addresses.
  std::unordered_map<const torch::nn::Module*, torch::jit::ScopePtr> origins_;
  /// Enclosing registry reinstated when nested tracing ends.
  ExportTraceModules* previous_;
};

/// Temporarily attributes traced operations to the module performing them.
class ExportModuleScope final {
public:
  /// Enter the module’s export scope when a registry is active.
  explicit ExportModuleScope(const torch::nn::Module& module)
      : trace_(ExportTraceModules::active_) {
    if (trace_)
      enter(module);
  }

  /// Restore the enclosing graph scope on every exit.
  ~ExportModuleScope() {
    if (trace_)
      leave();
  }

  /// Keep each graph scope paired with a single restoration.
  ExportModuleScope(const ExportModuleScope&) = delete;
  /// Disallow replacing a scope while restoration remains pending.
  ExportModuleScope& operator=(const ExportModuleScope&) = delete;

private:
  /// Save the current scope and select the module’s origin or graph root.
  void enter(const torch::nn::Module& module);
  /// Reinstate the saved trace scope without throwing.
  void leave() noexcept;
  /// Registry borrowed from the enclosing export, null outside tracing.
  ExportTraceModules* trace_;
  /// Scope saved on entry for restoration at destruction.
  torch::jit::ScopePtr previous_;
};
}  // namespace mmltk::backend::models::rfdetr::detail

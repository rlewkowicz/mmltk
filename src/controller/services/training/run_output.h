#pragma once
#include <filesystem>
#include "controller/contracts/workflow/workflow_output.h"
#include <string_view>

namespace mmltk::controller::services {
/// Reserve a numbered child or an explicitly permitted empty root with an exclusive filesystem
/// claim that survives process exit. Create each numbered child atomically.
[[nodiscard]] std::filesystem::path reserve_run_output(const std::filesystem::path& root,
                                                       bool use_empty_root = false,
                                                       std::string_view prefix = "run");
/// Reserve workflow output using a fresh numbered destination for automatic selection.
[[nodiscard]] std::filesystem::path reserve_run_output(const contracts::WorkflowOutputSelection&,
                                                       contracts::FeatureId);
/// Rebase a nonempty report filename under the reserved run directory.
void relocate_run_report(const std::filesystem::path& directory, std::filesystem::path& report);
}  // namespace mmltk::controller::services

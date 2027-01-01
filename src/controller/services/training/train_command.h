#pragma once
#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "controller/services/artifact_store.h"

namespace mmltk::controller::services {
/// Allow ranks 30 seconds to drain GPU imports or atomic writes before outer group escalation.
inline constexpr std::chrono::seconds kTrainRankStopGrace{30};
/// Serialize the effective training request into the CLI argument vector, using the fallback preset
/// only when the request lacks one.
std::vector<std::string> build_train_command_arguments(
    const mmltk::backend::models::rfdetr::TrainRequest& request,
    std::string_view fallback_preset_name = {});
/// Acquire or verify scratch encoder weights before launch, requiring distributed workers to
/// receive a resolved path.
void prepare_train_encoder(mmltk::backend::models::rfdetr::TrainRequest&, const ArtifactStore&,
                           const ArtifactCancellationToken&);
/// Find the neighboring mmltk executable or throw when it is absent.
std::filesystem::path resolve_sibling_mmltk_cli(const std::filesystem::path& executable_path);
}  // namespace mmltk::controller::services

module;
#include <cstddef>
#include <filesystem>
#include <memory>
#include <stop_token>
#include "backend/data/loading/dataset_loader.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
/// Exports compiled source opening and loader construction for RF-DETR inference.
export module mmltk.backend.models.rfdetr.inference.loader;

/// Connects prediction requests to sequential dataset access and device execution.
export namespace mmltk::backend::models::rfdetr::inference_detail {
/// Opens a shared immutable compiled dataset for sequential prediction.
[[nodiscard]] std::shared_ptr<const mmltk::backend::data::CompiledDataset> open_source(
    const std::filesystem::path& path);
/// Builds an unshuffled loader without annotations, requiring a source and a positive prefetch
/// factor representable as an int.
[[nodiscard]] std::shared_ptr<mmltk::backend::data::DatasetLoader> make_loader(
    std::shared_ptr<const mmltk::backend::data::CompiledDataset> source,
    const PredictRequest& request, std::size_t effective_batch_size, std::size_t prefetch_factor,
    const mmltk::frameworks::gpu::DeviceExecution& execution,
    std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement = {},
    std::stop_token stop = {});
}  // namespace mmltk::backend::models::rfdetr::inference_detail

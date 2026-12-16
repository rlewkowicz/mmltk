module;
#include <cstddef>
#include <filesystem>
#include <memory>
#include <stop_token>
#include "src/backend/data/loading/dataset_loader.h"
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
export module mmltk.backend.models.rfdetr.inference.loader;
export namespace mmltk::backend::models::rfdetr::inference_detail {
[[nodiscard]] std::shared_ptr<const mmltk::backend::data::CompiledDataset> open_source(const std::filesystem::path& path);
[[nodiscard]] std::shared_ptr<mmltk::backend::data::DatasetLoader> make_loader(std::shared_ptr<const mmltk::backend::data::CompiledDataset> source, const PredictRequest& request,
 std::size_t effective_batch_size, std::size_t prefetch_factor, const mmltk::frameworks::gpu::DeviceExecution& execution,
 std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement = {}, std::stop_token stop = {});
}  // namespace mmltk::backend::models::rfdetr::inference_detail

module;
#include <algorithm>
#include <filesystem>
#include <limits>
#include <memory>
#include <stop_token>
#include <stdexcept>
#include <utility>
#include "backend/data/loading/dataset_loader.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
module mmltk.backend.models.rfdetr.inference.loader;

namespace mmltk::backend::models::rfdetr::inference_detail {
std::shared_ptr<const mmltk::backend::data::CompiledDataset> open_source(
    const std::filesystem::path& path) {
  /// Dataset implementation opened with sequential access for inference.
  using mmltk::backend::data::CompiledDataset;
  return std::make_shared<const CompiledDataset>(
      CompiledDataset::open(path, CompiledDataset::AccessPattern::Sequential));
}

std::shared_ptr<mmltk::backend::data::DatasetLoader> make_loader(
    std::shared_ptr<const mmltk::backend::data::CompiledDataset> source,
    const PredictRequest& request, const std::size_t effective_batch_size,
    const std::size_t prefetch_factor, const mmltk::frameworks::gpu::DeviceExecution& execution,
    std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement,
    std::stop_token stop) {
  if (!source || prefetch_factor == 0 ||
      prefetch_factor > static_cast<std::size_t>(std::numeric_limits<int>::max()))
    throw std::invalid_argument("invalid RF-DETR inference loader setup");
  const std::size_t population = source->header().num_images;
  mmltk::backend::data::DatasetLoader::Config config;
  config.source = std::move(source);
  config.batch_size = effective_batch_size;
  config.shuffle = false;
  config.device_id = request.device_id;
  config.loading = request;
  config.stop = stop;
  config.cpu_affinity = request.cpu_affinity;
  config.execution = execution;
  config.prefetch_factor = static_cast<int>(prefetch_factor);
  config.gather_workers = request.workers;
  config.limit_images =
      request.limit_images ? std::min(population, request.limit_images) : population;
  config.stage_annotations = false;
  return std::make_shared<mmltk::backend::data::DatasetLoader>(config, std::move(retirement));
}
}  // namespace mmltk::backend::models::rfdetr::inference_detail

#pragma once
#include "src/backend/data/loading/data_loading_options.h"
#include <cstddef>
#include <cstdint>
#include <span>
#include <cuda_runtime_api.h>
#include <memory>
#include <string>
#include <stdexcept>
#include <optional>
#include <stop_token>
#include "src/frameworks/gpu/cuda/device_execution.h"
#include "src/backend/data/compiled/compiled_dataset.h"
#include "src/common/concurrency/worker_pool.h"
#include "src/backend/imaging/resample/image_resize.h"
namespace mmltk::frameworks::gpu {
class TerminalCudaRetirementOwner;
}
namespace mmltk::backend::data {
class CompiledSourceReader;
struct DatasetIndexSchedule;
struct Batch {
 std::span<const std::uint64_t> draw_keys{};
 std::uint64_t microbatch_key = 0;
 size_t num_images = 0;
 const float* device_images = nullptr;
 // Ranged batches borrow the issuer, not a speculative pointer. A materialized
 // contiguous alias is supplied only for one bounded legacy writer.
 CompiledSourceReader* ranges = nullptr;
 const CompiledDataset* source = nullptr;
 [[nodiscard]] bool has_images() const noexcept { return device_images || (ranges && owner && image_indices); }
 const ImageAnnotations* annotation_views = nullptr;
 const uint32_t* image_indices = nullptr;
 size_t slot_index = 0;
 uint64_t lease_id = 0;
 const void* owner = nullptr;
 std::weak_ptr<const void> image_custody{};
 std::size_t image_capacity_bytes = 0;
 std::shared_ptr<const catalog::ClassCatalog> annotation_catalog{};
 std::stop_token stop{};
 [[nodiscard]] std::shared_ptr<const catalog::ClassCatalog> class_catalog() const noexcept { return annotation_catalog ? annotation_catalog : source ? source->class_catalog() : nullptr; }
 [[nodiscard]] ImageAnnotations annotations(std::size_t image) const {
  if (image >= num_images) throw std::out_of_range("batch annotation image");
  if (annotation_views) return annotation_views[image];
  if (!source || !image_indices) throw std::logic_error("batch annotation source unavailable");
  return source->annotations(image_indices[image]);
 }
};
class DatasetLoader {
public:
 struct Config {
  std::string compiled_path{};
  std::shared_ptr<const CompiledDataset> source{};
  std::shared_ptr<mmltk::common::concurrency::WorkerPool> reader_pool{};
  size_t batch_size = 32;
  bool shuffle = true;
  uint64_t seed = 42;
  int device_id = 0;
  int prefetch_factor = 6;
  // CPU ceiling for useful bounded chunks across slots; zero uses prefetch_factor.
  int gather_workers = 0;
  std::string cpu_affinity{};
  uint32_t batch_shard_rank = 0;
  uint32_t batch_shard_count = 1;
  bool drop_last = false;
  // Bound the ordered epoch prefix before scheduling physical reads; zero consumes the full schedule.
  std::size_t limit_images = 0;
  bool stage_annotations = true;
  DataLoadingOptions loading{};
  std::stop_token stop{};
  unsigned operation_rank{};
  std::optional<mmltk::frameworks::gpu::DeviceExecution> execution{};
  bool compatible_shards = false;
 };
 explicit DatasetLoader(const Config& config, std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement = {}, decltype(&cudaEventRecord) record_consumer = &cudaEventRecord);
 ~DatasetLoader();
 DatasetLoader(const DatasetLoader&) = delete;
 DatasetLoader& operator=(const DatasetLoader&) = delete;
 void begin_epoch();
 void begin_epoch(std::shared_ptr<const DatasetIndexSchedule>, std::size_t resume_offset = 0);
 bool next_batch(Batch& out);
 // Cancellation only wakes acquisition; joining and checked-out custody remain with the owner.
 bool next_batch(Batch& out, std::stop_token);
 // Immutable scheduled annotation view. It has no pixel storage or lease and
 // cannot be passed to image handoff/release APIs. The schedule must outlive it.
 [[nodiscard]] Batch describe_batch(const DatasetIndexSchedule&, std::size_t microbatch, std::size_t global_batch, std::size_t begin, std::size_t count) const;
 // Optional CPU pixels for this checked-out lease; valid until release_batch.
 // Contiguous images alias the source. Scattered GDR images gather once here.
 [[nodiscard]] std::span<const float> host_images(const Batch& batch);
 void wait_batch(const Batch& batch);
 void handoff_batch(const Batch& batch, void* consumer_stream);
 void release_batch(const Batch& batch);
 void release_batch(const Batch& batch, void* consumer_stream);
 void synchronize();
 // Stop/join CPU workers without releasing checked-out GPU storage. Idempotent.
 void stop_workers();
 [[nodiscard]] size_t num_images() const;
 [[nodiscard]] size_t num_batches() const;
 // Images in this rank's admitted batches, including its actual tail.
 [[nodiscard]] size_t admitted_images() const noexcept;
 [[nodiscard]] uint32_t image_width() const;
 [[nodiscard]] uint32_t image_height() const;
 [[nodiscard]] uint32_t num_classes() const;
 [[nodiscard]] uint32_t max_instances_per_image() const;
 [[nodiscard]] const std::shared_ptr<const catalog::ClassCatalog>& class_catalog() const noexcept;
 [[nodiscard]] const std::shared_ptr<const CompiledDataset>& compiled_source() const noexcept;
 [[nodiscard]] const char* class_name(uint32_t id) const;
 [[nodiscard]] size_t image_stride() const;
 [[nodiscard]] CompiledSourceReader& reader() const;
 [[nodiscard]] size_t num_label_instances() const;
 [[nodiscard]] size_t num_rle_pairs() const;
 [[nodiscard]] bool masks_available() const;
 [[nodiscard]] ImageAnnotations annotations(std::uint32_t slot) const;
 [[nodiscard]] const float* image_pixels(std::uint32_t slot) const;
 [[nodiscard]] auto eligible_slots() const { return compiled_source()->eligible_slots(); }
 [[nodiscard]] bool eligible(std::uint32_t slot) const { return compiled_source()->eligible(slot); }
 [[nodiscard]] mmltk::backend::imaging::resample::ImageResizeMode resize_mode() const;
 [[nodiscard]] const ImageEntry& image_entry(std::uint32_t index) const;
 [[nodiscard]] mmltk::backend::imaging::resample::ImageResizeGeometry geometry(std::uint32_t index) const;

private:
 struct Impl;
 std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::data

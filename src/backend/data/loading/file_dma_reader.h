#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include "src/backend/data/compiled/compiled_object_manifest.h"
#include "src/backend/data/compiled/compiled_tensor_format.h"
#include "src/backend/data/loading/compiled_transfer.h"
#include "src/frameworks/gpu/memory/device_dma_pool.h"
#include "src/frameworks/gpu/memory/dma_capability.h"
namespace mmltk::backend::data {
struct TensorFragment final {
 std::uint32_t draw{}, relative{};
 tensor::Sample sample{};
 tensor::Payload payload{};
 frameworks::gpu::DeviceDmaPool::Lease lease;
};
// Owned by one physical I/O worker, inside its DeviceDmaSession. Each call
// consumes a prefix of ordered draws. On slot pressure retain the suffix and
// resume from the consumer queue's completion event. Consumer leases must
// reserve TrySubmitDeferred before exposing pointers to a terminal stream.
class FileDmaReader final {
public:
 static constexpr char application_consumer[] = "compiled-cuda-ranges-v1";
 FileDmaReader(std::shared_ptr<const tensor::Object>, frameworks::gpu::DeviceDmaPool&, std::string consumers, DiskQueue = {});
 ~FileDmaReader();
 FileDmaReader(const FileDmaReader&) = delete;
 FileDmaReader& operator=(const FileDmaReader&) = delete;
 [[nodiscard]] DiskResources resources() const noexcept;
 [[nodiscard]] const frameworks::gpu::DmaCapability& capability() const noexcept;
 // Probe consumes cold grants through digest and physical release. It never
 // exports source pointers and never enables application reads on its own.
 [[nodiscard]] TensorRead probe(std::span<const TensorDraw>, std::stop_token = {});
 // Qualify the CUDA range reader on each physical endpoint of this split.
 // Raw registrations require the enrolled partition and an exact generation
 // pin. Optional unlock evidence still requires independent boot authority.
 void qualify(std::stop_token = {});
 // Completion and GPU visibility publish the retained immutable source.
 // DiskQueue::verify_payload adds explicit per-read integrity validation.
 [[nodiscard]] TensorRead read(std::span<const TensorDraw>, std::span<TensorFragment>, std::stop_token = {});

private:
 friend class CompiledSourceReader;
 struct SourceCapacity final : std::invalid_argument {
  SourceCapacity() : std::invalid_argument("compiled working set exceeds available source windows") {}
 };
 [[nodiscard]] static const tensor::Extent& extent(const tensor::Selection& selected, tensor::Payload payload) {
  switch (payload) {
   case tensor::Payload::Image: return selected.image;
   case tensor::Payload::Numeric: return selected.targets;
   case tensor::Payload::Semantics: return selected.semantics;
  }
  throw std::invalid_argument("unknown tensor payload");
 }
 void require_admitted() const;
 [[nodiscard]] TensorRead read_group(std::span<const TensorDraw>, std::span<TensorFragment>, std::stop_token);
 struct State;
 std::unique_ptr<State> state_;
};
}  // namespace mmltk::backend::data

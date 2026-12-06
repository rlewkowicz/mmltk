#pragma once
#include "image_assist.h"
#include "src/backend/data/mask_run.h"
#include <memory>
#include <optional>
#include <span>
#include <vector>
namespace mmltk::backend::data { struct SampleGeometry; }
namespace mmltk::backend::imaging::raster {
// One serialized GPU preparation/encoding slot. RGB remains pinned until the next Prepare.
// Masks are projected directly from device support and only occupied words are downloaded.
class TrainingSampleImage final {
public:
 explicit TrainingSampleImage(frameworks::gpu::DeviceContext,std::size_t worker_index=0);
 [[nodiscard]] static std::size_t WorkspaceBytes(const data::SampleGeometry&);
 static constexpr std::size_t maximum_mask_runs=1048576;
 ~TrainingSampleImage();
 TrainingSampleImage(const TrainingSampleImage&)=delete;
 TrainingSampleImage& operator=(const TrainingSampleImage&)=delete;
 struct Read {
  std::span<const std::uint8_t> rgb;
  std::vector<std::optional<std::vector<data::RLEPair>>> masks;
 };
 [[nodiscard]] Read Prepare(AssistImage,const data::SampleGeometry&,std::span<const AssistInstance> masks={},AssistLease mask_custody={});
private:
 struct Impl;
 std::shared_ptr<Impl> impl_;
};
}

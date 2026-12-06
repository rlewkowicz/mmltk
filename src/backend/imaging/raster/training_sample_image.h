#pragma once
#include "image_assist.h"
#include "src/backend/data/mask_run.h"
#include <memory>
#include <optional>
#include <span>
#include <vector>
namespace mmltk::backend::data {
struct SampleGeometry;
}
namespace mmltk::backend::imaging::raster {
// One serialized GPU preparation/encoding slot. RGB remains pinned until the next Prepare.
// Masks are projected directly from device support and only occupied words are downloaded.
class TrainingSampleImage final {
public:
 explicit TrainingSampleImage(frameworks::gpu::DeviceContext, std::size_t worker_index = 0);
 [[nodiscard]] static std::size_t MaskWorkspaceBytes(const data::SampleGeometry&);
 [[nodiscard]] static std::size_t WorkspaceBytes(const data::SampleGeometry&);
 static constexpr std::size_t maximum_mask_runs = 1048576;
 ~TrainingSampleImage();
 TrainingSampleImage(const TrainingSampleImage&) = delete;
 TrainingSampleImage& operator=(const TrainingSampleImage&) = delete;
 using Masks = std::vector<std::optional<std::vector<data::RLEPair>>>;
 struct Read {
  std::span<const std::uint8_t> rgb;
  Masks masks;
 };
 [[nodiscard]] Read Prepare(AssistImage, const data::SampleGeometry&, std::span<const AssistInstance> masks = {}, AssistLease mask_custody = {});
 // Project only candidate support on the captured device, with an aggregate bound.
 [[nodiscard]] Masks PrepareMasks(AssistImage, const data::SampleGeometry&, std::span<const AssistInstance>, AssistLease mask_custody, std::size_t maximum_runs);

private:
 [[nodiscard]] Read Prepare(AssistImage, const data::SampleGeometry&, std::span<const AssistInstance>, AssistLease, bool rgb, std::size_t maximum_runs);
 struct Impl;
 std::shared_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::imaging::raster

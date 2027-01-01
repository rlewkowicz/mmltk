#include "image_source_binding.h"
#include "image_pixel_history.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "frameworks/gpu/memory/dma_backing.h"

namespace mmltk::frameworks::gpu {
DeviceDmaPool* ImageSourceBinding::pool() const noexcept {
  return read ? read->owner : preimage ? preimage->pool : nullptr;
}

std::uint32_t ImageSourceBinding::extent_bytes() const noexcept {
  return read       ? read->lease.grant().request.key.useful_bytes
         : preimage ? preimage->original.request.key.useful_bytes
                    : 0;
}

namespace {
/// Express a nested view's origin and dimensions relative to its root crop.
ImageRegion relative_crop(const SourceImageView& root, const SourceImageView& view) noexcept {
  return {view.shape.origin_x - root.shape.origin_x, view.shape.origin_y - root.shape.origin_y,
          view.shape.width, view.shape.height};
}
}  // namespace

ImagePlaneView ImageSourceBinding::clean() const noexcept {
  if (bool(read) == bool(preimage) || !convert || (read && !*read))
    return {};
  const auto& root = read ? read->lease.grant().request.view : preimage->crop;
  const auto& shape = view.shape;
  const auto format = ImagePlaneDescriptor::u8_format(shape.layout, shape.channels);
  if (shape.origin_x < root.shape.origin_x || shape.origin_y < root.shape.origin_y ||
      shape.element != SourceElement::U8 || !format)
    return {};
  // A nested view retains the exact strides, offset and remaining span of the
  // original grant, including when a saved plane has a different physical pitch.
  const auto relative = relative_crop(root, view);
  if (root.crop(relative, extent_bytes()) != view)
    return {};
  if (preimage) {
    if (!preimage->storage || !pool() || !preimage->saved.valid())
      return {};
    auto result = preimage->saved;
    const auto delta = relative.y * result.descriptor.pitch_bytes + relative.x * 3U;
    result.data += delta;
    if (result.descriptor.available_bytes)
      result.descriptor.available_bytes -= delta;
    result.descriptor.requested_order = requested_order;
    result.descriptor.width = relative.width;
    result.descriptor.height = relative.height;
    return result;
  }
  const auto& grant = read->lease.grant();
  return {read->address + view.offset,
          {ImagePlaneKind::Clean, *format, shape.width, shape.height, shape.row_bytes,
           shape.plane_bytes, view.bytes, requested_order},
          {grant.ticket.generation, shape.width, shape.height, grant.ticket.epoch}};
}

bool ImageSourceBinding::valid(ImagePlaneView* checked) const noexcept {
  const auto pixels = clean();
  if (!pixels.valid())
    return false;
  if (layer) {
    if (!semantic.valid() || semantic.data == pixels.data ||
        semantic.descriptor.kind != ImagePlaneKind::Semantic ||
        semantic.descriptor.width != pixels.descriptor.width ||
        semantic.descriptor.height != pixels.descriptor.height)
      return false;
  } else if (semantic.data)
    return false;
  if (checked)
    *checked = pixels;
  return true;
}

bool ImageSourceBinding::sampleable(SamplingRange* checked) const noexcept {
  if (!read || !valid())
    return false;
  const auto& grant = read->lease.grant();
  const auto& root = grant.request.view;
  const auto bytes = view.covered_bytes(grant.request.key.useful_bytes);
  if (!bytes || !grant.initialized_bytes || grant.offset ||
      grant.request.padded_bytes != kDmaSlotBytes)
    return false;
  // Vulkan storage alignment is queried at import. Permit enough initialized
  // coverage for every supported alignment, then choose the smallest there.
  const auto start = view.offset & ~255U;
  const auto end = (std::uint64_t{view.offset} + bytes + 3U) & ~3ULL;
  if (start < root.offset || end > std::uint64_t{root.offset} + grant.initialized_bytes ||
      end > grant.request.padded_bytes)
    return false;
  if (checked)
    *checked = {relative_crop(root, view), bytes};
  return true;
}
}  // namespace mmltk::frameworks::gpu

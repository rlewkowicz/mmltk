#include "video_media_detail.h"
#include "video_cuda.h"
#include "video_frame_convert.h"
#include <cuda.h>
#include <string>
extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_cuda.h>
}

namespace mmltk::backend::media::video {
int attach_cuda_device(AVCodecContext& codec, int device) {
  const auto name = std::to_string(device);
  return av_hwdevice_ctx_create(&codec.hw_device_ctx, AV_HWDEVICE_TYPE_CUDA, name.c_str(), nullptr,
                                AV_CUDA_USE_CURRENT_CONTEXT);
}

void apply_frame_color(VideoColorConversion& conversion, const AVFrame& frame,
                       VideoColorSource source) noexcept {
  /// Selects standard luma coefficients from the shared conversion policy for decoded file and
  /// phone frames.
  using Color = VideoColorConversion;
  const bool file = source == VideoColorSource::File;
  conversion.full_range = frame.color_range == AVCOL_RANGE_JPEG;
  switch (frame.colorspace) {
    case AVCOL_SPC_UNSPECIFIED:
      conversion.set_matrix(file ? Color::bt601 : Color::bt709);
      break;
    case AVCOL_SPC_BT709:
      conversion.set_matrix(Color::bt709);
      break;
    case AVCOL_SPC_BT2020_NCL:
      conversion.set_matrix(Color::bt2020);
      break;
    case AVCOL_SPC_FCC:
      conversion.set_matrix(file ? Color::fcc : Color::bt601);
      break;
    case AVCOL_SPC_SMPTE240M:
      conversion.set_matrix(file ? Color::smpte240m : Color::bt601);
      break;
    default:
      conversion.set_matrix(Color::bt601);
      break;
  }
}
}  // namespace mmltk::backend::media::video

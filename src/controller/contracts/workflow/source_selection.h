#pragma once
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include "workflows.h"
#include "frameworks/reflection/reflected_declarations.h"

namespace mmltk::controller::contracts {
/// Input category determining which source settings are active.
enum class SourceKind : std::uint8_t {
  /// Read images from a compiled dataset.
  CompiledDataset,
  /// Open one selected image file.
  SingleImage,
  /// Enumerate images in a directory.
  ImageFolder,
  /// Capture incoming frames from a video device.
  VideoStream,
  /// Decode frames from a stored video.
  VideoFile,
};

/// Associate a prediction input kind with its reflected path field.
struct PredictionSourcePath final {
  /// Category for which the annotated path is authoritative.
  SourceKind kind;
};

/// Editable input paths, capture geometry and crop selection.
struct SourceSelectionState {
  /// Select which stored input configuration to use.
  SourceKind kind = SourceKind::CompiledDataset;
  /// Path to the compiled dataset chosen through the dataset picker.
  [[= PredictionSourcePath{SourceKind::CompiledDataset}]] MMLTK_MAX_PATH_BYTES[
      [= reflection::FileDialog<"Select compiled dataset", "Compiled datasets", "*.mmltk *.bin">{
        .mode = FileDialogMode::OpenFile}]] std::string compiled_path;
  /// Path to the individual image supplied as input.
  [[= PredictionSourcePath{SourceKind::SingleImage}]] MMLTK_MAX_PATH_BYTES[
      [= reflection::FileDialog<"Select image", "Images", "*.png *.jpg *.jpeg *.bmp *.webp">{
        .mode = FileDialogMode::OpenFile}]] std::string single_image_path;
  /// Directory to enumerate for image inputs.
  MMLTK_MAX_PATH_BYTES[[= reflection::FileDialog<"Select image directory", "Directories", "*">{
    .mode = FileDialogMode::OpenFolder}]] std::string image_directory;
  /// File supplying stored video frames.
  [[= PredictionSourcePath{SourceKind::VideoFile}]] MMLTK_MAX_PATH_BYTES[[= reflection::FileDialog<
      "Select video file", "Video files", "*.mp4 *.mkv *.mov *.avi *.webm *.m4v">{
    .mode = FileDialogMode::OpenFile}]] std::string video_file_path;
  /// Include subdirectories when looking for images.
  bool recursive = false;
  /// Nonnegative video capture device number.
  MMLTK_MINIMUM(int, 0) int device_index = 0;
  /// Requested frame width in pixels, at least one.
  MMLTK_MINIMUM(int, 1) int capture_width = 1920;
  /// Requested frame height in pixels, at least one.
  MMLTK_MINIMUM(int, 1) int capture_height = 1080;
  /// Positive requested capture rate in frames per second.
  MMLTK_MINIMUM(int, 1) int capture_fps = 120;
  /// Positive number of V4L2 capture buffers to request.
  MMLTK_MINIMUM(int, 1) int v4l2_buffer_count = 4;
  /// Horizontal offset of the crop in source pixels.
  MMLTK_MINIMUM(int, 0) int crop_x = 0;
  /// Vertical offset of the crop in source pixels.
  MMLTK_MINIMUM(int, 0) int crop_y = 0;
  /// Crop width in pixels. A nonzero extent must fit the capture width at the given offset.
  MMLTK_MINIMUM(int, 0) int crop_width = 0;
  /// Crop height in pixels. A nonzero extent must fit the capture height at the given offset.
  MMLTK_MINIMUM(int, 0) int crop_height = 0;
  /// Compare selection, stored paths, capture options and crop geometry.
  bool operator==(const SourceSelectionState&) const = default;
};
MMLTK_REFLECT_ENUM(SourceKind)
MMLTK_REFLECT_FIELDS(SourceSelectionState)

/// Return the annotated kind or no value. Reject ambiguous kinds and paths lacking a bounded string
/// or unique dialog.
template <class Declaration>
[[nodiscard]] consteval std::optional<SourceKind> prediction_path_kind() {
  std::optional<SourceKind> kind;
  std::size_t dialogs = 0U;
  Declaration::VisitAnnotations([&]<class Annotation>(const Annotation& annotation) {
    if constexpr (std::same_as<Annotation, PredictionSourcePath>) {
      if (kind || !frameworks::reflection::enum_contains(annotation.kind))
        throw "prediction path requires a single valid source kind";
      kind = annotation.kind;
    } else if constexpr (reflection::is_file_dialog_annotation<Annotation>) {
      ++dialogs;
    }
  });
  if (kind && (!std::same_as<typename Declaration::member_type, std::string> || dialogs != 1U ||
               frameworks::reflection::policy_of_member<Declaration::pointer>().maximum_bytes !=
                   frameworks::reflection::kMaximumPathBytes))
    throw "prediction sources require a bounded string path with a file dialog";
  return kind;
}

/// Visit every declared prediction input kind with its unique path member.
template <class Visitor>
constexpr void visit_prediction_source_fields(Visitor&& visitor) {
  frameworks::reflection::visit_materialized_members<SourceSelectionState>(
      [&]<class Declaration>(const auto&) {
        if constexpr (constexpr auto kind = prediction_path_kind<Declaration>(); kind.has_value())
          visitor.template operator()<*kind, Declaration::pointer>();
      });
}

static_assert([] {
  std::array<SourceKind, frameworks::reflection::kReflectedEnumEntries<SourceKind>.size()> kinds{};
  std::size_t count = 0U;
  visit_prediction_source_fields([&]<SourceKind Kind, auto>() {
    for (std::size_t prior = 0U; prior < count; ++prior)
      if (kinds[prior] == Kind)
        throw "prediction source kind selects multiple path fields";
    kinds[count++] = Kind;
  });
  return count != 0U;
}());

/// Return the selected path member or null for a source without a prediction path.
[[nodiscard]] constexpr auto prediction_source_member(SourceKind selected) noexcept
    -> std::string SourceSelectionState::* {
  std::string SourceSelectionState::* member = nullptr;
  visit_prediction_source_fields([&]<SourceKind Kind, auto Member>() {
    if (selected == Kind)
      member = Member;
  });
  return member;
}
}  // namespace mmltk::controller::contracts

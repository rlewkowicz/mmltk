#pragma once
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include "src/controller/contracts/workflows.h"
#include "src/frameworks/reflection/reflected_declarations.h"
namespace mmltk::controller::contracts {
enum class SourceKind : std::uint8_t {
 CompiledDataset,
 SingleImage,
 ImageFolder,
 VideoStream,
 VideoFile,
};
struct PredictionSourcePath final {
 SourceKind kind;
};
struct SourceSelectionState {
 SourceKind kind = SourceKind::CompiledDataset;
 [[= PredictionSourcePath{
  SourceKind::CompiledDataset
 }]] MMLTK_MAX_PATH_BYTES[[= reflection::FileDialog<"Select compiled dataset", "Compiled datasets", "*.mmltk *.bin">{.mode = FileDialogMode::OpenFile}]] std::string compiled_path;
 [[= PredictionSourcePath{
  SourceKind::SingleImage
 }]] MMLTK_MAX_PATH_BYTES[[= reflection::FileDialog<"Select image", "Images", "*.png *.jpg *.jpeg *.bmp *.webp">{.mode = FileDialogMode::OpenFile}]] std::string single_image_path;
 MMLTK_MAX_PATH_BYTES[[= reflection::FileDialog<"Select image directory", "Directories", "*">{.mode = FileDialogMode::OpenFolder}]] std::string image_directory;
 [[= PredictionSourcePath{
  SourceKind::VideoFile
 }]] MMLTK_MAX_PATH_BYTES[[= reflection::FileDialog<"Select video file", "Video files", "*.mp4 *.mkv *.mov *.avi *.webm *.m4v">{.mode = FileDialogMode::OpenFile}]] std::string video_file_path;
 bool recursive = false;
 MMLTK_MINIMUM(int, 0) int device_index = 0;
 MMLTK_MINIMUM(int, 1) int capture_width = 1920;
 MMLTK_MINIMUM(int, 1) int capture_height = 1080;
 MMLTK_MINIMUM(int, 1) int capture_fps = 120;
 MMLTK_MINIMUM(int, 1) int v4l2_buffer_count = 4;
 MMLTK_MINIMUM(int, 0) int crop_x = 0;
 MMLTK_MINIMUM(int, 0) int crop_y = 0;
 MMLTK_MINIMUM(int, 0) int crop_width = 0;
 MMLTK_MINIMUM(int, 0) int crop_height = 0;
 bool operator==(const SourceSelectionState&) const = default;
};
MMLTK_REFLECT_ENUM(SourceKind)
MMLTK_REFLECT_FIELDS(SourceSelectionState)
template <class Declaration>
[[nodiscard]] consteval std::optional<SourceKind> prediction_path_kind() {
 std::optional<SourceKind> kind;
 std::size_t dialogs = 0U;
 Declaration::VisitAnnotations([&]<class Annotation>(const Annotation& annotation) {
  if constexpr (std::same_as<Annotation, PredictionSourcePath>) {
   if (kind || !frameworks::reflection::enum_contains(annotation.kind)) throw "prediction path requires a single valid source kind";
   kind = annotation.kind;
  } else if constexpr (reflection::is_file_dialog_annotation<Annotation>) {
   ++dialogs;
  }
 });
 if (kind && (!std::same_as<typename Declaration::member_type, std::string> || dialogs != 1U ||
              frameworks::reflection::policy_of_member<Declaration::pointer>().maximum_bytes != frameworks::reflection::kMaximumPathBytes))
  throw "prediction sources require a bounded string path with a file dialog";
 return kind;
}
template <class Visitor>
constexpr void visit_prediction_source_fields(Visitor&& visitor) {
 frameworks::reflection::visit_materialized_members<SourceSelectionState>([&]<class Declaration>(const auto&) {
  if constexpr (constexpr auto kind = prediction_path_kind<Declaration>(); kind.has_value()) visitor.template operator()<*kind, Declaration::pointer>();
 });
}
static_assert([] {
 std::array<SourceKind, frameworks::reflection::kReflectedEnumEntries<SourceKind>.size()> kinds{};
 std::size_t count = 0U;
 visit_prediction_source_fields([&]<SourceKind Kind, auto>() {
  for (std::size_t prior = 0U; prior < count; ++prior)
   if (kinds[prior] == Kind) throw "prediction source kind selects multiple path fields";
  kinds[count++] = Kind;
 });
 return count != 0U;
}());
[[nodiscard]] constexpr auto prediction_source_member(SourceKind selected) noexcept -> std::string SourceSelectionState::* {
 std::string SourceSelectionState::* member = nullptr;
 visit_prediction_source_fields([&]<SourceKind Kind, auto Member>() {
  if (selected == Kind) member = Member;
 });
 return member;
}
}  // namespace mmltk::controller::contracts

#include "backend/models/rfdetr/contract/encoder_pretraining.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "backend/data/compiled/compiled_file_utils.h"
#include "backend/data/compiler/dataset_compiler.h"
#include "backend/data/compiler/dataset_compile_phase.h"
#include "backend/data/compiler/dataset_compile_progress.h"
#include "backend/media/codec_resources.h"
#include "common/types/container_utils.h"
#include "pch_std.h"
#include <stb_image.h>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}
#include "backend/imaging/raster/class_palette.h"
#include "controller/contracts/visual_source.h"
#include "frameworks/reflection/reflection_metadata.h"
#include "controller/contracts/workspace/workspace_input.h"
#include "controller/subsystems/explore/explore_system.h"
#include "controller/presentation/visual/annotation_palette.h"
#include "browser_audit.h"
#include "audit_facts.h"
#include "control_bounds.h"

namespace mmltk::acceptance::wayland {
namespace {
constexpr std::array content_fields{"content_session", "source_kind",   "source_instance",
                                    "source_revision", "content_width", "content_height"};
constexpr std::array grid_fields{"columns",         "rows",         "first_row",  "matching_count",
                                 "visible_indices", "row_capacity", "row_origin", "card_extent"};
constexpr auto source_fields =
    common::join_arrays(content_fields, std::array{"dataset_identity"}, grid_fields);
constexpr auto image_fields = common::join_arrays(
    std::array{"surface", "width", "height", "presentation_revision", "frame_revision"},
    content_fields, grid_fields);
constexpr std::array overlap_fields{"dataset_identity", "card_extent", "augmentation_enabled",
                                    "augmentation_seed"};
constexpr auto pixel_fields = common::join_arrays(
    overlap_fields, std::array{"overlay_boxes", "overlay_masks", "overlay_labels"});

[[nodiscard]] std::array<double, 4> audit_coordinates(const nlohmann::json& record,
                                                      double fallback = 0.0) noexcept {
  return {numeric(record, "a", fallback), numeric(record, "b", fallback),
          numeric(record, "c", fallback), numeric(record, "d", fallback)};
}

[[nodiscard]] bool control_round_trip(const nlohmann::json& record, std::string_view control) {
  return record.value("control", "") == control && record.value("detail", "") == "round-trip" &&
         numeric(record, "a") == 1.0 && numeric(record, "b") == 1.0 &&
         numeric(record, "d") > numeric(record, "c");
}

auto measured_bounds(const nlohmann::json& record, const char* field) -> std::optional<Bounds> {
  const auto value = record.find(field);
  if (value == record.end() || !value->is_array() || value->size() != 4U ||
      !std::ranges::all_of(*value, [](const nlohmann::json& number) {
        return number.is_number() && std::isfinite(number.get<double>());
      }))
    return std::nullopt;
  const auto bounds = Bounds::from_rect(value->get<std::array<double, 4>>());
  return bounds.valid() ? std::optional{bounds} : std::nullopt;
}

// Inspect terminal files in the packaged process's shared filesystem. Decoding
// holds one reusable frame and packet regardless of recording duration.
struct SavedVideoDecode final {
  backend::media::codec::Owned<AVFormatContext, avformat_close_input> format;
  backend::media::codec::Context codec;
  backend::media::codec::Frame frame{av_frame_alloc()};
  backend::media::codec::Packet packet{av_packet_alloc()};

  std::uint64_t Count(const std::filesystem::path& path) {
    if (!frame || !packet ||
        avformat_open_input(std::out_ptr(format), path.c_str(), nullptr, nullptr) < 0)
      return 0;
    if (avformat_find_stream_info(format.get(), nullptr) < 0)
      return 0;
    const AVCodec* decoder = nullptr;
    const int track = av_find_best_stream(format.get(), AVMEDIA_TYPE_VIDEO, -1, -1, &decoder, 0);
    if (track < 0 || format->streams[track]->codecpar->codec_id != AV_CODEC_ID_H264)
      return 0;
    codec.reset(avcodec_alloc_context3(decoder));
    if (!codec ||
        avcodec_parameters_to_context(codec.get(), format->streams[track]->codecpar) < 0 ||
        avcodec_open2(codec.get(), decoder, nullptr) < 0)
      return 0;
    std::uint64_t count = 0;
    const auto receive = [&] {
      for (;;) {
        const int status = avcodec_receive_frame(codec.get(), frame.get());
        if (status == AVERROR_EOF || status == AVERROR(EAGAIN))
          return true;
        if (status < 0 || frame->width <= 0 || frame->height <= 0)
          return false;
        ++count;
        av_frame_unref(frame.get());
      }
    };
    while (av_read_frame(format.get(), packet.get()) >= 0) {
      const bool accepted = packet->stream_index != track ||
                            (avcodec_send_packet(codec.get(), packet.get()) >= 0 && receive());
      av_packet_unref(packet.get());
      if (!accepted)
        return 0;
    }
    if (avcodec_send_packet(codec.get(), nullptr) < 0 || !receive())
      return 0;
    return count;
  }
};

bool saved_prediction_file(const std::string& name, const std::string& stage,
                           std::uint64_t expected) {
  const std::filesystem::path path{name};
  std::error_code error;
  if (!std::filesystem::is_regular_file(path, error) ||
      std::filesystem::file_size(path, error) == 0 || error)
    return false;
  if (stage == "video" || stage == "stop") {
    SavedVideoDecode decoded;
    const auto count = decoded.Count(path);
    if (!count || (stage == "video" && count != expected))
      return false;
    for (const auto& entry : std::filesystem::directory_iterator(path.parent_path(), error))
      if (entry.path().extension() == ".json")
        return false;
    return !error;
  }
  std::uint64_t count = 0;
  for (const auto& entry : std::filesystem::directory_iterator(path.parent_path(), error)) {
    if (entry.path().extension() != ".png")
      continue;
    int width = 0, height = 0, channels = 0;
    std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> pixels(
        stbi_load(entry.path().c_str(), &width, &height, &channels, 4), stbi_image_free);
    if (!pixels || width <= 0 || height <= 0)
      return false;
    ++count;
  }
  return !error && count == expected;
}
}  // namespace

auto AtlasDrawAudit::acquisition_for(const SampleKey& key) const -> const nlohmann::json* {
  const auto found = acquisitions.find(key);
  return found != acquisitions.end() ? &found->second : nullptr;
}

auto AtlasDrawAudit::empty_draw_submitted(const SurfaceAudit& physical) const -> bool {
  if (!valid || !empty_seen)
    return false;
  return std::ranges::any_of(acquisitions, [&](const auto& entry) {
    const auto& [key, record] = entry;
    const auto count = record.find("matching_count");
    if (count == record.end() || !count->is_number_unsigned() || *count != 0U)
      return false;
    const auto& [identity, publication] = key;
    const auto surface = physical.surfaces.find(identity);
    if (surface == physical.surfaces.end() || surface->second.width != scalar(record, "width") ||
        surface->second.height != scalar(record, "height"))
      return false;
    const auto draw = surface->second.custody.find(publication);
    return draw != surface->second.custody.end() && draw->second.acquired &&
           draw->second.settled != 0U;
  });
}

auto AtlasDrawAudit::check(const bool passed, const std::string_view reason,
                           const nlohmann::json& record, const nlohmann::json* prior,
                           const std::string_view field, const nlohmann::json* expected) -> bool {
  if (!passed)
    failure.capture(reason, record, [&] {
      nlohmann::json context{{"completed_scroll_stages", stages},
                             {"completed_held_stages", held_stages.size()},
                             {"return_stage", return_stage},
                             {"away_return", away_return},
                             {"source_count", sources.size()},
                             {"acquisition_count", acquisitions.size()},
                             {"ready_sample_count", ready_cell_samples.size()},
                             {"retained_pixel_count", retained_cell_pixels.size()},
                             {"retained_readiness_count", retained_ready.size()},
                             {"record_limit", kAcceptanceRecordLimit}};
      if (stages.size() < stage_names.size())
        context["expected_scroll_stage"] = stage_names[stages.size()];
      if (held_stages.size() < held_names.size())
        context["expected_held_stage"] = held_names[held_stages.size()];
      if (return_stage < return_names.size())
        context["expected_return_stage"] = return_names[return_stage];
      if (staged_allocation)
        context["staged_allocation"] = *staged_allocation;
      if (!last_draw && last_draw_reset)
        context["last_draw_reset"] = *last_draw_reset;
      if (prior)
        context["prior"] = *prior;
      if (!field.empty())
        context["field"] = field;
      if (expected)
        context["expected"] = *expected;
      return context;
    });
  return passed;
}

auto AtlasDrawAudit::check_fields(const nlohmann::json& record, const nlohmann::json& prior,
                                  std::span<const char* const> fields,
                                  const std::string_view reason) -> bool {
  const auto* field = differing_field(record, prior, fields);
  return !field || check(false, reason, record, &prior, field,
                         prior.contains(field) ? &prior[field] : nullptr);
}

auto AtlasDrawAudit::source_key(const nlohmann::json& record) -> SourceKey {
  return {scalar(record, "content_session"), scalar(record, "source_kind"),
          scalar(record, "source_instance"), scalar(record, "source_revision")};
}

auto AtlasDrawAudit::sample_key(const nlohmann::json& record) -> SampleKey {
  return {record.value("surface", ""), scalar(record, "presentation_revision")};
}

auto AtlasDrawAudit::allocation_key(const nlohmann::json& record) -> AllocationKey {
  return {record.value("surface", ""), scalar(record, "width"), scalar(record, "height")};
}

auto AtlasDrawAudit::observe_staged_rows(const AllocationKey& allocation, const std::uint64_t rows)
    -> void {
  if (!staged_allocation) {
    staged_allocation = allocation;
  } else if (*staged_allocation != allocation) {
    return;
  } else {
    if (rows == previous_staged_rows + 1U)
      staged_transitions |= 1U;
    if (previous_staged_rows == rows + 1U)
      staged_transitions |= 2U;
  }
  grid_round_trip = staged_transitions == 3U;
  previous_staged_rows = rows;
}

auto AtlasDrawAudit::differing_field(const nlohmann::json& left, const nlohmann::json& right,
                                     std::span<const char* const> fields) -> const char* {
  const auto found = std::ranges::find_if(fields, [&](const auto* field) {
    return !left.contains(field) || !right.contains(field) || left[field] != right[field];
  });
  return found != fields.end() ? *found : nullptr;
}

auto AtlasDrawAudit::same_fields(const nlohmann::json& left, const nlohmann::json& right,
                                 std::span<const char* const> fields) -> bool {
  return differing_field(left, right, fields) == nullptr;
}

auto AtlasDrawAudit::ready_pixels_complete(const nlohmann::json& record) -> bool {
  const auto samples = ready_cell_samples.find(sample_key(record));
  if (!check(samples != ready_cell_samples.end(), "stage_ready_pixel_samples_missing", record) ||
      !check(visible(record), "stage_ready_pixels_not_visible", record) ||
      !check(record.contains("ready_slots") && record["ready_slots"].is_array() &&
                 record.contains("visible_indices") && record["visible_indices"].is_array(),
             "stage_ready_pixel_metadata_invalid", record))
    return false;
  const auto columns = scalar(record, "columns");
  if (!check(columns != 0U, "stage_ready_pixel_columns_zero", record))
    return false;
  const double side = record["image"][2].get<double>() / static_cast<double>(columns);
  const auto x = record.value("preview_x", 0.0), y = record.value("preview_y", 0.0),
             preview = record.value("preview_size", 0.0);
  if (!check(preview > 0.0 && x > 0.0 && y > 0.0 && x + preview < side && y + preview < side,
             "stage_ready_pixel_preview_invalid", record))
    return false;
  for (std::size_t slot = 0U; slot < record["visible_indices"].size(); ++slot) {
    if (slot >= record["ready_slots"].size() || record["ready_slots"][slot] != true)
      continue;
    const double left = record["image"][0].get<double>() +
                        static_cast<double>(slot % columns) * side + x + .2 * preview;
    const double top = record["image"][1].get<double>() +
                       static_cast<double>(slot / columns) * side + y + .2 * preview;
    const double width = std::min(left + .6 * preview, record["clip"][0].get<double>() +
                                                           record["clip"][2].get<double>()) -
                         std::max(left, record["clip"][0].get<double>());
    const double height = std::min(top + .6 * preview, record["clip"][1].get<double>() +
                                                           record["clip"][3].get<double>()) -
                          std::max(top, record["clip"][1].get<double>());
    if (width >= 2.0 && height >= 2.0) {
      const nlohmann::json& index = record["visible_indices"][slot];
      if (!check(samples->second.contains(index.get<std::uint64_t>()),
                 "stage_ready_cell_sample_missing", record, nullptr, "compiled_index", &index))
        return false;
    }
  }
  return true;
}

auto AtlasDrawAudit::source_stage_matches_draw(const nlohmann::json& record) -> bool {
  return check(last_draw.has_value(), "stage_last_draw_missing", record) &&
         check_fields(record, *last_draw, source_fields, "stage_source_differs_from_draw") &&
         check(sample_key(record) == sample_key(*last_draw), "stage_sample_differs_from_draw",
               record, &*last_draw) &&
         ready_pixels_complete(record);
}

auto AtlasDrawAudit::clear_last_draw(const nlohmann::json& record) -> void {
  if (last_draw)
    last_draw_reset = record;
  last_draw.reset();
}

auto AtlasDrawAudit::stage(const nlohmann::json& record) -> void {
  const auto name = record.value("control", "");
  if (name.starts_with("resize-")) {
    static constexpr std::array names{"resize-landscape", "resize-portrait-return",
                                      "resize-landscape-return"};
    bool matching =
        check(resize_stages.size() < names.size() && name == names[resize_stages.size()],
              "resize_stage_out_of_order", record) &&
        source_stage_matches_draw(record);
    if (matching) {
      const auto& clip = record.at("clip");
      const auto& image = record.at("image");
      matching = check(image[1].get<double>() + image[3].get<double>() >=
                           clip[1].get<double>() + clip[3].get<double>() - 1.0,
                       "resized_atlas_does_not_cover_lower_rows", record);
      if (!resize_stages.empty()) {
        const auto& previous = resize_stages.back();
        const bool portrait = name == "resize-portrait-return";
        matching =
            matching &&
            check(portrait ? scalar(record, "rows") > scalar(previous, "rows")
                           : scalar(record, "rows") < scalar(previous, "rows"),
                  "resize_row_direction_mismatch", record, &previous) &&
            check_fields(record, previous, std::array{"dataset_identity", "columns", "first_row"},
                         "resize_changed_gallery_identity");
      }
    }
    valid = valid && matching;
    if (matching)
      resize_stages.push_back(record);
    clear_last_draw(record);
    return;
  }
  if (name == "away-return") {
    const bool matching =
        check(!away_return, "away_return_repeated", record) && source_stage_matches_draw(record);
    valid = valid && matching;
    away_return = matching;
    clear_last_draw(record);
    return;
  }
  if (name.starts_with("held-")) {
    bool matching =
        check(held_stages.size() < held_names.size() && name == held_names[held_stages.size()],
              "held_stage_out_of_order", record) &&
        source_stage_matches_draw(record);
    if (matching && held_stages.contains("held-visible")) {
      const auto& baseline = held_stages.at("held-visible");
      matching = check_fields(record, baseline,
                              std::array{"columns", "card_extent", "dataset_identity", "first_row"},
                              "held_stage_differs_from_baseline") &&
                 check(record["clip"][3] == baseline["clip"][3], "held_stage_clip_height_changed",
                       record, &baseline);
      if (name == "held-aligned" || name == "held-extra" || name == "held-restored")
        matching =
            matching &&
            check(return_baseline.has_value(), "held_stage_return_baseline_missing", record) &&
            check(scalar(record, "rows") ==
                      scalar(*return_baseline, "rows") + (name == "held-extra" ? 1U : 0U),
                  "held_stage_row_count_mismatch", record, &*return_baseline);
    }
    valid = valid && matching;
    if (matching)
      held_stages.emplace(name, record);
    clear_last_draw(record);
    return;
  }
  if (name.starts_with("return-")) {
    bool matching = check(return_stage < return_names.size() && name == return_names[return_stage],
                          "return_stage_out_of_order", record) &&
                    source_stage_matches_draw(record);
    if (matching && return_baseline) {
      matching =
          check_fields(record, *return_baseline,
                       std::array{"columns", "card_extent", "dataset_identity"},
                       "return_stage_differs_from_baseline") &&
          check(record["clip"][3] == (*return_baseline)["clip"][3],
                "return_stage_clip_height_changed", record, &*return_baseline) &&
          check(scalar(record, "first_row") == 0U, "return_stage_first_row_not_zero", record) &&
          check(scalar(record, "rows") ==
                    scalar(*return_baseline, "rows") + (return_stage == 2U ? 1U : 0U),
                "return_stage_row_count_mismatch", record, &*return_baseline);
    }
    valid = valid && matching;
    if (matching) {
      if (!return_baseline)
        return_baseline = record;
      ++return_stage;
      return_round_trip = return_stage == return_names.size();
    }
    clear_last_draw(record);
    return;
  }
  bool matching =
      check(stages.size() < stage_names.size() && name == stage_names[stages.size()],
            "scroll_stage_out_of_order", record) &&
      check(last_draw.has_value(), "stage_last_draw_missing", record) &&
      check_fields(record, *last_draw, image_fields, "scroll_stage_image_differs_from_draw") &&
      check_fields(record, *last_draw, std::array{"bounds", "image", "clip"},
                   "scroll_stage_geometry_differs_from_draw");
  const auto allocation = allocation_key(record);
  matching = matching && check(!staged_allocation || *staged_allocation == allocation,
                               "scroll_stage_allocation_changed", record);
  if (matching) {
    const auto row = scalar(record, "first_row");
    const double image_top = record["image"][1].get<double>();
    const double clip_top = record["clip"][1].get<double>();
    if (name == "fractional")
      matching =
          check(row == 0U && image_top < clip_top, "fractional_stage_row_or_clip_mismatch", record);
    if (name == "row1")
      matching = check(row == 1U, "scroll_stage_expected_row1", record);
    if (name == "row2")
      matching = check(row == 2U, "scroll_stage_expected_row2", record);
    if (name == "row10")
      matching = check(row == 10U, "scroll_stage_expected_row10", record);
    if (name == "row9")
      matching = check(row == 9U, "scroll_stage_expected_row9", record);
    if (name == "restored")
      matching = check(row == 0U && std::abs(image_top - clip_top) < 1.0,
                       "restored_stage_row_or_clip_mismatch", record);
    if (name == "end") {
      const auto columns = scalar(record, "columns");
      const auto total = scalar(record, "matching_count");
      matching =
          check(columns != 0U && row + scalar(record, "rows") == (total + columns - 1U) / columns,
                "end_stage_row_mismatch", record) &&
          check(std::abs(image_top + record["image"][3].get<double>() - clip_top -
                         record["clip"][3].get<double>()) < 1.0,
                "end_stage_clip_mismatch", record);
    }
  }
  valid = valid && matching;
  if (matching) {
    stages.emplace(name);
    observe_staged_rows(allocation, scalar(record, "rows"));
  }
  clear_last_draw(record);
}

auto AtlasDrawAudit::visible(const nlohmann::json& record) -> bool {
  const auto image = measured_bounds(record, "image"), clip = measured_bounds(record, "clip"),
             bounds = measured_bounds(record, "bounds");
  if (!image || !clip || !bounds || clip->x < 0.0 || clip->y < 0.0)
    return false;
  return std::max(image->x, clip->x) < std::min(image->x + image->width, clip->x + clip->width) &&
         std::max(image->y, clip->y) < std::min(image->y + image->height, clip->y + clip->height);
}

auto AtlasDrawAudit::consume(const nlohmann::json& record) -> void {
  const std::string event = record.value("event", "");
  if (event == "integration.atlas_ready_cell") {
    const auto acquisition = acquisitions.find(sample_key(record));
    bool matching =
        check(acquisition != acquisitions.end(), "ready_cell_acquisition_missing", record) &&
        check(record.value("matched", false), "ready_cell_pixels_mismatched", record) &&
        check(scalar(record, "sampled_pixels") != 0U, "ready_cell_sampled_pixels_zero", record) &&
        check_fields(record, acquisition->second, source_fields,
                     "ready_cell_source_differs_from_acquisition");
    const auto index = scalar(record, "compiled_index");
    if (matching) {
      const auto& indices = record["visible_indices"];
      const auto found = std::ranges::find(indices, nlohmann::json(index));
      const auto slot = static_cast<std::size_t>(found - indices.begin());
      matching = check(found != indices.end(), "ready_cell_index_not_visible", record) &&
                 check(record.contains("ready_slots") && slot < record["ready_slots"].size() &&
                           record["ready_slots"][slot] == true,
                       "ready_cell_slot_not_ready", record);
    }
    matching =
        matching && check(record.contains("cell_sample_x") && record.contains("cell_sample_y") &&
                              record.contains("cell_sample_rgba"),
                          "ready_cell_sample_point_missing", record);
    if (matching) {
      if (pixel_meaning && !same_fields(record, *pixel_meaning, pixel_fields))
        retained_cell_pixels.clear();
      pixel_meaning = record;
      const auto point =
          std::tuple{index, scalar(record, "cell_sample_x"), scalar(record, "cell_sample_y")};
      const auto prior = retained_cell_pixels.find(point);
      if (prior != retained_cell_pixels.end() && return_stage > 0U && stages.empty() &&
          !away_return && prior->second.rgba != scalar(record, "cell_sample_rgba")) {
        const nlohmann::json expected = prior->second.rgba;
        matching = check(false, "retained_ready_cell_pixel_changed", record,
                         acquisition_for(prior->second.sample), "cell_sample_rgba", &expected);
      }
      if (retained_cell_pixels.size() >= kAcceptanceRecordLimit &&
          prior == retained_cell_pixels.end())
        matching = check(false, "retained_cell_pixel_capacity_exhausted", record);
      else {
        auto& retained = retained_cell_pixels[point];
        retained.rgba = scalar(record, "cell_sample_rgba");
        retained.sample = acquisition->first;
      }
    }
    valid = valid && matching;
    if (matching) {
      if (ready_cell_samples.size() >= kAcceptanceRecordLimit &&
          !ready_cell_samples.contains(sample_key(record)))
        valid = check(false, "ready_cell_sample_capacity_exhausted", record);
      else
        ready_cell_samples[sample_key(record)].emplace(index);
    }
    return;
  }
  if (event == "iced.gallery.source") {
    const auto key = source_key(record);
    const auto session = std::pair{key[0], key[3]};
    const auto existing = sources.find(key);
    if (std::ranges::any_of(key, [](const auto value) { return value == 0U; })) {
      valid = check(false, "gallery_source_identity_zero", record);
    } else if (existing != sources.end()) {
      // Cached pixels retain their source revision when a new work
      // generation observes them. Only their physical source facts
      // are immutable; readiness is checked on each actual draw.
      valid = valid &&
              check_fields(record, existing->second, source_fields, "gallery_source_facts_changed");
    } else if (sources.size() >= kAcceptanceRecordLimit || sessions.contains(session)) {
      const auto conflicting = sessions.find(session);
      valid =
          check(false,
                sources.size() >= kAcceptanceRecordLimit ? "gallery_source_capacity_exhausted"
                                                         : "gallery_source_session_revision_reused",
                record, conflicting != sessions.end() ? &sources.at(conflicting->second) : nullptr);
    } else {
      sources.emplace(key, record);
      sessions.emplace(session, key);
    }
    return;
  }
  if (event == "iced.surface.sample_acquired") {
    if (scalar(record, "content_session") !=
        presentation_source_session(controller::PresentationSourceKind::Explore))
      return;
    const auto key = sample_key(record);
    if (acquisitions.size() >= kAcceptanceRecordLimit || acquisitions.contains(key)) {
      const auto prior = acquisitions.find(key);
      valid = check(false,
                    acquisitions.size() >= kAcceptanceRecordLimit
                        ? "sample_acquisition_capacity_exhausted"
                        : "sample_acquisition_repeated",
                    record, prior != acquisitions.end() ? &prior->second : nullptr);
      return;
    }
    acquisitions.emplace(key, record);
    return;
  }
  if (event == "iced.surface.scroll_stage") {
    stage(record);
    return;
  }
  if (textual(record, "control") != kExploreGalleryControl)
    return;
  if (event == "iced.surface.sample_draw_clipped" || event == "iced.surface.sample_draw_rejected") {
    clear_last_draw(record);
    return;
  }
  if (event != "iced.surface.draw_encoded")
    return;
  const auto source = sources.find(source_key(record));
  const auto capture = acquisitions.find(sample_key(record));
  const auto columns = scalar(record, "columns"), rows = scalar(record, "rows");
  const auto width = scalar(record, "content_width"), height = scalar(record, "content_height");
  bool matching = check(source != sources.end(), "draw_gallery_source_missing", record) &&
                  check(capture != acquisitions.end(), "draw_sample_acquisition_missing", record) &&
                  check(visible(record), "draw_visible_geometry_invalid", record) &&
                  check(SurfaceAudit::valid_identity(record.value("surface", "")) &&
                            scalar(record, "presentation_revision") != 0U,
                        "draw_sample_identity_invalid", record) &&
                  check(width <= scalar(record, "width") && height <= scalar(record, "height"),
                        "draw_content_exceeds_allocation", record) &&
                  check(scalar(record, "source_revision") == scalar(record, "frame_revision"),
                        "draw_source_frame_revision_mismatch", record) &&
                  check(columns != 0U && rows != 0U && width != 0U && height != 0U &&
                            scalar(record, "card_extent") != 0U,
                        "draw_atlas_geometry_empty", record) &&
                  check(scalar(record, "row_capacity") >= rows &&
                            scalar(record, "row_origin") < scalar(record, "row_capacity"),
                        "draw_atlas_row_capacity_invalid", record) &&
                  check(width / columns == scalar(record, "card_extent") && width % columns == 0U,
                        "draw_atlas_column_extent_mismatch", record) &&
                  check(height == scalar(record, "row_capacity") * scalar(record, "card_extent"),
                        "draw_atlas_capacity_height_mismatch", record);
  if (matching) {
    matching =
        check_fields(record, source->second, source_fields, "draw_source_facts_mismatch") &&
        check_fields(record, capture->second, image_fields, "draw_acquisition_facts_mismatch") &&
        check_fields(record, capture->second, std::array{"layer", "slot"},
                     "draw_acquisition_slot_mismatch");
    const auto& image = record["image"];
    const auto& bounds = record["bounds"];
    matching = matching &&
               check(std::abs(image[2].get<double>() / static_cast<double>(columns) -
                              image[3].get<double>() / static_cast<double>(rows)) < 0.01,
                     "draw_card_aspect_mismatch", record) &&
               check(image[0] == bounds[0] && image[1] == bounds[1] && image[2] == bounds[2],
                     "draw_image_bounds_mismatch", record);
  }
  if (matching) {
    matching = check(record.contains("visible_indices") && record["visible_indices"].is_array() &&
                         record.contains("ready_slots") && record["ready_slots"].is_array() &&
                         record["ready_slots"].size() == record["visible_indices"].size(),
                     "draw_readiness_cardinality_mismatch", record);
  }
  if (matching) {
    const auto count = record.find("matching_count");
    matching = check(count != record.end() && count->is_number_unsigned(),
                     "draw_matching_count_invalid", record) &&
               check(scalar(record, "matching_count") != 0U || record["visible_indices"].empty(),
                     "draw_empty_gallery_has_visible_cells", record);
  }
  if (matching && overlap_draw && !same_fields(record, *overlap_draw, overlap_fields))
    retained_ready.clear();
  if (matching) {
    for (std::size_t slot = 0U; slot < record["visible_indices"].size(); ++slot) {
      if (!record["visible_indices"][slot].is_number_unsigned() ||
          !record["ready_slots"][slot].is_boolean()) {
        const nlohmann::json expected{
          {"slot", slot}, {"visible_indices_type", "unsigned"}, {"ready_slots_type", "boolean"}};
        matching = check(false, "draw_slot_metadata_type_invalid", record, nullptr,
                         "visible_indices/ready_slots", &expected);
        break;
      }
      const auto index = record["visible_indices"][slot].get<std::uint64_t>();
      const bool ready = record["ready_slots"][slot].get<bool>();
      const auto found = retained_ready.find(index);
      // The return window is deliberately retained. Other distant
      // scrolls can legitimately evict cells from the bounded cache.
      if (return_stage > 0U && !away_return && stages.empty() &&
          !held_stages.contains("held-complete") && found != retained_ready.end() &&
          found->second.ready && !ready) {
        const nlohmann::json expected{{"compiled_index", index}, {"ready", true}};
        matching = check(false, "retained_ready_cell_became_placeholder", record,
                         acquisition_for(found->second.sample), "ready_slots", &expected);
      }
      if (retained_ready.size() >= kAcceptanceRecordLimit && found == retained_ready.end())
        matching = check(false, "retained_readiness_capacity_exhausted", record);
      else {
        auto& retained = retained_ready[index];
        retained.ready = ready;
        retained.sample = capture->first;
      }
    }
  }
  valid = valid && matching;
  if (matching) {
    overlap_draw = record;
    seen = true;
    empty_seen = empty_seen || scalar(record, "matching_count") == 0U;
    if (staged_allocation)
      observe_staged_rows(allocation_key(record), rows);
    last_draw = record;
    last_draw_reset.reset();
    drawn_rows.emplace(scalar(record, "first_row"));
  } else {
    clear_last_draw(record);
  }
}

auto BrowserAudit::held_placeholder_motion(const std::uint64_t index,
                                           const std::uint64_t generation) const -> bool {
  const auto held = atlas_draws.held_stages.find("held-visible");
  if (!atlas_draws.valid || held == atlas_draws.held_stages.end() || pending_hover_index != index ||
      pending_read_generation != generation || held_visible_ordinal == 0U ||
      pending_hover_ordinal <= held_visible_ordinal)
    return false;
  const auto& draw = held->second;
  const auto columns = scalar(draw, "columns"), side = scalar(draw, "card_extent");
  const auto& indices = draw["visible_indices"];
  const auto image = std::ranges::find(indices, nlohmann::json(index));
  if (columns == 0U || side == 0U || image == indices.end())
    return false;
  const auto slot = static_cast<std::size_t>(image - indices.begin());
  return std::ranges::any_of(shared_explore_motion, [&](const auto& motion) {
    return motion.ordinal > held_visible_ordinal && motion.ordinal < pending_hover_ordinal &&
           motion.x >= static_cast<double>((slot % columns) * side) &&
           motion.x < static_cast<double>((slot % columns + 1U) * side) &&
           motion.y >= static_cast<double>((slot / columns) * side) &&
           motion.y < static_cast<double>((slot / columns + 1U) * side);
  });
}

auto BrowserAudit::consume_gallery_generation(const nlohmann::json& record) -> void {
  const auto generation = scalar(record, "gallery_generation");
  const auto indices = record.find("visible_indices");
  if (generation == 0U || indices == record.end() || !indices->is_array() ||
      indices->size() > mmltk::controller::kExploreVisibleItemCapacity) {
    bounds_valid = false;
    return;
  }
  std::vector<std::uint32_t> visible_indices;
  visible_indices.reserve(indices->size());
  std::map<std::uint64_t, std::uint64_t> slots;
  for (std::size_t slot = 0U; slot != indices->size(); ++slot) {
    const auto& compiled_index = (*indices)[slot];
    if (!compiled_index.is_number_unsigned() ||
        compiled_index.get<std::uint64_t>() > std::numeric_limits<std::uint32_t>::max()) {
      bounds_valid = false;
      return;
    }
    const auto value = compiled_index.get<std::uint32_t>();
    visible_indices.push_back(value);
    slots.emplace(slot, value);
  }
  std::vector<bool> ready_slots;
  if (const auto readiness = record.find("ready_slots"); readiness != record.end()) {
    if (!readiness->is_array() || readiness->size() != slots.size() ||
        !std::ranges::all_of(*readiness, [](const auto& ready) { return ready.is_boolean(); })) {
      bounds_valid = false;
      return;
    }
    ready_slots = readiness->get<std::vector<bool>>();
  }
  const GalleryGenerationEvidence evidence{
    .slots = std::move(slots),
    .digest = mmltk::controller::explore_visible_indices_digest(visible_indices),
    .source_revision = scalar(record, "source_revision"),
    .snapshot_revision = scalar(record, "source_observation_revision"),
    .ready_slots = std::move(ready_slots),
  };
  const auto existing = gallery_generations.find(generation);
  if (existing != gallery_generations.end()) {
    bounds_valid = bounds_valid && existing->second.slots == evidence.slots &&
                   existing->second.digest == evidence.digest;
    if (evidence.source_revision >= existing->second.source_revision) {
      existing->second.source_revision = evidence.source_revision;
      existing->second.snapshot_revision = evidence.snapshot_revision;
      existing->second.ready_slots = evidence.ready_slots;
    }
  } else if (gallery_generations.size() == kAcceptanceGenerationLimit) {
    bounds_valid = false;
  } else {
    gallery_generations.emplace(generation, evidence);
  }
}

namespace {
std::optional<std::uint64_t> progress_integer(const nlohmann::json& facts, const char* field) {
  const auto found = facts.find(field);
  if (found == facts.end() || !found->is_number_integer())
    return std::nullopt;
  if (!found->is_number_unsigned() && found->get<std::int64_t>() < 0)
    return std::nullopt;
  return found->get<std::uint64_t>();
}

std::optional<std::size_t> training_progress_case(const nlohmann::json& bar, std::size_t capacity) {
  if (!bar.is_object())
    return std::nullopt;
  const auto index = progress_integer(bar, "case");
  if (!index || *index >= capacity)
    return std::nullopt;
  const bool evaluation = *index % 2U != 0U;
  if (textual(bar, "phase") != (evaluation ? "Validate" : "Train") ||
      textual(bar, "purpose") != (evaluation ? "ScheduledValidation" : "None") ||
      textual(bar, "scope") != "Model" ||
      textual(bar, "weights") != (evaluation ? "Ema" : "Ordinary") ||
      progress_integer(bar, "model") != 0U || !progress_integer(bar, "generation").value_or(0) ||
      !progress_integer(bar, "sequence").value_or(0))
    return std::nullopt;
  const auto saved = bar.find("saved"), dark = bar.find("dark");
  if (saved == bar.end() || !saved->is_boolean() ||
      saved->get<bool>() != (*index == 2U || *index == 3U) || dark == bar.end() ||
      !dark->is_boolean() || dark->get<bool>() != (*index >= 4U))
    return std::nullopt;
  for (const auto* field : {"width", "height"}) {
    const auto dimension = bar.find(field);
    if (dimension == bar.end() || !dimension->is_number())
      return std::nullopt;
    const auto value = dimension->get<double>();
    if (!std::isfinite(value) || value <= 0.0)
      return std::nullopt;
  }
  const auto completed = progress_integer(bar, "completed").value_or(0),
             total = progress_integer(bar, "total").value_or(0);
  const auto width = progress_integer(bar, "canvas_width").value_or(0),
             fill = progress_integer(bar, "filled").value_or(0);
  if (!completed || completed >= total || !fill || fill >= width ||
      std::abs(static_cast<double>(fill) - static_cast<double>(width) *
                                               static_cast<double>(completed) /
                                               static_cast<double>(total)) > 2.5)
    return std::nullopt;
  return static_cast<std::size_t>(*index);
}

std::string dataset_count(std::uint64_t value) {
  std::string result = std::to_string(value);
  for (std::size_t position = result.size(); position > 3U;) {
    position -= 3U;
    result.insert(position, ",");
  }
  return result;
}

std::string dataset_size(std::uint64_t bytes) {
  if (bytes == 0U)
    return "0 KiB";
  constexpr std::array units{"KiB", "MiB", "GiB", "TiB"};
  std::uint64_t divisor = 1024U;
  std::size_t unit = 0U;
  while (unit + 1U < units.size() && bytes >= divisor * 1024U) {
    divisor *= 1024U;
    ++unit;
  }
  const std::uint64_t precision = bytes < 1024U ? 1000U : 10U;
  const auto fraction = ((bytes % divisor) * precision + divisor / 2U) / divisor;
  const auto whole = bytes / divisor + fraction / precision;
  std::string decimals = std::to_string(fraction % precision);
  if (precision == 1000U)
    decimals.insert(0U, 3U - decimals.size(), '0');
  return dataset_count(whole) + "." + decimals + " " + units[unit];
}

std::string dataset_quantity(const nlohmann::json& facts, bool bytes, bool known, bool complete) {
  const auto completed = facts.at("completed").get<std::uint64_t>(),
             total = facts.at("total").get<std::uint64_t>();
  const auto format = bytes ? dataset_size : dataset_count;
  if (known && complete && completed == total)
    return format(completed);
  return format(completed) + " / " + (known ? format(total) : "?");
}

std::optional<std::string> dataset_native_caption(const nlohmann::json& facts,
                                                  std::string_view id) {
  using namespace mmltk::backend::data;
  if (!facts.is_object() || !facts.contains("generation") ||
      !facts["generation"].is_number_unsigned() || facts["generation"] == 0U ||
      !facts.contains("completed") || !facts["completed"].is_number_unsigned() ||
      !facts.contains("total") || !facts["total"].is_number_unsigned())
    return std::nullopt;
  if (id == "train.dataset.progress.work") {
    if (!facts.contains("phase") || !facts["phase"].is_number_unsigned() || facts["phase"] == 0U ||
        facts["phase"] > static_cast<std::uint8_t>(DatasetCompilePhase::Publishing))
      return std::nullopt;
    const auto phase = static_cast<DatasetCompilePhase>(facts["phase"].get<std::uint8_t>());
    std::string label(dataset_compile_phase_label(phase));
    label[0] = static_cast<char>(label[0] - 'a' + 'A');
    return label + " · " +
           dataset_quantity(facts,
                            phase == DatasetCompilePhase::Downloading ||
                                phase == DatasetCompilePhase::Extracting,
                            facts["total"] != 0U, false);
  }
  if (!facts.contains("activity") || !facts["activity"].is_number_unsigned() ||
      facts["activity"] > static_cast<std::uint8_t>(DatasetCompileActivity::Complete) ||
      !facts.contains("known") || !facts["known"].is_boolean() || !facts.contains("active") ||
      !facts["active"].is_boolean() || !facts.contains("complete") ||
      !facts["complete"].is_boolean() || !facts.contains("invalidated") ||
      !facts["invalidated"].is_number_unsigned() || !facts.contains("unit") ||
      !facts["unit"].is_number_unsigned() ||
      facts["unit"] > static_cast<std::uint8_t>(DatasetCompileUnit::Rows))
    return std::nullopt;
  const bool acquisition = id == "train.dataset.progress.acquisition";
  const std::string label = acquisition                             ? "Acquisition"
                            : id == "train.dataset.progress.labels" ? "Labels/masks"
                                                                    : "Pixels";
  const auto activity = static_cast<DatasetCompileActivity>(facts["activity"].get<std::uint8_t>());
  const auto unit = static_cast<DatasetCompileUnit>(facts["unit"].get<std::uint8_t>());
  const bool known = facts["known"].get<bool>(), active = facts["active"].get<bool>(),
             complete = facts["complete"].get<bool>();
  if ((active && complete) || (known && facts["completed"] > facts["total"]))
    return std::nullopt;
  std::string status;
  if (activity == DatasetCompileActivity::Unnecessary)
    status = "No acquisition needed";
  else if (complete)
    status = "Complete";
  else if (!active)
    status = "Waiting";
  else
    switch (activity) {
      case DatasetCompileActivity::Waiting:
        status = "Waiting";
        break;
      case DatasetCompileActivity::Unnecessary:
        status = "No acquisition needed";
        break;
      case DatasetCompileActivity::Acquiring:
        status = "Acquiring sources";
        break;
      case DatasetCompileActivity::Normalizing:
        status = "Normalizing annotations";
        break;
      case DatasetCompileActivity::Preparing:
        status = "Preparing labels and masks";
        break;
      case DatasetCompileActivity::Compiling:
        status = "Compiling image pixels";
        break;
      case DatasetCompileActivity::Complete:
        status = "Complete";
        break;
    }
  std::string expected =
      label + "\n" + status + " · " +
      dataset_quantity(facts, unit == DatasetCompileUnit::Bytes, known, complete);
  switch (unit) {
    case DatasetCompileUnit::Rows:
      expected += " rows";
      break;
    case DatasetCompileUnit::Images:
      expected += " images";
      break;
    case DatasetCompileUnit::Items:
    case DatasetCompileUnit::Bytes:
      break;
  }
  const auto invalidated = facts["invalidated"].get<std::uint64_t>();
  if (invalidated != 0U)
    expected += " · " + dataset_count(invalidated) + " invalidated by repair";
  return expected;
}
}  // namespace

void BrowserAudit::audit_dataset_geometry(std::uint64_t key) {
  const bool narrow = key >= 80U;
  const auto finite = [](const auto& rectangle) {
    return std::ranges::all_of(rectangle, [](double value) { return std::isfinite(value); });
  };
  if (!dataset_viewport || !finite(*dataset_viewport) || (*dataset_viewport)[2] <= 0.0 ||
      (*dataset_viewport)[3] <= 0.0) {
    dataset_geometry_valid = false;
    return;
  }
  const auto contains = [](const auto& outer, const auto& inner) {
    return inner[0] >= outer[0] - 0.1 && inner[1] >= outer[1] - 0.1 &&
           inner[0] + inner[2] <= outer[0] + outer[2] + 0.1 &&
           inner[1] + inner[3] <= outer[1] + outer[3] + 0.1;
  };
  const auto visible = [](const auto& bounds, const auto& clip) {
    const double left = std::max(bounds[0], clip[0]), top = std::max(bounds[1], clip[1]);
    return std::array{left, top,
                      std::max(0.0, std::min(bounds[0] + bounds[2], clip[0] + clip[2]) - left),
                      std::max(0.0, std::min(bounds[1] + bounds[3], clip[1] + clip[3]) - top)};
  };
  const auto choices = dataset_draw_rows.find("train.dataset.benchmark_choices"),
             coconut = dataset_draw_rows.find("train.dataset.coconut_options");
  const auto custom = dataset_paints.find("train.dataset.benchmark.custom"),
             recipe = dataset_paints.find("train.dataset.benchmark.coconut");
  for (const auto& [id, paint] : dataset_paints) {
    const bool peer =
        id == "train.dataset.benchmark.custom" || id == "train.dataset.benchmark.coconut";
    // During an outer collapse its operation intentionally hides descendants;
    // its retained drawing still must remain inside that outer disclosure.
    const auto disclosure = peer || coconut == dataset_draw_rows.end() ? choices : coconut;
    bool valid = paint.fields == 15U && finite(paint.bounds) && finite(paint.label) &&
                 finite(paint.clip) && finite(paint.font) && paint.bounds[2] > 0.0 &&
                 paint.bounds[3] > 0.0 && paint.label[2] > 0.0 && paint.label[3] > 0.0 &&
                 contains(paint.bounds, paint.label) && contains(*dataset_viewport, paint.clip) &&
                 disclosure != dataset_draw_rows.end();
    if (disclosure != dataset_draw_rows.end())
      valid = valid && contains(disclosure->second.first, paint.clip);
    const auto drawn = visible(paint.bounds, paint.clip);
    if (drawn[2] > 0.0 && drawn[3] > 0.0 && drawn[3] < paint.bounds[3] - 0.1)
      dataset_partial_clip = true;
    dataset_geometry_valid = dataset_geometry_valid && valid;
  }
  if (custom != dataset_paints.end() && recipe != dataset_paints.end()) {
    const auto& a = custom->second;
    const auto& b = recipe->second;
    const bool peers = std::abs(a.bounds[0] - b.bounds[0]) < 0.1 &&
                       std::abs(a.label[0] - b.label[0]) < 0.1 && a.font[0] > 0.0 &&
                       std::abs(a.font[0] - b.font[0]) < 0.1 &&
                       std::abs(a.font[1] - b.font[1]) < 0.1;
    dataset_geometry_valid = dataset_geometry_valid && peers;
    if (peers)
      dataset_coconut_layouts.emplace(narrow, "peers");
  }
  const auto recovery = dataset_paints.find("train.dataset.coconut.recover_dropped_masks");
  std::optional<double> nested_start, description_gap, previous_bottom;
  for (const auto* id : {"train.dataset.validation.coconut", "train.dataset.validation.stock",
                         "train.dataset.validation.coconut_stock"}) {
    const auto radio = dataset_paints.find(id),
               description = dataset_paints.find(std::string(id) + ".description");
    if (radio == dataset_paints.end() || description == dataset_paints.end())
      continue;
    const auto& a = radio->second;
    const auto& b = description->second;
    // The description starts at the actual radio label, and below the full radio.
    const double gap = b.bounds[1] - a.bounds[1] - a.bounds[3];
    bool valid = std::abs(b.bounds[0] - a.label[0]) < 0.1 && gap >= 0.0 && b.font[0] > 0.0 &&
                 b.font[0] < a.font[0] && b.font[1] > 0.0;
    if (nested_start)
      valid = valid && std::abs(a.bounds[0] - *nested_start) < 0.1 &&
              std::abs(gap - *description_gap) < 0.1 && a.bounds[1] >= *previous_bottom;
    nested_start = a.bounds[0];
    description_gap = gap;
    previous_bottom = b.bounds[1] + b.bounds[3];
    const double lines = b.label[3] / b.font[1];
    valid = valid && lines >= 1.0 - 0.01 && std::abs(lines - std::round(lines)) < 0.01;
    if (recipe != dataset_paints.end())
      valid = valid && a.bounds[0] > recipe->second.bounds[0];
    else if (coconut != dataset_draw_rows.end())
      valid = valid && a.bounds[0] > coconut->second.first[0];
    else
      continue;
    if (coconut != dataset_draw_rows.end()) {
      const auto& panel = coconut->second.first;
      valid = valid && a.bounds[0] > panel[0] &&
              std::max(a.bounds[0] + a.bounds[2], b.bounds[0] + b.bounds[2]) <=
                  panel[0] + panel[2] + 0.1;
    }
    if (recovery != dataset_paints.end()) {
      const auto& c = recovery->second;
      valid =
          valid && std::abs(c.font[0] - b.font[0]) < 0.1 && std::abs(c.font[1] - b.font[1]) < 0.1;
      const double recovery_lines = c.label[3] / b.font[1];
      valid = valid && std::abs(c.bounds[0] - a.bounds[0]) < 0.1 && recovery_lines >= 1.0 - 0.01 &&
              std::abs(recovery_lines - std::round(recovery_lines)) < 0.01;
      if (dataset_draw_rows.contains("train.dataset.coconut.recover_dropped_masks")) {
        valid = valid && c.reference && std::abs((*c.reference)[0] - c.label[2]) < 0.2 &&
                std::abs((*c.reference)[1] - c.label[3]) < 0.2 &&
                std::abs((*c.reference)[2] - b.font[0]) < 0.1 &&
                std::abs((*c.reference)[3] - b.font[1]) < 0.1;
      }
      if (valid && c.reference) {
        dataset_coconut_layouts.emplace(narrow, "recovery");
      }
    }
    dataset_geometry_valid = dataset_geometry_valid && valid;
    if (valid)
      dataset_coconut_layouts.emplace(narrow, id);
  }
  // A visible identified layout is not sufficient: it must have reached draw.
  for (const auto& [id, row] : dataset_draw_rows) {
    if (id != "train.dataset.coconut.recover_dropped_masks" &&
        !id.starts_with("train.dataset.validation.") && id != "train.dataset.benchmark.custom" &&
        id != "train.dataset.benchmark.coconut")
      continue;
    const auto clipped = visible(row.first, *dataset_viewport);
    if (clipped[2] > 0.1 && clipped[3] > 0.1 && !dataset_paints.contains(id))
      dataset_geometry_valid = false;
  }
}

bool BrowserAudit::dataset_transitions_complete() const {
  if (!dataset_geometry_valid || !dataset_partial_clip)
    return false;
  for (const bool narrow : {false, true})
    for (const auto* id :
         {"train.dataset.benchmark.custom", "train.dataset.benchmark.coconut",
          "train.dataset.coconut.recover_dropped_masks", "train.dataset.validation.coconut",
          "train.dataset.validation.stock", "train.dataset.validation.coconut_stock",
          "train.dataset.validation.coconut.description",
          "train.dataset.validation.stock.description",
          "train.dataset.validation.coconut_stock.description"})
      if (!dataset_label_pixels.contains({narrow, id}))
        return false;
  for (const bool narrow : {false, true})
    for (const auto* id :
         {"peers", "recovery", "train.dataset.validation.coconut", "train.dataset.validation.stock",
          "train.dataset.validation.coconut_stock"})
      if (!dataset_coconut_layouts.contains({narrow, id}))
        return false;
  if (!dataset_dividers_valid || !dataset_hidden_input || !dataset_reversal || !dataset_drag_edit ||
      !dataset_offscreen_release)
    return false;
  for (const auto* id : {"train.dataset.benchmark_divider", "train.dataset.dimensions_divider"})
    if (!dataset_divider_pixels.contains({12U, id}))
      return false;
  for (std::uint64_t index = 0U; index < 12U; ++index) {
    const auto before = dataset_transition_frames.find(20U + index),
               after = dataset_transition_frames.find(1U + index);
    if (before == dataset_transition_frames.end() || before->second.empty() ||
        after == dataset_transition_frames.end() || after->second.empty())
      return false;
    const auto baseline = before->second.back();
    for (const auto& frame : after->second)
      if (std::abs(frame[0] - baseline[0]) > 1.0 || std::abs(frame[3] - baseline[3]) > 1.0 ||
          !std::equal(frame.begin() + 4, frame.end(), baseline.begin() + 4,
                      [](double a, double b) { return std::abs(a - b) < 0.1; }))
        return false;
    const double target = after->second.back()[2];
    if (index != 5U && std::abs(target - baseline[2]) > 1.0 &&
        !std::ranges::any_of(after->second, [baseline, target](const auto& frame) {
          return frame[2] > std::min(target, baseline[2]) &&
                 frame[2] < std::max(target, baseline[2]);
        }))
      return false;
  }
  for (const auto before_key : {40U, 80U}) {
    const auto before = dataset_transition_frames.find(before_key),
               after = dataset_transition_frames.find(before_key + 1U);
    if (before == dataset_transition_frames.end() || before->second.empty() ||
        after == dataset_transition_frames.end() || after->second.empty())
      return false;
    const auto& original = before->second.back();
    for (const auto& frame : after->second)
      if (!std::equal(frame.begin() + 4, frame.end(), original.begin() + 4,
                      [](double a, double b) { return std::abs(a - b) < 0.1; }))
        return false;
    const double baseline = original[2], target = after->second.back()[2];
    if (std::abs(target - baseline) > 1.0 &&
        !std::ranges::any_of(after->second, [baseline, target](const auto& frame) {
          return frame[2] > std::min(target, baseline) && frame[2] < std::max(target, baseline);
        }))
      return false;
  }
  const auto& closing = dataset_transition_frames.at(6U);
  const double full = dataset_transition_frames.at(25U).back()[1];
  if (!std::ranges::any_of(closing,
                           [full](const auto& frame) { return frame[1] > 0.0 && frame[1] < full; }))
    return false;
  const auto& opening = dataset_transition_frames.at(7U);
  const double reversed = dataset_transition_frames.at(26U).back()[1];
  if (!std::ranges::any_of(opening, [reversed, full](const auto& frame) {
        return frame[1] > reversed && frame[1] < full;
      }))
    return false;
  for (const auto key : {50U, 51U, 52U})
    if (!dataset_transition_frames.contains(key) || dataset_transition_frames.at(key).empty())
      return false;
  const double expanded = dataset_transition_frames.at(51U).back()[2];
  return expanded > 0.0 && dataset_transition_frames.at(52U).back()[2] == 0.0 &&
         std::ranges::any_of(dataset_transition_frames.at(51U), [expanded](const auto& frame) {
           return frame[2] > 0.0 && frame[2] < expanded;
         });
}

bool BrowserAudit::compile_resize_complete(std::uint64_t generation) const {
  const auto found = compile_resize_steps.find(generation);
  return compile_resize_valid && found != compile_resize_steps.end() &&
         found->second == std::set<unsigned>{0, 1, 2, 3};
}

bool BrowserAudit::dataset_presentation_complete() const {
  if (!dataset_status_valid || !dataset_narrow_status_readable)
    return false;
  if (!dataset_presentation_valid || dataset_custody_cases != 6U || dataset_custody_state != 0U ||
      dataset_custody_drains != 3U || dataset_retired_scope != 0U ||
      dataset_fixture_cases.size() != 36U || dataset_fixture_pixels.size() != 36U)
    return false;
  for (const auto base : {200U, 209U, 218U, 227U}) {
    for (std::uint64_t stage = 0U; stage < 9U; ++stage) {
      if (!dataset_fixture_heights.contains(base + stage))
        return false;
      for (const auto* id : {"train.dataset.benchmark_divider", "train.dataset.dimensions_divider"})
        if (!dataset_divider_pixels.contains({base + stage, id}))
          return false;
    }
    const double held = dataset_fixture_heights.at(base);
    for (std::uint64_t stage = 1U; stage < 5U; ++stage)
      if (std::abs(dataset_fixture_heights.at(base + stage) - held) > 0.5)
        return false;
    const double terminal = dataset_fixture_heights.at(base + 5U);
    if (terminal >= held || dataset_fixture_heights.at(base + 6U) != 0.0 ||
        dataset_fixture_heights.at(base + 8U) >= held ||
        !dataset_fixture_frames.contains(base + 5U))
      return false;
    if (!std::ranges::any_of(dataset_fixture_frames.at(base + 5U), [held, terminal](double height) {
          return height > terminal && height < held;
        }))
      return false;
  }
  return true;
}

auto BrowserAudit::consume(const nlohmann::json& record) -> void {
  atlas_draws.consume(record);
  const std::string event = record.value("event", "");
  if (event == "firefox.adapter.selected") {
    const auto display = record.value("display_pci_bus_id", "");
    if (display.empty() || record.value("adapter_pci_bus_id", "") != display)
      workspace_protocol_failure = true;
  } else if (event == "iced.surface.renderer_reconstructed")
    ++renderer_reconstructions[record.value("requested_surface", "")];
  else if (event == "iced.surface.draw_encoded") {
    owned_atlas_seen = atlas_draws.seen;
    const auto control = record.value("control", "");
    if (control == kExploreGalleryControl && atlas_draws.last_draw)
      owned_atlas_current = true;
    else if (control == EXPLORE_DETAIL_WORKSPACE || control == "workflow.visual.workspace")
      owned_atlas_current = false;
  } else if (event == "iced.surface.sample_draw_missing") {
    const auto control = record.value("control", "");
    if (!owned_atlas_interrupted && owned_atlas_current &&
        (control.empty() || control == kExploreGalleryControl))
      owned_atlas_failure.capture("owned_atlas_sample_draw_missing", record, [&] {
        const auto& prior =
            atlas_draws.overlap_draw ? atlas_draws.overlap_draw : prior_scenario_atlas_draw;
        nlohmann::json context{{"browser_ordinal", ordinal + 1U},
                               {"owned_atlas_current", owned_atlas_current}};
        if (prior)
          context["prior"] = *prior;
        return context;
      });
    owned_atlas_interrupted =
        owned_atlas_interrupted ||
        (owned_atlas_current && (control.empty() || control == kExploreGalleryControl));
  }
  ++ordinal;
  if (record.contains("custody_scope") || record.contains("custody_case")) {
    const auto step = scalar(record, "custody_case");
    const auto control = record.value("control", "");
    const unsigned bit = event == "integration.dataset_pixels" && control == "dataset.presentation"
                             ? 1U
                         : event == "integration.dataset_divider_pixels" &&
                                 control == "train.dataset.benchmark_divider"
                             ? 2U
                         : event == "integration.dataset_divider_pixels" &&
                                 control == "train.dataset.dimensions_divider"
                             ? 4U
                             : 0U;
    const bool valid = bit != 0U && (dataset_custody_reports & bit) == 0U &&
                       (step == 1U || step == 3U || step == 6U) &&
                       step == dataset_custody_cases + 1U &&
                       scalar(record, "custody_scope") == dataset_custody_scope &&
                       dataset_custody_state != 0U && scalar(record, "a") == 200U;
    dataset_presentation_valid = dataset_presentation_valid && valid;
    if (valid)
      dataset_custody_reports |= bit;
  }
  if (event == "iced.surface.scroll_stage" && record.value("control", "") == "held-visible" &&
      atlas_draws.valid && atlas_draws.held_stages.contains("held-visible"))
    held_visible_ordinal = ordinal;
  if (event == "iced.gallery.source")
    consume_gallery_generation(record);
  if (event == "integration.phase_progress") {
    const auto deadline_class =
        frameworks::reflection::try_enum_from_name<controller::contracts::IntegrationProgressClass>(
            record.value("control", ""));
    const std::string phase = record.value("detail", "");
    bounds_valid = bounds_valid && deadline_class && !phase.empty();
    if (deadline_class && !phase.empty()) {
      if (phase == phase_progress_name) {
        bounds_valid = bounds_valid && phase_progress_class == deadline_class;
      } else {
        phase_progress_class = deadline_class;
        phase_progress_name = phase;
        operation_progress_in_phase = false;
        ++phase_progress_revision;
      }
    }
  } else if (event == "integration.scratch.pixels") {
    const auto key = std::pair{record.value("stage", 99U), record.value("index", 99U)};
    if (key.first > 3 || key.second > 2 || !scratch_pixels.emplace(key, record).second)
      scratch_invalid = true;
  } else if (event == "integration.scratch.prepared" ||
             event == "integration.scratch.fresh-session" ||
             event == "integration.scratch.resumed-session") {
    if (!scratch_records.emplace(event, record).second)
      scratch_invalid = true;
  } else if (event == "integration.keypoint.catalog") {
    const auto key = std::pair{record.value("control", ""), record.value("detail", "")};
    if (keypoint_catalog.size() >= 2 * mmltk::backend::models::rfdetr::kPresetCatalog.size() ||
        !keypoint_catalog.emplace(key, record).second)
      keypoint_catalog_invalid = true;
  } else if (event == "integration.keypoint.training-artifact" ||
             event == "integration.keypoint.training-output") {
    auto& evidence = event == "integration.keypoint.training-artifact" ? keypoint_training_artifact
                                                                       : keypoint_training_output;
    if (!evidence.is_null())
      keypoint_catalog_invalid = true;
    else
      evidence = record;
  } else if (event == "integration.workflow.completed" &&
             (textual(record, "detail") == "live-empty-document" ||
              textual(record, "detail") == "live-filtered-document")) {
    if (!live_imports.emplace(textual(record, "detail"), record).second)
      keypoint_pixel_invalid = true;
  } else if (event == "integration.workflow.pixels" &&
             (record.contains("native_joints") ||
              record.value("detail", "").starts_with("keypoint-"))) {
    const auto stage = record.value("detail", "");
    if (!keypoint_pixels.emplace(stage, record).second)
      keypoint_pixel_invalid = true;
  } else if (event == "integration.workflow.pixels" &&
             record.value("detail", "") == "validate-to-explore") {
    const auto sampled = scalar(record, "c"), colored = scalar(record, "d");
    const auto width = scalar(record, "sample_width"), height = scalar(record, "sample_height");
    validate_to_explore_pixels =
        record.value("control", "") == kExploreGalleryControl && scalar(record, "a") != 0U &&
        scalar(record, "b") != 0U && record.value("ready_tile", false) &&
        record.value("matched", false) && record.contains("compiled_index") && width > 0U &&
        width <= 8U && height > 0U && height <= 8U && sampled == width * height && colored >= 12U &&
        colored <= sampled && colored * 2U >= sampled;
  } else if (event == "integration.workflow.progress") {
    auto bar = nlohmann::json::parse(textual(record, "detail"), nullptr, false);
    if (bar.is_object()) {
      constexpr std::pair<const char*, const char*> fields[]{
        {"a", "completed"}, {"b", "total"}, {"c", "canvas_width"}, {"d", "filled"}};
      for (const auto& [measurement, field] : fields) {
        const auto value = record.find(measurement);
        bar[field] = value != record.end() && value->is_string()
                         ? scalar(record, measurement)
                         : progress_integer(record, measurement).value_or(0);
      }
    }
    const auto index = training_progress_case(bar, training_progress_bars.size());
    if (textual(record, "control") != "train.progress.bar" || !index ||
        !training_progress_bars[*index].is_null())
      invalid_progress_bar = true;
    else
      training_progress_bars[*index] = std::move(bar);
  } else if (event == "integration.training_source_run" &&
             record.value("control", "") == "train.metrics.plot" &&
             record.value("detail", "") == "retained-pixels") {
    training_source_runs.push_back(audit_coordinates(record, -1.0));
  } else if (event == "integration.training_sources" &&
             record.value("control", "") == "train.metrics.plot" &&
             record.value("detail", "") == "retained-pixels") {
    training_sources.push_back(audit_coordinates(record, -1.0));
  } else if (event == "integration.validation_progressive") {
    validation_progressive.push_back(record);
  } else if (event == "integration.validation_restored_tile") {
    validation_restored_tiles.push_back(record);
  } else if (event == "integration.validation_saved_sample") {
    validation_saved_samples.push_back(record);
  } else if (event == "integration.workflow_gpu_layout") {
    workflow_gpu_layout[{record.value("detail", ""), record.value("control", "")}] =
        audit_coordinates(record);
  } else if (event == "integration.workflow_precision_focus") {
    workflow_precision_focus[record.value("control", "")] = numeric(record, "a") == 1.0;
  } else if (event == "integration.workflow_keyboard") {
    const auto key = record.value("detail", "");
    if (key == "Space" || key == "Enter")
      workflow_keyboard[record.value("control", "")] = key;
  } else if (event == "integration.workflow_precision_selected") {
    if (numeric(record, "a") > 0 && numeric(record, "b") == 1)
      workflow_precision_selected[record.value("control", "")].insert(record.value("detail", ""));
  } else if (event == "integration.workflow_gpu_selected") {
    workflow_gpu_selected[record.value("control", "")] = audit_coordinates(record);
  } else if (event == "integration.validation_layout" || event == "integration.validation_text") {
    validation_layout[{record.value("detail", ""), record.value("control", "")}] =
        audit_coordinates(record);
  } else if (event == "integration.validation_confidence_edit") {
    validation_confidence_edits.push_back(record);
  } else if (event == "integration.validation_confidence_pixels") {
    validation_confidence_pixels.push_back(record);
  } else if (event == "integration.prediction.saving") {
    const auto index = numeric(record, "a", -1.0);
    if (index >= 0.0 && index < 3.0 && index == std::floor(index) && numeric(record, "b") == 1.0)
      prediction_saving_controls[static_cast<std::size_t>(index)] = true;
    else
      prediction_failure.capture("prediction saving-control evidence is invalid", record,
                                 [] { return nlohmann::json::object(); });
  } else if (event == "integration.prediction.no_output") {
    const auto stage = record.value("detail", "");
    const std::filesystem::path directory = record.value("control", "");
    const auto claim = directory / ".mmltk-run-claim";
    const auto processed = scalar(record, "a");
    std::error_code error;
    bool claim_only = std::filesystem::is_directory(claim, error) &&
                      std::filesystem::is_empty(claim, error) && !error;
    std::filesystem::path unexpected_entry;
    if (claim_only) {
      for (std::filesystem::directory_iterator entries(directory, error), end;
           !error && entries != end; entries.increment(error)) {
        if (entries->path() != claim) {
          unexpected_entry = entries->path();
          claim_only = false;
          break;
        }
      }
      claim_only = claim_only && !error;
    }
    const std::size_t index = stage == "compiled" ? 0U
                              : stage == "image"  ? 1U
                                                  : prediction_no_outputs.size();
    const auto expected = index < prediction_processed.size() ? prediction_processed[index] : 0U;
    const bool valid = claim_only && processed > 0U && processed == expected;
    if (index < prediction_no_outputs.size())
      prediction_no_outputs[index] = valid;
    if (!valid)
      prediction_failure.capture(
          "prediction media-disabled output differs from its reserved run", record, [&] {
            return nlohmann::json{{"claim_only", claim_only},
                                  {"processed", processed},
                                  {"expected_processed", expected},
                                  {"filesystem_error", error.message()},
                                  {"unexpected_entry", unexpected_entry.string()}};
          });
  } else if (event == "integration.prediction.output") {
    const auto stage = record.value("detail", "");
    const auto path = record.value("control", "");
    const bool directory = numeric(record, "d") > 0.0;
    const bool no_json = numeric(record, "c", -1.0) == 0.0;
    const auto samples = scalar(record, "a");
    const auto processed = scalar(record, "b");
    const std::size_t index = stage == "compiled" ? 0U
                              : stage == "image"  ? 1U
                              : stage == "video"  ? 2U
                              : stage == "stop"   ? 3U
                                                  : prediction_outputs.size();
    if (index == 0U)
      prediction_outputs[0] = directory && no_json && path.ends_with(".png") && samples > 0U &&
                              saved_prediction_file(path, stage, samples);
    else if (index == 1U)
      prediction_outputs[1] = directory && no_json && path.ends_with("/sample.png") &&
                              samples == 1U && saved_prediction_file(path, stage, 1U);
    else if (index == 2U)
      prediction_outputs[2] = directory && path.ends_with("/prediction.mkv") && processed > 0U &&
                              no_json && saved_prediction_file(path, stage, processed);
    else if (index == 3U)
      prediction_outputs[3] = directory && path.ends_with("/prediction.partial.mkv") && no_json &&
                              saved_prediction_file(path, stage, 0U);
    if (index == 0U && prediction_outputs[0])
      prediction_processed[0] = processed;
    else if (index == 1U && prediction_outputs[1])
      prediction_processed[1] = processed;
    if (index >= prediction_outputs.size() || !prediction_outputs[index])
      prediction_failure.capture("prediction saved-media verification failed", record, [&] {
        return nlohmann::json{{"directory_admitted", directory},
                              {"no_json", no_json},
                              {"samples", samples},
                              {"processed", processed}};
      });
  } else if (event == "integration.workflow.operation_admitted") {
    const auto name = record.value("control", "");
    const auto generation = scalar(record, "a");
    if ((name != "train" && name != "validate" && name != "predict" && name != "export") ||
        generation == 0U)
      workflow_gpu_invalid = true;
    else {
      auto& admissions = workflow_gpu_admissions[name];
      if (admissions.size() >= 64U && !admissions.contains(generation))
        workflow_gpu_invalid = true;
      else
        admissions.insert(generation);
    }
  } else if (event == "integration.workflow.operation_progress") {
    constexpr std::array<std::string_view, 4U> primary_controls{
      "train.primary", "validate.primary", "predict.primary", "export.primary"};
    const auto control = std::ranges::find(primary_controls, record.value("control", ""));
    const auto native_progress = std::pair{scalar(record, "a"), scalar(record, "b")};
    if (control != primary_controls.end() && native_progress.first != 0U &&
        native_progress.second != 0U &&
        phase_progress_class == controller::contracts::IntegrationProgressClass::work &&
        phase_progress_name == "Workflows(" + record.value("detail", "") + ")") {
      auto name = std::string{*control};
      name.resize(name.find('.'));
      auto& observed = workflow_gpu_operations[name];
      if (observed.size() >= 64U && !observed.contains(native_progress.first))
        workflow_gpu_invalid = true;
      else
        observed.insert(native_progress.first);
      auto& prior = workflow_progress[static_cast<std::size_t>(control - primary_controls.begin())];
      if (native_progress > prior) {
        prior = native_progress;
        operation_progress_in_phase = true;
        ++work_progress_revision;
      }
    }
  } else if (event == "integration.explore_reopen_wait") {
    const auto revision = scalar(record, "a");
    if (revision > reopen_snapshot_progress) {
      reopen_snapshot_progress = revision;
      ++work_progress_revision;
    }
  } else if (event == "integration.explore_reopen_draw") {
    const auto presentation_revision = scalar(record, "d");
    if (presentation_revision > reopen_draw_progress) {
      reopen_draw_progress = presentation_revision;
      ++work_progress_revision;
    }
  } else if (event == "integration.control_bounds") {
    const std::string control = record.value("control", "");
    const double width = numeric(record, "c");
    const double height = numeric(record, "d");
    const Bounds bounds{
      .x = numeric(record, "a"),
      .y = numeric(record, "b"),
      .width = width,
      .height = height,
    };
    bounds_valid = bounds_valid && !control.empty() && width > 0.0 && height > 0.0;
    if (!control.empty())
      controls.insert(control);
    // CLEANUP-IGNORE: Each stable visual control maps to a distinct acceptance-evidence slot.
    if (control == EXPLORE_DATASET_PANE)
      explore_dataset = bounds;
    else if (control == kExploreGalleryControl)
      explore_gallery = bounds;
    else if (control == EXPLORE_DETAILS_PANE)
      explore_details = bounds;
    else if (control == COMPILE_DATASET && record.value("detail", "") == "compile-placement")
      compile_action = bounds;
    else if (control == COMPILE_PROGRESS && record.value("detail", "") == "compile-placement")
      compile_progress = bounds;
    else if (control == TRAIN_MODEL_CARD)
      model_card = bounds;
    else if (control == TRAIN_MODEL_PROGRESS)
      model_progress = bounds;
    else if (control == TRAIN_MODEL_SELECTOR)
      model_parts[0] = bounds;
    else if (control == TRAIN_MODEL_CHOOSER)
      model_parts[1] = bounds;
    else if (control == TRAIN_MODEL_DIVIDER)
      model_parts[2] = bounds;
    else if (control == TRAIN_MODEL_CUSTOM)
      model_parts[3] = bounds;
    else if (control == TRAIN_MODEL_STATUS)
      model_parts[4] = bounds;
    else if (control == TRAIN_MODEL_ACTION)
      model_parts[5] = bounds;
    else if (control == SETTINGS_MODAL)
      settings_modal = bounds;
    else if (control == SETTINGS_FOOTER)
      settings_footer = bounds;
    else if (control == "settings.preferences.scroll")
      settings_preferences = bounds;
    else if (control == SETTINGS_RESET)
      settings_reset = bounds;
    else if (control == SETTINGS_CLOSE)
      settings_close = bounds;
    else if (control == "settings.group.appearance")
      settings_appearance = bounds;
    else if (control == "settings.group.typography")
      settings_typography = bounds;
    else if (control == "settings.group.environment")
      settings_environment = bounds;
    else if (control == "settings.show_fps")
      settings_show_fps = bounds;
    else if (control == STATUS_PANEL)
      status_panel = bounds;
    else if (control == STATUS_COPY)
      status_copy = bounds;
    else if (control == STATUS_DISMISS)
      status_dismiss = bounds;
    else if (control == BENCHMARK_OVERRIDE)
      benchmark_override = bounds;
    else if (control == ANNOTATION_SIDEBAR)
      annotation_sidebar = bounds;
    else if (control == ANNOTATION_TIMELINE)
      annotation_timeline = bounds;
    else if (control == ANNOTATION_OPERATION)
      annotation_operation = bounds;
    else if (control == ANNOTATION_STOP)
      annotation_stop = bounds;
    else if (control == ANNOTATION_BRUSH_RADIUS)
      annotation_brush = bounds;
    else if (control.starts_with("annotation.tool."))
      annotation_tool_control = bounds;
    for (std::size_t index = 0; index < SETTINGS_NUMERIC_CONTROLS.size(); ++index) {
      if (control == SETTINGS_NUMERIC_CONTROLS[index])
        settings_numeric_controls[index] = bounds;
      else if (control == std::string{SETTINGS_NUMERIC_CONTROLS[index]} + ".label")
        settings_numeric_labels[index] = bounds;
      else if (control == std::string{SETTINGS_NUMERIC_CONTROLS[index]} + ".value")
        settings_numeric_values[index] = bounds;
    }
  } else if (event == "integration.advanced_field") {
    const Bounds bounds{
      .x = numeric(record, "a"),
      .y = numeric(record, "b"),
      .width = numeric(record, "c"),
      .height = numeric(record, "d"),
    };
    const std::string field_detail = record.value("detail", "");
    const auto indexed = [&field_detail, &bounds](const std::string_view prefix, auto& output) {
      if (!field_detail.starts_with(prefix))
        return false;
      std::size_t index = 0U;
      const std::string_view suffix{field_detail.data() + prefix.size(),
                                    field_detail.size() - prefix.size()};
      const auto parsed = std::from_chars(suffix.data(), suffix.data() + suffix.size(), index);
      if (parsed.ec != std::errc{} || parsed.ptr != suffix.data() + suffix.size() ||
          index >= output.size())
        return false;
      output[index] = bounds;
      return true;
    };
    if (field_detail == "container")
      advanced_container = bounds;
    else if (field_detail == "training-basics")
      training_basics = bounds;
    else if (field_detail == "training-grid")
      advanced_training_grid = bounds;
    else if (field_detail == "worker-counts")
      advanced_workers[0] = bounds;
    else if (field_detail == "worker-caps")
      advanced_workers[1] = bounds;
    else if (field_detail == "worker-apply")
      advanced_workers[2] = bounds;
    else if (field_detail == "assignment")
      advanced_assignment = bounds;
    else if (field_detail == "dn-toggle")
      advanced_denoising_toggle = bounds;
    else if (field_detail == "rank-batch")
      advanced_rank_batch = bounds;
    else if (field_detail == "aggregate-batch")
      advanced_aggregate_batch = bounds;
    else if (field_detail == "train-lanes")
      advanced_train_lanes = bounds;
    else if (field_detail == "validation-lanes")
      advanced_validation_lanes = bounds;
    else if (!indexed("fixed-", advanced_fixed) && !indexed("effective-", advanced_effective) &&
             !indexed("match-free-", advanced_match_free) &&
             !indexed("augmentation-", advanced_augmentation))
      static_cast<void>(indexed("dn-", advanced_denoising));
  } else if (event == "integration.page_region") {
    const std::string control = record.value("control", "");
    const std::string page = record.value("detail", "");
    const Bounds bounds{
      .x = numeric(record, "a"),
      .y = numeric(record, "b"),
      .width = numeric(record, "c"),
      .height = numeric(record, "d"),
    };
    bounds_valid = bounds_valid && !control.empty() && !page.empty() && bounds.valid();
    const std::string identity = page + ":" + control;
    page_bounds.insert_or_assign(identity, bounds);
  } else if (event == "integration.fluent_shell") {
    fluent = record.value("control", "") == "navigation" &&
             (record.value("detail", "") == "light" || record.value("detail", "") == "dark") &&
             numeric(record, "a") >= 0.0 && numeric(record, "b") >= 0.0 &&
             numeric(record, "c") >= 0.0 && numeric(record, "d") == 1.0;
  } else if (event == "integration.primary_action.pixels") {
    const std::string control = record.value("control", "");
    const std::string label = record.value("label", "");
    const bool active = record.value("active", false);
    const auto labels = [&]() -> std::pair<std::string_view, std::string_view> {
      if (control == "train.primary")
        return {"Start Training", "Stop Training"};
      if (control == "validate.primary")
        return {"Start Validation", "Stop Validation"};
      if (control == "predict.primary")
        return {"Run Predict", "Stop Predict"};
      if (control == "export.primary")
        return {"Run Export", "Stop Export"};
      if (control == "live.primary")
        return {"Start Live", "Stop Live"};
      if (control == "annotation.save")
        return {"Save Annotations", "Save Annotations"};
      return {};
    }();
    const auto button = measured_bounds(record, "screen_bounds"),
               frame = measured_bounds(record, "frame_bounds"),
               clip = measured_bounds(record, "clip_bounds"),
               text = measured_bounds(record, "label_bounds");
    const bool geometry =
        button && frame && clip && text && clip->contains(*frame, 0.0) &&
        frame->contains(*button, 0.01) && button->contains(*text, 0.01) &&
        std::abs(button->width - record.value("width", 0.0)) < 0.01 &&
        std::abs(button->height - record.value("height", 0.0)) < 0.01 &&
        std::abs(2.0 * (button->x - frame->x) + button->width - frame->width) < 0.01 &&
        std::abs(2.0 * (button->y - frame->y) + button->height - frame->height) < 0.01;
    if (labels.first.empty() || label != (active ? labels.second : labels.first) || !geometry ||
        record.value("segments", -1) != (active ? 10 : 0) || record.value("band_leaks", -1) != 0) {
      failed = true;
    } else {
      if (!active)
        primary_idle_labels.insert(label);
      else {
        const bool dark = record.value("dark", false);
        primary_active_themes.insert(dark);
        const std::string identity = control + (dark ? ":dark" : ":light");
        const double phase = record.value("phase", -1.0);
        if (const auto found = primary_phases.find(identity); found != primary_phases.end()) {
          const double advance = std::fmod(phase - found->second + 1.0, 1.0);
          if (advance >= 0.02 && advance < 0.25)
            primary_phase_progress.insert(identity);
        }
        primary_phases.insert_or_assign(identity, phase);
      }
    }
  } else if (event == "integration.rendered_style") {
    const auto role = record.value("detail", "");
    if ((role == "shared-primary" || role == "shared-secondary") && numeric(record, "d") == 1.0 &&
        (numeric(record, "a") > 0.0 || numeric(record, "b") > 0.0 || numeric(record, "c") > 0.0)) {
      auto& colors = role == "shared-primary" ? shared_primary_colors : shared_secondary_colors;
      const auto id = record.value("control", "");
      colors.insert_or_assign(id, audit_coordinates(record));
      rendered_style_keys.insert_or_assign(id, scalar(record, "render_key"));
    }
    if (record.value("control", "") == BENCHMARK_OVERRIDE &&
        record.value("detail", "") == "benchmark-accent") {
      const auto references = record.value("checkbox", std::vector<double>{});
      const auto ink = audit_coordinates(record);
      const bool valid =
          references.size() == 16 && ink.back() == 1.0 && record.value("marker_ink", 0U) > 0 &&
          record.value("label_ink", 0U) > 0 &&
          std::ranges::all_of(references,
                              [](double channel) { return channel >= 0.0 && channel <= 1.0; }) &&
          std::equal(ink.begin(), ink.end(), references.begin()) &&
          !std::equal(ink.begin(), ink.end(), references.begin() + 4) &&
          std::equal(ink.begin(), ink.end(), references.begin() + 8) &&
          !std::equal(ink.begin(), ink.end(), references.begin() + 12);
      bounds_valid = bounds_valid && valid;
      benchmark_accent = valid;
      rendered_style_keys.insert_or_assign(BENCHMARK_OVERRIDE, scalar(record, "render_key"));
    }
  } else if (event == "integration.rendered_control") {
    const std::string control = record.value("control", "");
    const auto key = scalar(record, "a");
    const double scale = numeric(record, "d");
    bounds_valid =
        bounds_valid && !control.empty() && key != 0U && numeric(record, "b") > 0.0 &&
        numeric(record, "c") > 0.0 && scale > 0.0 && rendered_style_keys.contains(control) &&
        rendered_style_keys.at(control) == key &&
        (!rendered_control_keys.contains(control) || rendered_control_keys.at(control) == key);
    if (!control.empty() && key != 0U) {
      rendered_controls.insert(control);
      rendered_control_keys.insert_or_assign(control, key);
    }
  } else if (event == "integration.model_copy") {
    model_copy = record.value("control", "") == TRAIN_MODEL_CARD &&
                 record.value("detail", "") == "Model" && numeric(record, "a") == 1.0;
  } else if (event == "integration.explore_integer") {
    if (scalar(record, "b") > scalar(record, "a") && scalar(record, "c") == 1U &&
        scalar(record, "d") == 1U) {
      const auto control = record.value("control", "");
      explore_integer_controls.insert(control);
      const auto target = scalar(record, "detail");
      if (target == (std::uint64_t{1} << 53U) + 1U || target == (std::uint64_t{1} << 53U) + 3U) {
        explore_integer_precision = true;
        explore_seed_control = control;
        explore_seed_target = target;
      }
    }
  } else if (event == "integration.explore_integer_paste_baseline") {
    if (!explore_seed_control.empty() && record.value("control", "") == explore_seed_control &&
        scalar(record, "detail") != explore_seed_target && scalar(record, "a") != 0U &&
        scalar(record, "c") == 1U && scalar(record, "d") == 1U)
      explore_paste_baseline = record;
  } else if (event == "integration.explore_integer_paste") {
    if (explore_paste_baseline && record.value("control", "") == explore_seed_control &&
        scalar(record, "detail") == explore_seed_target &&
        scalar(record, "a") == scalar(*explore_paste_baseline, "a") &&
        scalar(record, "b") > scalar(record, "a") && scalar(record, "c") == 1U &&
        scalar(record, "d") == 1U)
      explore_paste_value = record;
  } else if (event == "integration.explore_integer_paste_restored") {
    explore_paste_restored =
        explore_paste_baseline && explore_paste_value &&
        record.value("control", "") == explore_seed_control &&
        scalar(record, "detail") == scalar(*explore_paste_baseline, "detail") &&
        scalar(record, "a") == scalar(*explore_paste_value, "b") &&
        scalar(record, "b") > scalar(record, "a") && scalar(record, "c") == 1U &&
        scalar(record, "d") == 1U;
  } else if (event == "integration.atlas_resize_measured") {
    if (record.value("detail", "") == "detail-layout" && numeric(record, "b") > 0.0 &&
        numeric(record, "c") > 0.0 && scalar(record, "d") == 1U)
      detail_resize_measurements.insert(scalar(record, "a"));
  } else if (event == "integration.atlas_resize") {
    if (numeric(record, "a") > 0.0 && numeric(record, "b") > 0.0 && scalar(record, "c") > 0U &&
        scalar(record, "d") >= scalar(record, "c"))
      measured_resize_returns.insert(record.value("detail", ""));
  } else if (event == "integration.spinnerless") {
    const bool valid =
        numeric(record, "b") == 1.0 && numeric(record, "c") == 1.0 && numeric(record, "d") == 1.0;
    if (record.value("detail", "") == "integer-upper-lower-edges")
      spinnerless_integer = valid;
    else if (record.value("detail", "") == "floating-upper-lower-edges")
      spinnerless_floating = valid;
  } else if (event == "integration.advanced_edit") {
    const bool persisted =
        numeric(record, "c") > numeric(record, "b") && numeric(record, "d") == 1.0;
    if (record.value("detail", "") == "integer")
      advanced_integer_persisted = persisted;
    else if (record.value("detail", "") == "floating")
      advanced_floating_persisted = persisted;
  } else if (event == "integration.show_fps") {
    show_fps_round_trip = control_round_trip(record, "settings.show_fps");
  } else if (event == "integration.workspace_fps") {
    auto label = textual(record, "detail");
    double displayed = 0.0;
    bool valid_text = false;
    if (label.ends_with(" FPS")) {
      label.remove_suffix(4U);
      const auto parsed = std::from_chars(label.data(), label.data() + label.size(), displayed);
      valid_text = parsed.ec == std::errc{} && parsed.ptr == label.data() + label.size();
    }
    workspace_fps_text |=
        record.value("control", "") == kExploreGalleryControl && valid_text &&
        numeric(record, "a") > 0.0 && numeric(record, "b") >= 0.5 &&
        std::abs(displayed - numeric(record, "a") / numeric(record, "b")) <= 0.5 &&
        numeric(record, "c", -1.0) >= 0.0 && numeric(record, "d", -1.0) >= 0.0 &&
        std::abs(numeric(record, "c") - numeric(record, "d")) < 0.01;
  } else if (event == "integration.workspace_fps_pixels") {
    workspace_fps_pixels |= record.value("control", "") == kExploreGalleryControl &&
                            record.value("detail", "") == "visible-counter" &&
                            numeric(record, "a") > 0.0 && numeric(record, "b") >= 0.5 &&
                            numeric(record, "c") >= 12.0 && numeric(record, "d") > 0.0;
  } else if (event == "integration.perceptual_controls") {
    perceptual_controls_round_trip = true;
  } else if (event == "integration.benchmark_inactive") {
    benchmark_inactive = record.value("control", "") == DATASET_BROWSE &&
                         record.value("detail", "") == "unchanged" && numeric(record, "a") == 7.0 &&
                         numeric(record, "b") == 1.0 && numeric(record, "c") > 0.0;
  } else if (event == "integration.benchmark_baseline") {
    if (record.value("detail", "") == "native-settled")
      benchmark_baseline = audit_coordinates(record);
  } else if (event == "integration.benchmark_choice") {
    if (record.value("detail", "") == "native-settled")
      benchmark_choices.insert_or_assign(
          scalar(record, "a"), std::pair{record.value("control", ""), audit_coordinates(record)});
  } else if (event == "integration.benchmark_click") {
    const auto index = scalar(record, "a");
    if (record.value("detail", "") == (index == 2U || index == 3U ? "keyboard" : "real-click") &&
        numeric(record, "b") == 1.0)
      benchmark_clicks.insert_or_assign(index, record.value("control", ""));
  } else if (event == "integration.benchmark_visibility") {
    if (record.value("detail", "") == "current-tree")
      benchmark_visibility.insert_or_assign(
          std::pair{scalar(record, "a"), record.value("control", "")}, audit_coordinates(record));
  } else if (event == "integration.benchmark_override") {
    benchmark_round_trip = control_round_trip(record, BENCHMARK_OVERRIDE);
  } else if (event == "integration.bootstrap") {
    bootstrap = record.value("detail", "") == "typed-bootstrap";
  } else if (event == "integration.dataset_configured") {
    dataset_configured = record.value("detail", "") == "typed-settings" &&
                         record.value("control", "") == COMPILE_RESOLUTION &&
                         scalar(record, "a") != 0U && scalar(record, "b") == 1U;
  } else if (event == "integration.compile_progress") {
    active_compile_generation = scalar(record, "a");
    compile_completed = scalar(record, "b");
    compile_total = scalar(record, "c");
    compile_dropped = scalar(record, "d");
    progress = record.value("control", "") == COMPILE_PROGRESS && scalar(record, "a") != 0U &&
               !record.value("detail", "").empty() &&
               (compile_total == 0U || compile_completed <= compile_total);
    if (progress && progress_ordinal == 0U)
      progress_ordinal = ordinal;
  } else if (event == "integration.dataset_native_work" ||
             event == "integration.dataset_native_track") {
    const auto id = record.value("control", "");
    const auto facts = nlohmann::json::parse(record.value("detail", ""), nullptr, false);
    if (facts.is_discarded() || dataset_native_facts.size() >= 4U ||
        !dataset_native_facts.emplace(id, facts).second)
      dataset_native_valid = false;
  } else if (event == "integration.dataset_label_pixels") {
    const auto key = scalar(record, "a");
    if (((key >= 2U && key <= 5U) || (key >= 121U && key <= 125U)) && numeric(record, "b") > 0.0 &&
        numeric(record, "c") >= 20.0 && scalar(record, "d") == 1U && numeric(record, "line") > 0.0)
      dataset_label_pixels.emplace(key >= 121U, record.value("control", ""));
  } else if (event == "integration.dataset_status_reference") {
    if (dataset_status_reference)
      dataset_status_valid = false;
    dataset_status_reference.emplace(record.value("control", ""), audit_coordinates(record));
  } else if (event == "integration.dataset_status_font") {
    const auto [size, normal, line, height] = audit_coordinates(record);
    const auto reference = std::exchange(dataset_status_reference, std::nullopt);
    const auto [requested, secondary, reference_line, step] =
        reference ? reference->second : std::array<double, 4>{};
    const double minimum = std::min(normal, std::max(secondary, normal - 2.0));
    const bool fitted =
        step == 0.5 &&
        (std::abs(size - minimum) < 0.01 ||
         std::abs((normal - size) / step - std::round((normal - size) / step)) < 0.01);
    const bool valid = reference && reference->first == record.value("control", "") &&
                       requested == normal && secondary > 0.0 && reference_line > 0.0 &&
                       std::isfinite(size) && std::isfinite(normal) && std::isfinite(line) &&
                       std::isfinite(height) && size > 0.0 && size >= minimum && size <= normal &&
                       fitted && std::abs(line - reference_line) < 0.1 && height > 0.0 &&
                       std::abs(height - line) < 0.1;
    dataset_status_valid = dataset_status_valid && valid;
    if (record.value("control", "") == "train.dataset.progress.pixels") {
      if (dataset_pixels_status_font)
        dataset_status_valid = false;
      dataset_pixels_status_font = std::array{size, normal, line, height};
    }
  } else if (event == "integration.dataset_viewport") {
    dataset_viewport = audit_coordinates(record);
  } else if (event == "integration.dataset_label_reference") {
    const auto paint = dataset_paints.find(record.value("control", ""));
    if (paint == dataset_paints.end() || paint->second.reference)
      dataset_geometry_valid = false;
    else
      paint->second.reference = audit_coordinates(record);
  } else if (event == "integration.dataset_paint" || event == "integration.dataset_label" ||
             event == "integration.dataset_clip" || event == "integration.dataset_font") {
    if (dataset_paints.size() < 9U || dataset_paints.contains(record.value("control", ""))) {
      auto& paint = dataset_paints[record.value("control", "")];
      const auto values = audit_coordinates(record);
      const unsigned field = event == "integration.dataset_paint"   ? 1U
                             : event == "integration.dataset_label" ? 2U
                             : event == "integration.dataset_clip"  ? 4U
                                                                    : 8U;
      if (paint.fields & field)
        dataset_geometry_valid = false;
      paint.fields |= field;
      (field == 1U   ? paint.bounds
       : field == 2U ? paint.label
       : field == 4U ? paint.clip
                     : paint.font) = values;
    } else
      dataset_geometry_valid = false;
  } else if (event == "integration.dataset_draw") {
    if (dataset_draw_rows.size() < 32U)
      dataset_draw_rows.insert_or_assign(
          record.value("control", ""),
          std::pair{audit_coordinates(record), record.value("detail", "")});
  } else if (event == "integration.dataset_frame") {
    const auto key = scalar(record, "a");
    dataset_fixture_caption_frame.reset();
    if ((key >= 1U && key <= 12U) || (key >= 20U && key <= 31U) || (key >= 80U && key <= 98U) ||
        (key >= 120U && key <= 126U))
      audit_dataset_geometry(key);
    constexpr std::array track_ids{"train.dataset.progress.acquisition",
                                   "train.dataset.progress.labels",
                                   "train.dataset.progress.pixels"};
    if ((key >= 1U && key <= 12U) || (key >= 20U && key <= 31U) || key == 40U || key == 41U ||
        (key >= 50U && key <= 52U) || key == 80U || key == 81U) {
      const auto coconut = dataset_draw_rows.find("train.dataset.coconut_options");
      const auto choices = dataset_draw_rows.find(key >= 80U   ? "train.dataset.splits"
                                                  : key >= 50U ? "diagnostics.content"
                                                  : key >= 40U ? "train.dataset.compile_size"
                                                               : "train.dataset.benchmark_choices");
      const auto index = key >= 20U ? key - 20U : key - 1U;
      const auto trigger =
          dataset_draw_rows.find(index == 0U || index >= 10U ? "train.dataset.benchmark_override"
                                                             : "train.dataset.benchmark.coconut");
      if (!dataset_viewport || (*dataset_viewport)[2] <= 0.0 || (*dataset_viewport)[3] <= 0.0)
        dataset_geometry_valid = false;
      const auto before_key = key >= 1U && key <= 12U    ? key + 19U
                              : key == 41U || key == 81U ? key - 1U
                                                         : 0U;
      if (before_key != 0U && dataset_viewport && dataset_transition_frames.contains(before_key) &&
          !dataset_transition_frames.at(before_key).empty()) {
        const auto& before = dataset_transition_frames.at(before_key).back();
        if (!std::equal(dataset_viewport->begin(), dataset_viewport->end(), before.begin() + 4,
                        [](double a, double b) { return std::abs(a - b) < 0.1; }) ||
            std::abs(numeric(record, "b") - before[8]) > 0.1)
          dataset_geometry_valid = false;
      }
      auto& frames = dataset_transition_frames[key];
      if (frames.size() < 180U)
        frames.push_back({numeric(record, "c"),
                          coconut == dataset_draw_rows.end() ? 0.0 : coconut->second.first[3],
                          choices == dataset_draw_rows.end() ? 0.0 : choices->second.first[3],
                          trigger == dataset_draw_rows.end() ? 0.0 : trigger->second.first[1],
                          dataset_viewport ? (*dataset_viewport)[0] : 0.0,
                          dataset_viewport ? (*dataset_viewport)[1] : 0.0,
                          dataset_viewport ? (*dataset_viewport)[2] : 0.0,
                          dataset_viewport ? (*dataset_viewport)[3] : 0.0, numeric(record, "b")});
      if (key < 50U)
        for (const auto* id :
             {"train.dataset.benchmark_divider", "train.dataset.dimensions_divider"}) {
          const auto divider = dataset_draw_rows.find(id);
          dataset_dividers_valid = dataset_dividers_valid && divider != dataset_draw_rows.end() &&
                                   divider->second.first[2] > 0 && divider->second.first[3] > 0;
        }
      std::optional<double> spacing;
      const auto adjacent = [&](const char* before, const char* after) {
        const auto a = dataset_draw_rows.find(before), b = dataset_draw_rows.find(after);
        if (a == dataset_draw_rows.end() || b == dataset_draw_rows.end())
          return false;
        const double gap = b->second.first[1] - a->second.first[1] - a->second.first[3];
        if (!spacing)
          spacing = gap;
        return gap >= -0.01 && std::abs(gap - *spacing) < 1.01;
      };
      if (key < 50U)
        dataset_dividers_valid =
            dataset_dividers_valid &&
            adjacent("train.dataset.benchmark_choices", "train.dataset.benchmark_divider") &&
            adjacent("train.dataset.benchmark_divider", "train.dataset.source") &&
            adjacent("train.dataset.overwrite.observed", "train.dataset.dimensions_divider") &&
            adjacent("train.dataset.dimensions_divider", "train.dataset.compile_dimensions");
    } else if (key == 100U && !dataset_native_facts.empty()) {
      bool valid = dataset_native_facts.size() == 4U && active_compile_generation != 0U;
      bool exposed = true;
      for (const auto* id :
           {"train.dataset.progress.work", track_ids[0], track_ids[1], track_ids[2]}) {
        const auto row = dataset_draw_rows.find(id);
        const auto facts = dataset_native_facts.find(id);
        const auto caption = facts == dataset_native_facts.end()
                                 ? std::nullopt
                                 : dataset_native_caption(facts->second, id);
        valid =
            valid && caption && scalar(facts->second, "generation") == active_compile_generation;
        // A disclosure's intermediate draws intentionally omit clipped text and
        // rows. They supply no complete caption proof, but do not corrupt facts.
        exposed = exposed && caption && row != dataset_draw_rows.end() &&
                  row->second.first[2] > 0.0 && row->second.first[3] > 0.0 &&
                  row->second.second == *caption;
      }
      dataset_native_valid = dataset_native_valid && valid;
      if (valid && exposed) {
        dataset_native_generations.insert(active_compile_generation);
        for (const auto* id : track_ids)
          compile_tracks.insert(id);
      }
    } else if (key >= 200U && key < 236U) {
      const auto area = dataset_draw_rows.find("train.dataset.progress.area");
      const auto work = dataset_draw_rows.find("train.dataset.progress.work");
      const auto cached = dataset_draw_rows.find("train.dataset.progress.source.objects365v2");
      const auto stage = (key - 200U) % 9U;
      dataset_presentation_valid = dataset_presentation_valid && area != dataset_draw_rows.end();
      bool captions = area != dataset_draw_rows.end();
      if (area != dataset_draw_rows.end()) {
        dataset_fixture_heights.insert_or_assign(key, area->second.first[3]);
        auto& frames = dataset_fixture_frames[key];
        if (frames.size() < 180U)
          frames.push_back(area->second.first[3]);
      }
      if (stage < 4U) {
        captions = captions && work != dataset_draw_rows.end() && cached != dataset_draw_rows.end();
        if (work != dataset_draw_rows.end()) {
          const std::string phase = stage == 2U ? "Syncing" : stage == 3U ? "Publishing" : "Pixels";
          captions = captions && work->second.second == phase + " · 1,234 / 5,678";
        }
        if (cached != dataset_draw_rows.end()) {
          const std::string expected =
              stage == 1U
                  ? "Objects365 v2 · Active\n4.0 KiB / ? · 0 / ? images\nResuming train-patch\n4.0 "
                    "KiB / ? · attempt 3 · 1.0 KiB retained · 2 retries · 1,234 images invalidated"
                  : "Objects365 v2 · Cached\n85.0 GiB · 345,491 images";
          captions = captions && cached->second.second == expected;
        }
        for (const auto* id : track_ids) {
          captions = captions && dataset_draw_rows.contains(id);
          if (stage >= 2U && dataset_draw_rows.contains(id))
            captions = captions &&
                       dataset_draw_rows.at(id).second.find("Complete · ") != std::string::npos;
        }
        if (stage < 2U && dataset_draw_rows.contains(track_ids[0]) &&
            dataset_draw_rows.contains(track_ids[1])) {
          captions = captions &&
                     dataset_draw_rows.at(track_ids[0]).second.find(" / ?") != std::string::npos &&
                     dataset_draw_rows.at(track_ids[1]).second.find("Waiting · 2,345 / 9,876") !=
                         std::string::npos;
        }
      } else {
        dataset_presentation_valid = dataset_presentation_valid &&
                                     work == dataset_draw_rows.end() &&
                                     cached == dataset_draw_rows.end();
        for (const auto* id : track_ids)
          dataset_presentation_valid =
              dataset_presentation_valid && !dataset_draw_rows.contains(id);
        const std::string terminal = stage == 4U   ? "Cancelling…"
                                     : stage == 5U ? "Cancelled"
                                     : stage == 6U ? ""
                                                   : "Completed\nLocal fixture output";
        if (area != dataset_draw_rows.end())
          captions = captions && area->second.second == terminal &&
                     (stage != 6U || area->second.first[3] == 0.0);
      }
      // Intermediate frames prove reflow and immediate removal of stale bars.
      // Complete text is required on the final draw joined by the fixture receipt.
      if (captions)
        dataset_fixture_caption_frame = key;
    }
    if (((key >= 200U && key <= 208U) || (key >= 218U && key <= 226U)) && (key - 200U) % 9U < 2U &&
        dataset_pixels_status_font) {
      const auto pixels = dataset_draw_rows.find("train.dataset.progress.pixels");
      const auto fixture = dataset_draw_rows.find("integration.dataset.fixture"),
                 divider = dataset_draw_rows.find("train.dataset.benchmark_divider");
      const bool narrow_compiling =
          fixture != dataset_draw_rows.end() && std::abs(fixture->second.first[2] - 224.0) < 0.1 &&
          divider != dataset_draw_rows.end() && pixels != dataset_draw_rows.end() &&
          pixels->second.second == "Pixels\nCompiling image pixels · 2,345 / 9,876 images" &&
          pixels->second.first[2] > 0.0 &&
          std::abs(pixels->second.first[2] - divider->second.first[2]) < 0.1 &&
          std::abs(pixels->second.first[0] - divider->second.first[0]) < 0.1 &&
          pixels->second.first[0] >= fixture->second.first[0] &&
          pixels->second.first[0] + pixels->second.first[2] <=
              fixture->second.first[0] + fixture->second.first[2] + 0.1;
      dataset_narrow_status_readable =
          dataset_narrow_status_readable || (dataset_status_valid && narrow_compiling);
    }
    if (dataset_status_reference)
      dataset_status_valid = false;
    dataset_status_reference.reset();
    dataset_pixels_status_font.reset();
    dataset_viewport.reset();
    dataset_paints.clear();
    dataset_draw_rows.clear();
    dataset_native_facts.clear();
  } else if (event == "integration.dataset_drag_edit") {
    dataset_drag_edit = record.value("detail", "") == "native-settled" &&
                        numeric(record, "a") > 0.0 && numeric(record, "b") > 0.0 &&
                        scalar(record, "c") != 0U && scalar(record, "d") == 1U;
  } else if (event == "integration.dataset_offscreen_release") {
    dataset_offscreen_release = record.value("detail", "") == "native-unchanged" &&
                                scalar(record, "a") != 0U && scalar(record, "b") == 1U;
  } else if (event == "integration.dataset_reversal") {
    const auto baseline = dataset_transition_frames.find(25U),
               observed = dataset_transition_frames.find(6U);
    const double full = numeric(record, "a"), closing = numeric(record, "b"),
                 reopening = numeric(record, "c");
    dataset_reversal =
        !dataset_reversal && record.value("control", "") == "train.dataset.coconut_options" &&
        record.value("detail", "") == "actual-draw" && scalar(record, "d") == 1U && closing > 0.0 &&
        closing < reopening && reopening < full && baseline != dataset_transition_frames.end() &&
        !baseline->second.empty() && std::abs(baseline->second.back()[1] - full) < 0.1 &&
        observed != dataset_transition_frames.end() && !observed->second.empty() &&
        std::abs(observed->second.back()[1] - reopening) < 0.1 &&
        std::ranges::any_of(
            observed->second,
            [closing](const auto& frame) { return std::abs(frame[1] - closing) < 0.1; });
  } else if (event == "integration.dataset_hidden_input") {
    dataset_hidden_input =
        record.value("detail", "") == "real-click-during-collapse" && scalar(record, "b") == 1U;
  } else if (event == "integration.dataset_custody") {
    const auto step = scalar(record, "case");
    const auto scope = scalar(record, "scope");
    const auto phase = record.value("detail", "");
    const bool stimulus_case = step == 1U || step == 2U || step == 4U || step == 5U;
    const bool observed_case = step == 1U || step == 3U || step == 6U;
    const bool quiet = scalar(record, "snapshots") == 0U && scalar(record, "reads") == 0U &&
                       scalar(record, "reports") == 0U;
    bool valid = step >= 1U && step <= 6U && step == dataset_custody_cases + 1U &&
                 scalar(record, "key") == 200U &&
                 record.value("control", "") == "dataset.presentation" &&
                 record.contains("snapshots") && record.contains("reads") &&
                 record.contains("reports") && record.contains("stimulus");
    const auto owner = scalar(record, "owner");
    if (phase == "deferred" || phase == "restored" || phase == "replaced" || phase == "drained") {
      valid = record.value("control", "") == "dataset.presentation" &&
              scalar(record, "key") == 200U && record.contains("snapshots") &&
              record.contains("reads") && record.contains("reports") &&
              record.value("stimulus", false) && step == dataset_retired_case && scope != 0U &&
              scope == dataset_retired_scope && owner == dataset_retired_owner && quiet;
      const auto current_owner = scalar(record, "current_owner");
      if (phase == "deferred") {
        valid = valid && (dataset_retired_checks & 1U) == 0U &&
                record.value("owner_current", false) == (step != 5U) &&
                record.value("request_current", false) == (step == 4U) &&
                record.value("geometry_current", false) == (step != 4U) &&
                current_owner == (step == 5U ? dataset_replacement_owner : owner);
        if (step == 2U)
          valid = valid && scalar(record, "current_scope") > scope &&
                  scalar(record, "current_key") == 200U;
        if (step == 4U)
          valid = valid && scalar(record, "current_scope") == scope &&
                  scalar(record, "current_key") == 200U &&
                  numeric(record, "original_width") == dataset_original_width &&
                  numeric(record, "current_width") == dataset_changed_width;
        if (valid)
          dataset_retired_checks |= 1U;
      } else if (phase == "restored") {
        valid = valid && step == 4U && dataset_retired_checks == 1U &&
                numeric(record, "original_width") == dataset_original_width &&
                numeric(record, "current_width") == dataset_original_width;
        if (valid)
          dataset_retired_checks |= 2U;
      } else if (phase == "replaced") {
        valid = valid && step == 5U && dataset_retired_checks == 0U && current_owner != 0U &&
                current_owner != owner && record.value("scratch_empty", false) &&
                record.contains("owner_reports") && scalar(record, "owner_reports") == 0U;
        if (valid) {
          dataset_replacement_owner = current_owner;
          dataset_retired_checks |= 2U;
        }
      } else {
        valid = valid && dataset_retired_checks == (step == 2U ? 1U : 3U) &&
                record.value("restored", false) &&
                current_owner == (step == 5U ? dataset_replacement_owner : owner) &&
                (step == 5U
                     ? record.value("scratch_empty", false) && record.contains("owner_reports") &&
                           scalar(record, "owner_reports") == 0U
                     : record.value("scratch_unchanged", false) &&
                           record.value("reports_unchanged", false));
        if (valid) {
          dataset_retired_scope = 0U;
          ++dataset_custody_drains;
        }
      }
    } else if (phase == "admitted") {
      valid = valid && dataset_custody_state == 0U && owner != 0U &&
              scope > dataset_custody_scope && quiet && !record.value("stimulus", false);
      if (valid) {
        dataset_custody_scope = scope;
        dataset_custody_owner = owner;
        dataset_custody_state = 1U;
        dataset_custody_reports = 0U;
      }
    } else if (phase == "stimulus") {
      valid = valid && dataset_custody_state == 1U && scope == dataset_custody_scope &&
              owner == dataset_custody_owner && stimulus_case && quiet &&
              record.value("stimulus", false);
      if (step != 1U)
        valid = valid && dataset_retired_scope == 0U;
      if (step == 4U)
        valid = valid && numeric(record, "original_width") > 0.0 &&
                numeric(record, "current_width") > 0.0 &&
                numeric(record, "original_width") != numeric(record, "current_width");
      if (valid) {
        dataset_custody_state = 2U;
        if (step != 1U) {
          dataset_retired_scope = scope;
          dataset_retired_case = static_cast<unsigned>(step);
          dataset_retired_owner = owner;
          dataset_retired_checks = 0U;
          dataset_original_width = numeric(record, "original_width");
          dataset_changed_width = numeric(record, "current_width");
        }
      }
    } else {
      valid = valid && scope == dataset_custody_scope && owner == dataset_custody_owner &&
              dataset_custody_state == (stimulus_case ? 2U : 1U) &&
              record.value("stimulus", false) == stimulus_case &&
              dataset_custody_reports == (observed_case ? 7U : 0U) &&
              phase == (observed_case ? "observed" : "invalidated") &&
              (observed_case ? scalar(record, "snapshots") == 1U && scalar(record, "reads") == 3U &&
                                   scalar(record, "reports") == 3U
                             : quiet);
      if (observed_case)
        valid = valid && dataset_retired_scope == 0U;
      if (valid) {
        ++dataset_custody_cases;
        dataset_custody_state = 0U;
      }
    }
    dataset_presentation_valid = dataset_presentation_valid && valid;
  } else if (event == "integration.dataset_divider_pixels") {
    const auto key = scalar(record, "a");
    const auto control = record.value("control", "");
    if ((key == 12U || (key >= 200U && key < 236U)) && record.value("matched", false) &&
        (control == "train.dataset.benchmark_divider" ||
         control == "train.dataset.dimensions_divider") &&
        std::abs(numeric(record, "c") - numeric(record, "b")) <= 2.0 &&
        numeric(record, "d") > 0.0 &&
        std::abs(numeric(record, "d") - numeric(record, "scale")) <= 0.65 &&
        numeric(record, "gap") <= 0.12 && numeric(record, "center") > 0.0 &&
        std::abs(numeric(record, "center") - numeric(record, "centroid")) <= 0.65)
      dataset_divider_pixels.emplace(key, control);
  } else if (event == "integration.dataset_pixels") {
    const auto key = scalar(record, "a");
    if (key >= 200U && key < 236U && numeric(record, "b") > 0 && record.contains("bars") &&
        record.at("bars").is_array()) {
      const auto stage = (key - 200U) % 9U;
      const auto& bars = record.at("bars");
      bool valid = bars.size() == (stage < 4U ? 3U : 0U) &&
                   (stage == 6U ? record.value("detail", "") == "empty-component" &&
                                      numeric(record, "c") == 0 && numeric(record, "d") == 0
                                : numeric(record, "c") > 0 && numeric(record, "d") >= 20);
      for (std::size_t index = 0; valid && index < bars.size(); ++index) {
        const auto& bar = bars[index];
        if (!bar.is_object() || !bar.contains("blank") || !bar.at("blank").is_boolean()) {
          valid = false;
          break;
        }
        const double width = numeric(bar, "width"), checked = numeric(bar, "checked"),
                     filled = numeric(bar, "filled", -1.0), radius = numeric(bar, "radius");
        const bool blank = stage < 2U && index == 0U;
        valid = width > 0.0 && radius > 0 && checked > 0 && checked <= width && filled >= 0 &&
                filled <= checked && bar.at("blank") == blank &&
                std::abs(checked + radius * 2 - width) <= 2.0 &&
                (blank         ? filled == 0
                 : stage >= 2U ? filled == checked
                               : filled > 0 && filled < checked &&
                                     std::abs(filled + radius - width * 2345.0 / 9876.0) <= 2.0);
      }
      if (valid)
        dataset_fixture_pixels.insert(key);
    }
  } else if (event == "integration.dataset_fixture") {
    const auto key = scalar(record, "b");
    if (key == scalar(record, "a") + 200U && key < 236U && scalar(record, "c") >= 4U &&
        scalar(record, "d") == 1U) {
      dataset_presentation_valid =
          dataset_presentation_valid && dataset_fixture_caption_frame == key;
      dataset_fixture_cases.insert(key);
    }
  } else if (event == "integration.compile_resize") {
    const auto facts = nlohmann::json::parse(record.value("detail", ""), nullptr, false);
    bool valid = !facts.is_discarded() && facts.is_object() && facts.contains("transition") &&
                 facts["transition"].is_object();
    for (const auto* name :
         {"css", "backing", "configured", "viewport", "prior_viewport", "root", "ui_root"})
      valid = valid && facts.contains(name) && facts[name].is_array() &&
              facts[name].size() == (std::string_view{name}.ends_with("root") ? 4U : 2U) &&
              std::ranges::all_of(facts[name], [](const auto& value) { return value.is_number(); });
    if (valid) {
      const auto generation = facts.value("generation", std::uint64_t{0});
      const auto step = facts.value("step", 4U);
      const auto& transition = facts["transition"];
      const double scale = facts.value("root_scale", 0.0), dpi = facts.value("device_scale", 0.0);
      valid = generation == active_compile_generation && generation != 0 && step < 4 && scale > 0 &&
              dpi > 0 && facts.value("inputs", 1U) == 0 &&
              facts.value("before_revision", std::uint64_t{0}) != 0 &&
              facts.value("revision", std::uint64_t{0}) >=
                  facts.value("before_revision", std::uint64_t{0}) &&
              facts.value("root_revision", std::uint64_t{0}) ==
                  facts.value("revision", std::uint64_t{0}) &&
              facts.contains("request_sequence") && facts.contains("root_before_draw") &&
              facts.value("root_before_draw", std::uint64_t{0}) >=
                  facts.value("request_sequence", std::uint64_t{0}) &&
              facts.value("ui_root_sequence", std::uint64_t{0}) >
                  facts.value("request_sequence", std::uint64_t{0}) &&
              transition.value("sequence", std::uint64_t{0}) >
                  facts.value("root_before_draw", std::uint64_t{0}) &&
              transition.value("sequence", std::uint64_t{0}) >
                  facts.value("ui_root_sequence", std::uint64_t{0}) &&
              transition.value("event", "") == "iced.window.presented" &&
              !transition.value("pending_resize", true);
      for (std::size_t axis = 0; axis < 2; ++axis) {
        const double backing = facts["backing"][axis].get<double>();
        valid = valid && backing > 0 &&
                std::abs(facts["css"][axis].get<double>() * dpi - backing) <= 1 &&
                facts["configured"][axis].get<double>() == backing &&
                std::abs(facts["root"][axis].get<double>()) < 1 &&
                std::abs(facts["root"][axis + 2].get<double>() * scale - backing) <= 2 &&
                transition.value(axis == 0 ? "width" : "height", 0.0) == backing;
      }
      for (std::size_t index = 0; index < 4; ++index)
        valid = valid && std::abs(facts["ui_root"][index].get<double>() -
                                  facts["root"][index].get<double>()) < 1;
      if (step >= 2)
        valid = valid && facts["viewport"] != facts["prior_viewport"];
      else
        valid = valid && facts["css"][0] == (step == 0 ? 480 : 960) &&
                facts["css"][1] == (step == 0 ? 900 : 720);
      if (valid && (compile_resize_steps.size() < 2U || compile_resize_steps.contains(generation)))
        compile_resize_steps[generation].insert(step);
    }
    compile_resize_valid = compile_resize_valid && valid;
  } else if (event == "integration.compile_cancelled") {
    if (record.value("detail", "") == "native-inactive" && scalar(record, "b") == 0U)
      cancelled_compile_generation = scalar(record, "a");
  } else if (event == "integration.compile_metrics") {
    const std::uint64_t elapsed = scalar(record, "a");
    const auto expected =
        mmltk::backend::data::estimate_progress(compile_completed, compile_total, elapsed);
    compile_metrics = record.value("control", "") == COMPILE_PROGRESS &&
                      record.value("detail", "") == "elapsed-eta-throughput-dropped" && progress &&
                      scalar(record, "b") == expected.remaining_seconds &&
                      scalar(record, "c") == expected.throughput_per_second &&
                      scalar(record, "d") == compile_dropped;
  } else if (event == "integration.dataset_complete") {
    dataset_complete = compile_resize_complete(cancelled_compile_generation) &&
                       compile_resize_complete(active_compile_generation) && dataset_native_valid &&
                       dataset_native_generations.contains(cancelled_compile_generation) &&
                       dataset_native_generations.contains(active_compile_generation) &&
                       cancelled_compile_generation != 0U &&
                       scalar(record, "a") > cancelled_compile_generation &&
                       scalar(record, "a") == active_compile_generation;
    dataset_complete_ordinal = ordinal;
    compiled_images = scalar(record, "b");
    compiled_width = scalar(record, "c");
    compiled_height = scalar(record, "d");
  } else if (event == "integration.explore_ready") {
    explore_ready = scalar(record, "a") != 0U && scalar(record, "b") != 0U &&
                    scalar(record, "c") != 0U && scalar(record, "d") != 0U;
  } else if (event == "integration.explore_sweep_observed") {
    sweep = record.value("detail", "") == "typed-viewport" &&
            scalar(record, "b") > scalar(record, "a") && scalar(record, "c") != 0U &&
            scalar(record, "d") != 0U;
  } else if (event == "integration.explore_scrolled") {
    scrolled = scalar(record, "b") > scalar(record, "a");
  } else if (event == "integration.explore_detail") {
    detail = scalar(record, "b") != 0U;
  } else if (event == "integration.explore_augmentation") {
    const auto frame_revision = scalar(record, "d");
    const bool valid =
        scalar(record, "b") > scalar(record, "a") && frame_revision > scalar(record, "c");
    if (record.value("detail", "") == "enabled-rendered-seed-zero") {
      augmentation_enabled = augmentation_enabled || valid;
      if (valid)
        augmentation_frames.insert_or_assign(0U, frame_revision);
    } else if (record.value("detail", "") == "rerolled-distinct-seed") {
      augmentation_rerolled = augmentation_rerolled || valid;
      if (valid)
        augmentation_frames.insert_or_assign(1U, frame_revision);
    }
  } else if (event == "integration.explore_reshuffle") {
    reshuffle_order_only = record.value("detail", "") == "order-only" &&
                           scalar(record, "b") > scalar(record, "a") &&
                           scalar(record, "c") == scalar(record, "d");
  } else if (event == "integration.annotation_pixel" || event == "integration.annotation_swatch" ||
             event == "integration.annotation_capability") {
    const auto expected = record.value("expected", std::vector<double>{});
    const auto observed = record.value("observed", std::vector<double>{});
    double tolerance = event == "integration.annotation_pixel" ? 24.0 : 3.0;
    bool matched = record.value("matched", false) && expected.size() == 3U && observed.size() >= 3U;
    if (event == "integration.annotation_capability") {
      const auto sampled = scalar(record, "sampled");
      const auto matching = scalar(record, "matching");
      matched = matched && matching > sampled / 2 && matching <= sampled;
    }
    if (matched) {
      double gain = 1.0;
      double minimum = 0.0;
      const double peak = std::max({observed[0], observed[1], observed[2]});
      const double low = std::min({observed[0], observed[1], observed[2]});
      const double scale =
          event == "integration.annotation_pixel" ? record.value("source_to_screen", 0.0) : 1.0;
      matched = matched && std::isfinite(scale) && scale > 0.0;
      if (event == "integration.annotation_pixel" && scale > 0.0 && scale < 1.0 &&
          std::ranges::max(expected) == 255.0 && std::ranges::min(expected) == 0.0 &&
          peak - low >= 127.5) {
        minimum = low;
        gain = 255.0 / (peak - low);
        tolerance = 48.0;
      }
      double error = 0.0;
      for (std::size_t channel = 0U; channel < 3U; ++channel) {
        matched = matched && std::isfinite(expected[channel]) && std::isfinite(observed[channel]) &&
                  expected[channel] >= 0.0 && expected[channel] <= 255.0 &&
                  observed[channel] >= 0.0 && observed[channel] <= 255.0;
        error = std::max(error, std::abs(expected[channel] - (observed[channel] - minimum) * gain));
      }
      bool blended = false;
      if (matched && event == "integration.annotation_pixel" && scale < 1.0 &&
          std::ranges::max(expected) != std::ranges::min(expected)) {
        // Independently verify filtered coverage over the pixel-evidence PNG fixture.
        constexpr std::array background{48.0, 80.0, 112.0};
        double dot = 0.0, norm = 0.0;
        for (std::size_t channel = 0U; channel < 3U; ++channel) {
          const double delta = expected[channel] - background[channel];
          dot += (observed[channel] - background[channel]) * delta;
          norm += delta * delta;
        }
        const double coverage = norm > 0.0 ? dot / norm : 0.0;
        blended = coverage >= scale / 2.0 && coverage <= 1.0;
        for (std::size_t channel = 0U; channel < 3U; ++channel)
          blended = blended &&
                    std::abs(observed[channel] -
                             std::lerp(background[channel], expected[channel], coverage)) <= 3.0;
      }
      matched = matched && (error <= tolerance || blended);
    }
    annotation_pixels_valid = annotation_pixels_valid && matched;
    if (event == "integration.annotation_pixel") {
      annotation_pixels_valid =
          annotation_pixels_valid && scalar(record, "a") != 0U && scalar(record, "b") != 0U;
      if (annotation_pixel_frames.size() < kAcceptanceRecordLimit)
        annotation_pixel_frames.emplace(scalar(record, "a"), scalar(record, "b"));
    } else if (event == "integration.annotation_swatch")
      ++annotation_swatches;
    else
      annotation_capabilities.insert(record.value("detail", ""));
  } else if (event == "integration.annotation_tail") {
    // Iced rounds scroll offsets to the nearest logical pixel.
    if (scalar(record, "a") >= 32U && numeric(record, "b") > 0.0 && numeric(record, "c") >= -0.5 &&
        numeric(record, "d") >= -0.5)
      annotation_tails[record.value("detail", "")].emplace(record.value("control", ""),
                                                           scalar(record, "a"));
  } else if (event == "integration.annotation_reachable") {
    if (numeric(record, "a") >= -1.0 && numeric(record, "b") >= -1.0 &&
        numeric(record, "c") > 0.0 && numeric(record, "d") > 0.0)
      annotation_reachable[record.value("detail", "")].insert(record.value("control", ""));
  } else if (event == "integration.annotation_layout") {
    annotation_layouts.insert(record.value("detail", ""));
    const auto [center, inspector, page, viewport] = audit_coordinates(record);
    // The setup pane and inspector have independent limits. The frontend
    // measures both gaps and the full extent before reporting this layout.
    const double setup_and_gaps = page - center - inspector;
    annotation_layout_valid = annotation_layout_valid && center > inspector && inspector > 0.0 &&
                              center > setup_and_gaps && setup_and_gaps > 0.0 && viewport > 0.0 &&
                              std::abs(page - std::max(1020.0, viewport)) < 1.0 &&
                              record.value("detail", "") == (viewport < 1020.0 ? "narrow" : "wide");
  } else if (event == "integration.annotation_product") {
    ++annotation_product_operations[record.value("detail", "")];
    annotation_pixels_valid =
        annotation_pixels_valid &&
        annotation_pixel_frames.contains({scalar(record, "a"), scalar(record, "b")});
  } else if (event == "integration.annotation_preview") {
    if (scalar(record, "b") > scalar(record, "a") && scalar(record, "c") != 0U)
      ++annotation_previews;
  } else if (event == "integration.annotation_shape") {
    annotation_shapes.insert(record.value("detail", ""));
  } else if (event == "integration.viewer_import_edit") {
    viewer_import_edits.insert(record.value("detail", ""));
  } else if (event == "integration.atlas_scale") {
    const double x = numeric(record, "c"), y = numeric(record, "d");
    if (x <= 0.0 || y <= 0.0 || std::abs(x - y) > 0.0001)
      atlas_geometry_valid = false;
    else if (atlas_scaled_frames.size() < kAcceptanceRecordLimit)
      atlas_scaled_frames.emplace(scalar(record, "a"), scalar(record, "b"));
  } else if (event == "integration.explore_mouse") {
    if (record.value("detail", "") == "shared-input-admitted" &&
        scalar(record, "c") ==
            static_cast<std::uint64_t>(mmltk::controller::WorkspaceMouseKind::Motion)) {
      if (shared_explore_motion.size() < kAcceptanceRecordLimit)
        shared_explore_motion.push_back({numeric(record, "a"), numeric(record, "b"), ordinal});
      else
        bounds_valid = false;
    }
  } else if (event == "integration.pending_hover") {
    pending_hover_index = scalar(record, "a");
    pending_read_generation = scalar(record, "b");
    pending_hover_ordinal = ordinal;
  } else if (event == "integration.pending_selection") {
    pending_selection_index = scalar(record, "a");
    bounds_valid = bounds_valid && pending_read_generation == scalar(record, "b");
  } else if (event == "integration.capacity_retry") {
    capacity_retry_frame = scalar(record, "a");
    capacity_retry_publication = scalar(record, "b");
  } else if (event == "integration.atlas_capacity") {
    atlas_native_capacity = record.value("detail", "") == "native-visible-capacity-exceeded";
  } else if (event == "integration.atlas_geometry") {
    const double width = numeric(record, "c"), height = numeric(record, "d");
    if (width <= 0.0 || height <= 0.0 || std::abs(width - height) > 0.01)
      atlas_geometry_valid = false;
    else if (square_atlas_frames.size() < kAcceptanceRecordLimit)
      square_atlas_frames.emplace(scalar(record, "a"), scalar(record, "b"));
  } else if (event == "integration.atlas_checkbox") {
    atlas_visibility_modes.emplace(scalar(record, "b"));
  } else if (event == "integration.atlas_notice") {
    if (numeric(record, "c") > 0.0 && numeric(record, "d") > 0.0)
      atlas_notices.emplace(record.value("control", ""));
  } else if (event == "integration.atlas_window") {
    atlas_device_scales.emplace(numeric(record, "c"));
  } else if (event == "integration.atlas_window_draw") {
    if (numeric(record, "b") > 0.0 && numeric(record, "c") > 0.0)
      atlas_window_draws.emplace(record.value("detail", ""));
  } else if (event == "integration.atlas_visibility") {
    atlas_themes.emplace(record.value("detail", ""));
  } else if (event == "integration.atlas_scroll") {
    atlas_scroll_stages.emplace(record.value("detail", ""));
  } else if (event == "integration.gallery_no_input_complete") {
    gallery_no_input_complete = scalar(record, "a") != 0U && scalar(record, "b") != 0U &&
                                scalar(record, "c") != 0U && scalar(record, "d") != 0U;
  } else if (event == "integration.atlas_canvas_pixels") {
    if (scalar(record, "c") != 0U && scalar(record, "c") == scalar(record, "d"))
      atlas_canvas_pixels.emplace(scalar(record, "a"), scalar(record, "b"));
  } else if (event == "integration.initial_atlas_complete") {
    initial_atlas_complete =
        record.value("detail", "") == "no-input-canvas-pixels" && scalar(record, "a") != 0U &&
        scalar(record, "b") != 0U &&
        atlas_canvas_pixels.contains({scalar(record, "c"), scalar(record, "d")});
  } else if (event == "integration.viewer_complete") {
    viewer_presentation = scalar(record, "a");
    viewer_complete =
        scalar(record, "a") != 0U && scalar(record, "b") != 0U && scalar(record, "c") == 1U;
  } else if (event == "integration.viewer_overlay") {
    if (scalar(record, "c") != 0U && scalar(record, "d") != 0U)
      viewer_overlay_modes.insert(scalar(record, "b"));
  } else if (event == "integration.viewer_label_rgb") {
    if (viewer_label_colors.size() < 256U || viewer_label_colors.contains(scalar(record, "a")))
      viewer_label_colors.insert_or_assign(
          scalar(record, "a"),
          std::array{numeric(record, "b"), numeric(record, "c"), numeric(record, "d")});
  } else if (event == "integration.viewer_label_frame") {
    if (record.value("detail", "") == "exact-scene-product" && scalar(record, "d") == 0U &&
        scalar(record, "b") != 0U)
      viewer_label_products.emplace(scalar(record, "c"), scalar(record, "a"));
  } else if (event == "integration.viewer_label_catalog") {
    const auto found = viewer_label_colors.find(scalar(record, "a"));
    if (found != viewer_label_colors.end() && scalar(record, "b") != 0U) {
      std::uint8_t red = 0U, green = 0U, blue = 0U;
      mmltk::backend::imaging::raster::color::class_color(static_cast<int>(scalar(record, "a")),
                                                          static_cast<int>(scalar(record, "b")),
                                                          red, green, blue);
      const std::array expected{red, green, blue};
      for (std::size_t channel = 0U; channel != expected.size(); ++channel)
        viewer_class_colors =
            viewer_class_colors &&
            std::abs(found->second[channel] - expected[channel] / 255.0) <= 1.0 / 255.0;
      viewer_labels_without_boxes = viewer_labels_without_boxes || scalar(record, "c") == 0U;
    }
  } else if (event == "integration.explore_detail_source") {
    detail_source = record.value("detail", "") == "padded-to-original-sampling" &&
                    scalar(record, "a") == scalar(record, "c") &&
                    scalar(record, "b") >= scalar(record, "d") && scalar(record, "c") != 0U &&
                    scalar(record, "d") != 0U;
  } else if (event == "integration.explore_detail_fit") {
    detail_fit = record.value("detail", "") == "centered-contained" &&
                 numeric(record, "c") <= numeric(record, "a") + 1.0 &&
                 numeric(record, "d") <= numeric(record, "b") + 1.0 &&
                 (std::abs(numeric(record, "c") - numeric(record, "a")) < 1.0 ||
                  std::abs(numeric(record, "d") - numeric(record, "b")) < 1.0);
  } else if (event == "integration.viewer_sample" && numeric(record, "d") > 0.0) {
    original_detail_drawn = original_detail_drawn ||
                            (scalar(record, "a") == 512U && scalar(record, "b") == 256U &&
                             std::abs(numeric(record, "c") / numeric(record, "d") - 2.0) < 0.01);
  } else if (event == "integration.explore_reopened") {
    reopened = record.value("detail", "") == "usable-after-reopen" && scalar(record, "a") != 0U &&
               scalar(record, "b") != 0U && scalar(record, "c") != 0U && scalar(record, "d") != 0U;
  } else if (event == "integration.ui_scale_drag") {
    if (record.value("detail", "") == "second-position")
      ui_scale_drag = numeric(record, "a") == numeric(record, "c") && numeric(record, "b") > 0.85 &&
                      numeric(record, "a") != numeric(record, "b") && numeric(record, "d") == 2.0;
    else if (record.value("detail", "") == "released-and-settled")
      ui_scale_released = numeric(record, "b") > 0.85 &&
                          numeric(record, "b") == numeric(record, "c") &&
                          numeric(record, "d") != 0.0;
  } else if (event == "integration.ui_scale_pointer") {
    const std::string stage = record.value("detail", "");
    const bool pressed = stage != "released";
    if (record.value("control", "") == "settings.ui_scale" &&
        numeric(record, "b") == (pressed ? 1.0 : 0.0) && numeric(record, "c") > 0.0 &&
        numeric(record, "d") > 0.0)
      ui_scale_pointer_stages.insert(stage);
  } else if (event == "integration.ui_scale_restored") {
    ui_scale_restored = record.value("control", "") == "settings.ui_scale" &&
                        record.value("detail", "") == "baseline" &&
                        numeric(record, "a") == numeric(record, "b") &&
                        numeric(record, "b") == numeric(record, "c") && numeric(record, "d") != 0.0;
  } else if (event == "integration.status.notice") {
    const std::string transition = record.value("detail", "");
    const auto id = scalar(record, "a");
    const bool addition =
        transition == "stop-added" || transition == "oom-added" || transition == "pair-added";
    const bool removal = transition == "removed" || transition == "pair-removed";
    const bool changed = addition ? status_notice_ids.insert(id).second
                                  : removal && status_notice_ids.erase(id) == 1U;
    status_notice_valid = status_notice_valid && id != 0U && changed &&
                          status_notice_ids.size() == scalar(record, "b");
    status_notice_transitions.push_back(transition);
  } else if (event == "integration.status.stage") {
    if (record.value("detail", "") == "completed" && numeric(record, "b") == 1.0 &&
        scalar(record, "a") <= 58U)
      status_stages.insert(scalar(record, "a"));
  } else if (event == "integration.status.modal") {
    if (numeric(record, "a") == 1.0 && numeric(record, "b") == 1.0 && numeric(record, "c") == 1.0 &&
        numeric(record, "d") == 1.0)
      status_modals.insert(record.value("detail", ""));
  } else if (event == "integration.status.focus") {
    if (numeric(record, "a") == 1.0)
      status_focus_targets.insert(record.value("detail", ""));
  } else if (event == "integration.status.latch") {
    status_escape_latch =
        record.value("detail", "") == "escape-inside-closed" && numeric(record, "a") == 1.0;
  } else if (event == "integration.status.exercise") {
    status_exercise = record.value("detail", "") == "rendered-input-complete" &&
                      scalar(record, "a") == 32U && numeric(record, "c") >= 2000.0 &&
                      numeric(record, "d") == 1.0;
  } else if (event == "integration.status.pulse") {
    if (numeric(record, "a") == 1.0 && numeric(record, "c") >= 2000.0)
      status_motion.insert(record.value("detail", ""));
  } else if (event == "integration.status.visibility") {
    status_hidden_quiet =
        record.value("detail", "") == "native-hidden" && record.value("a", "") == "true" &&
        numeric(record, "b") == numeric(record, "c") && numeric(record, "d") == 350.0;
  } else if (event == "integration.status.text") {
    const std::string part = record.value("detail", "");
    const double line = part == "first"    ? 0.0
                        : part == "middle" ? 41.0
                        : part == "last"   ? 81.0
                                           : -1.0;
    const auto band = measured_bounds(record, "lineBox"),
               viewport = measured_bounds(record, "scroll");
    if (band && viewport && viewport->contains(*band, 0.5) && line >= 0.0 &&
        numeric(record, "a") > 20.0 && numeric(record, "b") == line &&
        numeric(record, "c") == band->y && numeric(record, "d") == band->height)
      status_text_parts.insert(part);
  } else if (event == "integration.status.header" || event == "integration.status.healthy") {
    const auto trigger = measured_bounds(record, "trigger"),
               settings = measured_bounds(record, "settings"),
               info = measured_bounds(record, "info");
    const bool header =
        trigger && settings && info && trigger->x >= 0.0 &&
        trigger->x + trigger->width <= info->x && info->x + info->width <= settings->x + 0.5 &&
        std::abs(trigger->height - settings->height) < 0.5 &&
        std::abs(info->height - settings->height) < 0.5 && numeric(record, "a") == trigger->width &&
        numeric(record, "b") == settings->width;
    if (!header)
      failed = true;
    else if (event == "integration.status.healthy" && numeric(record, "c") > 3.0 &&
             numeric(record, "d") == 0.0)
      status_healthy_themes.insert(record.value("detail", ""));
    else if (event == "integration.status.header" && !record.value("compact", false) &&
             numeric(record, "c") > 8.0 && numeric(record, "d") > 2.0)
      status_themes.insert(record.value("detail", ""));
  } else if (event == "integration.status.selection") {
    status_selection =
        record.value("detail", "") == "exact-selected-detail" && numeric(record, "a") == 1.0;
  } else if (event == "integration.status.clipboard") {
    if (record.value("detail", "") == "exact-title-blank-line-detail" &&
        numeric(record, "a") == 1.0)
      ++status_clipboard_reads;
  } else if (event == "integration.status") {
    status_usable = record.value("detail", "") == "copy-and-dismiss" &&
                    numeric(record, "a") == 1.0 && numeric(record, "b") == 1.0 &&
                    numeric(record, "c") == 1.0;
  } else if (event == "integration.explore_exact_grid") {
    const auto columns = scalar(record, "c");
    const auto rows = scalar(record, "d");
    exact_grid = record.value("detail", "") == "oversized-logical-fill" && columns != 0U &&
                 rows != 0U && scalar(record, "a") % columns == 0U &&
                 scalar(record, "b") % rows == 0U &&
                 scalar(record, "a") / columns == scalar(record, "b") / rows;
    exact_grid_width = scalar(record, "a");
    exact_grid_height = scalar(record, "b");
  } else if (event == "integration.explore_exact_grid_capacity") {
    exact_grid_revision = scalar(record, "a");
    exact_grid_frame_revision = scalar(record, "b");
    exact_grid_capacity_width = scalar(record, "c");
    exact_grid_capacity_height = scalar(record, "d");
  } else if (event == "integration.explore_scroll_placeholder") {
    newest_placeholder = record.value("detail", "") == "newest-without-wait-all" &&
                         scalar(record, "a") != 0U && scalar(record, "b") != 0U &&
                         scalar(record, "c") != 0U && scalar(record, "d") != 0U;
  } else if (event == "integration.explore_final_cursor") {
    final_cursor_revision = scalar(record, "a");
    final_cursor_frame_revision = scalar(record, "b");
    final_cursor_generation = scalar(record, "c");
    final_cursor_slot_count = scalar(record, "d");
  } else if (event == "integration.explore_pointer_inverse") {
    pointer_inverse = record.value("detail", "") == "rendered-grid-slot" &&
                      scalar(record, "a") == scalar(record, "b") && scalar(record, "d") != 0U;
    pointer_slot = scalar(record, "a");
    pointer_compiled_index = scalar(record, "c");
    pointer_revision = scalar(record, "d");
  } else if (event == "integration.explore_pointer_scheduled") {
    pending_pointer_frame_revision = scalar(record, "a");
  } else if (event == "integration.surface_click_dispatched" &&
             record.value("control", "") == kExploreGalleryControl) {
    const auto dispatched_frame_revision = scalar(record, "a");
    const bool dispatched =
        record.value("detail", "") == "real-canvas-pointer" &&
        pending_pointer_frame_revision != 0U &&
        dispatched_frame_revision >= pending_pointer_frame_revision &&
        surface_draws.contains(scalar(record, "b")) &&
        surface_scales.contains(std::pair{scalar(record, "b"), dispatched_frame_revision}) &&
        numeric(record, "c") > 0.0 && numeric(record, "d") > 0.0;
    if (dispatched) {
      pointer_dispatched = true;
      pending_pointer_frame_revision = dispatched_frame_revision;
    }
  } else if (event == "integration.explore_pointer_selected") {
    const bool selected =
        record.value("detail", "") == "selected-from-dispatched-pointer" &&
        scalar(record, "a") == pointer_revision && scalar(record, "b") == pointer_slot &&
        scalar(record, "c") == pointer_compiled_index &&
        scalar(record, "c") == scalar(record, "d") && explore_slots.contains(pointer_revision) &&
        explore_slots.at(pointer_revision).contains(pointer_slot) &&
        explore_slots.at(pointer_revision).at(pointer_slot) == pointer_compiled_index &&
        observed_frame_revision_for_slots(explore_slots.at(pointer_revision),
                                          pending_pointer_frame_revision);
    if (selected) {
      pointer_selected = true;
      pointer_frame_revision = pending_pointer_frame_revision;
    }
  } else if (event == "integration.explore_slot") {
    const auto revision = scalar(record, "a");
    const auto frame_revision = scalar(record, "b");
    const auto slot = scalar(record, "c");
    const auto compiled_index = scalar(record, "d");
    if (revision != 0U && frame_revision != 0U) {
      if (!explore_slots.contains(revision) && explore_slots.size() == kAcceptanceSnapshotLimit) {
        bounds_valid = false;
        return;
      }
      auto& slots = explore_slots[revision];
      bounds_valid = bounds_valid && slot < mmltk::controller::kExploreVisibleItemCapacity &&
                     (!slots.contains(slot) || slots.at(slot) == compiled_index) &&
                     (!explore_slot_frames.contains(revision) ||
                      explore_slot_frames.at(revision) == frame_revision);
      if (slot < mmltk::controller::kExploreVisibleItemCapacity)
        slots.insert_or_assign(slot, compiled_index);
      explore_slot_frames.insert_or_assign(revision, frame_revision);
      atlas_identities = true;
    }
  } else if (event == "integration.upscale_growth") {
    const bool complete_growth = record.value("detail", "").ends_with("-four-times") &&
                                 scalar(record, "c") == scalar(record, "a") * 4U &&
                                 scalar(record, "d") == scalar(record, "b") * 4U &&
                                 (scalar(record, "c") > 1500U || scalar(record, "d") > 1125U);
    upscale_growth = upscale_growth || complete_growth;
    if (complete_growth)
      upscale_modes.insert(record.value("detail", ""));
  } else if (event == "integration.upscale_presentation") {
    const bool complete_presentation =
        record.value("detail", "") == "complete-four-times-exported-frame" &&
        scalar(record, "a") == scalar(record, "c") && scalar(record, "b") == scalar(record, "d") &&
        scalar(record, "a") > 1500U && scalar(record, "b") > 0U;
    upscale_presentation = upscale_presentation || complete_presentation;
    if (complete_presentation)
      upscale_presentations.insert(record.value("control", ""));
  } else if (event == "integration.upscale_completed_pixels") {
    if (record.value("detail", "") == "exact-completed-primary" && scalar(record, "a") > 0U &&
        scalar(record, "b") > 0U && scalar(record, "c") > 0U && scalar(record, "d") >= 32U)
      upscale_completed_pixels.insert(record.value("control", ""));
  } else if (event == "integration.upscale_same_method") {
    if (record.value("detail", "") == "same-completed-result" && scalar(record, "a") > 0U &&
        scalar(record, "b") > 0U && scalar(record, "c") > 0U && scalar(record, "d") == 1U)
      upscale_same_method.insert(record.value("control", ""));
  } else if (event == "integration.upscale_later_frame") {
    upscale_later_frame = record.value("detail", "") == "distinct-imported-frame" &&
                          scalar(record, "b") > scalar(record, "a") && scalar(record, "c") != 0U &&
                          scalar(record, "d") != 0U;
  } else if (event == "integration.viewer_navigation") {
    const auto control = record.value("control", "");
    if (record.value("detail", "") == "automatic-basic-completed-draw" &&
        scalar(record, "a") != scalar(record, "b") && scalar(record, "c") != 0U &&
        scalar(record, "d") != 0U && (control == EXPLORE_NEXT || control == EXPLORE_PREVIOUS))
      viewer_navigation_draws[control == EXPLORE_NEXT ? 0U : 1U] = scalar(record, "d");
  } else if (event == "integration.annotation_ready") {
    annotation_ready = record.value("detail", "") == "receiver-owned" && scalar(record, "a") != 0U;
  } else if (event == "integration.annotation_tool_observed") {
    annotation_tool = record.value("detail", "") == "typed-tool" &&
                      record.value("control", "").starts_with("annotation.tool.") &&
                      scalar(record, "b") > scalar(record, "a");
  } else if (event == "integration.annotation_pointer_observed") {
    annotation_pointer = record.value("detail", "") == "typed-interaction" &&
                         scalar(record, "b") > scalar(record, "a") && scalar(record, "c") != 0U;
  } else if (retain_surface_reports && event == "integration.surface_draw") {
    const std::uint64_t revision = scalar(record, "a");
    if (revision != 0U && record.value("detail", "") == "draw")
      surface_draws.insert(revision);
    if (revision != 0U && record.value("detail", "") == "redraw")
      surface_redraws.insert(revision);
  } else if (retain_surface_reports && event == "integration.surface_draw_ordinal") {
    const std::uint64_t revision = scalar(record, "a");
    if (revision != 0U && scalar(record, "b") != 0U && numeric(record, "d") == 1.0)
      ++surface_redraw_counts[revision];
  } else if (retain_surface_reports && event == "integration.surface_geometry") {
    if (record.value("detail", "") == "shader-viewport" &&
        surface_geometries.size() < kAcceptanceRecordLimit)
      surface_geometries.push_back({
        .presentation_revision = scalar(record, "a"),
        .source_revision = scalar(record, "b"),
        .width = numeric(record, "c"),
        .height = numeric(record, "d"),
      });
    else if (record.value("detail", "") == "shader-viewport")
      bounds_valid = false;
  } else if (retain_surface_reports && event == "integration.surface_container") {
    if (record.value("detail", "") == "rendered-contain-container" &&
        surface_containers.size() < kAcceptanceRecordLimit)
      surface_containers.push_back({
        .presentation_revision = scalar(record, "a"),
        .source_revision = scalar(record, "b"),
        .width = numeric(record, "c"),
        .height = numeric(record, "d"),
        .control = record.value("control", ""),
      });
    else if (record.value("detail", "") == "rendered-contain-container")
      bounds_valid = false;
  } else if (retain_surface_reports && event == "integration.surface_content") {
    const auto key = std::pair{scalar(record, "a"), scalar(record, "b")};
    if (record.value("detail", "") == "exported-native-frame" &&
        (surface_contents.contains(key) || surface_contents.size() < kAcceptanceRecordLimit))
      surface_contents.insert_or_assign(key, std::pair{scalar(record, "c"), scalar(record, "d")});
    else if (record.value("detail", "") == "exported-native-frame")
      bounds_valid = false;
  } else if (event == "integration.surface_scale") {
    const auto revision = scalar(record, "a");
    const auto source = scalar(record, "b");
    const double scale = numeric(record, "c");
    bounds_valid = bounds_valid && revision != 0U && source != 0U && scale > 0.0 &&
                   std::abs(scale - numeric(record, "d")) < 0.0001;
    if (retain_surface_reports && revision != 0U && source != 0U && scale > 0.0)
      surface_scales.insert_or_assign({revision, source}, scale);
  } else if (event == "integration.complete") {
    const std::uint64_t annotation_revision = scalar(record, "a");
    const std::uint64_t exported_receipt = scalar(record, "b");
    const std::uint64_t frame_receipt = scalar(record, "c");
    const std::uint64_t browser_receipt = scalar(record, "d");
    complete = record.value("detail", "") == "typed-mvc-wayland" && annotation_revision != 0U &&
               exported_receipt != 0U && exported_receipt == frame_receipt &&
               frame_receipt == browser_receipt;
    presentation_receipt = exported_receipt;
    if (!complete)
      failed = true;
  } else if (event == "integration.failed" || event == "browser.invalid_webgpu_texture") {
    failed = true;
  } else if (event == "firefox.workspace.admitted") {
    firefox_import = true;
  } else if (event == "firefox.workspace.claim_outcome") {
    firefox_claim = record.value("outcome", "") == "claimed";
  } else if (event == "firefox.workspace.ready" ||
             event == "firefox.workspace.import_ready_emitted" ||
             event == "firefox.workspace.registry_inserted") {
    firefox_ready = true;
  } else if (event == "firefox.workspace.channel_terminal" &&
             record.value("terminal", "") == "protocol_failure") {
    workspace_protocol_failure = true;
  } else if (event.find("panic") != std::string::npos || event == "browser.panic") {
    panic = true;
  }
}

auto BrowserAudit::readiness_blockers() const -> std::string {
  static const std::array expected{
    "navigation.train",
    "navigation.validate",
    "navigation.predict",
    "navigation.live",
    "navigation.annotate",
    "navigation.export",
    "navigation.explore",
    TRAIN_CARD,
    DATASET_SOURCE,
    COMPILED_DIRECTORY,
    COMPILE_DIMENSIONS,
    COMPILE_RESOLUTION,
    COMPILE_DATASET,
    COMPILE_PROGRESS,
    TRAIN_MODEL_CARD,
    TRAIN_MODEL_PROGRESS,
    TRAIN_MODEL_SELECTOR,
    TRAIN_MODEL_CHOOSER,
    TRAIN_MODEL_DIVIDER,
    TRAIN_MODEL_CUSTOM,
    TRAIN_MODEL_STATUS,
    TRAIN_MODEL_ACTION,
    MATCH_FREE_ASSIGNMENT,
    "workflow.setup",
    "workflow.workspace_and_advanced",
    "workflow.workspace",
    "workflow.advanced",
    "workflow.diagnostics",
    EXPLORE_OPEN,
    EXPLORE_DATASET_PANE,
    EXPLORE_DETAILS_PANE,
    EXPLORE_CARD,
    kExploreGalleryControl,
    EXPLORE_LATER,
    EXPLORE_AUGMENTATION_TOGGLE,
    EXPLORE_AUGMENTATION_REROLL,
    EXPLORE_RESHUFFLE,
    EXPLORE_DETAIL_ORIGINAL,
    EXPLORE_DETAIL_FIT,
    EXPLORE_UPSCALE_BASIC,
    EXPLORE_UPSCALE_FAST,
    EXPLORE_UPSCALE_NEURAL,
    EXPLORE_NEXT,
    EXPLORE_PREVIOUS,
    EXPLORE_ANNOTATE,
    ANNOTATION_SURFACE,
    ANNOTATION_SIDEBAR,
    ANNOTATION_TIMELINE,
    ANNOTATION_OPERATION,
    ANNOTATION_STOP,
    ANNOTATION_BRUSH_RADIUS,
    SETTINGS_MODAL,
    STATUS_PANEL,
    STATUS_COPY,
    STATUS_DISMISS,
    "settings.group.appearance",
    "settings.group.typography",
    "settings.group.environment",
    "settings.show_fps",
    BENCHMARK_OVERRIDE,
    "settings.ui_scale",
    "settings.ui_scale.label",
    "settings.ui_scale.value",
    "settings.font_size",
    "settings.font_size.label",
    "settings.font_size.value",
    "settings.secondary_font_size",
    "settings.secondary_font_size.label",
    "settings.secondary_font_size.value",
    "settings.mono_font_size",
    "settings.mono_font_size.label",
    "settings.mono_font_size.value",
    "settings.text_input_font_size",
    "settings.text_input_font_size.label",
    "settings.text_input_font_size.value",
    SETTINGS_FOOTER,
    SETTINGS_RESET,
    SETTINGS_CLOSE,
  };
  static const std::array pages{"Train", "Validate", "Predict", "Export", "Live", "Annotate"};
  static const std::array regions{"workflow.setup", "workflow.workspace_and_advanced",
                                  "workflow.workspace", "workflow.advanced",
                                  "workflow.diagnostics"};
  const auto page_bound = [this](const std::string_view page,
                                 const std::string_view control) -> const Bounds* {
    const auto found = page_bounds.find(std::string{page} + ":" + std::string{control});
    return found == page_bounds.end() ? nullptr : &found->second;
  };
  const auto page_prefix = [](const std::string_view page) {
    return page == "Train"      ? "train"
           : page == "Validate" ? "validate"
           : page == "Predict"  ? "predict"
           : page == "Live"     ? "live"
           : page == "Annotate" ? "annotation"
                                : "export";
  };
  const auto primary_action = [&page_prefix](const std::string_view page) {
    return std::string{page_prefix(page)} + (page == "Annotate" ? ".save" : ".primary");
  };
  const bool every_region = std::ranges::all_of(
      pages, [this, &page_prefix, &primary_action](const std::string_view page) {
        const std::string_view prefix = page_prefix(page);
        return std::ranges::all_of(
                   regions,
                   [this, page](const std::string_view region) {
                     return page_bounds.contains(std::string{page} + ":" + std::string{region});
                   }) &&
               page_bounds.contains(std::string{page} + ":" + primary_action(page)) &&
               !page_bounds.contains(std::string{page} + ":" + prefix + ".status");
      });
  const bool primary_action_clearance =
      std::ranges::all_of(pages, [&page_bound, &primary_action](const std::string_view page) {
        const std::string action = primary_action(page);
        const Bounds* const progress_bounds = page_bound(page, action + ".progress");
        const Bounds* const action_bounds = page_bound(page, action);
        return progress_bounds == nullptr && action_bounds != nullptr;
      });
  const bool primary_action_geometry =
      std::ranges::all_of(pages, [&page_bound, &primary_action](const std::string_view page) {
        const std::string action = primary_action(page);
        const Bounds* const action_bounds = page_bound(page, action);
        const Bounds* const setup_bounds = page_bound(page, "workflow.setup");
        return action_bounds && setup_bounds && action_bounds->valid() &&
               setup_bounds->centers_horizontally(*action_bounds) &&
               action_bounds->y >= setup_bounds->y + setup_bounds->height;
      });
  // Setup scrolls independently above its fixed footer. The center occupies
  // the entire body, so its bottom edge also bounds that footer.
  const bool pinned_actions =
      std::ranges::all_of(pages, [&page_bound, &primary_action](const std::string_view page) {
        const auto* setup = page_bound(page, "workflow.setup");
        const auto* action = page_bound(page, primary_action(page));
        const auto* center = page_bound(page, "workflow.workspace_and_advanced");
        if (!setup || !action || !center)
          return false;
        const auto inset = center->y + center->height - action->y - action->height;
        return inset > 0.0 && inset < action->height && action->width < setup->width;
      });
  const bool sidebar_card_placement = std::ranges::all_of(
      std::array{"Train", "Validate", "Predict", "Export", "Live"},
      [&page_bound, &page_prefix](const std::string_view page) {
        const auto* diagnostics = page_bound(page, "workflow.diagnostics");
        const auto* center = page_bound(page, "workflow.workspace_and_advanced");
        if (!diagnostics || !center || !diagnostics->valid() || !center->valid() ||
            diagnostics->x < center->x + center->width - 1.0)
          return false;
        const auto in_column = [diagnostics](const Bounds* card) {
          return card && card->valid() && diagnostics->centers_horizontally(*card) &&
                 diagnostics->contains_horizontally(*card);
        };
        const auto* first =
            page_bound(page, std::string{page_prefix(page)} + (page == "Live"    ? ".card.ttd"
                                                               : page == "Train" ? ".card.summary"
                                                                                 : ".card.output"));
        if (!in_column(first) || std::abs(first->y - diagnostics->y) >= 1.0)
          return false;
        if (page == "Live")
          return true;
        if (!diagnostics->contains(*first))
          return false;
        if (page != "Train")
          return true;
        const auto* plots = page_bound(page, "train.card.plots");
        const auto* output = page_bound(page, "train.card.output");
        return in_column(plots) && in_column(output) && diagnostics->contains(*plots) &&
               diagnostics->contains(*output) && first->y + first->height <= plots->y + 1.0 &&
               plots->y + plots->height <= output->y + 1.0;
      });
  const bool compile_progress_placement =
      compile_progress.valid() && compile_action.valid() &&
      compile_progress.aligned_with(compile_action) &&
      compile_progress.y + compile_progress.height <= compile_action.y &&
      compile_action.y - compile_progress.y - compile_progress.height < compile_action.height;
  const bool model_progress_placement =
      model_card.valid() && model_progress.valid() && model_card.contains(model_progress);
  const bool model_composition = [&] {
    if (!std::ranges::all_of(model_parts, [](const Bounds& bounds) { return bounds.valid(); }))
      return false;
    const auto& [selector, chooser, divider, custom, status, action] = model_parts;
    const bool paired = std::abs(chooser.y - custom.y) < 1.0;
    const bool actions =
        paired
            ? std::abs(chooser.height - custom.height) < 1.0 && custom.x > chooser.x + chooser.width
            : chooser.aligned_with(custom) && custom.y > chooser.y + chooser.height;
    return std::ranges::all_of(model_parts,
                               [this](const Bounds& part) { return model_card.contains(part); }) &&
           model_card.contains(model_progress) && selector.contains(chooser) &&
           selector.contains(divider) && selector.contains(custom) &&
           std::abs(custom.width - chooser.width) < 1.0 && actions &&
           chooser.y >= divider.y + divider.height - 1.0 &&
           status.y >= selector.y + selector.height - 1.0 &&
           model_progress.y >= status.y + status.height - 1.0 &&
           action.y >= model_progress.y + model_progress.height - 1.0;
  }();
  const bool reference_columns = std::ranges::all_of(pages, [&](const std::string_view page) {
    const auto *left = page_bound(page, "workflow.setup"),
               *center = page_bound(page, "workflow.workspace_and_advanced"),
               *right = page_bound(page, "workflow.diagnostics");
    const auto* workspace = page_bound(page, "workflow.workspace");
    const auto* options = page_bound(page, "workflow.advanced");
    const bool setup_options = page == "Validate" || page == "Predict" || page == "Export";
    if (!left || !center || !right || !workspace || !options ||
        !center->contains_horizontally(*workspace) || std::abs(center->x - workspace->x) >= 1.0)
      return false;
    if (setup_options) {
      if (!left->contains_horizontally(*options) || std::abs(left->x - options->x) >= 1.0)
        return false;
    } else if (page == "Live") {
      if (!workspace->aligned_with(*center) || !right->contains_horizontally(*options))
        return false;
    } else if (!workspace->aligned_with(*options))
      return false;
    const auto gap = center->x - left->x - left->width;
    return right->width > left->width && center->width > right->width && gap > 0.0 &&
           std::abs(right->x - center->x - center->width - gap) < 1.0 &&
           std::abs(center->y - left->y) < 1.0 && std::abs(right->y - center->y) < 1.0;
  });
  const auto *workspace = page_bound("Train", "workflow.workspace"),
             *advanced = page_bound("Train", "workflow.advanced");
  const bool vertical_composition =
      workspace && advanced && workspace->y + workspace->height <= advanced->y + 1.0;
  const auto left_gap = explore_gallery.x - explore_dataset.x - explore_dataset.width;
  const auto right_gap = explore_details.x - explore_gallery.x - explore_gallery.width;
  const bool explore_composition =
      explore_dataset.valid() && explore_gallery.valid() && explore_details.valid() &&
      left_gap > 0.0 && right_gap > 0.0 && std::abs(left_gap - right_gap) < 1.0 &&
      explore_gallery.width > std::max(explore_dataset.width, explore_details.width);
  const Bounds* const annotation_workspace = page_bound("Annotate", "workflow.workspace");
  const Bounds* const annotation_diagnostics = page_bound("Annotate", "workflow.diagnostics");
  const Bounds* const annotation_setup = page_bound("Annotate", "workflow.setup");
  const Bounds* const annotation_center = page_bound("Annotate", "workflow.workspace_and_advanced");
  const Bounds* const annotation_advanced = page_bound("Annotate", "workflow.advanced");
  const Bounds* const annotation_save = page_bound("Annotate", "annotation.save");
  const bool annotation_composition =
      annotation_workspace != nullptr && annotation_diagnostics != nullptr &&
      annotation_setup != nullptr && annotation_center != nullptr &&
      annotation_advanced != nullptr && annotation_save != nullptr && annotation_sidebar.valid() &&
      annotation_timeline.valid() && annotation_operation.valid() && annotation_stop.valid() &&
      annotation_brush.valid() && annotation_tool_control.valid() &&
      annotation_diagnostics->contains_horizontally(annotation_sidebar) &&
      annotation_diagnostics->contains_horizontally(annotation_operation) &&
      annotation_diagnostics->contains_horizontally(annotation_stop) &&
      annotation_center->contains_horizontally(annotation_brush) &&
      annotation_setup->contains_horizontally(annotation_tool_control) &&
      annotation_center->contains_horizontally(annotation_timeline) &&
      annotation_setup->centers_horizontally(*annotation_save) &&
      annotation_advanced->y >= annotation_workspace->y + annotation_workspace->height - 1.0;
  const bool settings_composition =
      settings_modal.valid() && settings_footer.valid() && settings_appearance.valid() &&
      settings_typography.valid() && settings_show_fps.valid() && settings_environment.valid() &&
      settings_appearance.y < settings_typography.y &&
      settings_show_fps.y >= settings_appearance.y - 1.0 &&
      settings_show_fps.y + settings_show_fps.height <=
          settings_appearance.y + settings_appearance.height + 1.0 &&
      settings_typography.y < settings_environment.y &&
      settings_modal.contains(settings_preferences) && settings_modal.contains(settings_footer) &&
      settings_preferences.y + settings_preferences.height <= settings_footer.y &&
      settings_preferences.contains_horizontally(settings_appearance) &&
      settings_preferences.contains_horizontally(settings_typography) &&
      settings_preferences.contains_horizontally(settings_environment) && settings_reset.valid() &&
      settings_close.valid() && settings_reset.x + settings_reset.width < settings_close.x &&
      settings_footer.contains(settings_reset) && settings_footer.contains(settings_close);
  const bool settings_numeric_alignment = [&] {
    const Bounds& reference_label = settings_numeric_labels.front();
    const Bounds& reference_value = settings_numeric_values.front();
    for (std::size_t index = 0; index < SETTINGS_NUMERIC_CONTROLS.size(); ++index) {
      const Bounds& control = settings_numeric_controls[index];
      const Bounds& label = settings_numeric_labels[index];
      const Bounds& value = settings_numeric_values[index];
      if (!control.valid() || !label.valid() || !value.valid() ||
          std::abs(label.x - reference_label.x) >= 1.0 ||
          std::abs(label.width - reference_label.width) >= 1.0 ||
          std::abs(value.x - reference_value.x) >= 1.0 ||
          std::abs(value.width - reference_value.width) >= 1.0 || !control.contains(label) ||
          !control.contains(value) || label.x + label.width > value.x + 1.0) {
        return false;
      }
    }
    return true;
  }();
  const std::array basic_training{advanced_fixed[2], advanced_fixed[0], advanced_fixed[3]};
  const std::array advanced_training{advanced_rank_batch, advanced_effective[0],
                                     advanced_train_lanes, advanced_aggregate_batch};
  const std::array advanced_validation{advanced_fixed[1], advanced_validation_lanes,
                                       advanced_effective[1]};
  const std::array advanced_optimizer{advanced_fixed[4], advanced_fixed[5], advanced_fixed[6],
                                      advanced_fixed[7]};
  // Independent sections can sit side by side. Check the batch grid as one
  // cell against its neighbors and its four children against the grid itself.
  const std::array sections{advanced_training_grid, advanced_assignment, advanced_denoising_toggle};
  const bool separated = advanced_container.contains_separated(
      {sections, advanced_workers, advanced_validation, advanced_optimizer, advanced_match_free,
       advanced_denoising, advanced_augmentation});
  const auto* train_setup = page_bound("Train", "workflow.setup");
  const bool advanced_composition =
      train_setup && train_setup->contains_horizontally(training_basics) &&
      training_basics.contains_compact_inputs(basic_training) && separated &&
      contains_worker_controls(advanced_container, advanced_workers,
                               advanced_training_grid.width) &&
      advanced_training_grid.contains_compact_inputs(advanced_training) &&
      advanced_container.contains_compact_inputs(advanced_validation) &&
      advanced_container.contains_compact_inputs(advanced_optimizer) &&
      advanced_container.contains_compact_inputs(advanced_match_free) &&
      advanced_container.contains_compact_inputs(advanced_denoising) &&
      advanced_container.contains_compact_inputs(advanced_augmentation, 3) &&
      std::abs(advanced_validation.front().x - advanced_workers.front().x) < 1.0 &&
      std::abs(advanced_validation.front().width - advanced_training.front().width) < 1.0 &&
      advanced_validation.front().y > advanced_training_grid.y + advanced_training_grid.height &&
      advanced_denoising_toggle.y > advanced_assignment.y + advanced_assignment.height &&
      advanced_match_free.front().y >
          advanced_denoising_toggle.y + advanced_denoising_toggle.height &&
      advanced_denoising.front().y >
          advanced_match_free.back().y + advanced_match_free.back().height;
  const bool status_composition =
      status_panel.valid() && status_copy.valid() && status_dismiss.valid() &&
      status_copy.x < status_dismiss.x && status_copy.y >= status_panel.y - 1.0 &&
      status_dismiss.y >= status_panel.y - 1.0 && status_panel.contains_horizontally(status_copy) &&
      status_panel.contains_horizontally(status_dismiss);
  const bool gallery_shader_fill =
      explore_gallery.valid() &&
      std::ranges::any_of(surface_geometries, [this](const auto& geometry) {
        const bool gallery_frame = std::ranges::any_of(
            explore_slot_frames,
            [&geometry](const auto& frame) { return frame.second == geometry.source_revision; });
        const auto key = std::pair{geometry.presentation_revision, geometry.source_revision};
        if (!gallery_frame || !surface_scales.contains(key))
          return false;
        const double scale = surface_scales.at(key);
        return std::abs(geometry.width / scale - explore_gallery.width) < 1.0 &&
               square_atlas_frames.contains(key) && atlas_scaled_frames.contains(key);
      });
  const bool detail_containers = detail_fit;
  // Automatic Basic may supersede the model canvas before the browser's
  // next frame. The exact source transition proves that product;
  // require the Original view to have been physically drawn.
  const bool padded_and_original_detail = detail_source && original_detail_drawn;
  static const std::set<std::string, std::less<>> expected_upscale_modes{
    "basic-four-times", "fast-four-times", "neural-four-times"};
  static const std::set<std::string, std::less<>> expected_upscale_presentations{
    EXPLORE_UPSCALE_BASIC, EXPLORE_UPSCALE_FAST, EXPLORE_UPSCALE_NEURAL};
  const bool bounded_exact_grid =
      exact_grid && exact_grid_revision != 0U && exact_grid_frame_revision != 0U &&
      exact_grid_width <= exact_grid_capacity_width &&
      exact_grid_height <= exact_grid_capacity_height &&
      explore_slot_frames.contains(exact_grid_revision) &&
      explore_slot_frames.at(exact_grid_revision) == exact_grid_frame_revision;
  const bool repeated_same_revision = std::ranges::any_of(
      surface_redraw_counts, [](const auto& draws) { return draws.second >= 3U; });
  const bool pointer_render_chain =
      pointer_frame_revision != 0U &&
      std::ranges::any_of(surface_geometries, [this](const auto& geometry) {
        const auto key = std::pair{geometry.presentation_revision, geometry.source_revision};
        return geometry.source_revision == pointer_frame_revision && surface_scales.contains(key) &&
               surface_draws.contains(geometry.presentation_revision);
      });
  static const std::array expected_drag_stages{"pressed", "moved-1", "moved-2", "released"};
  const bool complete_pointer_drag = std::ranges::all_of(
      expected_drag_stages,
      [this](const std::string_view stage) { return ui_scale_pointer_stages.contains(stage); });
  const auto uniform = [this](const ControlColors& colors, const auto& expected_controls) {
    return colors.size() == expected_controls.size() &&
           std::ranges::all_of(expected_controls, [&](const char* id) {
             const auto match = colors.find(id);
             return rendered_controls.contains(id) && match != colors.end() &&
                    match->second == colors.begin()->second;
           });
  };
  const bool action_colors =
      uniform(shared_primary_colors, std::array{DATASET_BROWSE, EXPLORE_OPEN}) &&
      uniform(shared_secondary_colors,
              std::array{COMPILE_DATASET, TRAIN_MODEL_ACTION, TRAIN_MODEL_CUSTOM}) &&
      shared_primary_colors.begin()->second != shared_secondary_colors.begin()->second;
  static const std::array expected_primary_labels{"Start Training", "Start Validation",
                                                  "Run Predict",    "Run Export",
                                                  "Start Live",     "Save Annotations"};
  // The terminal report must identify every missing observation in one run.
  const std::pair<bool, std::string_view> checks[]{
    {std::ranges::all_of(expected_primary_labels,
                         [this](const char* label) { return primary_idle_labels.contains(label); }),
     "primary action rendered labels"},
    {bootstrap && fluent && action_colors && benchmark_accent &&
         rendered_controls.contains(BENCHMARK_OVERRIDE),
     "shell and style"},
    {every_region, "ordinary workflow regions"},
    {primary_action_clearance, "primary action clearance"},
    {primary_action_geometry, "primary action geometry"},
    {pinned_actions, "run and save pinned in each setup pane"},
    {sidebar_card_placement,
     "right column placement of Train summary, plots and output, workflow outputs and Live timing"},
    {reference_columns, "workflow column geometry"},
    {vertical_composition, "workflow vertical composition"},
    {advanced_composition, "Advanced compact fields and separated groups"},
    {explore_integer_controls.size() == 5U && explore_integer_precision,
     "Explore integer editing and spinner suppression"},
    {explore_paste_restored, "Explore clipboard paste persistence and restoration"},
    {spinnerless_integer, "integer spinner suppression"},
    {spinnerless_floating, "floating spinner suppression"},
    {advanced_integer_persisted, "Advanced integer persistence"},
    {advanced_floating_persisted, "Advanced floating persistence"},
    {compile_progress_placement, "Dataset progress placement"},
    {model_progress_placement, "Model progress containment"},
    {model_composition && model_copy, "Model card composition"},
    {benchmark_override.valid() && benchmark_round_trip && benchmark_choices_complete(),
     "benchmark override interaction"},
    {perceptual_controls_round_trip, "independent perceptual controls round trip"},
    {explore_composition, "Explore composition"},
    {annotation_composition, "annotation composition"},
    {workspace_fps_text && workspace_fps_pixels, "visible workspace FPS"},
    {settings_composition && settings_numeric_alignment && show_fps_round_trip && ui_scale_drag &&
         ui_scale_released && ui_scale_restored && complete_pointer_drag && status_composition &&
         status_usable && status_exercise && status_notice_valid && status_notice_ids.empty() &&
         status_escape_latch && status_stages.size() == 59U &&
         status_notice_transitions ==
             std::vector<std::string>{"stop-added", "removed", "oom-added", "removed", "pair-added",
                                      "pair-added", "pair-removed", "pair-added", "pair-removed",
                                      "pair-removed"} &&
         status_modals == std::set<std::string>{"settings", "reset", "file-dialog"} &&
         status_focus_targets == std::set<std::string>{"next", "previous", "trigger"} &&
         status_selection && status_hidden_quiet &&
         status_motion == std::set<std::string>{"normal", "reduced"} &&
         status_text_parts == std::set<std::string>{"first", "middle", "last"} &&
         status_themes == std::set<std::string>{"light", "dark"} &&
         status_healthy_themes == std::set<std::string>{"light", "dark"} &&
         status_clipboard_reads == 2U,
     "Settings composition"},
    {dataset_native_valid && dataset_native_generations.contains(cancelled_compile_generation) &&
         dataset_native_generations.contains(active_compile_generation) &&
         compile_tracks.size() == 3U,
     "Dataset native captions"},
    {dataset_presentation_complete(), "Dataset presentation"},
    {dataset_transitions_complete(), "Dataset transitions"},
    {dataset_configured && progress && compile_metrics && dataset_complete &&
         progress_ordinal < dataset_complete_ordinal,
     "Dataset lifecycle"},
    {explore_ready, "ready snapshot"},
    {sweep, "viewport sweep"},
    {scrolled, "gallery scroll"},
    {detail, "detail selection"},
    {bounded_exact_grid, "bounded exact grid"},
    {newest_placeholder, "newest placeholder"},
    {pointer_inverse, "pointer inverse"},
    {pointer_dispatched, "pointer dispatch"},
    {pointer_selected, "pointer selection"},
    {gallery_shader_fill, "gallery shader fill"},
    {pointer_render_chain, "pointer render chain"},
    {atlas_identities, "atlas identities"},
    {augmentation_enabled, "augmentation enabled"},
    {augmentation_rerolled, "augmentation rerolled"},
    {reshuffle_order_only, "reshuffle order only"},
    {detail_source, "detail source"},
    {detail_fit, "detail fit"},
    {detail_containers, "detail containers"},
    {padded_and_original_detail, "padded and original detail"},
    {upscale_growth, "upscale growth"},
    {upscale_presentation, "upscale presentation"},
    {upscale_modes == expected_upscale_modes, "upscale modes"},
    {upscale_presentations == expected_upscale_presentations, "upscale presentations"},
    {upscale_completed_pixels == expected_upscale_presentations, "upscale completed method pixels"},
    {upscale_same_method == expected_upscale_presentations, "upscale exact re-click"},
    {upscale_later_frame, "upscale later frame"},
    {std::ranges::all_of(
         viewer_navigation_draws,
         [this](const auto draw) { return draw != 0U && surface_draws.contains(draw); }),
     "Previous/Next automatic upscale draws"},
    {reopened, "dataset reopen"},
    {repeated_same_revision, "same-revision redraw"},
    {annotation_ready && annotation_tool && annotation_pointer, "annotation lifecycle"},
    {terminal_evidence_settled(), "presentation completion"},
    {bounds_valid && !failed_before_termination(), "browser validity"},
    {firefox_import && firefox_claim && firefox_ready, "Firefox integration"},
    {std::ranges::all_of(expected,
                         [this](const std::string_view id) { return controls.contains(id); }),
     "expected controls"},
  };
  std::string missing;
  for (const auto& [passed, label] : checks) {
    if (passed)
      continue;
    if (!missing.empty())
      missing.append(", ");
    missing.append(label);
  }
  return missing;
}

auto BrowserAudit::prediction_output_blocker() const -> std::string_view {
  return first_failed_check(
      prediction_no_outputs[0], "compiled prediction media-disabled output",
      prediction_no_outputs[1], "single-image prediction media-disabled output",
      prediction_saving_controls[0], "compiled prediction saving controls",
      prediction_saving_controls[1], "single-image prediction saving controls",
      prediction_saving_controls[2], "video prediction saving controls", prediction_outputs[0],
      "compiled prediction saved PNGs", prediction_outputs[1], "single-image prediction saved PNG",
      prediction_outputs[2], "completed prediction video", prediction_outputs[3],
      "interrupted prediction video");
}

auto BrowserAudit::product_ready() const -> bool {
  return readiness_blockers().empty();
}

auto BrowserAudit::terminal_evidence_settled() const noexcept -> bool {
  // The completion receipt and its draw and redraw may arrive in either
  // order. An idle surface owes no further redraws after that join.
  return complete && presentation_receipt != 0U && surface_draws.contains(presentation_receipt) &&
         surface_redraws.contains(presentation_receipt);
}

auto BrowserAudit::rendered_frame_for_slots(
    const std::map<std::uint64_t, std::uint64_t>& native_slots, const std::uint64_t source_revision,
    const std::size_t minimum_redraws) const noexcept -> bool {
  const auto rendered = [this, minimum_redraws](const std::uint64_t source) noexcept {
    for (const auto& geometry : surface_geometries) {
      const auto key = std::pair{geometry.presentation_revision, geometry.source_revision};
      if (geometry.source_revision != source || !surface_scales.contains(key) ||
          !surface_draws.contains(geometry.presentation_revision) ||
          (minimum_redraws != 0U &&
           (!surface_redraw_counts.contains(geometry.presentation_revision) ||
            surface_redraw_counts.at(geometry.presentation_revision) < minimum_redraws)))
        continue;
      const double scale = surface_scales.at(key);
      const bool normalized =
          geometry.width > 0.0 && geometry.height > 0.0 && scale > 0.0 &&
          (!explore_gallery.valid() ||
           (std::abs(geometry.width / scale - explore_gallery.width) < 1.0 &&
            square_atlas_frames.contains(key) && atlas_scaled_frames.contains(key)));
      if (normalized)
        return true;
    }
    return false;
  };
  if (source_revision != 0U)
    return observed_frame_revision_for_slots(native_slots, source_revision) &&
           rendered(source_revision);
  for (const auto& [snapshot_revision, slots] : explore_slots) {
    if (slots == native_slots && explore_slot_frames.contains(snapshot_revision) &&
        rendered(explore_slot_frames.at(snapshot_revision)))
      return true;
  }
  return false;
}

auto BrowserAudit::observed_frame_revision_for_slots(
    const std::map<std::uint64_t, std::uint64_t>& native_slots,
    const std::uint64_t source_revision) const noexcept -> bool {
  return source_revision != 0U &&
         std::ranges::any_of(explore_slots, [this, &native_slots,
                                             source_revision](const auto& snapshot) {
           return snapshot.second == native_slots && explore_slot_frames.contains(snapshot.first) &&
                  explore_slot_frames.at(snapshot.first) == source_revision;
         });
}

auto BrowserAudit::final_cursor_slots() const noexcept
    -> const std::map<std::uint64_t, std::uint64_t>* {
  const auto slots = explore_slots.find(final_cursor_revision);
  if (final_cursor_revision == 0U || final_cursor_frame_revision == 0U ||
      final_cursor_generation == 0U || final_cursor_slot_count == 0U ||
      final_cursor_slot_count > mmltk::controller::kExploreVisibleItemCapacity ||
      slots == explore_slots.end() || slots->second.size() != final_cursor_slot_count ||
      !explore_slot_frames.contains(final_cursor_revision) ||
      explore_slot_frames.at(final_cursor_revision) != final_cursor_frame_revision)
    return nullptr;
  for (std::uint64_t slot = 0U; slot != final_cursor_slot_count; ++slot)
    if (!slots->second.contains(slot))
      return nullptr;
  return &slots->second;
}

auto BrowserAudit::pointer_slots() const noexcept -> const std::map<std::uint64_t, std::uint64_t>* {
  const auto slots = explore_slots.find(pointer_revision);
  return pointer_selected && slots != explore_slots.end() ? &slots->second : nullptr;
}

auto BrowserAudit::failed_before_termination() const noexcept -> bool {
  return !failure_blocker().empty();
}

auto BrowserAudit::failure_blocker() const noexcept -> std::string_view {
  const std::array checks{
    std::pair{failed, std::string_view{"integration failure"}},
    std::pair{panic, std::string_view{"browser panic"}},
    std::pair{workspace_protocol_failure, std::string_view{"workspace protocol failure"}},
    std::pair{!bounds_valid, std::string_view{"invalid browser bounds"}},
    std::pair{!dataset_geometry_valid,
              std::string_view{"invalid dataset label or viewport geometry"}},
    std::pair{!dataset_dividers_valid, std::string_view{"invalid dataset divider geometry"}},
  };
  return first_blocker(checks);
}

bool BrowserAudit::benchmark_choices_complete() const {
  if (!benchmark_inactive || !benchmark_baseline || benchmark_choices.size() != 12U ||
      benchmark_visibility.size() != 60U)
    return false;
  const auto& baseline = *benchmark_baseline;
  if ((baseline[0] != 0.0 && baseline[0] != 1.0) || (baseline[1] != 0.0 && baseline[1] != 1.0) ||
      (baseline[2] != 0.0 && baseline[2] != 1.0 && baseline[2] != 2.0) || baseline[3] <= 0.0)
    return false;
  constexpr std::array benchmark_controls{
    "train.dataset.benchmark.custom", "train.dataset.benchmark.coconut",
    "train.dataset.validation.coconut", "train.dataset.validation.stock",
    "train.dataset.validation.coconut_stock"};
  double previous_revision = baseline[3];
  double previous_dataset = baseline[1];
  double previous_validation = baseline[2];
  bool previous_enabled = baseline[0] == 1.0;
  for (std::size_t index = 0; index != 12U; ++index) {
    const auto found = benchmark_choices.find(index);
    if (found == benchmark_choices.end())
      return false;
    const auto& [control, values] = found->second;
    const double dataset = index == 5U ? 0.0 : (index >= 1U && index <= 8U ? 1.0 : baseline[1]);
    const double validation =
        index == 2U ? 1.0 : (index == 3U ? 2.0 : (index >= 4U && index <= 7U ? 0.0 : baseline[2]));
    const bool enabled = index < 10U || (index == 10U && baseline[0] == 1.0);
    const char* expected_control = BENCHMARK_OVERRIDE;
    if (index == 1U || index == 6U)
      expected_control = benchmark_controls[1];
    else if (index == 2U)
      expected_control = benchmark_controls[3];
    else if (index == 3U)
      expected_control = benchmark_controls[4];
    else if (index == 4U)
      expected_control = benchmark_controls[2];
    else if (index == 5U)
      expected_control = benchmark_controls[0];
    else if (index == 7U)
      expected_control = "train.dataset.browse";
    else if (index == 8U)
      expected_control = benchmark_controls[2U + static_cast<std::size_t>(baseline[2])];
    else if (index == 9U)
      expected_control = benchmark_controls[static_cast<std::size_t>(baseline[1])];
    const bool changed = dataset != previous_dataset || validation != previous_validation ||
                         enabled != previous_enabled;
    if (control != expected_control || values[1] != dataset || values[2] != validation ||
        values[3] < previous_revision || (changed && values[3] == previous_revision))
      return false;
    if ((index >= 1U && index <= 9U) || changed) {
      const auto clicked = benchmark_clicks.find(index);
      if (clicked == benchmark_clicks.end() || clicked->second != control)
        return false;
      if ((index == 2U || index == 3U) && !workflow_keyboard.contains(control))
        return false;
    }
    for (std::size_t choice = 0; choice != benchmark_controls.size(); ++choice) {
      const auto visible = benchmark_visibility.find({index, benchmark_controls[choice]});
      const double expected = enabled && (choice < 2U || dataset == 1.0) ? 1.0 : 0.0;
      if (visible == benchmark_visibility.end() || visible->second[1] != expected ||
          visible->second[2] != expected || visible->second[3] != values[3])
        return false;
    }
    previous_revision = values[3];
    previous_dataset = dataset;
    previous_validation = validation;
    previous_enabled = enabled;
  }
  return true;
}

bool BrowserAudit::training_progress_complete() const {
  if (invalid_progress_bar)
    return false;
  for (std::size_t i = 0; i < training_progress_bars.size(); ++i) {
    const auto& bar = training_progress_bars[i];
    if (training_progress_case(bar, training_progress_bars.size()) != i)
      return false;
    const bool evaluation = i % 2 != 0;
    const auto& native = training_progress_bars[i % 2];
    for (const auto* key : {"phase", "purpose", "scope", "weights", "model", "generation",
                            "sequence", "completed", "total"})
      if (bar.at(key) != native.at(key))
        return false;
    if (i >= 2 && evaluation &&
        (bar.at("width") != training_progress_bars[i - 1].at("width") ||
         bar.at("height") != training_progress_bars[i - 1].at("height")))
      return false;
  }
  const auto& train = training_progress_bars[0];
  const auto& validation = training_progress_bars[1];
  return train.at("generation") == validation.at("generation") &&
         train.at("sequence") < validation.at("sequence") &&
         train.at("total") != validation.at("total") &&
         training_progress_bars[2].at("width") == training_progress_bars[4].at("width") &&
         training_progress_bars[6].at("width") < training_progress_bars[4].at("width") &&
         training_progress_bars[6].at("filled") != training_progress_bars[7].at("filled");
}

bool BrowserAudit::validation_samples_complete() const {
  if (validation_saved_samples.size() != 6U || validation_progressive.size() != 2U ||
      validation_restored_tiles.size() != 6U)
    return false;
  const auto& opened = validation_progressive[0];
  const auto& closed = validation_progressive[1];
  const auto generation = scalar(opened, "a");
  if (!generation || !scalar(opened, "d") || opened.value("detail", "") != "opened" ||
      scalar(opened, "c") != 1U || !scalar(opened, "b") || scalar(opened, "b") >= 6U ||
      closed.value("detail", "") != "closed" || scalar(closed, "a") != generation ||
      scalar(closed, "b") != 6U || scalar(closed, "c") != 0U ||
      scalar(closed, "d") <= scalar(opened, "d"))
    return false;
  for (std::size_t index = 0U; index < validation_restored_tiles.size(); ++index) {
    const auto& tile = validation_restored_tiles[index];
    if (scalar(tile, "a") != generation || scalar(tile, "b") != index || !scalar(tile, "c") ||
        scalar(tile, "d") < 12U)
      return false;
  }
  if (scalar(validation_saved_samples.front(), "a") != generation)
    return false;
  bool selected_identity = false;
  std::set<std::uint64_t> identities;
  const auto& first = validation_saved_samples.front();
  for (const auto& sample : validation_saved_samples) {
    const auto index = scalar(sample, "b");
    selected_identity =
        selected_identity ||
        opened.value("control", "") == std::to_string(generation) + ":" + std::to_string(index);
    if (scalar(sample, "a") == 0U || scalar(sample, "a") != scalar(first, "a") ||
        scalar(sample, "c") != 6U || !identities.insert(index).second ||
        sample.value("control", "").empty() ||
        sample.value("control", "") != first.value("control", "") ||
        sample.value("detail", "") != "sample-" + std::to_string(index) + ".png")
      return false;
  }
  return selected_identity;
}

bool BrowserAudit::validation_confidence_complete() const {
  if (validation_confidence_edits.size() != 9U || validation_confidence_pixels.size() != 3U)
    return false;
  const auto generation = scalar(validation_confidence_edits.front(), "d");
  auto revision = scalar(validation_confidence_edits.front(), "c");
  if (!generation || !revision)
    return false;
  for (std::size_t index = 0U; index < validation_confidence_edits.size(); ++index) {
    const auto& edit = validation_confidence_edits[index];
    const auto expected = index < 6U ? 0.437 : index == 7U ? 1.0 : 0.0;
    const auto current = scalar(edit, "c");
    if (scalar(edit, "a") != index || std::abs(numeric(edit, "b") - expected) > 0.000001 ||
        scalar(edit, "d") != generation || (index > 0U && index < 6U && current != revision) ||
        (index >= 6U && current <= revision))
      return false;
    revision = current;
  }
  const auto& first = validation_confidence_pixels.front();
  if (!scalar(first, "clean") || !scalar(first, "detections"))
    return false;
  for (std::size_t index = 0U; index < validation_confidence_pixels.size(); ++index) {
    const auto& pixels = validation_confidence_pixels[index];
    if (!pixels.value("matched", false) ||
        pixels.value("control", "") != "validate.samples.atlas" ||
        scalar(pixels, "stage") != index + 6U ||
        numeric(pixels, "threshold") != (index == 1U ? 1.0 : 0.0) ||
        scalar(pixels, "generation") != generation ||
        scalar(pixels, "clean") != scalar(first, "clean") ||
        scalar(pixels, "detections") != scalar(first, "detections") ||
        numeric(pixels, "minimum") != numeric(first, "minimum") ||
        numeric(pixels, "maximum") != numeric(first, "maximum") ||
        !(numeric(pixels, "minimum") >= 0.0 && numeric(pixels, "maximum") < 1.0) ||
        scalar(pixels, "revision") != scalar(validation_confidence_edits[index + 6U], "c") ||
        (index == 1U ? scalar(pixels, "different") < 12U : scalar(pixels, "different") != 0U))
      return false;
  }
  return true;
}

void BrowserAudit::consume_native_gpu(const nlohmann::json& record) {
  if (record.value("event", "") != "workflow.gpu_execution")
    return;
  const auto name = record.value("participant", "");
  const auto owner = record.value("owner", "");
  const bool valid_owner =
      (name == "train" && owner == "training") || (name == "validate" && owner == "validation") ||
      (name == "predict" && owner == "prediction") || (name == "export" && owner == "export");
  const auto generation = scalar(record, "sequence"), rank = scalar(record, "value"),
             count = scalar(record, "detail");
  const auto device = record.value("device", std::int64_t{-1});
  const auto key = std::pair{name, generation};
  if (!valid_owner || generation == 0U || count == 0U || count > 64U || rank >= count ||
      device < 0 || (name != "train" && count != 1U) ||
      (workflow_gpu_runs.size() >= 256U && !workflow_gpu_runs.contains(key))) {
    workflow_gpu_invalid = true;
    return;
  }
  auto found = workflow_gpu_runs.try_emplace(key, count, -1).first;
  auto& ranks = found->second;
  if (ranks.size() != count || ranks[rank] != -1) {
    workflow_gpu_invalid = true;
    return;
  }
  ranks[rank] = device;
}

bool BrowserAudit::training_sources_complete() const {
  const std::vector<std::array<double, 4>> expected{
    {0, 1, 103, 10}, {1, 2, 103, 11}, {2, 2, 103, 11}, {3, 0, 103, 12}, {4, 1, 6, 4},
    {5, 2, 6, 5},    {6, 2, 12, 11},  {7, 2, 12, 11},  {8, 0, 12, 12},  {9, 0, 103, 12}};
  const std::vector<std::array<double, 4>> runs{
    {0, 0, 0, 0},    {1, 0, 0, 0},    {2, 0, 0, 0},    {3, 0, 0, 0},    {4, 1, 51, 100},
    {5, 1, 51, 100}, {6, 1, 51, 200}, {7, 1, 52, 200}, {8, 1, 52, 200}, {9, 0, 0, 0}};
  return training_sources == expected && training_source_runs == runs;
}

bool BrowserAudit::workflow_gpus_complete() const {
  if (workflow_gpu_invalid)
    return false;
  for (const auto& [key, ranks] : workflow_gpu_runs) {
    const auto& [name, generation] = key;
    const auto admission = workflow_gpu_admissions.find(name);
    const auto selection = workflow_gpu_selected.find(name);
    if (admission == workflow_gpu_admissions.end() || !admission->second.contains(generation) ||
        selection == workflow_gpu_selected.end() || ranks.size() != 1U ||
        static_cast<double>(ranks.front()) != selection->second[0])
      return false;
  }
  for (const std::string name : {"train", "validate", "predict", "export"}) {
    const auto selected = workflow_gpu_selected.find(name);
    const auto operations = workflow_gpu_operations.find(name);
    if (selected == workflow_gpu_selected.end() || operations == workflow_gpu_operations.end() ||
        operations->second.empty())
      return false;
    const auto& choice = selected->second;
    if (!std::isfinite(choice[0]) || choice[0] < 0 || choice[0] != std::floor(choice[0]) ||
        choice[1] <= 0 || choice[2] <= 0 || choice[3] != 1 || (choice[2] > 1 && choice[0] == 0))
      return false;
    for (const auto generation : operations->second) {
      const auto run = workflow_gpu_runs.find({name, generation});
      if (run == workflow_gpu_runs.end() || run->second.size() != 1U ||
          static_cast<double>(run->second.front()) != choice[0])
        return false;
    }
    double wide_width = 0.0;
    for (const std::string stage : {"light", "dark", "wide", "narrow"}) {
      if ((stage == "dark" && name != "train") || (stage == "wide" && name != "validate") ||
          (stage == "narrow" && name != "train" && name != "validate"))
        continue;
      const auto output = workflow_gpu_layout.find({stage, name + ".card.output"});
      const auto gpu = workflow_gpu_layout.find({stage, name + ".card.gpu"});
      if (output == workflow_gpu_layout.end() || gpu == workflow_gpu_layout.end())
        return false;
      const auto a = Bounds::from_rect(output->second), b = Bounds::from_rect(gpu->second);
      if (!a.valid() || !b.valid() || std::abs(a.x - b.x) > 1 || std::abs(a.width - b.width) > 1 ||
          b.y <= a.y + a.height)
        return false;
      if (name != "export") {
        const auto selected_precision = workflow_precision_selected.find(name);
        if (selected_precision == workflow_precision_selected.end() ||
            (selected_precision->second != std::set<std::string>{"fp32", "fp16", "bf16"} &&
             selected_precision->second != std::set<std::string>{"artifact"}))
          return false;
        std::array<Bounds, 3> radios{};
        std::size_t count = 0;
        for (const auto& [precision, caption] :
             std::array{std::pair{"fp32", "FP32"}, std::pair{"fp16", "AMP FP16"},
                        std::pair{"bf16", "AMP BF16"}}) {
          const auto control = workflow_gpu_layout.find({stage, name + ".precision." + precision});
          if (control == workflow_gpu_layout.end())
            return false;
          const auto id = name + ".precision." + precision;
          const bool editable = selected_precision->second.contains(precision);
          const auto focus = workflow_precision_focus.find(id);
          if (focus == workflow_precision_focus.end() || focus->second != editable ||
              (editable && !workflow_keyboard.contains(id)))
            return false;
          const auto radio = Bounds::from_rect(control->second);
          const auto label = workflow_gpu_layout.find({stage, name + ".label." + caption});
          if (!radio.valid() || !b.contains(radio) || label == workflow_gpu_layout.end())
            return false;
          const auto text = Bounds::from_rect(label->second);
          if (!text.valid() || !radio.contains(text) || text.x <= radio.x)
            return false;
          if (count > 0U) {
            const auto& previous = radios[count - 1U];
            if (std::abs(radio.width - radios.front().width) > 1.0)
              return false;
            if (std::abs(radio.y - previous.y) < 1.0) {
              if (radio.x <= previous.x + previous.width)
                return false;
            } else if (std::abs(radio.x - radios.front().x) > 1.0 ||
                       radio.y <= previous.y + previous.height)
              return false;
            for (std::size_t prior = 0; prior < count; ++prior)
              if (radio.y <= radios[prior].y + radios[prior].height &&
                  radio.x <= radios[prior].x + radios[prior].width &&
                  radio.x + radio.width >= radios[prior].x)
                return false;
          }
          radios[count++] = radio;
        }
        if (name == "validate") {
          const bool side_by_side = std::abs(radios[1].y - radios[0].y) < 1.0;
          if (stage == "wide") {
            if (!side_by_side)
              return false;
            wide_width = b.width;
          } else if (stage == "narrow" && (b.width >= wide_width || side_by_side ||
                                           std::abs(radios[2].x - radios[0].x) > 1.0))
            return false;
        }
      }
    }
  }
  return true;
}

bool BrowserAudit::validation_layout_complete() const {
  double wide_width = 0.0;
  for (const std::string_view stage : {"atlas", "wide", "narrow"}) {
    const auto find = [&](const char* control) -> std::optional<Bounds> {
      const auto found = validation_layout.find({std::string(stage), control});
      if (found == validation_layout.end())
        return std::nullopt;
      return Bounds::from_rect(found->second);
    };
    const auto atlas = find("validate.samples.atlas"), gt = find("validate.gt.group"),
               det = find("validate.pred.group");
    if (!atlas || !gt || !det || !atlas->valid() || !gt->valid() || !det->valid() ||
        !atlas->contains_horizontally(*gt) || !atlas->contains_horizontally(*det) ||
        gt->y < atlas->y + atlas->height || det->y < atlas->y + atlas->height)
      return false;
    const auto ground_truth = find("Ground truth"), detections = find("Detections"),
               confidence = find("Display confidence (preview only)");
    if (!ground_truth || !ground_truth->valid() || !gt->contains(*ground_truth) || !detections ||
        !detections->valid() || !det->contains(*detections) || !confidence || !confidence->valid())
      return false;
    const bool stacked = std::abs(det->x - gt->x) < 1.0 && det->y > gt->y + gt->height;
    const bool horizontal = std::abs(det->y - gt->y) < 1.0 && det->x > gt->x + gt->width;
    if (!stacked && !horizontal)
      return false;
    if (stage == "wide") {
      if (!horizontal)
        return false;
      wide_width = atlas->width;
    } else if (stage == "narrow" && (!stacked || atlas->width >= wide_width))
      return false;
  }
  return true;
}
}  // namespace mmltk::acceptance::wayland

namespace mmltk::acceptance::wayland {
bool BrowserAudit::keypoint_pixels_complete() const {
  if (keypoint_pixel_invalid || keypoint_pixels.size() != 13)
    return false;
  for (const auto stage :
       {"keypoint-explore", "keypoint-validate", "keypoint-predict", "keypoint-predict-upscale",
        "live-capture-only", "live-production-analysis", "live-filtered-detections",
        "live-zero-detections", "live-new-model-restart", "live-failure-raw", "live-upscale",
        "live-import-clean", "catalog-pe-image"}) {
    const auto found = keypoint_pixels.find(stage);
    if (found == keypoint_pixels.end())
      return false;
    const auto& record = found->second;
    const std::string_view name(stage);
    const bool analyzed_empty =
        name == "live-filtered-detections" || name == "live-zero-detections";
    const bool raw = name == "live-capture-only" || name == "live-failure-raw";
    const bool empty = raw || analyzed_empty;
    if (empty && record.value("analyzed", !analyzed_empty) != analyzed_empty)
      return false;
    const bool clean = name == "live-import-clean", catalog = name == "catalog-pe-image";
    const auto control = name == "keypoint-explore"    ? "explore.detail.workspace"
                         : name == "keypoint-validate" ? "validate.samples.atlas"
                                                       : "workflow.visual.workspace";
    const auto sampled = scalar(record, "c"), matched = scalar(record, "d"),
               joints = scalar(record, "native_joints");
    if (record.value("control", "") != control || scalar(record, "a") == 0 ||
        scalar(record, "b") == 0 || !record.value("matched", false) ||
        record.value("analyzed_empty", !analyzed_empty) != analyzed_empty || sampled == 0 ||
        matched > sampled || !record.value("current_receipt", false) ||
        scalar(record, "drawn_source") != scalar(record, "a") ||
        scalar(record, "drawn_presentation") != scalar(record, "b"))
      return false;
    if (clean || catalog) {
      if (joints != 0 || scalar(record, "source_samples") != sampled || matched != sampled ||
          record.value("clean_import", false) != clean ||
          record.value("catalog_image", false) != catalog ||
          (catalog && scalar(record, "variation") <= 12))
        return false;
    } else if (empty ? joints != 0 || matched * 10 < sampled * 7
                     : joints == 0 || sampled != joints || matched != sampled)
      return false;
    if (name == "keypoint-validate" && scalar(record, "oks_pixels") < 12)
      return false;
  }
  const auto& failed_pixels = keypoint_pixels.at("live-failure-raw");
  const auto& retained = keypoint_pixels.at("live-filtered-detections");
  for (bool empty : {false, true}) {
    const auto found = live_imports.find(empty ? "live-empty-document" : "live-filtered-document");
    if (found == live_imports.end())
      return false;
    const auto& imported = found->second;
    const auto& rendered = empty ? keypoint_pixels.at("live-zero-detections") : retained;
    if (!scalar(imported, "c") || scalar(imported, "a") != scalar(rendered, "drawn_source") ||
        scalar(imported, "b", 1) != 0)
      return false;
  }
  return scalar(live_imports.at("live-empty-document"), "c") >
             scalar(live_imports.at("live-filtered-document"), "c") &&
         scalar(failed_pixels, "a") > scalar(retained, "a");
}

bool BrowserAudit::scratch_complete() const {
  if (scratch_invalid || scratch_pixels.size() != 12 || scratch_records.size() != 3)
    return false;
  constexpr std::array control_names{"train.model.from_scratch", "train.model.custom_weights",
                                     "train.model.resume"};
  for (unsigned stage = 0; stage < 4; ++stage)
    for (unsigned index = 0; index < control_names.size(); ++index) {
      const auto found = scratch_pixels.find({stage, index});
      if (found == scratch_pixels.end())
        return false;
      const auto& value = found->second;
      const auto sampled = value.value("sampled", 0U);
      if (value.value("control", "") != control_names[index] || !value.value("matched", false) ||
          sampled < 64)
        return false;
      const auto ink = value.value("ordinary_ink", 0U);
      const auto mark = value.value("mark", 0U);
      const auto button = [&](const char* fill, const char* text) {
        const auto background = value.value(fill, 0U);
        const auto glyphs = value.value(text, 0U);
        return background > sampled / 2 && background <= sampled && glyphs >= 8 &&
               glyphs <= sampled - background;
      };
      if (index == 0) {
        if (ink < 8 || ink > sampled || mark > sampled - ink)
          return false;
        if (stage == 1 ? mark < 8 : mark != 0 || value.value("outline", 0U) < 8)
          return false;
      } else if (index == 1) {
        if (!button("ordinary", "ordinary_ink"))
          return false;
      } else if (stage < 2) {
        if (!button("disabled", "disabled_ink") || ink != 0)
          return false;
      } else if (!button("selected", "selected_ink"))
        return false;
    }
  const auto prepared = scratch_records.find("integration.scratch.prepared");
  const auto fresh = scratch_records.find("integration.scratch.fresh-session"),
             resumed = scratch_records.find("integration.scratch.resumed-session");
  if (prepared == scratch_records.end() || fresh == scratch_records.end() ||
      resumed == scratch_records.end())
    return false;
  const auto& encoder = *mmltk::backend::models::rfdetr::find_encoder_pretraining_asset(
      mmltk::backend::models::rfdetr::BackboneKind::PeCoreTiny);
  return prepared->second.value("detail", "") == encoder.sha256 &&
         scalar(prepared->second, "a") > 0 && scalar(prepared->second, "b") == 1 &&
         scalar(prepared->second, "c") == 0 &&
         scalar(resumed->second, "a") > scalar(fresh->second, "a") &&
         scalar(resumed->second, "b") > 0;
}

bool BrowserAudit::keypoint_catalog_complete() const {
  namespace rfdetr = mmltk::backend::models::rfdetr;
  if (keypoint_catalog_invalid || keypoint_catalog.size() != 2 * rfdetr::kPresetCatalog.size() ||
      keypoint_training_artifact.is_null() || keypoint_training_output.is_null())
    return false;
  std::uint64_t prediction_model = 0, pose_model = 0, pose_operation = 0;
  std::set<std::uint64_t> models, predictions;
  for (const auto& [key, record] : keypoint_catalog) {
    const auto row = scalar(record, "d");
    if (row >= rfdetr::kPresetCatalog.size())
      return false;
    const auto& preset = rfdetr::kPresetCatalog[row];
    const bool pose = preset.task == rfdetr::ModelTask::Keypoints;
    if (record.value("control", "") != key.first || record.value("detail", "") != key.second ||
        key.first != preset.preset_name || scalar(record, "a") == 0 ||
        scalar(record, "c") != preset.resolution)
      return false;
    if (key.second == "prepared") {
      if (scalar(record, "b") != 0)
        return false;
      continue;
    }
    if (key.second != "completed" || scalar(record, "b") == 0)
      return false;
    const auto prepared = keypoint_catalog.find({key.first, "prepared"});
    if (prepared == keypoint_catalog.end() ||
        scalar(prepared->second, "a") != scalar(record, "a") ||
        scalar(prepared->second, "d") != row)
      return false;
    const auto executed = workflow_gpu_runs.find({pose ? "train" : "predict", scalar(record, "b")});
    if (executed == workflow_gpu_runs.end() || executed->second.empty() ||
        std::ranges::any_of(executed->second, [](auto device) { return device < 0; }))
      return false;
    if (!models.insert(scalar(record, "a")).second)
      return false;
    if (pose) {
      pose_model = scalar(record, "a");
      pose_operation = scalar(record, "b");
    } else {
      if (!predictions.insert(scalar(record, "b")).second)
        return false;
      prediction_model = std::max(prediction_model, scalar(record, "a"));
    }
  }
  return !workflow_gpu_invalid && models.size() == rfdetr::kPresetCatalog.size() &&
         prediction_model != 0 && pose_model > prediction_model &&
         scalar(keypoint_training_artifact, "a") == pose_model &&
         scalar(keypoint_training_artifact, "b") == pose_operation &&
         scalar(keypoint_training_artifact, "c") > 0 &&
         !keypoint_training_artifact.value("control", "").empty() &&
         !keypoint_training_artifact.value("detail", "").empty() &&
         !keypoint_training_output.value("control", "").empty() &&
         std::ranges::all_of(std::array{"a", "b", "c", "d", "detail"}, [&](const auto* field) {
           return keypoint_training_output.contains(field) &&
                  keypoint_training_artifact.contains(field) &&
                  keypoint_training_output.at(field) == keypoint_training_artifact.at(field);
         });
}
}  // namespace mmltk::acceptance::wayland

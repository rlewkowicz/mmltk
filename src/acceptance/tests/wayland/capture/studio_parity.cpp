#include "studio_parity.h"
#include "backend/data/tests/test_fixture.h"
#include "backend/models/rfdetr/contract/training_metrics.h"
#include "common/io/checked_png.h"
#include "common/io/file_digest.h"
#include "common/io/path_publication.h"
#include "common/types/byte_encoding.h"
#include "controller/contracts/settings/gui_settings.h"
#include "controller/contracts/settings/gui_settings_mutation.h"
#include "controller/presentation/abi/workspace_surface_import_abi.h"
#include "frameworks/serialization/reflected_json.h"
#include "test_support/filesystem_test_utils.hpp"
#include "test_support/image_test_utils.hpp"
#include "pch_std.h"
#include <cuda.h>

namespace mmltk::acceptance::wayland::studio {
namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;
using testsupport::read_text_file;
using testsupport::write_text_file;
constexpr auto format = "mmltk.studio-parity.v1";

void check(bool valid, const std::string& failure) {
  if (!valid)
    throw std::runtime_error("studio parity: " + failure);
}

std::string digest(const fs::path& file) {
  return common::io::sha256_hex(common::io::sha256_file(file));
}

Json read_json(const fs::path& path) {
  return Json::parse(read_text_file(path));
}

void json_file(const fs::path& path, const Json& data) {
  write_text_file(path, data.dump() + "\n");
}

Json inventory(const fs::path& directory, bool sealed = false) {
  auto files = Json::object();
  for (const auto& entry : fs::recursive_directory_iterator(directory)) {
    const auto relative = entry.path().lexically_relative(directory).string();
    check(!entry.is_symlink(), "symlink in evidence or bundle: " + relative);
    if (entry.is_directory())
      continue;
    check(entry.is_regular_file(), "non-file in evidence or bundle: " + relative);
    if (sealed && (relative == "manifest.json" || relative == "manifest.sha256"))
      continue;
    files[relative] = digest(entry.path());
  }
  return files;
}

Json package() {
  const fs::path app = "/opt/mmltk/share/mmltk/browser-app";
  return {{"bundle", inventory(app)},
          {"protocol", read_text_file(app / "browser_protocol.marker")},
          {"browser_host", digest(MMLTK_TEST_MMLTK_GUI_LAUNCHER)},
          {"acceptance", digest(fs::canonical("/proc/self/exe"))},
          {"inspector", digest("/workspace/build/tools/mmltk")}};
}

Json conditions() {
  const auto first_line = [](const char* path) {
    std::ifstream input(path);
    std::string line;
    check(bool(std::getline(input, line)) && !line.empty(), std::string("cannot read ") + path);
    return line;
  };
  Json result{
    {"kernel", first_line("/proc/sys/kernel/osrelease")},
    {"driver", first_line("/proc/driver/nvidia/version")},
    {"graphics_abi", controller::presentation::detail::workspace_surface_import::kAbiVersion},
    {"pixel_format", "RGBA8"},
    {"prefers_reduced_motion", true},
    {"weston", digest("/usr/bin/weston")},
    {"compositor_config", digest("/workspace/tools/wayland/headless-weston.ini")},
    {"seat", digest("/usr/lib/weston/mmltk-headless-seat.so")}};
  for (const auto* font :
       {"src/frontend/iced/assets/SourceCodePro-Semibold.otf",
        "src/frontend/iced/assets/SourceSansPro-Regular.otf",
        "third_party/iced-fluent-theme/assets/font/Inter-VariableFont_opsz,wght.ttf",
        "third_party/iced-fluent-theme/assets/font/icons.ttf"})
    result["fonts"][font] = digest(fs::path("/workspace") / font);
  int count{};
  check(cuInit(0) == CUDA_SUCCESS && cuDeviceGetCount(&count) == CUDA_SUCCESS && count > 0,
        "CUDA device discovery failed");
  for (int ordinal = 0; ordinal < count; ++ordinal) {
    CUuuid uuid{};
    CUdevice device{};
    check(cuDeviceGet(&device, ordinal) == CUDA_SUCCESS &&
              cuDeviceGetUuid(&uuid, device) == CUDA_SUCCESS,
          "CUDA device identity unavailable");
    result["gpu_uuids"].push_back(common::types::hex_encode(
        {reinterpret_cast<const std::uint8_t*>(uuid.bytes), sizeof(uuid.bytes)}));
  }
  return result;
}

using Extent = std::array<int, 2>;
using Rect = std::array<double, 4>;

Extent physical_extent(const Json& layout) {
  const auto viewport = layout.at("viewport").get<Extent>();
  const auto ratio = layout.at("devicePixelRatio").get<double>();
  check(viewport[0] > 0 && viewport[1] > 0 && viewport[0] <= 8192 && viewport[1] <= 8192 &&
            ratio > 0 && ratio <= 8,
        "invalid viewport");
  // Firefox reports integral innerWidth and innerHeight, even if a Wayland
  // surface has a fractional CSS extent. Reconstruct device pixels from the
  // actual full-page canvas rect and cross-check the backing allocation.
  Extent size{int(std::lround(viewport[0] * ratio)), int(std::lround(viewport[1] * ratio))};
  if (layout.contains("canvas")) {
    const auto rect = layout.at("canvas").get<Rect>();
    check(rect[0] == 0 && rect[1] == 0 && std::lround(rect[2]) == viewport[0] &&
              std::lround(rect[3]) == viewport[1],
          "canvas does not cover the viewport");
    size = {int(std::lround(rect[2] * ratio)), int(std::lround(rect[3] * ratio))};
    check(size == layout.at("presentation").at("backing").get<Extent>(),
          "native canvas extent differs from the backing texture");
  }
  check(size[0] > 0 && size[1] > 0 && std::size_t(size[0]) * size[1] <= (16U << 20),
        "viewport exceeds the native inspector budget");
  return size;
}

testsupport::RgbaTestImage frame(const fs::path& directory, const Json& layout) {
  const auto path = directory / "frame.png";
  std::array<char, 26> header{};
  std::ifstream input(path, std::ios::binary);
  check(input.read(header.data(), header.size()) &&
            std::string_view(header.data(), 8) == std::string_view("\x89PNG\r\n\x1a\n", 8) &&
            header[24] == 8 && (header[25] == 2 || header[25] == 6),
        "expected an 8-bit RGB or RGBA viewport PNG: " + path.string());
  auto image = testsupport::read_rgba_image(path);
  check(physical_extent(layout) == Extent{image.width, image.height},
        "PNG extent does not match the complete native viewport: " + path.string());
  return image;
}

// A summed area table identifies exactly which visible rectangles contain a
// differing pixel. Every operation retains its original position and identity.
Json affected(const Json& layout, const std::vector<std::uint32_t>& sums, int width, int height) {
  const auto dpr = layout.at("devicePixelRatio").get<double>();
  auto controls = Json::array();
  const auto& nodes = layout.at("nodes");
  const auto sum = [&](int x, int y) {
    return sums[std::size_t(y) * (width + 1) + x];
  };
  for (std::size_t i = 0; i < nodes.size(); ++i) {
    const auto& node = nodes[i];
    if (node.at("visible").is_null())
      continue;
    const auto r = node.at("visible").get<Rect>();
    const auto left = std::clamp(int(std::floor(r[0] * dpr)), 0, width),
               top = std::clamp(int(std::floor(r[1] * dpr)), 0, height);
    const auto right = std::clamp(int(std::ceil((r[0] + r[2]) * dpr)), 0, width),
               bottom = std::clamp(int(std::ceil((r[1] + r[3]) * dpr)), 0, height);
    if (left >= right || top >= bottom)
      continue;
    const auto count = sum(right, bottom) + sum(left, top) - sum(right, top) - sum(left, bottom);
    if (count)
      controls.push_back({{"index", i},
                          {"id", node.at("id")},
                          {"kind", node.at("kind")},
                          {"css", node.at("css")},
                          {"visible", r},
                          {"pixels", count}});
  }
  return controls;
}

Json pixel_difference(const fs::path& reference, const fs::path& candidate, const Json& before,
                      const Json& after, bool changed_semantics) {
  auto original = frame(reference, before), actual = frame(candidate, after);
  const int width = std::max(original.width, actual.width),
            height = std::max(original.height, actual.height);
  const bool same_extent = original.width == actual.width && original.height == actual.height;
  if (same_extent && !changed_semantics &&
      std::memcmp(original.pixels.get(), actual.pixels.get(), std::size_t(width) * height * 4) == 0)
    return {{"equal", true}, {"differing_pixels", 0}, {"max_delta", 0}, {"first", nullptr}};
  // Preserve the complete union of both viewports. A missing sample has no
  // RGBA delta and is reported separately from changes to existing pixels.
  std::vector<std::uint8_t> union_pixels;
  if (!same_extent)
    union_pixels.resize(std::size_t(width) * height * 4);
  auto* diff = same_extent ? actual.pixels.get() : union_pixels.data();
  std::vector<std::uint32_t> sums(std::size_t(width + 1) * (height + 1));
  Json first;
  int largest = 0;
  std::uint32_t missing{}, extra{};
  for (int y = 0; y != height; ++y) {
    unsigned row = 0;
    for (int x = 0; x != width; ++x) {
      const auto sample = [=](const testsupport::RgbaTestImage& image) {
        return x < image.width && y < image.height
                   ? image.pixels.get() + (std::size_t(y) * image.width + x) * 4
                   : nullptr;
      };
      const auto* expected = sample(original);
      const auto* pixels = sample(actual);
      int delta = 0;
      if (expected && pixels) {
        for (int channel = 0; channel < 4; ++channel)
          delta = std::max(delta, std::abs(int(expected[channel]) - int(pixels[channel])));
      } else if (expected)
        ++missing;
      else if (pixels)
        ++extra;
      const bool changed = delta || bool(expected) != bool(pixels);
      if (changed) {
        if (first.is_null())
          first = {x, y};
        largest = std::max(largest, delta);
        ++row;
      }
      sums[std::size_t(y + 1) * (width + 1) + x + 1] =
          row + sums[std::size_t(y) * (width + 1) + x + 1];
      auto* mark = diff + (std::size_t(y) * width + x) * 4;
      mark[0] = changed && expected ? 255 : 0;
      mark[1] = 0;
      mark[2] = changed && pixels ? 255 : 0;
      mark[3] = expected || pixels ? 255 : 0;
    }
  }
  check(common::io::write_png_file((candidate / "diff.png").c_str(), width, height, 4, diff,
                                   width * 4) != 0,
        "cannot encode pixel difference");
  return {{"equal", sums.back() == 0},
          {"differing_pixels", sums.back()},
          {"first", first},
          {"max_delta", largest},
          {"diff", "diff.png"},
          {"reference", {original.width, original.height}},
          {"candidate", {actual.width, actual.height}},
          {"missing_pixels", missing},
          {"extra_pixels", extra},
          {"reference_controls", affected(before, sums, width, height)},
          {"candidate_controls", affected(after, sums, width, height)}};
}
}  // namespace

Json operation_tree(const Json& layout) {
  const auto& nodes = layout.at("nodes");
  check(layout.at("kind") == "iced-operation-tree" && layout.at("captureStable") == true &&
            layout.at("truncated") == false && nodes.is_array() && !nodes.empty(),
        "unstable or incomplete inspector tree");
  Json tree = layout;
  tree.erase("nodes");
  auto& roots = tree["roots"] = Json::array();
  std::vector<Json> assembled;
  std::vector<std::size_t> slots;
  assembled.reserve(nodes.size());
  slots.reserve(nodes.size());
  for (std::size_t i = 0; i < nodes.size(); ++i) {
    const auto& node = nodes[i];
    const auto& parent = node.at("parent");
    check(parent.is_null() || (parent.is_number_unsigned() && parent.get<std::size_t>() < i),
          "invalid parent at node " + std::to_string(i));
    check(node.at("kind").is_string() && node.contains("id") && node.contains("text") &&
              node.contains("focused") && node.contains("scroll") &&
              node.at("bounds").size() == 4 && node.at("css").size() == 4 &&
              (node.at("visible").is_null() || node.at("visible").size() == 4) &&
              !node.contains("index") && !node.contains("children"),
          "invalid operation " + std::to_string(i));
    auto& children = parent.is_null() ? roots : assembled[parent.get<std::size_t>()].at("children");
    slots.push_back(children.size());
    children.push_back(nullptr);
    auto& item = assembled.emplace_back(node);
    item["index"] = i;
    item["children"] = Json::array();
  }
  for (auto i = nodes.size(); i-- != 0;) {
    const auto& parent = nodes[i].at("parent");
    auto& children = parent.is_null() ? roots : assembled[parent.get<std::size_t>()].at("children");
    children[slots[i]] = std::move(assembled[i]);
  }
  return tree;
}

namespace {
// The server publishes asynchronous state events independently of command
// acknowledgements. Compare both ordered streams within each dispatch window.
// A new dispatch, rejection or other observation is a hard ordering boundary.
void order_deliveries(Json& effects) {
  auto& records = effects.get_ref<Json::array_t&>();
  const auto event = [](const Json& row) {
    return row.get_ref<const std::string&>().starts_with("event ");
  };
  const auto delivery = [&](const Json& row) {
    const auto& text = row.get_ref<const std::string&>();
    return event(row) || (text.starts_with("reply ") && text.ends_with(" ok"));
  };
  auto first = records.begin();
  while (first != records.end()) {
    const auto last = std::find_if_not(first, records.end(), delivery);
    std::stable_partition(first, last, event);
    if (last == records.end())
      break;
    first = std::next(last);
  }
}
}  // namespace

Json compare(const fs::path& reference, const fs::path& candidate) {
  auto before = read_json(reference / "frame.layout.json"),
       after = read_json(candidate / "frame.layout.json");
  // The traversal revision guards each capture locally. Preserve it in both
  // raw reports, without treating a diagnostic sequence as widget state.
  before.erase("revision");
  after.erase("revision");
  auto interleaving = Json::object();
  for (const auto* path : {"/studio/effects", "/products/studio/effects"}) {
    const Json::json_pointer trace(path);
    if (!before.contains(trace) || !after.contains(trace))
      continue;
    auto& expected = before.at(trace);
    auto& observed = after.at(trace);
    if (expected == observed)
      continue;
    interleaving[path] = Json::diff(expected, observed);
    order_deliveries(expected);
    order_deliveries(observed);
  }
  auto semantic = Json::diff(before, after);
  auto actions =
      Json::diff(read_json(reference / "inputs.json"), read_json(candidate / "inputs.json"));
  auto pixels =
      pixel_difference(reference, candidate, before, after, !semantic.empty() || !actions.empty());
  const bool equal = pixels.at("equal") == true && semantic.empty() && actions.empty();
  return {{"equal", equal},
          {"pixels", std::move(pixels)},
          {"semantic_diff", std::move(semantic)},
          {"input_diff", std::move(actions)},
          {"delivery_diff", std::move(interleaving)}};
}

namespace {
using Command = std::vector<std::string>;
enum class Gesture : std::uint8_t {
  Away,
  Hover,
  Press,
  Drag,
  Tab,
  Escape,
  SelectTile,
  ScrollStrip
};
enum class Fixture : std::uint8_t {
  Defaults,
  History,
  Dataset,
  Error,
  LongPath,
  Picker,
  Filmstrip,
  Evaluations
};

struct Scene {
  std::string name, anchor;
  Extent size;
  std::vector<Command> commands{};
  Gesture gesture = Gesture::Away;
  std::string target{};
  std::string condition = "true";
};

struct Sequence {
  std::string name;
  std::vector<Scene> scenes{};
  controller::contracts::UiSettingsState appearance{};
  bool high_dpi = false;
  std::optional<unsigned> elapsed_ms = 2400;
  Fixture fixture = Fixture::Defaults;
  std::string sample{};
};

Command click(std::string id) {
  return {"click", "--id", std::move(id)};
}

Command resize(Extent size) {
  return {"resize", "--width", std::to_string(size[0]), "--height", std::to_string(size[1])};
}

constexpr Extent desktop{1500, 1100};
constexpr Extent display{};
constexpr int strip_images = 40;

std::string strip_ready() {
  return "layout.products.slot?.ready && layout.products.slot.columns === layout.products.columns "
         "&& layout.products.slot.featured === layout.products.slot.index";
}

std::string strip_row(int row) {
  return strip_ready() +
         " && layout.products.columns === 10 && layout.products.slot.firstRow === " +
         std::to_string(row);
}

constexpr int strip_last_row = (strip_images - 1) / 10;

std::vector<Sequence> matrix(bool smoke) {
  std::vector<Sequence> visits;
  const auto sequence = [&](std::string name) -> Sequence& {
    return visits.emplace_back(Sequence{.name = std::move(name)});
  };
  constexpr std::array<std::pair<const char*, const char*>, 7> workspaces{
    {{"train", "train.card.model"},
     {"validate", "validate.card.model"},
     {"predict", "predict.card.model"},
     {"export", "export.card.model"},
     {"live", "live.card.model"},
     {"annotate", "annotation.workspace.surface"},
     {"explore", "explore.gallery.workspace"}}};
  const auto pages = [&](Sequence& group, Extent size, bool drawer = false) {
    const auto suffix =
        smoke ? std::string{}
              : "-" + group.name + "-" + (size == display ? "display" : std::to_string(size[0]));
    for (const auto& [page, anchor] : workspaces)
      group.scenes.push_back({page + suffix,
                              drawer && std::string_view(anchor).ends_with(".card.model")
                                  ? "workflow.workspace"
                                  : anchor,
                              size,
                              {click("navigation." + std::string(page))}});
  };
  if (smoke) {
    auto& visit = sequence("smoke");
    visit.elapsed_ms.reset();
    pages(visit, desktop);
    return visits;
  }
  auto& dpi = sequence("hidpi");
  dpi.high_dpi = true;
  pages(dpi, {1020, 800});
  for (bool dark : {false, true}) {
    auto& visit = sequence(dark ? "dark" : "light");
    visit.appearance.dark_mode = dark;
    for (auto extent : {desktop, Extent{1020, 800}, Extent{1019, 800}, Extent{1920, 1080},
                        Extent{2560, 1440}, display})
      pages(visit, extent);
    const auto suffix = "-" + visit.name;
    visit.scenes.push_back({"settings-short" + suffix,
                            "settings.preferences.scroll",
                            {1020, 510},
                            {click("navigation.settings")}});
    visit.scenes.push_back({"settings-scrolled" + suffix,
                            "settings.footer",
                            {1020, 510},
                            {{"scroll", "--id", "settings.preferences.scroll", "--dy", "500"}}});
    visit.scenes.push_back(
        {"reset" + suffix, "settings.reset.confirm", {1020, 510}, {click("settings.reset")}});
    visit.scenes.push_back({"reset-dismiss" + suffix,
                            "settings.footer",
                            {1020, 510},
                            {click("settings.reset.cancel")}});
    visit.scenes.push_back({"system-info" + suffix,
                            "system_info.modal",
                            {1500, 510},
                            {click("settings.close"), click("navigation.system_info")}});
  }
  constexpr Extent studio_size{1500, 950};
  constexpr auto saved = "layout.nodes.some(n => n.text?.startsWith('Saved history'))";
  for (const std::string design : {"dock", "sheet", "stage"}) {
    auto& visit = sequence(design);
    visit.appearance.dark_mode = design != "sheet";
    visit.appearance.show_tooltips = false;
    const bool drawer = design == "stage";
    visit.scenes.push_back({"selected-" + design,
                            "settings.layouts",
                            studio_size,
                            {click("navigation.settings"), click("settings.layout." + design)}});
    visit.scenes.push_back(
        {"applied-" + design, "workflow.workspace", studio_size, {click("settings.close")}});
    pages(visit, studio_size, drawer);
    if (drawer) {
      for (const auto& route : workspaces) {
        const std::string page{route.first};
        visit.scenes.push_back({"setup-" + page,
                                "workspace.setup.close",
                                {1020, 800},
                                {click("navigation." + page), click("workspace.setup.toggle")}});
        visit.scenes.push_back({"dismiss-" + page,
                                "workspace.setup.toggle",
                                {1020, 800},
                                {click("workspace.setup.close")},
                                Gesture::Away,
                                {},
                                "!layout.nodes.some(n => n.id === 'workspace.setup.close')"});
      }
    }
    visit.scenes.push_back({"reopened-" + design,
                            "settings.layout." + design,
                            studio_size,
                            {click("navigation.settings")}});
    // Keep the window fixed while the logical viewport changes in either direction.
    auto appearance = visit.appearance;
    appearance.layout_key = design;
    for (const int percent : {90, 110}) {
      auto& zoom = sequence(design + "-zoom-" + std::to_string(percent));
      zoom.appearance = appearance;
      zoom.appearance.ui_scale = static_cast<float>(percent) / 100.F;
      pages(zoom, studio_size, drawer);
      zoom.scenes.push_back({"settings-" + zoom.name,
                             "settings.layout." + design,
                             studio_size,
                             {click("navigation.settings")}});
    }
    auto& charts = sequence("charts-" + design);
    charts.appearance = appearance;
    charts.fixture = Fixture::Evaluations;
    charts.scenes = {
      {charts.name + "-grid",
       "train.metrics.chart.AverageRecall",
       studio_size,
       {},
       Gesture::Away,
       {},
       std::string(saved) + " && ['Box AP50:95', 'Box AR@300', 'Mask AP50:95', "
                            "'0.525'].every(label => layout.nodes.some(n => n.text === label))"},
      {charts.name + "-expanded",
       "train.metrics.back",
       studio_size,
       {click("train.metrics.expand.Loss")}},
    };
    if (design == "dock") {
      charts.scenes.push_back(
          {"charts-all",
           "train.metrics.page.1",
           studio_size,
           {click("train.metrics.back"), click("train.plots.Errors"), click("train.plots.Area"),
            click("train.plots.Throughput"), click("train.plots.Gpu")},
           Gesture::Away,
           {},
           "layout.nodes.filter(n => n.id?.startsWith('train.metrics.chart.')).length === 6 && "
           "layout.nodes.some(n => n.text === 'Mask F1')"});
      charts.scenes.push_back(
          {"charts-breakdowns",
           "train.metrics.chart.Area",
           studio_size,
           {click("train.metrics.page.1")},
           Gesture::Away,
           {},
           "layout.nodes.filter(n => n.id?.startsWith('train.metrics.chart.')).length === 3 && "
           "layout.nodes.some(n => n.text === 'Box AP small')"});
      charts.scenes.push_back({"charts-gpu",
                               "train.metrics.back",
                               studio_size,
                               {click("train.metrics.expand.Gpu")},
                               Gesture::Away,
                               {},
                               "layout.nodes.some(n => n.text === 'GPU memory used (GiB)') && "
                               "layout.nodes.some(n => n.text === 'GPU temperature (°C)')"});
      charts.scenes.push_back(
          {"charts-none",
           "train.metrics.plot",
           studio_size,
           {click("train.metrics.back"), click("train.plots.Loss"),
            click("train.plots.LearningRate"), click("train.plots.Errors"), click("train.plots.Ap"),
            click("train.plots.AverageRecall"), click("train.plots.Confidence"),
            click("train.plots.Area"), click("train.plots.Throughput"), click("train.plots.Gpu")},
           Gesture::Away,
           {},
           "layout.nodes.some(n => n.text === 'No charts selected')"});
      charts.scenes.push_back({"charts-reset",
                               "train.metrics.chart.Loss",
                               studio_size,
                               {click("train.metrics.charts"), click("train.metrics.reset"),
                                click("train.metrics.charts")}});
    }
  }
  auto& chart_dpi = sequence("charts-hidpi");
  chart_dpi.fixture = Fixture::Evaluations;
  chart_dpi.high_dpi = true;
  chart_dpi.scenes.push_back(
      {"charts-hidpi-grid", "train.metrics.chart.Loss", {1020, 800}, {}, Gesture::Away, {}, saved});
  auto& strip = sequence("filmstrip");
  strip.fixture = Fixture::Filmstrip;
  strip.appearance.layout_key = "stage";
  strip.appearance.show_tooltips = false;
  strip.scenes.push_back({"strip-loaded",
                          "explore.gallery.ready",
                          desktop,
                          {click("navigation.explore"), click("workspace.setup.toggle"),
                           click("explore.open"), click("workspace.setup.close")},
                          Gesture::Away,
                          {},
                          strip_ready() + " && layout.products.slot.firstRow === 0"});
  for (const std::string columns : {"1", "3", "4", "10"}) {
    strip.scenes.push_back(
        {"strip-columns-" + columns,
         "explore.gallery.ready",
         desktop,
         {click("explore.gallery.columns"), click("explore.gallery.columns." + columns)},
         Gesture::Away,
         {},
         strip_ready() + " && layout.products.columns === " + columns});
  }
  strip.scenes.push_back(
      {"strip-grid",
       "explore.gallery.ready",
       desktop,
       {click("explore.gallery.mode")},
       Gesture::Away,
       {},
       "layout.products.slot?.ready && layout.products.slot.featured === undefined"});
  strip.scenes.push_back({"strip-restore",
                          "explore.gallery.ready",
                          desktop,
                          {click("explore.gallery.mode")},
                          Gesture::Away,
                          {},
                          strip_row(0)});
  strip.scenes.push_back({"strip-scrolled",
                          "explore.gallery.ready",
                          desktop,
                          {},
                          Gesture::ScrollStrip,
                          {},
                          strip_row(strip_last_row)});
  strip.scenes.push_back({"strip-detail",
                          "explore.detail.open_annotation",
                          desktop,
                          {},
                          Gesture::SelectTile,
                          {},
                          "layout.products.completedBasic"});
  auto& selector = sequence("selector");
  selector.appearance.show_tooltips = false;
  selector.scenes = {
    {"train-hover", "train.model.choose", desktop, {}, Gesture::Hover, "train.model.choose"},
    {"train-pressed", "train.model.choose", desktop, {}, Gesture::Press, "train.model.choose"},
    {"train-chooser", "train.model.presets", desktop, {}},
    {"train-chooser-keyboard", "train.model.presets", desktop, {}, Gesture::Tab},
    {"train-chooser-dismiss", "train.model.choose", desktop, {}, Gesture::Escape},
  };
  auto& editor = sequence("editors");
  editor.scenes = {
    {"train-charts", "train.metrics.selector", desktop, {click("train.metrics.charts")}},
    {"train-plot-options",
     "train.metrics.step_frequency",
     desktop,
     {click("train.metrics.display")}},
    {"train-compilation",
     "train.dataset.options.fields",
     desktop,
     {click("train.metrics.display"), click("train.dataset.options")}},
    {"train-bottom",
     "train.card.advanced",
     desktop,
     {{"scroll", "--x", "12", "--y", "500", "--dy", "5000"}}},
    {"predict-image",
     "predict.resampling.native",
     desktop,
     {click("navigation.predict"), click("predict.source.image")}},
    {"predict-video", "predict.source.video", desktop, {click("predict.source.video")}},
    {"live-regions",
     "live.region.new.allowed",
     desktop,
     {click("navigation.live"), click("live.panel.Regions")}},
    {"live-assist",
     "live.assist.add",
     desktop,
     {click("live.panel.Assist")},
     Gesture::Away,
     {},
     "layout.nodes.some(n => n.id === 'live.assist.layers')"},
    {"live-samples", "live.samples", desktop, {click("live.panel.Samples")}},
    {"annotation-tool",
     "annotation.workspace.surface",
     desktop,
     {click("navigation.annotate"), click("annotation.tool.box")}},
    {"explore-disclosure",
     "explore.dataset.loading",
     desktop,
     {click("navigation.explore"), click("explore.dataset.loading.toggle")}},
  };
  auto& picker = sequence("picker");
  picker.fixture = Fixture::Picker;
  picker.scenes = {
    {"model-picker",
     "dialog.file.entries",
     desktop,
     {click("train.model.custom_weights")},
     Gesture::Away,
     {},
     "layout.studio.dialogActive"},
    {"model-picker-cancelled",
     "train.model.choose",
     desktop,
     {click("dialog.file.stop")},
     Gesture::Away,
     {},
     "!layout.studio.dialogActive"},
    {"output-picker",
     "dialog.file.entries",
     {1500, 510},
     {click("train.output.browse")},
     Gesture::Away,
     {},
     "layout.studio.dialogActive"},
    {"output-new-folder", "dialog.file.new_name", desktop, {click("dialog.file.new")}},
  };
  auto& history = sequence("history");
  history.appearance.show_tooltips = false;
  history.fixture = Fixture::History;
  history.scenes = {
    {"chart-history",
     "train.metrics.chart.Loss",
     desktop,
     {},
     Gesture::Away,
     {},
     std::string(saved) + " && layout.nodes.some(n => n.text === 'Waiting for validation')"},
    {"chart-waiting",
     "train.metrics.back",
     desktop,
     {click("train.metrics.expand.Ap")},
     Gesture::Away,
     {},
     "layout.nodes.some(n => n.text === 'Waiting for validation')"},
    {"chart-waiting-back", "train.metrics.chart.Loss", desktop, {click("train.metrics.back")}},
    {"chart-expanded", "train.metrics.back", desktop, {click("train.metrics.expand.Loss")}},
    {"chart-hover",
     "train.metrics.chart.Loss",
     desktop,
     {},
     Gesture::Hover,
     "train.metrics.chart.Loss"},
    {"chart-drag",
     "train.metrics.chart.Loss",
     desktop,
     {},
     Gesture::Drag,
     "train.metrics.chart.Loss"},
    {"chart-restored", "train.metrics.chart.Loss", desktop, {click("train.metrics.back")}},
  };
  auto& gallery = sequence("gallery");
  gallery.appearance.show_tooltips = false;
  gallery.fixture = Fixture::Dataset;
  gallery.scenes = {
    {"gallery-populated",
     "explore.gallery.ready",
     desktop,
     {click("navigation.explore"), click("explore.open")},
     Gesture::Away,
     {},
     "layout.products.slot && layout.products.slot.columns === layout.products.columns"},
    {"detail-selected",
     "explore.detail.open_annotation",
     desktop,
     {},
     Gesture::SelectTile,
     {},
     "layout.products.completedBasic"},
    {"annotation-populated",
     "annotation.workspace.surface",
     desktop,
     {click("explore.detail.open_annotation")},
     Gesture::Away,
     {},
     "!!layout.products.annotation"},
    {"annotation-box",
     "annotation.workspace.surface",
     desktop,
     {click("annotation.tool.box")},
     Gesture::Away,
     {},
     "layout.products.annotation?.tool === 'Box'"},
    {"annotation-drag",
     "annotation.workspace.surface",
     desktop,
     {},
     Gesture::Drag,
     "annotation.workspace.surface",
     "layout.products.annotation?.tool === 'Box'"},
    {"annotation-drawn",
     "annotation.workspace.surface",
     desktop,
     {},
     Gesture::Away,
     {},
     "layout.products.annotation?.tool === 'Box'"},
    {"annotation-select",
     "annotation.workspace.surface",
     desktop,
     {click("annotation.tool.select")},
     Gesture::Away,
     {},
     "layout.products.annotation?.tool === 'Select'"},
  };
  auto& failure = sequence("failure");
  failure.appearance.show_tooltips = false;
  failure.fixture = Fixture::Error;
  failure.scenes = {
    {"dataset-error",
     "explore.gallery.empty",
     desktop,
     {click("navigation.explore"), click("explore.open")}},
    {"status-error",
     "status.panel",
     desktop,
     {click("navigation.status")},
     Gesture::Hover,
     "navigation.status"},
    {"status-recovered",
     "explore.open",
     desktop,
     {click("status.1.dismiss")},
     Gesture::Away,
     {},
     "!layout.nodes.some(n => n.id === 'status.1.notice')"},
  };
  auto& hints = sequence("hints");
  hints.appearance.tooltip_delay_ms = 0;
  hints.fixture = Fixture::LongPath;
  hints.scenes = {
    {"model-long", "train.model.choose", {1020, 800}, {}},
    {"model-hint", "train.model.choose", desktop, {}, Gesture::Hover, "train.model.choose"},
    {"frequency-hint",
     "train.metrics.step_frequency",
     desktop,
     {click("train.metrics.display")},
     Gesture::Hover,
     "train.metrics.step_frequency"},
    {"frequency-focus",
     "train.metrics.step_frequency",
     desktop,
     {click("train.metrics.step_frequency")},
     Gesture::Away,
     {},
     "layout.nodes.some(n => n.id === id && n.focused === true)"},
  };
  auto& catalog = sequence("catalog");
  catalog.appearance.show_tooltips = false;
  catalog.sample = "live";
  catalog.scenes = {
    {"live-catalog",
     "live.class.5.0",
     desktop,
     {click("navigation.live")},
     Gesture::Away,
     {},
     "layout.studio.catalogRows === 80 && layout.nodes.some(n => n.id === 'live.class.5.79')"},
    {"live-class-open", "live.class.5.0.threshold", desktop, {click("live.class.5.0")}},
    {"live-class-narrow", "live.class.5.0.editor", {1020, 800}, {}},
    {"live-class-wide", "live.class.5.0.editor", {2560, 1440}, {}},
    {"live-class-last",
     "live.class.5.79",
     desktop,
     {{"scroll", "--id", "workflow.inspector.scroll", "--dy", "8000"}},
     Gesture::Hover,
     "live.class.5.79"},
  };
  auto& prepare = sequence("preparing");
  prepare.sample = "preparing";
  prepare.scenes.push_back(
      {"train-preparing",
       "train.primary.stop",
       desktop,
       {},
       Gesture::Away,
       {},
       "layout.nodes.some(n => n.text === 'Synchronizing training GPUs and session')"});
  auto& interrupted = sequence("interrupted");
  interrupted.appearance.show_tooltips = false;
  interrupted.sample = "interrupted";
  interrupted.scenes.push_back({"train-interrupted",
                                "train.primary.start",
                                desktop,
                                {click("navigation.status")},
                                Gesture::Hover,
                                "navigation.status",
                                "layout.nodes.some(n => n.id === 'status.panel')"});
  auto& widths = sequence("widths");
  widths.appearance.show_tooltips = false;
  // Viewport crossings measured on the original package with presets open.
  for (int width : {1399, 1400, 1401, 1926, 1927, 1928}) {
    widths.scenes.push_back({"weights-" + std::to_string(width),
                             "train.model.presets",
                             {width, 800},
                             width == 1399 ? std::vector<Command>{click("train.model.choose")}
                                           : std::vector<Command>{}});
  }
  for (const auto& [name, member, low, high] : std::array<
           std::tuple<const char*, float controller::contracts::UiSettingsState::*, float, float>,
           5>{{{"scale", &controller::contracts::UiSettingsState::ui_scale, 0.85F, 1.75F},
               {"primary", &controller::contracts::UiSettingsState::font_size, 10, 32},
               {"secondary", &controller::contracts::UiSettingsState::secondary_font_size, 9, 28},
               {"mono", &controller::contracts::UiSettingsState::mono_font_size, 9, 28},
               {"input", &controller::contracts::UiSettingsState::text_input_font_size, 9, 31}}}) {
    for (const auto value : {low, high}) {
      auto& group = sequence(name + std::string(value == low ? "-minimum" : "-maximum"));
      group.appearance.*member = value;
      group.scenes.push_back({"train-" + group.name, "train.model.choose", desktop, {}});
      group.scenes.push_back({"settings-" + group.name,
                              "settings.footer",
                              {1020, 510},
                              {click("navigation.settings")}});
    }
  }
  for (unsigned elapsed : {0U, 50U, 100U, 600U, 2399U, 2400U}) {
    auto& group = sequence("motion-" + std::to_string(elapsed));
    group.elapsed_ms = elapsed;
    group.scenes.push_back({group.name + "-open",
                            "train.dataset.options.fields",
                            desktop,
                            {click("train.dataset.options")}});
    group.scenes.push_back({group.name + "-reverse",
                            "train.dataset.options.fields",
                            desktop,
                            {click("train.dataset.options")}});
    auto& active = sequence("busy-" + std::to_string(elapsed));
    active.elapsed_ms = elapsed;
    active.sample = "busy";
    active.scenes.push_back({active.name,
                             "train.primary.stop",
                             desktop,
                             {},
                             Gesture::Away,
                             {},
                             "layout.nodes.some(n => n.text === 'Training epoch 3 of 12')"});
  }
  return visits;
}

Json required_cases(const std::vector<Sequence>& visits) {
  std::set<std::string> names;
  auto required = Json::array();
  for (const auto& group : visits) {
    for (const auto& scene : group.scenes) {
      check(names.emplace(scene.name).second, "duplicate case " + scene.name);
      required.push_back(
          {{"id", scene.name},
           {"sequence", group.name},
           {"anchor", scene.anchor},
           {"size", scene.size},
           {"commands", scene.commands},
           {"gesture", scene.gesture},
           {"target", scene.target},
           {"high_dpi", group.high_dpi},
           {"appearance", group.appearance},
           {"elapsed_ms", group.elapsed_ms ? Json(*group.elapsed_ms) : Json(nullptr)},
           {"fixture", group.fixture},
           {"sample", group.sample},
           {"condition", scene.condition}});
    }
  }
  return required;
}

Json gestures(const Scene& scene, const Json& layout) {
  auto pointer = Json::array({{{"type", "pointerMove"}, {"x", 2}, {"y", 2}}});
  auto keys = Json::array();
  if (!scene.target.empty()) {
    const auto& nodes = layout.at("nodes");
    const auto position = std::ranges::find_if(nodes, [&](const Json& node) {
      return node.at("id") == scene.target && !node.at("visible").is_null();
    });
    check(position != nodes.end(), "missing gesture target " + scene.target);
    const auto rect = position->at("visible").get<Rect>();
    pointer[0]["x"] = std::lround(rect[0] + rect[2] / 2);
    pointer[0]["y"] = std::lround(rect[1] + rect[3] / 2);
  }
  if (scene.gesture == Gesture::Press || scene.gesture == Gesture::Drag)
    pointer.push_back({{"type", "pointerDown"}, {"button", 0}});
  if (scene.gesture == Gesture::Drag)
    pointer.push_back({{"type", "pointerMove"}, {"x", 64}, {"y", 32}, {"origin", "pointer"}});
  if (scene.gesture == Gesture::Tab || scene.gesture == Gesture::Escape) {
    const auto value = scene.gesture == Gesture::Tab ? "\uE004" : "\uE00C";
    for (const auto event : {"keyDown", "keyUp"})
      keys.push_back({{"type", event}, {"value", value}});
  }
  auto actions = Json::array({{{"type", "pointer"}, {"id", "pointer"}, {"actions", pointer}}});
  if (!keys.empty())
    actions.push_back({{"type", "key"}, {"id", "key"}, {"actions", keys}});
  return {{"actions", std::move(actions)}};
}
}  // namespace

Json case_matrix(bool smoke) {
  return required_cases(matrix(smoke));
}

Json read_reference(const fs::path& directory) {
  check(fs::canonical(directory) == directory, "reference is not a canonical directory");
  const auto manifest = directory / "manifest.json";
  const auto sha = digest(manifest);
  check(read_text_file(directory / "manifest.sha256") == sha + "\n",
        "reference manifest checksum mismatch");
  auto result = read_json(manifest);
  const auto& request = result.at("request");
  const auto smoke = request.at("smoke").get<bool>();
  check(result.at("format") == format && request.at("reference") == true &&
            request.at("cases").empty() && result.at("status") == "passed" &&
            result.at("complete") == true,
        "not a complete, successful studio reference");
  check(request.at("directory") == directory.string() &&
            result.at("matrix") == (smoke ? "smoke" : "full") && result.at("full_matrix") == !smoke,
        "reference path or matrix does not match the capture request");
  check(result.at("files") == inventory(directory, true) &&
            result.at("files").at("source.patch") == request.at("patch_sha256") &&
            read_json(directory / "request.json") == request,
        "reference files missing, changed or added");
  const auto required = case_matrix(smoke);
  const auto& cases = result.at("cases");
  check(result.at("required") == required && cases.is_array() && cases.size() == required.size(),
        "stale or incomplete studio case matrix");
  for (std::size_t index = 0; index < required.size(); ++index) {
    const auto& item = cases[index];
    const auto id = required[index].at("id").get<std::string>();
    check(item.at("id") == id && item.at("status") == "passed",
          "missing, skipped or duplicate case " + id);
    for (auto file : {"frame.png", "frame.layout.json", "frame.html", "tree.json", "inputs.json"})
      check(result.at("files").contains("cases/" + id + "/" + file),
            "missing evidence for " + id + ": " + file);
  }
  result["sha256"] = sha;
  return result;
}

namespace {
void seal(const fs::path& attempt, Json& report) {
  report["files"] = inventory(attempt, true);
  json_file(attempt / "manifest.json", report);
  write_text_file(attempt / "manifest.sha256", digest(attempt / "manifest.json") + "\n");
}

void protect(const fs::path& directory) {
  const auto readonly = [](const fs::path& path) {
    fs::permissions(path, fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write,
                    fs::perm_options::remove);
  };
  for (const auto& entry : fs::recursive_directory_iterator(directory))
    readonly(entry.path());
  readonly(directory);
}

bool wanted(const Json& requested, const std::string& name) {
  return requested.empty() ||
         std::ranges::any_of(requested, [&](const Json& id) { return id == name; });
}

void validate_selection(const Json& focus, const Json& required) {
  check(focus.is_array(), "invalid focused selection");
  std::set<std::string> selected;
  for (const auto& item : focus) {
    const auto id = item.get<std::string>();
    check(selected.emplace(id).second, "duplicate selected case " + id);
    check(std::ranges::any_of(required, [&](const Json& entry) { return entry.at("id") == id; }),
          "unknown selected case " + id);
  }
}

backend::models::rfdetr::MetricSummary validation_summary(double ap) {
  const double precision = ap + 0.26, recall = ap + 0.14;
  return {
    .ap = ap,
    .ap50 = ap + 0.24,
    .ap75 = ap + 0.03,
    .available = true,
    .average_recall = {ap - 0.05, ap + 0.08, recall},
    .detection_limits = {1U, 10U, 300U},
    .area_ap = {ap - 0.07, ap + 0.02, ap + 0.14},
    .area_ar = {recall - 0.11, recall + 0.03, recall + 0.09},
    .confidence = {.precision = precision,
                   .recall = recall,
                   .f1 = 2.0 * precision * recall / (precision + recall)},
    .confidence_threshold = 0.5,
  };
}

void training_history(const fs::path& path, const controller::contracts::TrainViewState& train,
                      bool evaluations) {
  namespace rf = backend::models::rfdetr;
  // Use the native persisted types with explicit source, run and attempt
  // identities. A running training job coalesces observations under pressure.
  rf::TrainingRun run{};
  run.run_id = "studio-history";
  run.attempt_id = "studio-attempt";
  run.configuration = train.request;
  run.configuration.output_dir = path;
  run.configuration.epochs = 12;
  run.configuration.use_ema = false;
  run.sources = rf::training_source_catalog(run.configuration);
  const auto source = run.sources.default_source.value();
  check(source.scope == rf::TrainingRecordScope::Model,
        "chart fixture requires a model trajectory");
  run.evaluated_weights = source.weights;
  std::vector<std::byte> scratch(rf::kTrainingManifestBytes);
  const auto encode = [&](const auto& value) {
    return frameworks::serialization::reflected_json(
        value, scratch, {.max_bytes = scratch.size(), .max_items = 65536, .max_depth = 32});
  };
  json_file(path / "run.json", encode(run));
  rf::TrainingRecord entry{};
  entry.run_id = run.run_id;
  entry.attempt_id = run.attempt_id;
  entry.role = rf::TrainingRecordRole::Epoch;
  entry.evaluated_weights = source.weights;
  auto& progress = entry.progress;
  progress.scope = source.scope;
  progress.model_id = source.model_id;
  progress.session_id = run.run_id;
  progress.phase = rf::TrainingPhase::EpochComplete;
  progress.total_epochs = run.configuration.epochs;
  progress.steps_per_epoch = 128;
  write_text_file(path / "metrics.jsonl", [&](std::ostream& stream) {
    for (int i = 1; i <= progress.total_epochs; ++i) {
      entry.sequence = i;
      progress.epoch = i - 1;
      progress.optimizer_steps = progress.steps_per_epoch;
      progress.global_optimizer_step = progress.steps_per_epoch * i;
      progress.scalars = {};
      progress.val.reset();
      progress.artifact.reset();
      progress.evaluation_purpose.reset();
      progress.scalars.total = 2.0 / i + 0.15;
      progress.scalars.classification = 1.2 / i;
      progress.scalars.giou = 0.8 / i;
      progress.scalars.learning_rate = 0.0001 * (1 + progress.total_epochs - i);
      progress.scalars.class_error = 32.0 / i;
      progress.scalars.images_per_second = 114.0 + i * 0.5;
      if (evaluations) {
        constexpr double gib = 1024.0 * 1024.0 * 1024.0;
        progress.scalars.gpu_utilization_percent = 79.0 + i;
        progress.scalars.gpu_memory_used_bytes = (5.0 + 0.25 * i) * gib;
        progress.scalars.gpu_memory_total_bytes = 12.0 * gib;
        if (i % 4 == 0)
          progress.scalars.gpu_temperature_celsius = 53.0 + i;
        if (i % 2 == 1) {
          const double ap = 0.14 + 0.035 * i;
          auto& validation = progress.val.emplace();
          validation.model_detection_budget = 300;
          validation.bbox = validation_summary(ap);
          // A missing mask evaluation breaks that line only. The last evaluation
          // precedes the run's last epoch, including the isolated mask observation.
          if (i != 3 && i != 9)
            validation.mask = validation_summary(ap - 0.045);
          progress.evaluation_purpose = rf::EvaluationPurpose::ScheduledValidation;
          auto& artifact = progress.artifact.emplace();
          artifact.session_id = progress.session_id;
          artifact.model_id = progress.model_id;
          artifact.weights = source.weights;
          artifact.epoch = static_cast<std::uint64_t>(progress.epoch);
          artifact.path = path / ("epoch-" + std::to_string(artifact.epoch) + ".fixture");
          write_text_file(artifact.path, entry.attempt_id + "-" + std::to_string(entry.sequence));
          artifact.sha256 = digest(artifact.path);
          artifact.evaluation = validation;
        }
      }
      stream << encode(entry).dump() << '\n';
    }
  });
}

void prepare_inputs(const Sequence& group, const fs::path& working, const fs::path& evidence,
                    const fs::path& source, controller::contracts::GuiSettingsState& settings) {
  namespace data = backend::data::testsupport;
  const auto path = working / "fixture";
  const bool recording = source.empty();
  switch (group.fixture) {
    case Fixture::Defaults:
      return;
    case Fixture::LongPath: {
      auto& train = settings.workflows.train;
      train.model_source = controller::contracts::ModelSelectionSource::Custom;
      train.request.weights_path = working / ("long-trained-model-" + std::string(96, 'w') + ".pt");
      return;
    }
    case Fixture::Picker:
      if (recording) {
        write_text_file(path / "weights.pt", "display only");
        write_text_file(path / "output/saved.json", "{}");
      }
      break;
    case Fixture::History:
    case Fixture::Evaluations:
      settings.workflows.train.output = {.automatic = false, .directory = path.string()};
      if (recording)
        training_history(path, settings.workflows.train, group.fixture == Fixture::Evaluations);
      break;
    case Fixture::Filmstrip:
    case Fixture::Dataset:
    case Fixture::Error: {
      if (group.fixture != Fixture::Error)
        prepare_upscale_cache(working);
      auto& explore = settings.workflows.explore;
      explore.dataset_source = controller::contracts::ExploreDatasetSource::Custom;
      explore.source_transfer = backend::data::SourceTransfer::H2d;
      const data::FixtureSpec fixture{
        .root_dir = path.string(),
        .width = 256,
        .height = 256,
        .num_images = group.fixture == Fixture::Filmstrip ? strip_images : 1,
        .background_images = 0,
        .pixel_evidence = true};
      explore.custom_compiled_path = data::compiled_bin_path(fixture);
      if (recording) {
        if (group.fixture == Fixture::Error)
          write_text_file(explore.custom_compiled_path, "short");
        else {
          data::create_synthetic_dataset(fixture);
          data::compile_existing_fixture(fixture);
        }
      }
      break;
    }
  }
  const auto from = recording ? path : source / "fixture";
  const auto to = recording ? evidence / "fixture" : path;
  const auto files = inventory(from);
  for (const auto& [relative, checksum] : files.items()) {
    const auto original = from / relative, copy = to / relative;
    fs::create_directories(copy.parent_path());
    fs::copy_file(original, copy);
    fs::last_write_time(copy, fs::last_write_time(original));
    check(digest(copy) == checksum.get_ref<const std::string&>(),
          "source fixture copy changed for " + relative);
  }
  json_file(evidence / "inputs.json", files);
}

struct Viewport {
  Extent requested{};
  Extent measured{};
};

Json capture(const Scene& scene, Inspector inspect, const fs::path& target, const Sequence& group,
             Json& inputs, Viewport& viewport) {
  std::cout << "studio parity " << scene.name << '\n' << std::flush;
  const auto invoke = [&](Command command) {
    inputs.push_back(command);
    return inspect(std::move(command));
  };
  const auto script = [&](const std::string& name, const std::string& body) {
    const auto file = target / (name + ".js");
    write_text_file(file, body);
    return inspect({"script", "--script", file.string()});
  };
  const auto requested =
      scene.size == display
          ? script("display", "return [screen.availWidth,screen.availHeight];").get<Extent>()
          : scene.size;
  // A fractional-scale window can lie between two CSS extents. Reapplying
  // the rounded delta on each navigation alternates between different native
  // surfaces. Keep the same measured window for consecutive scenes at one size.
  const bool unchanged = viewport.requested == requested;
  const auto measured = invoke(resize(unchanged ? viewport.measured : requested));
  const Extent actual{measured.at("width").get<int>(), measured.at("height").get<int>()};
  check(!unchanged || actual == viewport.measured,
        "window extent changed between pages at " + scene.name);
  viewport = {requested, actual};
  std::size_t step = 0;
  for (const auto& command : scene.commands) {
    if (command.size() == 3 && command[0] == "click" && command[1] == "--id") {
      const auto& id = command[2];
      auto prior = script("before-" + std::to_string(step), await_layout_script(id, "true"));
      if (!std::ranges::any_of(prior.at("nodes"), [&](const auto& node) {
            return node.at("id") == id && !node.at("visible").is_null();
          }))
        static_cast<void>(reveal(invoke, std::move(prior), id.c_str()));
    }
    invoke(command);
    ++step;
  }
  std::string condition = scene.condition;
  if (group.elapsed_ms)
    condition = "layout.studio?.pending === 0 && (" + condition + ")";
  const bool filmstrip = group.fixture == Fixture::Filmstrip;
  if (scene.gesture == Gesture::ScrollStrip || scene.gesture == Gesture::SelectTile) {
    const bool scroll = scene.gesture == Gesture::ScrollStrip;
    const auto ready =
        filmstrip ? strip_row(scroll ? 0 : strip_last_row) : "!!layout.products.slot";
    const auto tile = script("gallery", await_layout_script("explore.gallery.ready", ready))
                          .at("products")
                          .at("slot");
    const auto coordinate = [&](const char* key) {
      return std::to_string(std::lround(tile.at(key).get<double>()));
    };
    if (scroll) {
      invoke({"scroll", "--x", coordinate("x"), "--y", coordinate("y"), "--dy", "5000"});
      condition += " && layout.products.slot.dataset === " + tile.at("dataset").dump() +
                   " && layout.products.slot.index !== " + tile.at("index").dump();
    } else {
      condition += " && layout.products.selectedDataset === " + tile.at("dataset").dump() +
                   " && layout.products.selected === " + tile.at("index").dump();
      invoke({"click", "--x", coordinate(filmstrip ? "focusX" : "x"), "--y",
              coordinate(filmstrip ? "focusY" : "y")});
    }
  }
  // At zero exposure a disclosure is mounted with zero height. Its trigger
  // remains measurable throughout opening and reversal.
  const auto before =
      script("ready", await_layout_script(scene.anchor == "train.dataset.options.fields"
                                              ? "train.dataset.options"
                                              : scene.anchor,
                                          condition));
  // Ready means that the first tile is visible. The remaining native upload
  // and presentation receipts must also settle before recording any gesture.
  if (group.fixture == Fixture::Dataset || filmstrip) {
    script("settled", R"JS(
   return (async () => {
    const deadline = performance.now() + 8000;
    let prior;
    let consecutive = 0;
    do {
     await new Promise(requestAnimationFrame);
     const current = await window.mmltkInspector.layout({products:true});
     if (current.truncated) throw Error("Incomplete gallery tree");
     const state = JSON.stringify(current);
     consecutive = !current.studio.pending && prior === state ? consecutive + 1 : 0;
     if (consecutive === 2) return true;
     prior = state;
    } while (performance.now() < deadline);
    throw Error("Gallery publication did not settle");
   })();
  )JS");
  }
  const auto actions = gestures(scene, before);
  json_file(target / "actions.json", actions);
  inputs.push_back(actions);
  json_file(target / "inputs.json", inputs);
  const auto screenshot =
      inspect({"snapshot", "--device-pixels", "--actions", (target / "actions.json").string(),
               "--out", (target / "frame").string()});
  check(screenshot.at("stable") == true, "layout or presentation changed during " + scene.name);
  auto layout = read_json(target / "frame.layout.json");
  const auto tree = operation_tree(layout);
  json_file(target / "tree.json", tree);
  const auto size = layout.at("viewport").get<Extent>();
  check(size == actual, "viewport changed after resize for " + scene.name);
  // At fractional DPI the compositor allocates physical pixels, so the
  // requested CSS size need not be representable. The exact returned layout,
  // backing size and every PNG channel must still match the paired run.
  check(scene.size == display || group.high_dpi || size == requested,
        "viewport clamped for " + scene.name + ": " + Json(size).dump() + " requested " +
            Json(requested).dump());
  check(layout.at("devicePixelRatio") == (group.high_dpi ? 1.5 : 1.0),
        "unexpected compositor scale for " + scene.name);
  check(layout.at("scale").get<float>() == group.appearance.ui_scale,
        "unexpected UI scale for " + scene.name);
  const auto& presentation = layout.at("presentation");
  check(presentation.at("cursor").is_string() && presentation.at("format").is_string() &&
            presentation.at("alphaMode").is_string() && layout.at("products").is_object(),
        "missing presentation evidence for " + scene.name);
  const auto& nodes = layout.at("nodes");
  check(std::ranges::any_of(nodes, [&](const Json& node) { return node.at("id") == scene.anchor; }),
        "did not reach " + scene.anchor + " for " + scene.name);
  if (scene.gesture == Gesture::Escape)
    check(std::ranges::none_of(
              nodes, [](const Json& node) { return node.at("id") == "train.model.presets"; }),
          "Escape did not dismiss the chooser");
  if (scene.gesture == Gesture::Tab)
    check(std::ranges::any_of(nodes, [](const Json& node) { return node.at("focused") == true; }),
          "Tab did not focus a control");
  if (scene.gesture == Gesture::Drag && before.at("products").contains("annotation")) {
    const auto source = before.at("products").at("annotation").at("source").dump();
    script("released",
           await_layout_script(scene.anchor,
                               "layout.studio.pending === 0 && layout.products.annotation?.tool "
                               "=== 'Box' && BigInt(layout.products.annotation.source) > BigInt(" +
                                   source + ")"));
  }
  if (group.elapsed_ms) {
    const auto& state = layout.at("studio");
    check(state.at("elapsedMs") == *group.elapsed_ms && state.at("truncated") == false &&
              state.at("connection") == "Connected" && state.at("effects").is_array() &&
              state.at("pending") == 0,
          "missing, truncated or unsettled studio state for " + scene.name);
  }
  const auto image = frame(target, layout);
  return {{"id", scene.name},
          {"status", "passed"},
          {"requested", requested},
          {"viewport", size},
          {"pixels", {image.width, image.height}},
          {"ratio", layout.at("devicePixelRatio")},
          {"ui_scale", layout.at("scale")},
          {"presentation", layout.at("presentation")},
          {"operations", nodes.size()},
          {"roots", tree.at("roots").size()},
          {"products", layout.at("products")}};
}

void execute(const fs::path& attempt, Json& report, const Json& request) {
  const fs::path directory = request.at("directory").get<std::string>();
  check(directory.parent_path() == attempt.parent_path() && directory != attempt &&
            fs::weakly_canonical(directory) == directory,
        "invalid studio directory");
  const bool recording = request.at("reference").get<bool>();
  check(!recording || !fs::exists(directory), "reference destination exists");
  check(
      digest(attempt / "source.patch") == request.at("patch_sha256").get_ref<const std::string&>(),
      "capture source changed");
  const auto baseline = recording ? Json(nullptr) : read_reference(directory);
  const bool smoke = (recording ? request : baseline.at("request")).at("smoke").get<bool>();
  const auto visits = matrix(smoke);
  const auto& focus = request.at("cases");
  check(!recording || focus.empty(), "reference capture must include every case");
  report["required"] = required_cases(visits);
  validate_selection(focus, report.at("required"));
  report["package"] = package();
  report["conditions"] = conditions();
  report["matrix"] = smoke ? "smoke" : "full";
  if (!recording) {
    report["reference_sha256"] = baseline.at("sha256");
    check(baseline.at("conditions") == report.at("conditions"),
          "host, driver, graphics ABI, compositor or fonts differ from reference");
    check(baseline.at("package").at("protocol") == report.at("package").at("protocol"),
          "protocol differs from reference");
  }
  bool passed = true;
  auto& cases = report["cases"] = Json::array();
  for (const auto& group : visits) {
    auto last = std::ranges::find_if(group.scenes | std::views::reverse,
                                     [&](const Scene& scene) { return wanted(focus, scene.name); });
    if (last == group.scenes.rend())
      continue;
    const auto evidence = attempt / "sessions" / group.name;
    // Each wrapper invocation has a private tmpfs. Keep visible paths identical
    // across processes and reject a prior occupant instead of reusing it.
    const auto working = fs::temp_directory_path() / ("mmltk-studio-" + group.name);
    check(fs::create_directory(working), "studio working directory collision: " + working.string());
    auto settings = controller::contracts::default_gui_settings_state();
    settings.ui = group.appearance;
    prepare_inputs(group, working, evidence,
                   recording ? fs::path{} : directory / "sessions" / group.name, settings);
    const auto initial = controller::contracts::snapshot_gui_settings(settings);
    json_file(working / ".mmltk-data/gui.json", initial);
    json_file(evidence / "initial.json", initial);
    if (!recording)
      check(digest(evidence / "initial.json") == baseline.at("files")
                                                     .at("sessions/" + group.name + "/initial.json")
                                                     .get_ref<const std::string&>(),
            "fixture settings changed for " + group.name);
    auto inputs = Json::array();
    std::string current;
    try {
      visit_browser(working, evidence, group.high_dpi, group.elapsed_ms, group.sample,
                    [&](Inspector inspect) {
                      Viewport viewport;
                      for (const auto& scene : group.scenes) {
                        current = scene.name;
                        // Re-play prior input in the same lifetime for a focused retry. Keep the
                        // replay separate from the cases that count towards the requested proof.
                        const bool selected = wanted(focus, scene.name);
                        const auto target = attempt / (selected ? "cases" : "replay") / scene.name;
                        auto observation = capture(scene, inspect, target, group, inputs, viewport);
                        if (selected) {
                          if (!recording) {
                            auto result = compare(directory / "cases" / scene.name, target);
                            json_file(target / "comparison.json", result);
                            if (result.at("equal") != true) {
                              passed = false;
                              observation["status"] = "failed";
                              std::cerr << "studio parity mismatch " << scene.name << " in "
                                        << target << '\n';
                            }
                            observation["comparison"] = std::move(result);
                          }
                          cases.push_back(std::move(observation));
                        }
                        if (&scene == &*last)
                          break;
                      }
                    });
    } catch (const std::exception& error) {
      // The next group has a separate host, settings and fixture. Preserve the
      // failed session and collect independent diagnostics in the same run.
      passed = false;
      report["failures"].push_back(
          {{"group", group.name}, {"scene", current}, {"detail", error.what()}});
      std::cerr << "studio parity capture failed for " << group.name << '/' << current << ": "
                << error.what() << '\n';
    }
    fs::remove_all(working);
  }
  const auto expected = focus.empty() ? report.at("required").size() : focus.size();
  check(expected > 0 && cases.size() == expected, "requested scenes were not captured");
  if (!recording)
    check(baseline.at("sha256") == digest(directory / "manifest.json") &&
              read_text_file(directory / "manifest.sha256") ==
                  baseline.at("sha256").get<std::string>() + "\n" &&
              baseline.at("files") == inventory(directory, true),
          "reference changed during comparison");
  report["complete"] = focus.empty();
  report["full_matrix"] = focus.empty() && !smoke;
  report["status"] = passed ? "passed" : "failed";
  seal(attempt, report);
  check(passed, "one or more scenes differed, see " + (attempt / "manifest.json").string());
  if (recording) {
    protect(attempt);
    static_cast<void>(common::io::commit_staged_path_atomically(attempt, directory, false));
  }
}
}  // namespace

void run() {
  const auto* configured = std::getenv("MMLTK_STUDIO_ATTEMPT");
  check(configured && *configured, "use --studio-reference or --studio-compare");
  const fs::path attempt = configured;
  check(attempt.string().starts_with("/workspace/build/validation/") &&
            fs::canonical(attempt) == attempt && !fs::exists(attempt / "manifest.json"),
        "invalid or reused studio attempt");
  const auto request = read_json(attempt / "request.json");
  Json report{
    {"format", format}, {"request", request}, {"status", "incomplete"}, {"complete", false}};
  try {
    execute(attempt, report, request);
  } catch (...) {
    if (!fs::exists(attempt / "manifest.json")) {
      report["status"] = "failed";
      try {
        throw;
      } catch (const std::exception& error) {
        report["failure"] = error.what();
      } catch (...) {
        report["failure"] = "packaged browser assertion or process failure";
      }
      seal(attempt, report);
    }
    throw;
  }
}
}  // namespace mmltk::acceptance::wayland::studio

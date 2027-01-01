#include "pch_std.h"
#include <catch2/catch_test_macros.hpp>
#include <stb_image_write.h>
#include "pch_json.h"
#include "studio_parity.h"
#include "common/io/file_digest.h"
#include "test_support/filesystem_test_utils.hpp"

namespace {
using Json = nlohmann::json;
}  // namespace

namespace mmltk::acceptance::wayland {
TEST_CASE("Studio parity preserves repeated operations and every device pixel",
          "[workspace][audit][studio]") {
  testsupport::ScopedTempDir temporary{"studio-pixel"};
  const auto original = temporary / "original", current = temporary / "current";
  const Json rect{0, 0, 2, 1};
  const Json root{{"kind", "container"}, {"parent", nullptr},  {"id", nullptr},
                  {"text", nullptr},     {"focused", nullptr}, {"scroll", nullptr},
                  {"bounds", rect},      {"css", rect},        {"visible", rect}};
  auto repeated = root;
  repeated.update(
      {{"parent", 0U}, {"id", "repeated"}, {"text", "Weights"}, {"visible", {1, 0, 1, 1}}});
  auto clipped = repeated;
  clipped["visible"] = nullptr;
  auto nested = root;
  nested["parent"] = 1U;
  const Json layout{{"kind", "iced-operation-tree"},
                    {"captureStable", true},
                    {"truncated", false},
                    {"viewport", {2, 1}},
                    {"devicePixelRatio", 2},
                    {"revision", "2"},
                    {"nodes", {root, repeated, nested, clipped, root}},
                    {"presentation", {{"cursor", "text"}}},
                    {"products", {{"image", 4}}},
                    {"studio", {{"effects", {"event Live 1", "event Live 2"}}}}};
  const auto tree = studio::operation_tree(layout);
  const auto& roots = tree.at("roots");
  REQUIRE(roots.size() == 2);
  const auto& children = roots.at(0).at("children");
  REQUIRE(children.size() == 2);
  CHECK(children.at(0).at("children").at(0).at("index") == 2);
  CHECK(children.at(0).at("id") == children.at(1).at("id"));
  CHECK(children.at(1).at("index") == 3);
  CHECK(children.at(1).at("visible").is_null());
  CHECK(roots.at(1).at("index") == 4);
  for (const auto& path : {"/truncated", "/captureStable", "/nodes/2/parent", "/nodes/2/bounds"}) {
    auto invalid = layout;
    auto& value = invalid.at(Json::json_pointer(path));
    value = value.is_boolean() ? Json(!value.get<bool>()) : Json(2U);
    CHECK_THROWS(static_cast<void>(studio::operation_tree(invalid)));
  }
  std::array<std::uint8_t, 4 * 2 * 4> pixels{};
  const auto write_frame = [&](const std::filesystem::path& dir) {
    REQUIRE(stbi_write_png((dir / "frame.png").c_str(), 4, 2, 4, pixels.data(), 16));
  };
  for (const auto& path : {original, current}) {
    testsupport::write_text_file(path / "inputs.json", "[1,2]");
    testsupport::write_text_file(path / "frame.layout.json", layout.dump());
    write_frame(path);
  }
  REQUIRE(studio::compare(original, current).at("equal") == true);
  SECTION(
      "A single alpha step identifies the exact affected operations, including both anonymous "
      "roots") {
    pixels[31] = 1;
    write_frame(current);
    const auto report = studio::compare(original, current);
    CHECK(report.at("equal") == false);
    const auto& difference = report.at("pixels");
    CHECK(difference.at("first") == Json{3, 1});
    CHECK(difference.at("differing_pixels") == 1);
    CHECK(difference.at("max_delta") == 1);
    CHECK(std::filesystem::is_regular_file(current / "diff.png"));
    const auto& affected = difference.at("reference_controls");
    REQUIRE(affected.size() == 4);
    CHECK(affected.at(1).at("index") == 1);
    CHECK(affected.at(1).at("visible") == repeated.at("visible"));
    CHECK(affected.at(3).at("index") == 4);
    CHECK(difference.at("candidate_controls") == affected);
    pixels[0] = pixels[1] = 5;
    pixels[22] = 255;
    write_frame(current);
    const auto altered = studio::compare(original, current).at("pixels");
    CHECK(altered.at("first") == Json{0, 0});
    CHECK(altered.at("differing_pixels") == 3);
    CHECK(altered.at("max_delta") == 255);
  }
  SECTION("Equally painted trees retain independent state and command order") {
    const auto changes = Json::object({{"/nodes/1/text", "Model"},
                                       {"/nodes/1/css/0", 1},
                                       {"/nodes/1/visible", nullptr},
                                       {"/nodes/1/focused", true},
                                       {"/nodes/1/scroll", {0, 8}},
                                       {"/presentation/cursor", "pointer"},
                                       {"/products/image", 5},
                                       {"/studio/effects", {"event Live 2", "event Live 1"}}});
    for (const auto& [path, value] : changes.items()) {
      CAPTURE(path);
      auto changed = layout;
      changed.at(Json::json_pointer(path)) = value;
      testsupport::write_text_file(current / "frame.layout.json", changed.dump());
      const auto difference = studio::compare(original, current);
      CHECK(difference.at("equal") == false);
      CHECK(difference.at("pixels").at("equal") == true);
      CHECK_FALSE(difference.at("semantic_diff").empty());
    }
    testsupport::write_text_file(current / "frame.layout.json", layout.dump());
    testsupport::write_text_file(current / "inputs.json", "[2,1]");
    const auto difference = studio::compare(original, current);
    CHECK(difference.at("equal") == false);
    CHECK_FALSE(difference.at("input_diff").empty());
  }
  SECTION(
      "Asynchronous notifications may pass successful replies but retain every delivery and "
      "command boundary") {
    auto record = [&](const auto& path, const Json& effects) {
      auto state = layout;
      state["studio"]["effects"] = effects;
      state["products"]["studio"] = state.at("studio");
      testsupport::write_text_file(path / "frame.layout.json", state.dump());
    };
    const Json effects{"queued FileDialogStop 2", "reply FileDialogStop 2 ok", "event FileDialog 0",
                       "event Upscale 5", "reply PresentationSelect 3 ok"};
    record(original, effects);
    auto observed = effects;
    std::swap(observed[1], observed[2]);
    record(current, observed);
    const auto ok = studio::compare(original, current);
    CHECK(ok.at("equal") == true);
    CHECK(ok.at("delivery_diff").size() == 2);
    for (const auto& changed :
         {Json{"event FileDialog 0", "queued FileDialogStop 2", "reply FileDialogStop 2 ok",
               "event Upscale 5", "reply PresentationSelect 3 ok"},
          Json{"queued FileDialogStop 2", "reply FileDialogStop 2 ok", "event Upscale 5",
               "event FileDialog 0", "reply PresentationSelect 3 ok"},
          Json{"queued FileDialogStop 2", "reply PresentationSelect 3 ok", "event FileDialog 0",
               "event Upscale 5", "reply FileDialogStop 2 ok"},
          Json{"queued FileDialogStop 2", "reply FileDialogStop 2 ok", "event Upscale 5",
               "reply PresentationSelect 3 ok"},
          Json{"queued FileDialogStop 2", "reply FileDialogStop 2 error", "event FileDialog 0",
               "event Upscale 5", "reply PresentationSelect 3 ok"}}) {
      record(current, changed);
      CHECK_FALSE(studio::compare(original, current).at("equal").get<bool>());
    }
  }
  SECTION("Fractional CSS extents preserve the full physical backing size") {
    auto scaled = layout;
    scaled.update({{"viewport", {3, 1}},
                   {"devicePixelRatio", 1.5},
                   {"canvas", {0, 0, 4.0 / 1.5, 2.0 / 1.5}}});
    scaled["presentation"]["backing"] = {4, 2};
    for (const auto& path : {original, current})
      testsupport::write_text_file(path / "frame.layout.json", scaled.dump());
    CHECK(studio::compare(original, current).at("equal") == true);
    scaled["presentation"]["backing"] = {5, 2};
    testsupport::write_text_file(current / "frame.layout.json", scaled.dump());
    CHECK_THROWS(static_cast<void>(studio::compare(original, current)));
    scaled["presentation"]["backing"] = {4, 2};
    scaled["canvas"][0] = 1;
    testsupport::write_text_file(current / "frame.layout.json", scaled.dump());
    CHECK_THROWS(static_cast<void>(studio::compare(original, current)));
  }
  SECTION("Cropped viewport evidence cannot compare") {
    REQUIRE(stbi_write_png((current / "frame.png").c_str(), 3, 2, 4, pixels.data(), 16));
    CHECK_THROWS(static_cast<void>(studio::compare(original, current)));
  }
  SECTION("Different native extents count every unmatched sample in either viewport") {
    auto taller = layout;
    taller["viewport"] = {1, 2};
    testsupport::write_text_file(current / "frame.layout.json", taller.dump());
    REQUIRE(stbi_write_png((current / "frame.png").c_str(), 2, 4, 4, pixels.data(), 8));
    const auto mismatch = studio::compare(original, current).at("pixels");
    CHECK(mismatch.at("equal") == false);
    CHECK(mismatch.at("first") == Json{2, 0});
    CHECK(mismatch.at("missing_pixels") == 4);
    CHECK(mismatch.at("extra_pixels") == 4);
    CHECK(mismatch.at("differing_pixels") == 8);
    CHECK(std::filesystem::is_regular_file(current / "diff.png"));
  }
}

TEST_CASE("Studio reveal exposes a clipped field through its own pane on both axes",
          "[workspace][audit][studio]") {
  const Json clip{0, 0, 300, 160};
  const Json owner{{"id", "owner"}, {"kind", "scrollable"}, {"parent", nullptr},
                   {"css", clip},   {"visible", clip},      {"scroll", {0, 0}}};
  const Json nested{
    {"id", "nested"}, {"kind", "scrollable"}, {"parent", 0}, {"visible", {100, 0, 100, 160}}};
  const Json field{{"id", "field"},
                   {"kind", "text_input"},
                   {"parent", 0},
                   {"css", {283, 140, 34, 34}},
                   {"visible", {283, 140, 17, 20}}};
  const Json initial{{"nodes", {owner, nested, field}}};
  unsigned events = 0;
  const auto inspect = [&](const std::vector<std::string>& command) {
    ++events;
    REQUIRE(events == 1);
    REQUIRE(command.size() == 9);
    CHECK(command[0] == "scroll");
    const auto value = [&](std::string_view key) {
      const auto position = std::ranges::find(command, key);
      REQUIRE(position != command.end());
      REQUIRE(std::next(position) != command.end());
      return std::stoi(*std::next(position));
    };
    const auto x = value("--x"), y = value("--y"), dx = value("--dx"), dy = value("--dy");
    CHECK((x > 0 && x < 300 && (x < 100 || x > 200)));
    CHECK((y > 0 && y < 160));
    REQUIRE((dx > 0 && dy > 0));
    // An unrelated insertion changes operation order after input. The
    // recipient still has the same identity and owns the same children.
    Json result{{"nodes", {Json{{"id", nullptr}}, owner, nested, field}}};
    auto& nodes = result.at("nodes");
    nodes[1]["scroll"] = {dx, dy};
    nodes[2].update({{"parent", 1}, {"visible", {0, 0, 200 - dx, 160 - dy}}});
    nodes[3].update({{"parent", 1},
                     {"css", {283 - dx, 140 - dy, 34, 34}},
                     {"visible", {283 - dx, 140 - dy, 34, 34}}});
    return result;
  };
  const auto layout = studio::reveal(inspect, initial, "field");
  CHECK(events == 1);
  CHECK(layout.at("nodes").at(3).at("visible") == layout.at("nodes").at(3).at("css"));
}

TEST_CASE("Studio references require a complete, current and checksummed case matrix",
          "[workspace][audit][studio]") {
  testsupport::ScopedTempDir directory{"studio-seal"};
  const auto digest = [&](const std::string& path) {
    return common::io::sha256_hex(common::io::sha256_file(directory / path));
  };
  Json manifest{{"format", "mmltk.studio-parity.v1"},
                {"complete", true},
                {"matrix", "smoke"},
                {"full_matrix", false},
                {"status", "passed"},
                {"required", studio::case_matrix(true)}};
  const auto add = [&](const std::string& path, const std::string& contents) {
    testsupport::write_text_file(directory / path, contents);
    manifest["files"][path] = digest(path);
  };
  add("source.patch", "capture");
  const Json request{{"directory", directory.path().string()},
                     {"reference", true},
                     {"cases", Json::array()},
                     {"smoke", true},
                     {"patch_sha256", digest("source.patch")}};
  manifest["request"] = request;
  add("request.json", request.dump());
  const auto& required = manifest.at("required");
  REQUIRE(required.size() == 7);
  CHECK(studio::case_matrix(false).size() > required.size());
  for (const auto& scene : required) {
    const auto id = scene.at("id").get<std::string>();
    manifest["cases"].push_back({{"id", id}, {"status", "passed"}});
    for (auto name : {"frame.png", "frame.layout.json", "frame.html", "tree.json", "inputs.json"})
      add("cases/" + id + "/" + name, id);
  }
  const auto read = [&](const Json& record) {
    testsupport::write_text_file(directory / "manifest.json", record.dump());
    testsupport::write_text_file(directory / "manifest.sha256", digest("manifest.json") + "\n");
    return studio::read_reference(directory.path());
  };
  REQUIRE(read(manifest).at("required") == required);
  for (auto field : {"/complete", "/matrix", "/full_matrix", "/cases/0/status", "/cases/0/id",
                     "/required/0/size"}) {
    CAPTURE(field);
    auto altered = manifest;
    altered.at(Json::json_pointer(field)) =
        field == std::string_view{"/cases/0/id"} ? required.at(1).at("id") : Json("skipped");
    CHECK_THROWS(read(altered));
  }
  auto missing = manifest;
  missing["cases"].erase(0);
  CHECK_THROWS(read(missing));
  testsupport::write_text_file(directory / "manifest.json", manifest.dump());
  CHECK_THROWS(static_cast<void>(studio::read_reference(directory.path())));
  testsupport::write_text_file(directory / "source.patch", "tamper");
  CHECK_THROWS(read(manifest));
}
}  // namespace mmltk::acceptance::wayland

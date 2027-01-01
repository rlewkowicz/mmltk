#include <catch2/catch_test_macros.hpp>
#include "catalog/class_catalog.h"
#include "catalog/coco_catalog.h"
#include "frameworks/serialization/json_wire.h"
#include "frameworks/serialization/serialization.h"
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
namespace catalog = mmltk::backend::data::catalog;

TEST_CASE("Catalog preserves ordered foreground identity and exact names", "[catalog]") {
  const catalog::ClassCatalog first({"background", "person", "toothbrush"});
  const catalog::ClassCatalog reordered({"toothbrush", "background", "person"});
  CHECK(first.resolve("background") == 0U);
  CHECK_FALSE(first.resolve("Person"));
  CHECK_FALSE(first.ordered_equal(reordered));
  CHECK(first.permutation_to(reordered) == std::vector<std::uint32_t>{1, 2, 0});
  CHECK_THROWS(first.permutation_to(catalog::ClassCatalog({"background", "person", "car"})));
  CHECK(catalog::ClassCatalog{}.empty());
  CHECK(catalog::ClassCatalog(first.record()).ordered_equal(first));
}

TEST_CASE("Catalog correspondence preserves named joints across both permutations",
          "[catalog][keypoint]") {
  const catalog::ClassKeypointSchema model{
    {"left", "right", "nose"}, {{0, 2}, {1, 2}}, {1, 0, 2}, {.1, .2, .3}};
  const catalog::ClassKeypointSchema truth{
    {"nose", "left", "right"}, {{0, 1}, {0, 2}}, {0, 2, 1}, {.3, .1, .2}};
  const catalog::OrderedClassCatalog source{{{"person"}, {"car"}},
                                            std::vector<catalog::ClassKeypointSchema>{model, {}}};
  catalog::OrderedClassCatalog target{{{"car"}, {"person"}},
                                      std::vector<catalog::ClassKeypointSchema>{{}, truth}};
  const catalog::ClassCatalog admitted(source);
  std::vector<std::vector<catalog::JointIndex>> joints;
  CHECK(admitted.permutation_to(catalog::ClassCatalog(target), &joints) ==
        std::vector<std::uint32_t>{1, 0});
  CHECK(joints == std::vector<std::vector<catalog::JointIndex>>{{1, 2, 0}, {}});
  auto& person = target.keypoints->back();
  SECTION("changed sigma") {
    person.oks_sigmas[0] = .4;
  }
  SECTION("changed flip partner") {
    person.horizontal_flip = {0, 1, 2};
  }
  SECTION("changed skeleton") {
    person.skeleton.pop_back();
  }
  CHECK_THROWS_AS(admitted.permutation_to(catalog::ClassCatalog(target), &joints),
                  std::invalid_argument);
  CHECK(joints == std::vector<std::vector<catalog::JointIndex>>{{1, 2, 0}, {}});
}

TEST_CASE("Catalog rejects ambiguous or unrepresentable names", "[catalog]") {
  CHECK_THROWS(catalog::ClassCatalog({""}));
  CHECK_THROWS(catalog::ClassCatalog({std::string("a\0b", 3)}));
  CHECK_THROWS(catalog::ClassCatalog({"person", "person"}));
  CHECK_THROWS(catalog::ClassCatalog({std::string(257, 'x')}));
  CHECK_NOTHROW(catalog::ClassCatalog({std::string(31, 'x')}, 31));
  CHECK_THROWS(catalog::ClassCatalog({std::string(32, 'x')}, 31));
  CHECK_NOTHROW(catalog::ClassCatalog({std::string(30, 'x') + "a"}, 31));
  CHECK_THROWS(catalog::ClassCatalog({std::string(30, 'x') + "é"}, 31));
  std::vector<std::string> names;
  for (unsigned index = 0; index < 256; ++index)
    names.push_back("class-" + std::to_string(index));
  const catalog::ClassCatalog full(names);
  CHECK(full.resolve("class-255") == 255U);
  names.push_back("overflow");
  CHECK_THROWS(catalog::ClassCatalog(names));
}

TEST_CASE("COCO source IDs retain their sparse external domain", "[catalog]") {
  CHECK(catalog::coco_foreground_index(1) == 0U);
  CHECK(catalog::coco_foreground_index(13) == 11U);
  CHECK(catalog::coco_foreground_index(90) == 79U);
  CHECK_FALSE(catalog::coco_foreground_index(0));
  CHECK_FALSE(catalog::coco_foreground_index(12));
  CHECK(catalog::kCocoCategories[79].source_id == 90U);
  CHECK(catalog::kCocoNames[11] == "stop sign");
}

TEST_CASE("Class catalogs admit persisted names without a joint schema", "[catalog][keypoint]") {
  namespace serial = mmltk::frameworks::serialization;
  constexpr std::string_view persisted = R"({"names":[{"value":"person"},{"value":"car"}]})";
  constexpr serial::wire::Limits limits{.max_bytes = persisted.size(), .max_items = 16U};
  const auto bytes = serial::json_to_cbor(persisted, limits);
  const auto decoded = serial::decode<catalog::OrderedClassCatalog>({bytes, {}}, limits);
  REQUIRE(decoded);
  CHECK_FALSE(decoded->keypoints.has_value());
  const catalog::ClassCatalog admitted(*decoded);
  CHECK(admitted.size() == 2U);
  CHECK_FALSE(admitted.has_keypoints());
  CHECK(admitted.keypoints(0U).names.empty());
  auto explicit_empty = *decoded;
  explicit_empty.keypoints.emplace(2U);
  const catalog::ClassCatalog normalized(explicit_empty);
  CHECK(normalized.ordered_equal(admitted));
  CHECK_FALSE(normalized.record().keypoints.has_value());
}

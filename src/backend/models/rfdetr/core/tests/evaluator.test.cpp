#include "evaluator.h"
#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <array>
#include <atomic>
#include <chrono>
#include <future>
#include "common/concurrency/worker_pool.h"
#include "frameworks/gpu/cuda/device_execution.h"
#include "test_support/async/async_test_utils.hpp"
#include <cmath>
#include <bit>
#include <algorithm>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <span>
#include <vector>
#include <nlohmann/json.hpp>
#include "test_support/filesystem_test_utils.hpp"
#include "backend/data/compiler/dataset_compiler.h"
#include "backend/data/compiled/compiled_file_utils.h"
#include "backend/data/compiled/compiled_dataset.h"
#include "backend/data/tests/test_fixture.h"
#include "evaluation.h"
#include "frameworks/serialization/reflected_cbor.h"

namespace {
namespace test = mmltk::testsupport;
namespace serial = mmltk::frameworks::serialization;
constexpr char kEvaluationTags[] = "[rfdetr][evaluation][gpu]";
namespace data = mmltk::backend::data;
namespace r = mmltk::backend::models::rfdetr;
using Catch::Approx;

r::Prediction box(int category, std::array<float, 4> bounds, float score = 1.0F) {
  r::Prediction result{.class_reference = category, .score = score, .bbox_xyxy = bounds};
  result.has_mask = true;
  r::encode_mask_values_into(128U, 128U, result.mask, [&](std::uint32_t index) {
    const auto x = static_cast<float>(index % 128U), y = static_cast<float>(index / 128U);
    return x >= bounds[0] && x < bounds[2] && y >= bounds[1] && y < bounds[3];
  });
  return result;
}

class EvaluationFixture final {
public:
  explicit EvaluationFixture(const std::vector<std::vector<r::Prediction>>& images,
                             int resolution = 128,
                             const std::vector<std::vector<nlohmann::json>>& metadata = {},
                             std::span<const std::uint32_t> inactive = {})
      : root_("evaluator-answers") {
    const data::testsupport::FixtureSpec fixture{root_.path().string(),           "train", 128, 128,
                                                 static_cast<int>(images.size()), 0,       0};
    data::testsupport::create_synthetic_dataset(fixture);
    constexpr std::array names{"person", "ret", "scope", "iron_sight", "anchor_dot", "glint"};
    for (std::size_t image = 0; image < images.size(); ++image) {
      auto name = std::to_string(image + 1U);
      name.insert(0U, 6U - name.size(), '0');
      std::ofstream output(std::filesystem::path(data::testsupport::dataset_dir(fixture)) /
                           "train" / (name + ".jsonl"));
      std::size_t ordinal = 0;
      for (const auto& annotation : images[image]) {
        std::string runs;
        for (const auto& [start, count] : annotation.mask.runs) {
          if (!runs.empty())
            runs += ' ';
          runs += std::to_string(start) + ':' + std::to_string(count);
        }
        nlohmann::json record{{"class", names[annotation.class_reference]},
                              {"bbox_xyxy", annotation.bbox_xyxy},
                              {"image_size_wh", {128, 128}}};
        if (annotation.has_mask) {
          record["mask_rle_encoding"] = "row_major_start_length";
          record["mask_rle"] = runs;
        }
        if (!metadata.empty())
          record.update(metadata.at(image).at(ordinal));
        ++ordinal;
        output << record.dump() << '\n';
      }
    }
    data::CompilerConfig config;
    config.source_dir = data::testsupport::dataset_dir(fixture);
    config.output_dir = data::testsupport::compiled_dir(fixture);
    config.split = "train";
    config.target_width = resolution;
    config.target_height = resolution;
    config.num_workers = 1;
    const auto plan = data::DatasetCompiler::prepare(config, {config.split});
    data::DatasetCompiler::compile(plan, 0U);
    if (!inactive.empty()) {
      const auto path = data::testsupport::compiled_bin_path(fixture);
      auto header = data::read_compiled_header(path);
      header.num_images -= static_cast<std::uint32_t>(inactive.size());
      std::fstream output(path, std::ios::in | std::ios::out | std::ios::binary);
      output.write(reinterpret_cast<const char*>(&header), sizeof(header));
      const data::ImageEntry empty;
      for (const auto slot : inactive) {
        REQUIRE(slot < header.num_slots);
        output.seekp(static_cast<std::streamoff>(header.index_offset + slot * sizeof(empty)));
        output.write(reinterpret_cast<const char*>(&empty), sizeof(empty));
      }
      REQUIRE(output.good());
    }
    source.emplace(data::CompiledDataset::open(data::testsupport::compiled_bin_path(fixture)));
  }

  std::optional<data::CompiledDataset> source;

private:
  test::ScopedTempDir root_;
};

r::EvaluationDatasetOwner::ImageMatches match(const r::EvaluationDatasetOwner& owner,
                                              std::int64_t image,
                                              const std::vector<r::Prediction>& predictions,
                                              std::size_t cap, bool masks = false) {
  std::vector<float> scores, boxes;
  std::vector<std::int64_t> labels;
  std::vector<r::EncodedMask> encoded;
  for (const auto& prediction : predictions) {
    if (masks)
      encoded.push_back(prediction.mask);
    scores.push_back(prediction.score);
    labels.push_back(prediction.class_reference);
    boxes.insert(boxes.end(), prediction.bbox_xyxy.begin(), prediction.bbox_xyxy.end());
  }
  return owner.match_predictions(
      image,
      {static_cast<int>(image + 1), scores.data(), labels.data(), boxes.data(), scores.size()},
      std::nullopt, cap, encoded);
}

const r::EvaluationMetricDetail& row(const std::vector<r::EvaluationMetricDetail>& rows,
                                     r::EvaluationArea area, std::optional<std::uint32_t> category,
                                     r::EvaluationMetricKind kind = r::EvaluationMetricKind::Box) {
  const auto found = std::ranges::find_if(rows, [&](const auto& value) {
    return value.area == area && value.category == category && value.kind == kind;
  });
  REQUIRE(found != rows.end());
  return *found;
}
}  // namespace

TEST_CASE(
    "evaluation distinguishes unavailable categories, measured zero, masks and empty populations",
    kEvaluationTags) {
  EvaluationFixture fixture({{box(0, {0, 0, 32, 32})}, {}});
  r::EvaluationDatasetOwner owner(*fixture.source, r::EvaluationMetricSet::BBoxAndMask);
  owner.merge_matches(match(owner, 0, {}, 10, true));
  auto summary = owner.evaluate(10, r::EvaluationDetailRetention::Detailed);
  CHECK(summary.bbox.available);
  CHECK(summary.bbox.ap == 0.0);
  REQUIRE(summary.mask);
  CHECK(summary.mask->available);
  CHECK(summary.mask->ap == 0.0);
  auto details = owner.take_details();
  CHECK_FALSE(row(details, r::EvaluationArea::All, 5U).available);
  CHECK(row(details, r::EvaluationArea::Small, 0U).available);
  CHECK(row(details, r::EvaluationArea::Medium, 0U).available);  // Inclusive 32² boundary.
  CHECK_FALSE(row(details, r::EvaluationArea::Large, 0U).available);
  owner.clear_predictions();
  owner.merge_matches(match(owner, 0, {box(0, {0, 0, 32, 32})}, 10, true));
  summary = owner.evaluate(10, r::EvaluationDetailRetention::Detailed);
  CHECK(summary.bbox.ap == Approx(1.0));
  CHECK(summary.mask->ap == Approx(1.0));
  owner.limit_images(0);
  summary = owner.evaluate(10, r::EvaluationDetailRetention::Detailed);
  CHECK_FALSE(summary.bbox.available);
  CHECK(summary.bbox.confidence.f1 == 0.0);
  CHECK_FALSE(summary.bbox.average_recall[0]);
}

TEST_CASE("Compiled image IDs preserve wide slots and respect the evaluator limit",
          "[rfdetr][evaluation]") {
  CHECK(r::compiled_image_id(0) == 1);
  CHECK(r::compiled_image_slot(1) == 0U);
  constexpr auto last = std::numeric_limits<std::uint32_t>::max();
  CHECK(r::compiled_image_id(last) == 4294967296LL);
  CHECK(r::compiled_image_slot(4294967296LL) == last);
  for (auto invalid : {-1LL, 0LL, 4294967297LL})
    CHECK_THROWS_AS(r::compiled_image_slot(invalid), std::out_of_range);
  constexpr auto limit = std::numeric_limits<int>::max();
  CHECK(r::evaluation_image_id(limit - 1, "test slot") == limit);
  for (int slot : {-1, limit})
    CHECK_THROWS_WITH(r::evaluation_image_id(slot, "test slot"), "test slot");
}

TEST_CASE("evaluation matches eligible physical slots across inactive holes", kEvaluationTags) {
  const auto prediction = box(0, {0, 0, 32, 32});
  const std::array inactive{0U, 2U};
  EvaluationFixture fixture({{}, {prediction}, {}, {prediction}}, 128, {}, inactive);
  r::EvaluationDatasetOwner owner(*fixture.source, r::EvaluationMetricSet::BBoxAndMask);
  REQUIRE(owner.image_ids() == std::vector<int>{2, 4});
  CHECK_THROWS_AS(match(owner, 2, {}, 10, true), std::out_of_range);
  owner.limit_images(1);
  REQUIRE(owner.image_count() == 1);
  CHECK(owner.image_ids() == std::vector<int>{2});
  CHECK_THROWS_AS(match(owner, 3, {}, 10, true), std::out_of_range);
  CHECK_THROWS_AS(match(owner, 0, {}, 10, true), std::out_of_range);
  owner.merge_matches(match(owner, 1, {prediction}, 10, true));
  // CLEANUP-IGNORE: Physical-slot eligibility and original-area boundaries independently assert expected AP before different mask and area checks.
  const auto result = owner.evaluate(10, r::EvaluationDetailRetention::Detailed);
  CHECK(result.bbox.ap == Approx(1.0));
  REQUIRE(result.mask);
  CHECK(result.mask->ap == Approx(1.0));
}

TEST_CASE("Evaluation receipts bound admission and reduce held and empty images in order",
          "[rfdetr][evaluation][receipts][gpu]") {
  const auto prediction = box(0, {4, 4, 16, 16});
  EvaluationFixture fixture({{prediction}, {}});
  r::EvaluationDatasetOwner owner(*fixture.source, r::EvaluationMetricSet::BBoxAndMask);
  auto reference = owner;
  const auto execution = mmltk::frameworks::gpu::resolve_device_execution(
      0, mmltk::common::system::NumaTopology::Capture());
  mmltk::common::concurrency::WorkerPool workers(2, execution.placement.cpus, "match-test", 2,
                                                 &execution.placement, false);
  test::TestGate held("older image");
  std::promise<void> younger;
  r::EvaluationMatchQueue queue(owner, 2);
  // Unblock before the queue joins on any assertion failure.
  const auto release = release_on_exit(held);
  queue.submit(workers, 1, [&](const auto& dataset, auto) {
    held.ArriveAndWait();
    return match(dataset, 0, {prediction}, 1, true);
  });
  queue.submit(workers, 1, [&](const auto& dataset, auto) {
    auto matches = match(dataset, 1, {}, 1, true);
    younger.set_value();
    return matches;
  });
  test::await_test_promise(younger, "younger matching receipt");
  CHECK(queue.full());
  CHECK(queue.pending_images() == 2);
  CHECK_THROWS_AS(queue.next_slot(), std::logic_error);
  CHECK(owner.facts().prediction_count == 0);
  held.Release();
  CHECK(queue.reduce_oldest() == 1);
  CHECK(owner.facts().prediction_count == 1);
  CHECK(queue.next_slot() == 0);
  CHECK(queue.reduce_oldest() == 1);
  CHECK_FALSE(queue.pending());
  reference.merge_matches(match(reference, 0, {prediction}, 1, true));
  reference.merge_matches(match(reference, 1, {}, 1, true));
  CHECK(reference.evaluate(1, r::EvaluationDetailRetention::Detailed) ==
        owner.evaluate(1, workers, r::EvaluationDetailRetention::Detailed));
  const auto expected = reference.take_details();
  const auto actual = owner.take_details();
  REQUIRE(actual.size() == expected.size());
  for (std::size_t index = 0; index < expected.size(); ++index) {
    const auto lhs = serial::reflected_value(actual[index]);
    const auto rhs = serial::reflected_value(expected[index]);
    REQUIRE(lhs);
    REQUIRE(rhs);
    CHECK(*lhs == *rhs);
  }
}

TEST_CASE("Evaluation rejects a whole receipt when its second image has a different positive limit",
          "[rfdetr][evaluation][receipts][gpu]") {
  const auto prediction = box(0, {8, 8, 32, 32});
  EvaluationFixture fixture({{prediction}, {prediction}});
  r::EvaluationDatasetOwner owner(*fixture.source, r::EvaluationMetricSet::BBoxAndMask);
  mmltk::common::concurrency::WorkerPool workers(2);
  r::EvaluationMatchQueue queue(owner, 1);
  const auto before = owner.facts();
  const auto metrics = owner.evaluate(10, r::EvaluationDetailRetention::Detailed);
  queue.submit(workers, 2, [&](const auto& dataset, std::size_t image) {
    return match(dataset, image, {prediction}, image + 1, true);
  });
  CHECK_THROWS_WITH(queue.reduce_oldest(),
                    "evaluation match batches use inconsistent detection limits");
  CHECK(queue.pending_images() == 0);
  CHECK(queue.next_slot() == 0);
  const auto after = owner.facts();
  CHECK(after.prediction_count == before.prediction_count);
  CHECK(after.metric_set == before.metric_set);
  CHECK(after.ground_truth_count == before.ground_truth_count);
  CHECK(after.mask_rle_pair_count == before.mask_rle_pair_count);
  CHECK(owner.evaluate(10, r::EvaluationDetailRetention::Detailed) == metrics);
  queue.submit(workers, 2, [&](const auto& dataset, std::size_t image) {
    return match(dataset, image, {prediction}, 10, true);
  });
  REQUIRE(queue.reduce_oldest() == 2);
  CHECK(owner.facts().prediction_count == 2);
  const auto accepted = owner.evaluate(10, r::EvaluationDetailRetention::Detailed);
  CHECK(accepted.bbox.ap == Approx(1.0));
  REQUIRE(accepted.mask);
  CHECK(accepted.mask->ap == Approx(1.0));
}

TEST_CASE("Evaluation joins partially admitted and failed receipts before releasing their inputs",
          "[rfdetr][evaluation][receipts][gpu]") {
  EvaluationFixture fixture(std::vector<std::vector<r::Prediction>>(1));
  r::EvaluationDatasetOwner owner(*fixture.source, r::EvaluationMetricSet::BBox);
  mmltk::common::concurrency::WorkerPool workers(2);

  struct Admission {
    int& copies;
    std::atomic<int>& finished;

    Admission(int& copy_count, std::atomic<int>& completed)
        : copies(copy_count), finished(completed) {}

    Admission(Admission&&) = default;

    Admission(const Admission& other) : copies(other.copies), finished(other.finished) {
      if (++copies == 2)
        throw std::runtime_error("second admission failed");
    }

    r::EvaluationDatasetOwner::ImageMatches operator()(const r::EvaluationDatasetOwner&,
                                                       std::size_t) const {
      ++finished;
      throw std::runtime_error("sibling task failed");
    }
  };

  int copies = 0;
  std::atomic<int> finished = 0;
  test::TestGate sibling("matching sibling during cancellation");
  std::promise<void> failure;
  r::EvaluationMatchQueue queue(owner, 1);
  r::EvaluationMatchQueue::Match task = Admission(copies, finished);
  CHECK_THROWS_WITH(queue.submit(workers, 3, task), "second admission failed");
  CHECK(finished.load() == 1);
  CHECK(queue.pending() == 0);
  CHECK(queue.pending_images() == 0);
  CHECK(queue.next_slot() == 0);
  for (std::size_t first : {0U, 1U, 2U}) {
    finished = 0;
    auto borrow = std::make_shared<int>(0);
    std::weak_ptr<int> lifetime = borrow;
    queue.submit(
        workers, 3,
        [&, borrow](const auto&, std::size_t image) -> r::EvaluationDatasetOwner::ImageMatches {
          ++finished;
          if (image == first)
            throw std::runtime_error("first image");
          if (image > first)
            throw std::runtime_error("later image");
          return {};
        });
    borrow.reset();
    CHECK_THROWS_WITH(queue.reduce_oldest(), "first image");
    CHECK(finished.load() == 3);
    CHECK(lifetime.expired());
    CHECK(queue.pending_images() == 0);
    CHECK(owner.facts().prediction_count == 0);
  }
  queue.submit(workers, 2, [&](const auto& dataset, std::size_t image) {
    if (!image) {
      failure.set_value();
      throw std::runtime_error("cancelled image");
    }
    sibling.ArriveAndWait();
    return match(dataset, 0, {box(0, {1, 1, 3, 3})}, 1);
  });
  test::AwaitedTestGate running(sibling, std::chrono::seconds(20));
  test::await_test_promise(failure, "cancelled match");
  auto cancelled = test::launch_async([&] { queue.cancel(); });
  CHECK(sibling.StatusBeforeRelease(cancelled) != std::future_status::ready);
  cancelled.get();
  CHECK(queue.pending_images() == 0);
  CHECK(owner.facts().prediction_count == 0);
}

TEST_CASE("evaluation uses the 101-point envelope and all ten inclusive IoU thresholds",
          kEvaluationTags) {
  EvaluationFixture fixture({{box(0, {0, 0, 32, 32}), box(0, {64, 64, 96, 96})}});
  r::EvaluationDatasetOwner owner(*fixture.source, r::EvaluationMetricSet::BBox);
  owner.merge_matches(match(owner, 0, {box(0, {0, 0, 32, 32})}, 100));
  CHECK(owner.evaluate(100, r::EvaluationDetailRetention::Detailed).bbox.ap ==
        Approx(51.0 / 101.0));
  owner.clear_predictions();
  owner.merge_matches(
      match(owner, 0, {box(0, {96, 96, 128, 128}, 1.0F), box(0, {0, 0, 32, 32}, 0.9F)}, 100));
  CHECK(owner.evaluate(100, r::EvaluationDetailRetention::Detailed).bbox.ap ==
        Approx(51.0 / 202.0));
  owner.clear_predictions();
  owner.merge_matches(match(owner, 0, {box(0, {0, 0, 16, 32})}, 100));
  CHECK(owner.evaluate(100, r::EvaluationDetailRetention::Detailed).bbox.ap ==
        Approx(51.0 / 1010.0));
  auto details = owner.take_details();
  const auto& curve = row(details, r::EvaluationArea::All, 0U);
  CHECK(curve.average_precision[0] == Approx(51.0 / 101.0));
  CHECK(curve.average_precision[1] == 0.0);
  CHECK(curve.precision_curve[0][50] == 1.0);
  CHECK(curve.precision_curve[0][51] == 0.0);
}

TEST_CASE("evaluation shares candidates but keeps independent area ignores and score-prefix caps",
          kEvaluationTags) {
  EvaluationFixture fixture(
      {{box(0, {0, 0, 32, 32}), box(0, {0, 0, 40, 40}), box(5, {64, 64, 96, 96})}});
  r::EvaluationDatasetOwner owner(*fixture.source, r::EvaluationMetricSet::BBox);
  auto matches = match(
      owner, 0,
      {box(0, {90, 0, 120, 30}, .1F), box(0, {0, 0, 40, 40}, .9F), box(5, {64, 64, 96, 96}, .8F)},
      1);
  REQUIRE(matches.bbox.size() == 2U);  // Per-category cap, after ordering.
  CHECK(matches.bbox[0].prediction_ordinal == 1U);
  CHECK((matches.bbox[0].area_matched_bits[1] & 7U) == 7U);
  CHECK((matches.bbox[0].area_ignored_bits[1] & 7U) == 0U);
  CHECK((matches.bbox[0].area_ignored_bits[1] & 8U) != 0U);
  owner.merge_matches(std::move(matches));
  const auto summary = owner.evaluate(1, r::EvaluationDetailRetention::Detailed);
  REQUIRE(summary.bbox.average_recall[0]);
  CHECK(*summary.bbox.average_recall[0] == Approx(.75));
  auto details = owner.take_details();
  CHECK(row(details, r::EvaluationArea::All, 5U).average_precision[0] == Approx(1.0));
}

TEST_CASE("evaluation preserves COCO GT ties and upstream float64 confidence boundaries",
          kEvaluationTags) {
  EvaluationFixture fixture({{box(0, {0, 0, 20, 20}), box(0, {10, 0, 30, 20})}});
  r::EvaluationDatasetOwner owner(*fixture.source, r::EvaluationMetricSet::BBox);
  owner.merge_matches(
      match(owner, 0, {box(0, {5, 0, 25, 20}, .9F), box(0, {0, 0, 20, 20}, .8F)}, 10));
  auto summary = owner.evaluate(10, r::EvaluationDetailRetention::Detailed);
  CHECK(summary.bbox.confidence.recall == Approx(1.0));
  for (const auto [score, threshold] : std::array<std::pair<float, double>, 4>{
         {{.60F, .61}, {.58F, .58}, {.5F, .51}, {0.0F, .01}}}) {
    owner.clear_predictions();
    owner.merge_matches(match(
        owner, 0,
        {box(0, {0, 0, 20, 20}, 1.0F), box(0, {10, 0, 30, 20}, 1.0F), box(0, {0, 0, 20, 20}, score),
         box(0, {0, 0, 20, 20}, std::numeric_limits<float>::quiet_NaN())},
        10));
    summary = owner.evaluate(10, r::EvaluationDetailRetention::Detailed);
    CHECK(summary.bbox.confidence_threshold == Approx(threshold));
    CHECK(summary.bbox.confidence.f1 == Approx(1.0));
  }
}

TEST_CASE("evaluation macro F1 averages per-class F1 rather than pooled counts", kEvaluationTags) {
  EvaluationFixture fixture({{box(0, {0, 0, 20, 20}), box(5, {32, 0, 52, 20}),
                              box(5, {64, 0, 84, 20}), box(5, {96, 0, 116, 20})}});
  r::EvaluationDatasetOwner owner(*fixture.source, r::EvaluationMetricSet::BBox);
  owner.merge_matches(match(
      owner, 0, {box(0, {0, 0, 20, 20}), box(5, {32, 0, 52, 20}), box(5, {32, 0, 52, 20})}, 10));
  const auto summary = owner.evaluate(10, r::EvaluationDetailRetention::Detailed);
  CHECK(summary.bbox.confidence_threshold == 0.0);
  CHECK(summary.bbox.confidence.precision == Approx(.75));
  CHECK(summary.bbox.confidence.recall == Approx(2.0 / 3.0));
  CHECK(summary.bbox.confidence.f1 == Approx(.7));
}

TEST_CASE("evaluation areas use original geometry and preserve the inclusive 96 squared boundary",
          kEvaluationTags) {
  EvaluationFixture fixture({{box(0, {0, 0, 96, 96})}}, 64);
  r::EvaluationDatasetOwner owner(*fixture.source, r::EvaluationMetricSet::BBox);
  owner.merge_matches(match(owner, 0, {box(0, {0, 0, 48, 48})}, 10));
  // CLEANUP-IGNORE: Physical-slot eligibility and original-area boundaries independently assert expected AP before different mask and area checks.
  const auto summary = owner.evaluate(10, r::EvaluationDetailRetention::Detailed);
  CHECK(summary.bbox.ap == Approx(1.0));
  CHECK_FALSE(summary.bbox.area_ap[0]);
  REQUIRE(summary.bbox.area_ap[1]);
  CHECK(*summary.bbox.area_ap[1] == Approx(1.0));
  REQUIRE(summary.bbox.area_ap[2]);
  CHECK(*summary.bbox.area_ap[2] == Approx(1.0));
  CHECK_THROWS_AS(fixture.source->geometry(1U), std::out_of_range);
  CHECK_THROWS_AS(match(owner, 1, {}, 10), std::out_of_range);
  CHECK_THROWS_AS(owner.evaluate(0U, r::EvaluationDetailRetention::Detailed),
                  std::invalid_argument);
}

TEST_CASE("evaluation recall caps share the largest per-image ordered matching", kEvaluationTags) {
  std::vector<r::Prediction> predictions;
  for (int index = 0; index < 12; ++index) {
    const float x = static_cast<float>(index % 6) * 20.0F;
    const float y = static_cast<float>(index / 6) * 20.0F;
    predictions.push_back(box(0, {x, y, x + 10.0F, y + 10.0F}));
  }
  EvaluationFixture fixture({predictions});
  r::EvaluationDatasetOwner owner(*fixture.source, r::EvaluationMetricSet::BBox);
  owner.merge_matches(match(owner, 0, predictions, 12));
  const auto summary = owner.evaluate(12, r::EvaluationDetailRetention::Detailed);
  CHECK(summary.bbox.ap == Approx(1.0));
  CHECK(summary.bbox.detection_limits == std::array<std::uint32_t, 3>{1U, 10U, 12U});
  REQUIRE(summary.bbox.average_recall[0]);
  CHECK(*summary.bbox.average_recall[0] == Approx(1.0 / 12.0));
  REQUIRE(summary.bbox.average_recall[1]);
  CHECK(*summary.bbox.average_recall[1] == Approx(10.0 / 12.0));
  REQUIRE(summary.bbox.average_recall[2]);
  CHECK(*summary.bbox.average_recall[2] == Approx(1.0));
}

TEST_CASE("compact and detailed evaluation share all summary values and retain one ordered catalog",
          kEvaluationTags) {
  EvaluationFixture fixture({{box(0, {0, 0, 32, 32}), box(5, {32, 32, 96, 96})}, {}});
  r::EvaluationDatasetOwner owner(*fixture.source, r::EvaluationMetricSet::BBoxAndMask);
  const auto catalog = owner.class_catalog();
  auto names = std::vector<std::string>(catalog->names().rbegin(), catalog->names().rend());
  auto selected = std::make_shared<const data::catalog::ClassCatalog>(names);
  const auto permutation = selected->permutation_to(*catalog);
  CHECK(permutation.front() == catalog->size() - 1U);
  CHECK(permutation.back() == 0U);
  auto predictions = std::vector{box(static_cast<int>(permutation.back()), {0, 0, 32, 32}, .9F),
                                 box(static_cast<int>(permutation.front()), {32, 32, 96, 96}, .7F),
                                 box(0, {0, 0, 32, 32}, .7F)};
  owner.merge_matches(match(owner, 0, predictions, 10U, true));
  // Input replacement and source destruction do not relabel the evaluated run.
  selected =
      std::make_shared<const data::catalog::ClassCatalog>(std::vector<std::string>{"later input"});
  fixture.source.reset();
  CHECK(owner.class_catalog() == catalog);
  CHECK(owner.class_catalog()->names().front() == names.back());
  r::EvaluationDatasetOwner copied(owner);
  CHECK(copied.class_catalog() == catalog);
  for (const auto limit : {2U, 1U, 0U}) {
    owner.limit_images(limit);
    const auto compact = owner.evaluate(10U, r::EvaluationDetailRetention::CompactOnly);
    CHECK(owner.take_details().empty());
    const auto detailed = owner.evaluate(10U, r::EvaluationDetailRetention::Detailed);
    const auto compact_wire = serial::reflected_value(compact);
    const auto detailed_wire = serial::reflected_value(detailed);
    REQUIRE(compact_wire);
    REQUIRE(detailed_wire);
    CHECK(*compact_wire == *detailed_wire);
    const auto rows = owner.take_details();
    REQUIRE(rows.size() == (catalog->size() + 1U) * r::kEvaluationAreaCount * 2U);
    const auto& aggregate = row(rows, r::EvaluationArea::All, std::nullopt);
    CHECK_FALSE(aggregate.category_name);
    CHECK(aggregate.available == (limit != 0U));
    for (const auto& detail : rows)
      CHECK_FALSE(detail.category_name);  // Names are projected only on page copies.
  }
  CHECK(copied.image_ids() == std::vector<int>{1, 2});
  CHECK(copied.evaluate(10U, r::EvaluationDetailRetention::CompactOnly).bbox.available);
}

TEST_CASE("evaluation axes exactly preserve thresholds and curve extents", "[rfdetr][evaluation]") {
  constexpr std::array<double, 10> expected_iou{0.50, 0.55, 0.60, 0.65, 0.70,
                                                0.75, 0.80, 0.85, 0.90, 0.95};
  STATIC_REQUIRE(r::EvaluationAxisCatalog::valid());
  CHECK(r::kEvaluationAxes.iou == expected_iou);
  const r::EvaluationMetricDetail detail;
  CHECK(detail.average_precision.size() == r::kEvaluationAxes.iou.size());
  CHECK(detail.average_recall[0].size() == r::kEvaluationAxes.iou.size());
  CHECK(detail.precision_curve.size() == r::kEvaluationAxes.iou.size());
  CHECK(detail.precision_curve[0].size() == r::kEvaluationAxes.recall.size());
  for (std::size_t index = 0U; index < r::kEvaluationAxes.recall.size(); ++index) {
    CHECK(r::kEvaluationAxes.recall[index] == static_cast<double>(index) * 0.01);
    CHECK(r::kEvaluationAxes.confidence[index] == static_cast<double>(index) * 0.01);
  }
}

TEST_CASE("each native double IoU threshold is inclusive at its exact rational boundary",
          kEvaluationTags) {
  EvaluationFixture fixture({{box(0, {0, 0, 20, 20})}});
  r::EvaluationDatasetOwner owner(*fixture.source, r::EvaluationMetricSet::BBox);
  for (std::size_t index = 0U; index < r::kEvaluationIouCount; ++index) {
    const auto matches = match(owner, 0, {box(0, {0, 0, static_cast<float>(10U + index), 20})}, 1U);
    REQUIRE(matches.bbox.size() == 1U);
    CHECK(matches.bbox.front().area_matched_bits[0] ==
          static_cast<std::uint16_t>((1U << (index + 1U)) - 1U));
  }
}

TEST_CASE("COCO crowds repeat ignore matches while ordinary annotations retain priority",
          kEvaluationTags) {
  const auto crowd = box(0, {0, 0, 128, 128});
  const auto ordinary = box(0, {10, 10, 30, 30});
  EvaluationFixture fixture(
      {{crowd, ordinary, box(1, {0, 0, 128, 128})}}, 128,
      {{{{"iscrowd", true}}, {{"ignore", true}}, {{"iscrowd", true}, {"ignore", false}}}});
  r::EvaluationDatasetOwner owner(*fixture.source, r::EvaluationMetricSet::BBoxAndMask);
  CHECK(fixture.source->annotations(0).labels[1].raw_ignore());
  const auto prediction = box(0, {10, 10, 28, 30}, .9F);
  auto matches =
      match(owner, 0, {prediction, prediction, prediction, box(1, {4, 4, 8, 8})}, 10, true);
  REQUIRE(matches.bbox.size() == 4U);
  REQUIRE(matches.mask);
  for (const auto* records : {&matches.bbox, &*matches.mask}) {
    // Ordinary IoU=.9 takes precedence over crowd overlap=1 through .9;
    // the crowd absorbs the .95 threshold and every subsequent detection.
    CHECK((*records)[0].area_matched_bits[0] == 1023U);
    CHECK((*records)[0].area_ignored_bits[0] == 512U);
    CHECK((*records)[1].area_ignored_bits[0] == 1023U);
    CHECK((*records)[2].area_ignored_bits[0] == 1023U);
    CHECK((*records)[3].area_ignored_bits[0] == 1023U);
  }
  owner.merge_matches(std::move(matches));
  const auto summary = owner.evaluate(10, r::EvaluationDetailRetention::Detailed);
  CHECK(summary.bbox.ap == Approx(.9));
  CHECK(summary.mask->ap == Approx(.9));
  const auto details = owner.take_details();
  CHECK(row(details, r::EvaluationArea::All, 0U).ground_truth_count == 1U);
  CHECK_FALSE(row(details, r::EvaluationArea::All, 1U).available);
  CHECK_FALSE(row(details, r::EvaluationArea::All, 1U, r::EvaluationMetricKind::Mask).available);
}

TEST_CASE("evaluation retains duplicate fractional boxes and declared source area",
          kEvaluationTags) {
  const auto annotation = box(0, {10.25F, 11.5F, 20.75F, 22.25F});
  EvaluationFixture fixture({{annotation, annotation}}, 64,
                            {{{{"area", 9216.0}}, {{"area", 9216.0}}}});
  r::EvaluationDatasetOwner owner(*fixture.source, r::EvaluationMetricSet::BBoxAndMask);
  CHECK(owner.facts().ground_truth_count == 2U);
  auto prediction = annotation;
  for (auto& coordinate : prediction.bbox_xyxy)
    coordinate *= .5F;
  // Use the compiled categorical mask so this case isolates stored area.
  prediction.mask = {};
  prediction.mask.width = prediction.mask.height = 64;
  const auto compiled_annotations = fixture.source->annotations(0);
  const auto& packed = compiled_annotations.labels[0];
  const auto* runs = compiled_annotations.instance_rle(packed).data();
  for (std::size_t i = 0; i < packed.mask_rle_pairs; ++i) {
    prediction.mask.runs.emplace_back(runs[i].start, runs[i].length);
    prediction.mask.area += runs[i].length;
  }
  owner.merge_matches(match(owner, 0, {prediction, prediction}, 10, true));
  // CLEANUP-IGNORE: Duplicate geometry and known-empty masks independently assert their own expected box AP before distinct mask availability checks.
  const auto summary = owner.evaluate(10, r::EvaluationDetailRetention::Detailed);
  CHECK(summary.bbox.ap == Approx(1));
  CHECK(summary.mask->ap == Approx(1));
  const auto details = owner.take_details();
  for (const auto kind : {r::EvaluationMetricKind::Box, r::EvaluationMetricKind::Mask}) {
    CHECK_FALSE(row(details, r::EvaluationArea::Small, 0U, kind).available);
    CHECK(row(details, r::EvaluationArea::Medium, 0U, kind).ground_truth_count == 2U);
    CHECK(row(details, r::EvaluationArea::Large, 0U, kind).ground_truth_count == 2U);
  }
}

TEST_CASE(
    "known empty evaluation masks remain positive annotations and missing masks fail admission",
    kEvaluationTags) {
  auto annotation = box(0, {1.25F, 2.5F, 7.75F, 8.5F});
  annotation.mask.runs.clear();
  annotation.mask.area = 0;
  EvaluationFixture fixture({{annotation}});
  r::EvaluationDatasetOwner owner(*fixture.source, r::EvaluationMetricSet::BBoxAndMask);
  CHECK(owner.facts().mask_rle_pair_count == 0U);
  CHECK(r::resolve_evaluation_metric_set(*fixture.source, true) ==
        r::EvaluationMetricSet::BBoxAndMask);
  owner.merge_matches(match(owner, 0, {annotation}, 10, true));
  // CLEANUP-IGNORE: Duplicate geometry and known-empty masks independently assert their own expected box AP before distinct mask availability checks.
  const auto summary = owner.evaluate(10, r::EvaluationDetailRetention::Detailed);
  CHECK(summary.bbox.ap == Approx(1));
  REQUIRE(summary.mask);
  CHECK(summary.mask->available);
  CHECK(summary.mask->ap == 0);
  annotation.has_mask = false;
  EvaluationFixture missing({{annotation}});
  CHECK(r::resolve_evaluation_metric_set(*missing.source, true) == r::EvaluationMetricSet::BBox);
  CHECK_THROWS_AS(r::EvaluationDatasetOwner(*missing.source, r::EvaluationMetricSet::BBoxAndMask),
                  std::runtime_error);
}

TEST_CASE("COCO maxDets applies independently to each category", kEvaluationTags) {
  const auto first = box(0, {0, 0, 32, 32}, .9F);
  const auto second = box(1, {64, 64, 96, 96}, .8F);
  EvaluationFixture fixture({{first, second}});
  r::EvaluationDatasetOwner owner(*fixture.source, r::EvaluationMetricSet::BBox);
  owner.merge_matches(match(owner, 0, {first, second}, 1));
  CHECK(owner.evaluate(1, r::EvaluationDetailRetention::Detailed).bbox.ap == Approx(1.0));
  CHECK(r::resolve_evaluation_max_dets(0) == 500);
  CHECK(r::resolve_evaluation_max_dets(1) == 1);
}

TEST_CASE("packed mask words preserve scalar runs and exception-time state",
          "[rfdetr][evaluation]") {
  r::EncodedMask scalar, packed;
  for (const auto width : {0U, 1U, 7U, 8U, 9U, 63U, 64U, 65U, 127U}) {
    for (const auto height : {0U, 1U, 3U}) {
      const auto pixels = width * height;
      for (unsigned pattern = 0U; pattern < 6U; ++pattern) {
        const auto value = [=](std::uint32_t pixel) {
          switch (pattern) {
            case 0U:
              return false;
            case 1U:
              return true;
            case 2U:
              return pixel % 2U == 0U;
            case 3U:
              return pixel == pixels / 2U;
            case 4U:
              return pixel >= 6U && pixel < 130U;
            default:
              return (pixel / 17U) % 2U != 0U;
          }
        };
        // Deliberately unaligned start and nonzero padding bits in the final byte.
        std::vector<std::uint8_t> bytes(1U + (pixels + 7U) / 8U, 255U);
        for (std::uint32_t pixel = 0U; pixel < pixels; ++pixel)
          if (!value(pixel))
            bytes[1U + pixel / 8U] &= static_cast<std::uint8_t>(~(1U << (pixel % 8U)));
        for (const auto allowance : {0U, 1U, 2U, 31U, 512U}) {
          CAPTURE(width, height, pattern, allowance);
          const auto encode = [](auto&& operation) {
            try {
              operation();
            } catch (const std::invalid_argument& error) {
              return std::string(error.what());
            }
            return std::string{};
          };
          const auto scalar_error =
              encode([&] { r::encode_mask_values_into(height, width, scalar, value, allowance); });
          const auto packed_error = encode([&] {
            r::encode_mask_from_packed_data_into(bytes.data() + 1U, height, width, packed,
                                                 allowance);
          });
          CHECK(packed_error == scalar_error);
          CHECK(packed.height == scalar.height);
          CHECK(packed.width == scalar.width);
          CHECK(packed.area == scalar.area);
          CHECK(packed.runs == scalar.runs);
          CHECK(packed.runs.capacity() == scalar.runs.capacity());
        }
      }
    }
  }
  CHECK_THROWS_AS(r::encode_mask_from_packed_data_into(nullptr, 65536U, 65536U, packed, 0U),
                  std::invalid_argument);
  CHECK(packed.height == 65536U);
  CHECK(packed.width == 65536U);
  CHECK(packed.area == 0U);
  CHECK(packed.runs.empty());
  std::size_t remaining = 3U;
  const std::array<std::uint8_t, 3U> masks{0x05U, 0x00U, 0xffU};
  for (const auto byte : masks) {
    r::encode_mask_from_packed_data_into(&byte, 1U, 7U, packed, remaining);
    remaining -= packed.runs.size();
  }
  CHECK(remaining == 0U);
  CHECK_THROWS_AS(r::encode_mask_from_packed_data_into(masks.data(), 1U, 7U, packed, remaining),
                  std::invalid_argument);
  CHECK(packed.area == 1U);
  CHECK(packed.runs.empty());
}

TEST_CASE("evaluation retained prefixes preserve score bits records and metrics", kEvaluationTags) {
  const auto ordinary = box(0, {0, 0, 32, 32});
  EvaluationFixture fixture(
      {{ordinary, ordinary, box(0, {0, 0, 128, 128})}}, 128,
      {{{{"area", 1024.0}}, {{"area", 9216.0}, {"ignore", true}}, {{"iscrowd", true}}}});
  const std::array scores{0.0F,
                          -0.0F,
                          1.0F,
                          std::numeric_limits<float>::quiet_NaN(),
                          std::numeric_limits<float>::infinity(),
                          1.0F,
                          -std::numeric_limits<float>::infinity(),
                          std::numeric_limits<float>::quiet_NaN()};
  const std::array<std::uint32_t, 8U> order{4U, 2U, 5U, 0U, 1U, 6U, 3U, 7U};
  std::vector<r::Prediction> predictions;
  for (std::size_t index = 0U; index < scores.size(); ++index)
    predictions.push_back(box(0, {0, 0, index % 2U == 0U ? 32.0F : 24.0F, 32}, scores[index]));
  r::EvaluationDatasetOwner full(*fixture.source, r::EvaluationMetricSet::BBoxAndMask);
  const auto full_matches = match(full, 0, predictions, predictions.size(), true);
  REQUIRE(full_matches.mask);
  for (const auto cap : {1U, 3U, 8U, 12U}) {
    CAPTURE(cap);
    r::EvaluationDatasetOwner owner(*fixture.source, r::EvaluationMetricSet::BBoxAndMask);
    auto matches = match(owner, 0, predictions, cap, true);
    const auto count = std::min<std::size_t>(cap, predictions.size());
    REQUIRE(matches.bbox.size() == count);
    REQUIRE(matches.mask);
    REQUIRE(matches.mask->size() == count);
    CHECK(matches.bbox_iou_candidate_count == count * 3U);
    CHECK(matches.mask_iou_candidate_count == count * 3U);
    for (const bool masks : {false, true}) {
      const auto& actual = masks ? *matches.mask : matches.bbox;
      const auto& expected = masks ? *full_matches.mask : full_matches.bbox;
      for (std::size_t index = 0U; index < count; ++index) {
        CHECK(actual[index].prediction_ordinal == order[index]);
        CHECK(std::bit_cast<std::uint32_t>(actual[index].score) ==
              std::bit_cast<std::uint32_t>(scores[order[index]]));
        CHECK(actual[index].image_ordinal == expected[index].image_ordinal);
        CHECK(actual[index].category_index == expected[index].category_index);
        CHECK(actual[index].category_rank == expected[index].category_rank);
        CHECK(actual[index].area_matched_bits == expected[index].area_matched_bits);
        CHECK(actual[index].area_ignored_bits == expected[index].area_ignored_bits);
      }
    }
    std::vector<r::Prediction> prefix;
    for (std::size_t index = 0U; index < count; ++index)
      prefix.push_back(predictions[order[index]]);
    r::EvaluationDatasetOwner oracle(*fixture.source, r::EvaluationMetricSet::BBoxAndMask);
    oracle.merge_matches(match(oracle, 0, prefix, cap, true));
    owner.merge_matches(std::move(matches));
    const auto actual =
        serial::reflected_value(owner.evaluate(cap, r::EvaluationDetailRetention::Detailed));
    const auto expected =
        serial::reflected_value(oracle.evaluate(cap, r::EvaluationDetailRetention::Detailed));
    REQUIRE(actual);
    REQUIRE(expected);
    CHECK(*actual == *expected);
  }
  CHECK_THROWS_AS(match(full, 0, predictions, 0U, true), std::invalid_argument);
}

TEST_CASE("OKS uses named-schema sigmas occlusion and source geometry independently of confidence",
          "[rfdetr][evaluation][keypoints]") {
  using Visibility = data::catalog::KeypointVisibility;
  std::array<data::PackedKeypoint, 3> target{{{10, 20, Visibility::Visible},
                                              {20, 30, Visibility::Occluded},
                                              {0, 0, Visibility::Unannotated}}};
  std::array<float, 6> predictions{10, 20, 20, 30, 10000, 10000};
  const std::array<double, 3> sigmas{.1, .2, .3};
  r::KeypointPredictionView view{predictions.data(), 6, 3};
  CHECK(r::keypoint_oks(view, 0, target, sigmas, {0, 0, 40, 40}, 1600, {1, 1}) == Approx(1));
  predictions[2] += 10;
  CHECK(r::keypoint_oks(view, 0, target, sigmas, {0, 0, 40, 40}, 1600, {2, 1}) ==
        Approx((1 + std::exp(-400. / (.16 * 1600 * 2))) / 2));
  for (auto& point : target)
    point.visibility = Visibility::Unannotated;
  predictions = {0, 0, 80, 80, -40, -40};
  CHECK(r::keypoint_oks(view, 0, target, sigmas, {0, 0, 40, 40}, 1600, {1, 1}) == Approx(1));
  REQUIRE_THROWS(r::keypoint_oks(view, r::kMaximumPredictionCandidates, target, sigmas,
                                 {0, 0, 40, 40}, 1600, {1, 1}));
  view.prediction_stride = 5;
  REQUIRE_THROWS(r::keypoint_oks(view, 0, target, sigmas, {0, 0, 40, 40}, 1600, {1, 1}));
  view.prediction_stride = 6;
  view.joint_capacity = 2;
  REQUIRE_THROWS(r::keypoint_oks(view, 0, target, sigmas, {0, 0, 40, 40}, 1600, {1, 1}));
}

TEST_CASE(
    "Native keypoint evaluation retains bbox metrics twenty detections and schema-specific area "
    "results",
    "[rfdetr][evaluation][keypoints][gpu]") {
  test::ScopedTempDir root("keypoint-evaluation");
  data::testsupport::FixtureSpec spec{root.path().string(), "train", 128, 128, 2, 0, 0};
  data::testsupport::create_keypoint_dataset(spec);
  const auto dataset = data::testsupport::compile_fixture_source(spec);
  REQUIRE(r::resolve_evaluation_metric_set(dataset, false, true) ==
          r::EvaluationMetricSet::BBoxAndKeypoint);
  r::EvaluationDatasetOwner owner(dataset, r::EvaluationMetricSet::BBoxAndKeypoint);
  const auto annotations = dataset.annotations(1);
  const std::size_t capacity = dataset.class_catalog()->keypoints(0).names.size();
  const auto stride =
      static_cast<std::ptrdiff_t>(capacity) * r::KeypointPredictionView::joint_stride + 1;
  std::vector<float> joints(annotations.labels.size() * stride, -10000.F);
  std::vector<float> scores(annotations.labels.size(), .9F), boxes;
  std::vector<std::int64_t> labels;
  for (std::size_t index = 0; index < annotations.labels.size(); ++index) {
    const auto& label = annotations.labels[index];
    labels.push_back(label.class_id);
    boxes.insert(boxes.end(), {float(label.bbox_x1), float(label.bbox_y1), float(label.bbox_x2),
                               float(label.bbox_y2)});
    const auto source = annotations.instance_joints(index);
    for (std::size_t joint = 0; joint < source.size(); ++joint) {
      const auto offset = index * stride + joint * r::KeypointPredictionView::joint_stride;
      joints[offset] = source[joint].x;
      joints[offset + 1] = source[joint].y;
    }
  }
  const r::BBoxPredictionView boxes_view{2, scores.data(), labels.data(), boxes.data(),
                                         scores.size()};
  const r::KeypointPredictionView joint_view{joints.data(), stride, capacity};
  auto matches = owner.match_predictions(1, boxes_view, {}, 1, {}, joint_view);
  REQUIRE(matches.keypoint);
  CHECK(matches.keypoint->size() == 2);
  owner.merge_matches(std::move(matches));
  const auto summary = owner.evaluate(1, r::EvaluationDetailRetention::Detailed);
  CHECK(summary.bbox.ap == Approx(1));
  REQUIRE(summary.keypoint);
  CHECK(summary.keypoint->ap == Approx(1));
  CHECK((summary.keypoint->detection_limits == std::array<std::uint32_t, 3>{20, 20, 20}));
  CHECK_FALSE(summary.keypoint->area_ap[0]);
  REQUIRE(summary.keypoint->area_ap[2]);
  CHECK(*summary.keypoint->area_ap[2] == Approx(1));
  const auto details = owner.take_details();
  CHECK_FALSE(
      row(details, r::EvaluationArea::All, 2U, r::EvaluationMetricKind::Keypoint).available);
  CHECK(row(details, r::EvaluationArea::Large, 0U, r::EvaluationMetricKind::Keypoint).available);
  auto copy = owner;
  copy.clear_predictions();
  auto empty_joints = joint_view;
  empty_joints.data = nullptr;
  auto empty_matches = copy.match_predictions(1, {.image_id = 2}, {}, 1, {}, empty_joints);
  CHECK(empty_matches.bbox.empty());
  REQUIRE(empty_matches.keypoint);
  CHECK(empty_matches.keypoint->empty());
  CHECK(empty_matches.prediction_count == 0);
  copy.merge_matches(std::move(empty_matches));
  CHECK(copy.evaluate(1, r::EvaluationDetailRetention::CompactOnly).keypoint->ap == 0);
  CHECK(owner.evaluate(1, r::EvaluationDetailRetention::CompactOnly).keypoint->ap == Approx(1));
  REQUIRE_THROWS(owner.match_predictions(1, boxes_view, {}, 1, {}, empty_joints));
  empty_joints.prediction_stride = 0;
  REQUIRE_THROWS(copy.match_predictions(1, {.image_id = 2}, {}, 1, {}, empty_joints));
  REQUIRE_THROWS(owner.match_predictions(1, boxes_view, {}, 1));
  owner.limit_images(1);
  CHECK_FALSE(owner.evaluate(1, r::EvaluationDetailRetention::CompactOnly).keypoint->available);
}

TEST_CASE(
    "Keypoint matching retains crowd missing-joint ignores area filters and the twenty-result "
    "prefix",
    "[rfdetr][evaluation][keypoints][gpu]") {
  const test::ScopedTempDir root("keypoint-match-rules");
  const data::testsupport::FixtureSpec spec{root.path().string(), "train", 128, 128, 2, 0, 0};
  data::testsupport::create_keypoint_dataset(spec);
  {
    std::ofstream output(std::filesystem::path(data::testsupport::dataset_dir(spec)) / spec.split /
                         "000002.jsonl");
    output
        << R"({"class":"marker","bbox_xyxy":[20,20,60,60],"area":1600,"ignore":true,"keypoints":[20,20,2,40,40,1]})"
        << '\n';
    output
        << R"({"class":"marker","bbox_xyxy":[90,90,120,120],"area":900,"iscrowd":true,"keypoints":[100,100,2,110,110,2]})"
        << '\n';
    output << R"({"class":"marker","bbox_xyxy":[0,0,8,8],"area":64,"keypoints":[0,0,0,0,0,0]})"
           << '\n';
  }
  const auto dataset = data::testsupport::compile_fixture_source(spec);
  r::EvaluationDatasetOwner owner(dataset, r::EvaluationMetricSet::BBoxAndKeypoint);
  std::vector<float> joints(30 * 4);
  const auto set_joints = [&](std::size_t prediction, float first, float second) {
    std::ranges::copy(std::array{first, first, second, second}, joints.begin() + prediction * 4);
  };
  std::vector<float> scores(30), boxes(30 * 4);
  std::vector<std::int64_t> labels(30, 1);
  for (std::size_t prediction = 0; prediction < 30; ++prediction) {
    scores[prediction] = 1.F - static_cast<float>(prediction) / 32;
    set_joints(prediction, 80, 90);
  }
  set_joints(1, 20, 40);
  set_joints(2, 100, 110);
  set_joints(3, 100, 110);
  set_joints(4, 3, 4);
  const r::KeypointPredictionView joint_view{joints.data(), 4, 2};
  auto matches = owner.match_predictions(
      1, {2, scores.data(), labels.data(), boxes.data(), scores.size()}, {}, 1, {}, joint_view);
  REQUIRE(matches.keypoint);
  REQUIRE(matches.keypoint->size() == 20);
  REQUIRE(matches.bbox.size() == 1);
  CHECK(matches.bbox.front().prediction_ordinal == 0);
  for (std::size_t index = 0; index < matches.keypoint->size(); ++index) {
    CHECK(matches.keypoint->at(index).prediction_ordinal == index);
    CHECK(matches.keypoint->at(index).category_rank == index);
  }
  for (const std::size_t bbox_cap : {7U, 30U}) {
    const auto capped =
        owner.match_predictions(1, {2, scores.data(), labels.data(), boxes.data(), scores.size()},
                                {}, bbox_cap, {}, joint_view);
    REQUIRE(capped.keypoint);
    REQUIRE(capped.keypoint->size() == 20);
    CHECK(capped.bbox.size() == bbox_cap);
    for (std::size_t index = 0; index < capped.keypoint->size(); ++index)
      CHECK(capped.keypoint->at(index).prediction_ordinal == index);
  }
  CHECK(matches.keypoint->at(0).area_matched_bits[0] == 0);
  CHECK(matches.keypoint->at(1).area_matched_bits[0] == 1023);
  for (const std::size_t index : {2U, 3U, 4U})
    CHECK(matches.keypoint->at(index).area_ignored_bits[0] == 1023);
  owner.merge_matches(std::move(matches));
  const auto summary = owner.evaluate(1, r::EvaluationDetailRetention::Detailed);
  REQUIRE(summary.keypoint);
  CHECK(summary.keypoint->ap == Approx(.5));
  CHECK_FALSE(summary.keypoint->area_ap[0]);
  REQUIRE(summary.keypoint->area_ap[1]);
  CHECK(*summary.keypoint->area_ap[1] == Approx(1));
  CHECK_FALSE(summary.keypoint->area_ap[2]);
}

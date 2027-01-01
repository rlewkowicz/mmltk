#include "backend/ml/torch/tests/catch_support.h"
#include "distributed/distributed_launch.h"
#include "training_partition.h"
#include "training_observation.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "backend/data/image_decoder.h"
#include "backend/data/sample_geometry.h"
#include "common/io/file_memory.h"
#include "checkpoint/detail/training_session_checkpoint.h"
#include "backend/data/compiler/dataset_compiler.h"
#include "backend/data/compiler/directory_assets.h"
#include "backend/data/compiled/compiled_dataset.h"
#include "backend/data/compiled/compiled_file_utils.h"
#include "common/io/staging_directory.h"
#include "backend/data/loading/data_loading_options.h"
#include "backend/data/loading/dataset_loader.h"
#include "backend/data/loading/compiled_source_reader.h"
#include "input/detail/training_data_plan.h"
#include "optimization/training_epoch_policy.h"
#include "backend/data/tests/test_fixture.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "backend/models/rfdetr/contract/execution_plan.h"
#include "backend/models/rfdetr/contract/training_metrics.h"
#include "backend/models/rfdetr/contract/training_supervision.h"
#include "common/io/file_digest.h"
#include "frameworks/reflection/reflection_metadata.h"
#include "test_support/filesystem_test_utils.hpp"
#include "pch_json.h"
#include "pch_std.h"

namespace {
namespace fs = std::filesystem;
namespace data = mmltk::backend::data;
namespace io = mmltk::common::io;
namespace r = mmltk::backend::models::rfdetr;
namespace fixtures = r::testsupport;
namespace support = mmltk::testsupport;
using nlohmann::json;
using r::TrainingTransport;
constexpr std::array seeds{42, 1729, 65537};
constexpr int epochs = 20;
constexpr int batch_size = 30;
constexpr std::uint32_t train_size = 8192;
constexpr std::uint32_t validation_size = 2048;
constexpr double maximum_loss = .2;
using Samples = std::array<double, seeds.size()>;

double upper_loss(const Samples& losses) {
  // One-sided Student t at 95%, df=2, on three paired seed differences.
  static_assert(seeds.size() == 3);
  const double mean =
      std::accumulate(losses.begin(), losses.end(), 0.) / static_cast<double>(losses.size());
  double squared = 0;
  for (const double loss : losses) {
    if (!std::isfinite(loss))
      throw std::runtime_error("missing matched detection AP");
    squared += (loss - mean) * (loss - mean);
  }
  constexpr double t = .90 * std::sqrt(2. / (1. - .90 * .90));
  return mean + t * std::sqrt(squared / static_cast<double>(losses.size() * (losses.size() - 1)));
}

struct Admission final {
  fs::path path;
  io::FileSnapshot snapshot;
};

std::vector<fs::path> members(const fs::path& directory, data::CompiledSources& sources) {
  std::vector<fs::path> files;
  for (const auto& entry : fs::recursive_directory_iterator(directory)) {
    if (entry.is_symlink()) {
      // Format-13 split names are authenticated links to the local coordinator.
      // Keep their production admission alive through every paired trajectory.
      const auto selected = sources.select(entry.path());
      if (!selected.object())
        throw std::runtime_error("quality link is not a compiled tensor split");
    }
    if (entry.is_regular_file())
      files.push_back(entry.path());
  }
  std::ranges::sort(files);
  if (files.empty())
    throw std::runtime_error("missing quality inputs at " + directory.string());
  return files;
}

json fingerprint(const fs::path& file, std::vector<Admission>& admitted) {
  auto digest = io::try_file_digests(file, false);
  if (!digest)
    throw std::runtime_error("missing required training member " + file.string());
  admitted.push_back({file, digest->snapshot});
  return {{"path", file.string()},
          {"sha256", io::sha256_hex(digest->sha256)},
          {"bytes", digest->snapshot.bytes}};
}

void publish(const fs::path& path, const json& record) {
  const fs::path staging = path.string() + ".next";
  std::ofstream output(staging);
  output.exceptions(std::ios::failbit | std::ios::badbit);
  output << record.dump() << '\n';
  output.close();
  fs::rename(staging, path);
}

// One reproducible sample from each equal-population interval prevents
// contiguous source-generation runs from dominating a prefix. No image,
// annotation, identity or class is moved between original splits.
void select_split(const fs::path& source_split, const fs::path& stage, const std::string& split,
                  std::uint64_t ordinal, std::uint32_t size, json& categories, json& inputs,
                  std::vector<Admission>& admitted) {
  using data::directory::Asset;
  const auto population = categories.at("splits").at(split).at("total").get<std::uint64_t>();
  REQUIRE(size > 0);
  REQUIRE(size <= population);
  auto& record = inputs["selection"][split];
  record = {{"population", population}, {"sample_size", size}, {"split_ordinal", ordinal}};
  const auto target = stage / split;
  fs::create_directories(target);
  std::uint64_t background{};
  for (std::uint32_t index = 0; index < size; ++index) {
    const auto begin = population * index / size;
    const auto end = population * (index + 1) / size;
    const auto selected =
        begin + r::training_stochastic_key(42, ordinal, population, index, size) % (end - begin);
    json pair{{"source_index", selected}, {"staged_index", index}};
    for (auto asset : {Asset::Image, Asset::Annotation}) {
      const auto source =
          data::directory::asset_path(source_split, static_cast<std::uint32_t>(selected), asset);
      if (fs::is_symlink(source))
        throw std::runtime_error("quality member is not an ordinary Directory file");
      auto identity = fingerprint(source, admitted);
      const auto copy = data::directory::asset_path(target, index, asset);
      fs::copy_file(source, copy);
      if (identity.at("sha256") != io::sha256_hex(io::sha256_file(copy)))
        throw std::runtime_error("staged quality member differs");
      if (asset == Asset::Annotation) {
        std::ifstream labels(copy);
        bool empty = true;
        for (std::string line; std::getline(labels, line);) {
          if (line.empty())
            continue;
          const auto name = json::parse(line).at("class").get<std::string>();
          auto& count = record["source_boxes"][name];
          count = (count.is_null() ? 0ULL : count.get<std::uint64_t>()) + 1;
          empty = false;
        }
        if (!labels.eof())
          throw std::runtime_error("cannot read protected annotations");
        background += empty;
      }
      pair[asset == Asset::Image ? "image" : "annotation"] = std::move(identity);
    }
    record["members"].push_back(std::move(pair));
  }
  record["source_background"] = background;
  categories["splits"][split] = {
    {"total", size}, {"background", background}, {"annotated", size - background}};
}

void count_compiled(const data::CompilerConfig& config, const data::DatasetCompileSplitPlan& split,
                    const json& categories, json& inputs) {
  using data::directory::Asset;
  const auto source =
      data::CompiledDataset::open(fs::path(config.output_dir) / (split.split + ".bin"));
  auto& record = inputs["selection"].at(split.split);
  const auto& selected = record.at("members");
  const auto& catalog = categories.at("classes");
  REQUIRE(source.object());
  REQUIRE(source.slot_count() == selected.size());
  REQUIRE(source.eligible_count() == split.image_count);
  REQUIRE(selected.size() == split.image_count);
  REQUIRE(static_cast<std::uint32_t>(source.header().image_width) == config.target_width);
  REQUIRE(static_cast<std::uint32_t>(source.header().image_height) == config.target_height);
  REQUIRE(static_cast<decltype(config.resize_mode)>(source.header().resize_mode) ==
          config.resize_mode);
  REQUIRE(source.class_names().size() == catalog.size());
  std::vector<std::uint64_t> boxes(catalog.size()), held_out(catalog.size());
  for (std::size_t i = 0; i < catalog.size(); ++i) {
    // The protected Directory catalog is dense, ordered and one-based.
    REQUIRE(catalog.at(i).at("id") == i + 1);
    REQUIRE(catalog.at(i).at("name") == source.class_names()[i]);
    record["ordered_classes"].push_back(source.class_names()[i]);
  }
  data::ImageDecoder decoder;
  std::uint64_t background{};
  std::set<std::uint64_t> membership;
  const auto directory = fs::path(config.source_dir) / split.split;
  for (std::uint32_t slot = 0; slot < split.image_count; ++slot) {
    const auto& member = selected.at(slot);
    CAPTURE(split.split, slot);
    REQUIRE(member.at("staged_index") == slot);
    REQUIRE(membership.insert(member.at("source_index").get<std::uint64_t>()).second);
    const auto checked = [&](Asset asset) {
      const auto staged = data::directory::asset_path(directory, slot, asset);
      const auto& identity = member.at(asset == Asset::Image ? "image" : "annotation");
      REQUIRE(identity.at("sha256") == io::sha256_hex(io::sha256_file(staged)));
      return staged;
    };
    REQUIRE(source.eligible(slot));
    const auto& entry = source.image_entry(slot);
    REQUIRE(entry.source == data::AnnotationSource::Generic);
    const auto png = io::MappedFile::open_readonly(checked(Asset::Image).string());
    const auto header =
        decoder.read_header({png.data(), png.size()}, data::ImageCodecSelection::Stb);
    REQUIRE(static_cast<std::uint32_t>(entry.original_width) == header.width);
    REQUIRE(static_cast<std::uint32_t>(entry.original_height) == header.height);
    const auto geometry = source.geometry(slot);
    const auto labels = source.image_labels(slot);
    std::ifstream annotations(checked(Asset::Annotation));
    std::uint64_t line_number{};
    std::size_t seen{};
    std::optional<std::uint64_t> image_id;
    for (std::string line; std::getline(annotations, line);) {
      ++line_number;
      if (line.empty())
        continue;
      REQUIRE(seen < labels.size());
      const auto expected = json::parse(line);
      const auto& label = labels[seen++];
      CAPTURE(line_number);
      REQUIRE(label.has_complete_source_ordinal());
      REQUIRE(static_cast<std::uint64_t>(label.source_ordinal) == line_number);
      REQUIRE(label.class_id < catalog.size());
      const auto& category = catalog.at(label.class_id);
      REQUIRE(expected.at("class") == category.at("name"));
      REQUIRE(label.has_source_category());
      REQUIRE(static_cast<std::uint64_t>(label.source_category_id) ==
              expected.value("category_id", category.at("id").get<std::uint64_t>()));
      REQUIRE(label.has_annotation_id() == expected.contains("id"));
      if (label.has_annotation_id())
        REQUIRE(static_cast<std::uint64_t>(label.annotation_id) == expected.at("id"));
      if (expected.contains("image_id")) {
        image_id = expected.at("image_id").get<std::uint64_t>();
        REQUIRE(static_cast<std::uint64_t>(entry.source_image_id) == *image_id);
      }
      const auto flag = [&](const char* name) {
        if (!expected.contains(name))
          return false;
        const auto& value = expected.at(name);
        return value.is_boolean() ? value.get<bool>() : value.get<int>() == 1;
      };
      REQUIRE(label.is_crowd() == flag("iscrowd"));
      REQUIRE(label.raw_ignore() == flag("ignore"));
      REQUIRE(label.has_mask() == expected.contains("mask_rle"));
      if (expected.contains("area"))
        REQUIRE(static_cast<double>(label.original_area) == expected.at("area").get<double>());
      const auto original = expected.at("bbox_xyxy").get<std::array<double, 4>>();
      const std::array<float, 4> canvas{label.bbox_x1, label.bbox_y1, label.bbox_x2, label.bbox_y2};
      for (std::size_t coordinate = 0; coordinate < canvas.size(); ++coordinate) {
        const bool x = coordinate % 2 == 0;
        const auto projected =
            data::sample_coordinate(original[coordinate], x ? header.width : header.height,
                                    x ? geometry.resized_width : geometry.resized_height,
                                    x ? geometry.offset_x : geometry.offset_y);
        REQUIRE(canvas[coordinate] == static_cast<float>(projected));
      }
      ++boxes[label.class_id];
      if (!label.is_crowd())
        ++held_out[label.class_id];
    }
    REQUIRE(annotations.eof());
    REQUIRE(static_cast<bool>(entry.has_source_image_id) == image_id.has_value());
    REQUIRE(seen == labels.size());
    background += labels.empty();
  }
  REQUIRE(background == record.at("source_background"));
  record["compiled_background"] = background;
  REQUIRE(record.at("source_boxes").size() == boxes.size());
  for (std::size_t i = 0; i < boxes.size(); ++i) {
    const auto& name = source.class_names()[i];
    CAPTURE(name, split.split);
    REQUIRE(boxes[i] > 0);
    REQUIRE(record.at("source_boxes").at(name) == boxes[i]);
    record["compiled_boxes"][name] = boxes[i];
    record["evaluation_boxes"][name] = held_out[i];
  }
}

struct Job final {
  std::string label;
  r::TrainRequest request;
  bool concurrent{};
  std::string refusal{};
};

std::vector<Job> treatments(r::TrainRequest base, const std::array<int, 2>& devices, int lanes) {
  base.lanes = lanes;
  std::vector<Job> jobs;
  const auto add = [&](std::string name, std::vector<int> counts,
                       TrainingTransport transport = TrainingTransport::Ordinary,
                       bool automatic = false) -> Job& {
    auto& entry = jobs.emplace_back(std::move(name), base);
    auto& request = entry.request;
    request.output_dir /= entry.label;
    request.rank_batches = std::move(counts);
    request.transport = transport;
    request.automatic_batches = automatic;
    request.device_ids.assign_range(devices);
    request.device_id = devices.front();
    if (request.rank_batches.size() == 4)
      request.worker_devices = {devices[0], devices[0], devices[1], devices[1]};
    request.execution_lanes = request.worker_devices.empty() ? lanes : 1;
    return entry;
  };
  const auto solo = [&](std::string name, int which, bool concurrent = false) {
    auto& job = add(std::move(name), {batch_size});
    job.request.device_id = devices[which];
    job.request.device_ids = {devices[which]};
    job.concurrent = concurrent;
  };
  solo("solo-0", 0);
  solo("solo-1", 1);
  add("two-workers", {20, 10}, TrainingTransport::CudaStore);
  add("four-workers", {10, 10, 5, 5}, TrainingTransport::CudaStore);
  add("four-auto", {10, 10, 5, 5}, TrainingTransport::CudaStore, true);
  if (lanes == 1) {
    add("four-transfer", {10, 10, 5, 5}, TrainingTransport::VulkanTransfer);
    add("experimental-native", {10, 10, 5, 5}, TrainingTransport::NativeMultiRank);
    solo("legacy-h2d", 0);
    jobs.back().request.source_transfer = data::SourceTransfer::H2d;
    solo("independent-0", 0, true);
    solo("independent-1", 1, true);
  }
  // Freeze bound launch plans and verify them again through the same
  // production owner at process admission.
  for (auto& job : jobs)
    r::bind_training_workers(job.request);
  return jobs;
}

r::TrainRequest projected_request(const r::TrainRequest& launch, std::size_t rank) {
  if (launch.worker_plan.size() > 1)
    return r::training_rank_request(launch, static_cast<int>(rank),
                                    launch.output_dir / "rendezvous");
  auto request = launch;
  r::apply_training_partition(request, launch.worker_plan.at(rank));
  return request;
}

// Most workers share their complete chronology. Retain each distinct
// sequence once, including mismatched outcomes, across incremental receipts.
std::string persist_attempts(const json& history) {
  const auto raw = history.dump() + "\n";
  const auto digest = io::sha256_hex(
      io::sha256_bytes({reinterpret_cast<const std::uint8_t*>(raw.data()), raw.size()}));
  const auto directory =
      fs::path(MMLTK_TEST_SOURCE_ROOT) / "build/validation/gpu-dma-execution/quality-attempts";
  fs::create_directories(directory);
  const auto path = directory / (digest + ".json");
  if (!fs::exists(path))
    publish(path, history);
  REQUIRE(io::sha256_hex(io::sha256_file(path)) == digest);
  return digest;
}

json observe(const Job& job, const json& inputs) {
  const auto train_images = inputs.at("images").at("train").get<std::uint64_t>();
  const auto& request = job.request;
  const auto& output = request.output_dir;
  const auto run = r::decode_training_run_json(support::read_text_file(output / "run.json"));
  const auto& facts = run.execution;
  r::TrainingSessionAdmission session(output / "session.json");
  const auto& manifest = session.manifest();
  const auto& saved = session.continuation(0).values;
  const auto& counts = facts.rank_batches;
  const auto devices = r::training_devices(request);
  REQUIRE(session.model_count() == 1);
  REQUIRE(manifest.precision == r::ComputePrecision::Float16);
  REQUIRE(manifest.request.rank_batches == counts);
  REQUIRE(facts.worker_plan.size() == devices.size());
  REQUIRE(std::ranges::equal(facts.worker_plan, request.worker_plan));
  auto effective = r::reusable_train_request(projected_request(request, 0));
  if (request.automatic_batches)
    effective.rank_batches = counts;
  const r::TrainingBatchPartition partition(effective);
  REQUIRE(std::ranges::equal(partition.counts(), counts));
  REQUIRE(std::ranges::equal(partition.card_totals(), facts.card_batches));
  bool matched = run.configuration == effective && manifest.request == effective &&
                 session.continuation(0).configuration == effective;
  const auto physical = static_cast<std::uint64_t>(r::training_execution_lanes(request));
  matched &=
      facts.training.admitted_capacity == physical && saved.execution.admitted_capacity == physical;
  matched &= run.configuration.transport == request.transport &&
             run.configuration.source_transfer == request.source_transfer;
  matched &=
      request.source_transfer ==
      (job.label == "legacy-h2d" ? data::SourceTransfer::H2d : data::SourceTransfer::DmaRequired);
  matched &= facts.normalization == request.normalization;
  REQUIRE(counts.size() == devices.size());
  REQUIRE(std::accumulate(counts.begin(), counts.end(), 0) == batch_size);
  if (!request.automatic_batches)
    REQUIRE(counts == request.rank_batches);
  REQUIRE(facts.card_peak_bytes.size() == request.device_ids.size());
  REQUIRE(saved.batch_grant == static_cast<const r::TrainingBatchGrant&>(facts));
  REQUIRE(facts.card_batches.size() == request.device_ids.size());
  for (std::size_t card = 0; card < request.device_ids.size(); ++card) {
    int expected = 0;
    for (std::size_t rank = 0; rank < devices.size(); ++rank)
      if (devices[rank] == request.device_ids[card])
        expected += counts[rank];
    REQUIRE(facts.card_batches[card] == expected);
  }
  for (auto bytes : facts.card_peak_bytes)
    REQUIRE(bytes > 0);
  REQUIRE(facts.active_batch_norm == 0);
  REQUIRE(saved.normalization.layers.empty());
  const auto k = r::derive_execution_facts(request, 0).microbatches_per_attempt;
  const auto window = k * request.batch_size;
  const auto attempts = train_images / window * request.epochs;
  matched &= k == static_cast<std::uint64_t>(request.lanes) && request.grad_accum_steps == 1;
  matched &=
      saved.execution.microbatches_per_attempt == k && facts.training.microbatches_per_attempt == k;
  matched &= saved.execution.effective_batch_per_model == window &&
             facts.training.effective_batch_per_model == window;
  matched &= session.plan().shards.size() == 1 &&
             session.plan().shards.front().images.size() == train_images;
  REQUIRE(saved.schedule.consumed_attempts == attempts);
  REQUIRE(saved.schedule.consumed_microbatches == attempts * k);
  REQUIRE(saved.ema_completed_updates == static_cast<std::int64_t>(attempts));
  matched &= saved.schedule.successful_updates > 0;
  REQUIRE(saved.schedule.successful_updates <= attempts);
  json evidence{{"initialization", manifest.initialization},
                {"training", manifest.configuration},
                {"validation", manifest.validation},
                {"draw_plan", session.plan().plan_hash},
                {"unused_tail_per_epoch", train_images % window},
                {"counts", counts},
                {"trial_joint_peak_bytes", facts.card_peak_bytes},
                {"trial_card_baseline_bytes", facts.card_baseline_bytes},
                {"desktop_reserve_mib", request.desktop_reserve_mib},
                {"active_batch_norm", facts.active_batch_norm},
                {"attempts", attempts},
                {"updates", saved.schedule.successful_updates},
                {"images", attempts * window},
                {"successful_update_images", saved.schedule.successful_updates * window},
                {"images_per_attempt", window},
                {"microbatches_per_attempt", k},
                {"effective_request", json::parse(r::encode_train_request_json(run.configuration))},
                {"card_batches", facts.card_batches}};
  for (std::size_t rank = 0; rank < devices.size(); ++rank) {
    auto worker = json::parse(
        support::read_text_file(output / ("measurement-" + std::to_string(rank) + ".json")));
    REQUIRE(worker.at("rank") == rank);
    REQUIRE(worker.at("gpu") == devices[rank]);
    matched &= r::decode_train_request_json(worker.at("launch_request").dump()) ==
               projected_request(request, rank);
    matched &= worker.at("admitted_lanes") == physical;
    const auto& history = worker.at("attempt_history");
    REQUIRE(history.size() == attempts);
    const auto digest = persist_attempts(history);
    REQUIRE(std::cmp_equal(worker.at("draws").size(), request.epochs));
    if (rank == 0) {
      evidence["draws"] = worker.at("draws");
      evidence["history_sha256"] = digest;
      for (std::size_t epoch = 0; epoch < worker.at("draws").size(); ++epoch) {
        const auto& draws = worker.at("draws").at(epoch);
        matched &= draws.at("epoch") == epoch &&
                   draws.at("images") == train_images / window * window &&
                   draws.at("unused") == train_images % window;
      }
      std::uint64_t successful = 0;
      for (std::size_t step = 0; step < history.size(); ++step) {
        const auto& item = history.at(step);
        matched &= item.at("attempt") == step + 1 && item.at("microbatches") == k * (step + 1);
        matched &=
            item.at("ema_age") == step + 1 && item.at("epoch") == step / (train_images / window);
        const auto credit = item.at("successful").get<std::uint64_t>();
        matched &= credit == successful || credit == successful + 1;
        if (credit == successful)
          evidence["skipped_attempts"].push_back(step + 1);
        successful = credit;
      }
      matched &= successful == saved.schedule.successful_updates &&
                 history.back().at("scale") == saved.grad_scaler_scale;
      matched &= history.back().at("growth") == saved.grad_scaler_growth_tracker &&
                 history.back().at("lr") == json(saved.schedule.absolute_lrs);
    } else {
      matched &= worker.at("draws") == evidence.at("draws");
      matched &= evidence.at("history_sha256") == digest;
    }
    REQUIRE(worker.at("attempts") == attempts);
    REQUIRE(worker.at("images") == attempts * window);
    REQUIRE(worker.at("successful_updates") == saved.schedule.successful_updates);
    REQUIRE(worker.at("training_seconds").get<double>() > 0);
    REQUIRE(worker.at("warm_allocations").get<std::uint64_t>() > 0);
    REQUIRE(std::cmp_equal(worker.at("training_intervals").size(), request.epochs));
    REQUIRE(worker.at("first_attempt_including_specialization_seconds").get<double>() > 0.);
    REQUIRE(worker.at("observed_card_used_bytes").get<std::uint64_t>() > 0);
    REQUIRE(worker.at("observed_allocator_reserved_peak_bytes").get<std::uint64_t>() > 0);
    REQUIRE(worker.at("missing_publications") == 0);
    if (devices.size() > 1 && counts[rank] > 0) {
      REQUIRE(worker.at("publication_samples").get<std::uint64_t>() > 0);
      REQUIRE(worker.at("publication_ms").get<double>() >= worker.at("overlap_ms").get<double>());
    }
    worker.erase("attempt_history");
    worker["history_sha256"] = digest;
    evidence["workers"].push_back(std::move(worker));
  }
  // All rank processes use the same monotonic clock. Use one common work
  // range for each window and count each image exactly once. Drained epoch
  // boundaries keep validation, calibration and checkpoint I/O out of scope.
  auto& workers = evidence.at("workers");
  std::int64_t last{};
  for (const auto& worker : workers)
    last = std::max(last, worker.at("finished_ns").get<std::int64_t>());
  for (auto& worker : workers) {
    worker["run_completion_skew_seconds"] =
        static_cast<double>(last - worker.at("finished_ns").get<std::int64_t>()) * 1.e-9;
    worker["outside_training_intervals_seconds"] = 0.;
  }
  auto& windows = evidence["windows"] = json::array();
  std::size_t complete = 0;
  double training_seconds = 0.;
  for (const bool warm : {false, true}) {
    const auto* key = warm ? "warm_intervals" : "training_intervals";
    const auto& reference = workers.front().at(key);
    for (const auto& worker : workers)
      REQUIRE(worker.at(key).size() == reference.size());
    std::uint64_t first = warm ? r::TrainingRunObservation::warmup : 0, cursor = first, updates = 0;
    double seconds = 0.;
    for (std::size_t i = 0; i < reference.size(); ++i) {
      const auto& item = reference.at(i);
      REQUIRE(item.at("first_attempt") == cursor);
      cursor = item.at("past_attempt").get<std::uint64_t>();
      updates += item.at("successful_updates").get<std::uint64_t>();
      std::int64_t lower = std::numeric_limits<std::int64_t>::max(), upper = 0;
      for (const auto& worker : workers) {
        const auto& interval = worker.at(key).at(i);
        for (const auto* field : {"first_attempt", "past_attempt", "images", "successful_updates"})
          REQUIRE(interval.at(field) == item.at(field));
        lower = std::min(lower, interval.at("start_ns").get<std::int64_t>());
        upper = std::max(upper, interval.at("finish_ns").get<std::int64_t>());
      }
      REQUIRE(upper > lower);
      seconds += static_cast<double>(upper - lower) * 1.e-9;
      if (!warm) {
        for (auto& worker : workers) {
          const auto& span = worker.at(key).at(i);
          const auto active =
              span.at("finish_ns").get<std::int64_t>() - span.at("start_ns").get<std::int64_t>();
          worker["outside_training_intervals_seconds"].get_ref<double&>() +=
              static_cast<double>((upper - lower) - active) * 1.e-9;
        }
        continue;
      }
      if (complete < 3 && (seconds >= 60. || i + 1 == reference.size())) {
        const auto images = (cursor - first) * window;
        windows.push_back({{"first_attempt", first},
                           {"past_attempt", cursor},
                           {"seconds", seconds},
                           {"complete", seconds >= 60.},
                           {"images", images},
                           {"successful_updates", updates},
                           {"images_per_second", static_cast<double>(images) / seconds},
                           {"updates_per_second", static_cast<double>(updates) / seconds}});
        complete += seconds >= 60.;
        first = cursor;
        seconds = 0.;
        updates = 0;
      }
    }
    REQUIRE(cursor == attempts);
    if (!warm)
      training_seconds = seconds;
  }
  evidence["warm_allocator_scope"] = "all training intervals after " +
                                     std::to_string(r::TrainingRunObservation::warmup) +
                                     " attempts";
  evidence["completed_windows"] = complete;
  evidence["steady_target_met"] = complete == 3;
  evidence["training_seconds"] = training_seconds;
  evidence["training_images_per_second"] =
      static_cast<double>(attempts * window) / training_seconds;
  evidence["training_updates_per_second"] =
      static_cast<double>(saved.schedule.successful_updates) / training_seconds;
  const auto& ap = evidence.at("workers").front().at("held_out").at("Box");
  const auto& names = run.class_layout.foreground.names;
  const auto& held_out = inputs.at("selection").at("val");
  REQUIRE(ap.at("classes").size() == names.size());
  std::set<std::size_t> coverage;
  for (const auto& row : ap.at("classes")) {
    const auto category = row.at("category").get<std::size_t>();
    REQUIRE(category < names.size());
    REQUIRE(coverage.insert(category).second);
    REQUIRE(row.at("label") == names[category].value);
    REQUIRE(row.at("ground_truth") == held_out.at("evaluation_boxes").at(names[category].value));
    REQUIRE(row.at("ground_truth").get<std::uint64_t>() > 0);
    REQUIRE(row.at("ap").is_number());
    REQUIRE(std::isfinite(row.at("ap").get<double>()));
  }
  evidence["class_names"] = json::array();
  for (const auto& name : names)
    evidence["class_names"].push_back(name.value);
  const auto score = ap.at("ap").get<double>();
  REQUIRE(std::isfinite(score));
  REQUIRE(score >= 0.);
  REQUIRE(score <= 100.);
  REQUIRE(evidence.at("class_names") == held_out.at("ordered_classes"));
  evidence["box_ap"] = score;
  evidence["matched_work"] = matched;
  return evidence;
}

void execute(std::span<const Job> jobs, const json& inputs, json& results,
             const std::string& reference) {
  using Clock = std::chrono::steady_clock;
  fixtures::Workers children;
  std::vector<int> devices;
  std::stop_source cancellation;
  std::size_t world = 0;
  for (const auto& job : jobs)
    world += r::training_devices(job.request).size();
  children.reserve(world);
  devices.reserve(world);
  const auto started = Clock::now();
  try {
    for (const auto& job : jobs) {
      const auto& request = job.request;
      fs::create_directories(request.output_dir);
      auto workers =
          fixtures::start_distributed_workers(request.output_dir / "rendezvous", request,
                                              fixtures::kQualityRun, {}, nullptr, cancellation);
      for (auto& worker : workers)
        children.push_back(std::move(worker));
      devices.append_range(r::training_devices(request));
    }
  } catch (...) {
    fixtures::abort_worker_setup(std::current_exception(), cancellation, children, devices);
  }
  fixtures::require_successful_workers(children, devices);
  const auto seconds = std::chrono::duration<double>(Clock::now() - started).count();
  for (const auto& job : jobs) {
    CAPTURE(job.label, job.request.seed, job.request.lanes);
    auto record = observe(job, inputs);
    record["joint_wall_seconds"] = seconds;
    record["images_per_second"] = record.at("images").get<double>() / seconds;
    record["updates_per_second"] = record.at("updates").get<double>() / seconds;
    if (results.contains(reference) && results.at(reference).contains("matched_work")) {
      const auto& control = results.at(reference);
      bool matched =
          record.at("matched_work").get<bool>() && control.at("matched_work").get<bool>();
      for (const auto* key : {"initialization", "training", "validation", "draw_plan",
                              "class_names", "unused_tail_per_epoch", "attempts", "images",
                              "images_per_attempt", "microbatches_per_attempt", "draws"})
        matched &= record.at(key) == control.at(key);
      // Independent fast-kernel trajectories can encounter FP16 overflow on
      // different attempts. Their quality comparison fixes sampled work, not
      // floating-point history. observe() still requires exact chronology and
      // checkpoint agreement among every worker of each individual run.
      for (const auto* key : {"updates", "successful_update_images", "history_sha256"})
        record["independent_trajectory"][key] = {{"control", control.at(key)},
                                                 {"candidate", record.at(key)},
                                                 {"equal", record.at(key) == control.at(key)}};
      record["matched_work"] = matched;
    }
    record["successful_update_images_per_second"] =
        record.at("successful_update_images").get<double>() / seconds;
    results[job.label] = std::move(record);
  }
}

void qualify(const json& matched, json& qualification,
             std::optional<double> measured_solo_capacity) {
  REQUIRE(matched.size() == seeds.size());
  const bool comparable = std::ranges::all_of(matched, [](const json& sample) {
    return sample.at("control").at("matched_work").get<bool>() &&
           sample.at("candidate").at("matched_work").get<bool>();
  });
  if (!comparable) {
    qualification = {{"accepted", false},
                     {"reason",
                      "unmatched effective configuration or sampled work, or inconsistent "
                      "optimizer chronology within a run"}};
    CHECK(comparable);
    return;
  }
  Samples losses{};
  for (std::size_t i = 0; i < seeds.size(); ++i) {
    const auto& pair = matched.at(i);
    losses[i] = pair.at("control").at("box_ap").get<double>() -
                pair.at("candidate").at("box_ap").get<double>();
  }
  const double upper = upper_loss(losses);
  CAPTURE(losses, upper);
  // Keep the quality conclusion honest without making a comparative target a test failure.
  qualification = {{"paired_box_ap_loss", losses},
                   {"upper_95", upper},
                   {"accepted", upper <= maximum_loss},
                   {"quality_blocks_acceptance", false}};
  if (measured_solo_capacity)
    REQUIRE(*measured_solo_capacity > 0.);
  for (const auto& pair : matched) {
    json comparison;
    for (const auto* metric : {"images_per_second", "successful_update_images_per_second",
                               "updates_per_second", "training_images_per_second"}) {
      const auto control = pair.at("control").at(metric).get<double>();
      const auto actual = pair.at("candidate").at(metric).get<double>();
      comparison[metric] = {{"actual", actual}, {"speedup", actual / control}};
    }
    comparison["efficiency_against_short_solo_capacity"] =
        measured_solo_capacity
            ? json(pair.at("candidate").at("training_images_per_second").get<double>() /
                   *measured_solo_capacity)
            : json(nullptr);
    if (!measured_solo_capacity)
      comparison["efficiency_unavailable"] =
          "one solo GPU cannot admit the complete immutable storage object";
    qualification["comparisons"].push_back(std::move(comparison));
  }
}

TEST_CASE(
    "Matched Atto detection quality and throughput use immutable Directory objects and the full "
    "training owner",
    "[rfdetr][training][dma_quality][dma_balance]") {
  auto devices = fixtures::selected_devices();
  const auto repo = fs::canonical(MMLTK_TEST_SOURCE_ROOT);
  const auto local = [&](const fs::path& path) {
    auto checked = support::canonical_fixture_path(repo, path);
    if (!checked)
      throw std::runtime_error("quality campaign path escapes checkout: " + path.string());
    return std::move(*checked);
  };
  // The required recipe already lives in the campaign directory.
  const auto evidence = local("build/validation/gpu-dma-execution");
  const auto recipe = local(evidence / "training-benchmark-recipe.json");
  const auto category_file = local("dataset/categories.json");
  const io::StagingDirectory scratch(evidence / "quality-atto", ".", "-XXXXXX",
                                     "reserve isolated quality inputs");
  const auto stage = scratch.path() / "directory";
  const auto compiled = scratch.path() / "compiled";
  data::testsupport::PhysicalTargets targets(false, scratch.path());
  std::vector<Admission> admitted;
  json inputs{{"recipe_reference", fingerprint(recipe, admitted)},
              {"categories", fingerprint(category_file, admitted)},
              {"seeds", seeds},
              {"metric", "final scheduled detection box AP (0-100)"},
              {"one_sided_confidence", .95},
              {"maximum_loss", maximum_loss},
              {"warmup_attempts", r::TrainingRunObservation::warmup},
              {"steady_windows", 3},
              {"minimum_window_seconds", 60}};
  // The campaign receipt is kept outside source control. Bind it to the
  // evidence on this checkout and reject any mismatched workload.
  if (const auto path = evidence / "training-benchmark-input.json";
      fs::exists(fs::symlink_status(path))) {
    const auto specification = local(path);
    inputs["campaign"] = fingerprint(specification, admitted);
    const auto frozen = json::parse(support::read_text_file(specification));
    REQUIRE(frozen.at("paired_seeds") == json(seeds));
    REQUIRE(frozen.at("model") == "rf-detr-atto");
    REQUIRE(frozen.at("resolution") == 380);
    REQUIRE(frozen.at("epochs_per_trajectory") == epochs);
    REQUIRE(frozen.at("global_microbatch") == batch_size);
    REQUIRE(frozen.at("dataset_selection").at("training_images") == train_size);
    REQUIRE(frozen.at("dataset_selection").at("validation_images") == validation_size);
  }
  REQUIRE(inputs.at("recipe_reference").at("sha256") ==
          "9eb9f8a0fe3ad17d3a03dbec63866ee25a468d733cf3ad210a5fefcd0e97508f");
  REQUIRE(inputs.at("categories").at("sha256") ==
          "8492833e03fc771eb9f78caeb774ec87e966e2805aac47cb2ba4302619589da4");
  auto request = r::decode_train_request_json(
      json::parse(support::read_text_file(recipe)).at("configuration").dump());
  const auto* atto = r::find_preset_catalog_entry("rf-detr-atto");
  REQUIRE(atto);
  REQUIRE(atto->task == r::ModelTask::Detection);
  REQUIRE(atto->decoder_layer_count == 0);
  REQUIRE(atto->resolution == 380);
  request.preset_name = atto->preset_name;
  request.resolution = atto->resolution;
  request.weights_path = local(repo / ".cache/mmltk/weights" / atto->canonical_weight_filename);
  inputs["initial_model"] = fingerprint(request.weights_path, admitted);
  REQUIRE(inputs.at("initial_model").at("sha256") ==
          "f2ca1e3f34d8c51523e903a2303524b13e3f97a09fcb4abb461563a86638188c");
  request.epochs = epochs;
  request.batch_size = batch_size;
  request.train_compiled_path = compiled / "train.bin";
  request.val_compiled_path = compiled / "val.bin";
  request.source_transfer = data::SourceTransfer::DmaRequired;
  request.progress_bar = false;
  REQUIRE(request.grad_accum_steps == 1);
  REQUIRE(request.training_supervision.assignment == r::TrainAssignmentKind::Hungarian);
  REQUIRE_FALSE(request.training_supervision.denoising.enabled);
  REQUIRE(request.precision == r::ComputePrecision::Float16);
  REQUIRE(request.recipe.optimizer == r::TrainOptimizerKind::AdamW);
  REQUIRE(request.use_ema);
  REQUIRE(request.test_compiled_path.empty());
  REQUIRE(request.data_policy.balancing == r::TrainBalancing::Off);
  REQUIRE(request.lane_configuration.mode == r::TrainLaneMode::SharedGradients);
  REQUIRE(request.gpu_augmentation.enabled);
  REQUIRE(request.validation_lanes == 1);
  auto categories = json::parse(support::read_text_file(category_file));
  inputs["selection_method"] =
      "one training_stochastic_key(42,split_ordinal,population,stratum,sample_size) draw per "
      "equal-population ordinal stratum, zero-based";
  select_split(local("dataset/train"), stage, "train", 0, train_size, categories, inputs, admitted);
  select_split(local("dataset/val"), stage, "val", 1, validation_size, categories, inputs,
               admitted);
  publish(stage / "categories.json", categories);
  inputs["staged_categories"] = fingerprint(stage / "categories.json", admitted);
  data::CompilerConfig config;
  config.source_dir = stage.string();
  config.output_dir = compiled.string();
  config.target_width = config.target_height = atto->resolution;
  config.cuda_device_id = devices.front();
  config.layout = targets.layout;
  const auto plan = data::DatasetCompiler::prepare(config, {"train", "val"});
  REQUIRE(plan.splits.size() == 2);
  for (std::size_t i = 0; i < plan.splits.size(); ++i) {
    REQUIRE(plan.splits[i].split == (i == 0 ? "train" : "val"));
    REQUIRE(plan.splits[i].image_count == (i == 0 ? train_size : validation_size));
    inputs["images"][plan.splits[i].split] = plan.splits[i].image_count;
    const auto sealed = data::DatasetCompiler::compile(plan, i);
    REQUIRE(sealed.has_value() == (i + 1 == plan.splits.size()));
  }
  for (const auto& split : plan.splits)
    count_compiled(config, split, categories, inputs);
  for (const auto& file : admitted)
    file.snapshot.RequireUnchanged(file.path);
  admitted.clear();
  REQUIRE(fingerprint(request.weights_path, admitted) == inputs.at("initial_model"));
  data::CompiledSources compiled_sources;
  const auto freeze = [&](const fs::path& directory) {
    for (const auto& path : members(directory, compiled_sources))
      inputs["compiled_objects"].push_back(fingerprint(path, admitted));
  };
  freeze(compiled);
  for (const auto& destination : targets.layout.destinations)
    freeze(destination);
  std::array<std::vector<Job>, 2> trials;
  {
    // Qualify physical paths before choosing treatments. A solo comparison must
    // cover the same complete object, and the coordinator owns full evaluation.
    const auto training = std::make_shared<const data::CompiledDataset>(
        data::CompiledDataset::open(request.train_compiled_path));
    const auto validation = std::make_shared<const data::CompiledDataset>(
        data::CompiledDataset::open(request.val_compiled_path));
    std::array<std::unique_ptr<data::DatasetLoader>, 2> readers;
    std::array<std::uint64_t, 2> masks{};
    std::array<bool, 2> complete_training{}, complete_validation{};
    const auto complete = [](const data::DatasetLoader& loader) {
      return std::ranges::all_of(loader.eligible_slots(),
                                 [&](auto slot) { return loader.reader().admits(slot); });
    };
    for (std::size_t card = 0; card < devices.size(); ++card) {
      data::DatasetLoader::Config loader;
      loader.source = training;
      loader.compiled_path = request.train_compiled_path.string();
      loader.device_id = devices[card];
      loader.batch_size = batch_size;
      loader.compatible_shards = true;
      loader.loading.source_transfer = data::SourceTransfer::DmaRequired;
      readers[card] = std::make_unique<data::DatasetLoader>(loader);
      masks[card] = readers[card]->reader().admitted_shards();
      complete_training[card] = complete(*readers[card]);
      loader.source = validation;
      loader.compiled_path = request.val_compiled_path.string();
      data::DatasetLoader held_out(loader);
      complete_validation[card] = complete(held_out);
      inputs["storage_admission"][std::to_string(devices[card])] = {
        {"training_shards", masks[card]},
        {"validation_shards", held_out.reader().admitted_shards()},
        {"complete_training", complete_training[card]},
        {"complete_validation", complete_validation[card]}};
    }
    if ((!complete_training[0] || !complete_validation[0]) && complete_training[1] &&
        complete_validation[1]) {
      std::swap(devices[0], devices[1]);
      std::swap(readers[0], readers[1]);
      std::swap(masks[0], masks[1]);
      std::swap(complete_training[0], complete_training[1]);
      std::swap(complete_validation[0], complete_validation[1]);
    }
    REQUIRE(complete_training[0]);
    REQUIRE(complete_validation[0]);
    const auto admit = [&](Job& job) {
      if (job.request.source_transfer != data::SourceTransfer::DmaRequired)
        return;
      std::vector<std::uint64_t> ranks;
      for (const auto device : r::training_devices(job.request)) {
        const auto card =
            static_cast<std::size_t>(std::ranges::find(devices, device) - devices.begin());
        REQUIRE(card < devices.size());
        ranks.push_back(masks[card]);
        if (r::training_devices(job.request).size() == 1 &&
            (!complete_training[card] || !complete_validation[card])) {
          job.refusal = "solo GPU cannot read the complete train and validation objects";
          return;
        }
      }
      r::TrainingDataPlan placement(*readers[0], job.request, nullptr, ranks);
      if (!placement.storage_constrained())
        return;
      try {
        const r::TrainingBatchPartition partition(job.request);
        for (std::size_t model = 0; model < placement.shards().size(); ++model) {
          r::TrainingDonorHistory history(
              job.request.lane_configuration.mode == r::TrainLaneMode::SharedGradients
                  ? job.request.lanes
                  : 1,
              job.request.batch_size);
          (void)placement.place(*placement.epoch(model, 0), *readers[0], partition, 0,
                                job.request.automatic_batches, history, 0,
                                job.request.gpu_augmentation);
        }
      } catch (const std::invalid_argument& error) {
        job.refusal = error.what();
      }
    };
    for (int lanes : {1, 2}) {
      const auto profile = "L" + std::to_string(lanes) + "-A1";
      auto timed = request;
      timed.seed = seeds.front();
      timed.epochs = 1;
      // Shortening the run must preserve the full campaign's first-epoch
      // policy. Otherwise a trailing-ten-epochs rule disables augmentation
      // throughout this one-epoch trial and measures a different workload.
      const auto initial_policy = r::TrainingEpochPolicy(request.unfreeze_encoder_last_epochs,
                                                         request.disable_augmentation_last_epochs)
                                      .enter(0, request.epochs);
      timed.unfreeze_encoder_last_epochs = initial_policy.encoder_unfrozen ? 1 : 0;
      timed.disable_augmentation_last_epochs = initial_policy.augmentation_disabled ? 1 : 0;
      timed.output_dir = scratch.path() / "timing" / profile;
      auto& jobs = trials[lanes - 1];
      jobs = treatments(timed, devices, lanes);
      for (auto& job : jobs) {
        admit(job);
        inputs["timing_requests"][profile][job.label] =
            json::parse(r::encode_train_request_json(job.request));
        inputs["treatment_admission"][profile][job.label] = {{"admitted", job.refusal.empty()},
                                                             {"reason", job.refusal}};
      }
    }
  }
  // Timing selects one layout before the paired quality campaign. These
  // one-epoch trials establish performance only, never candidate quality.
  inputs["coordinator_directory"] = compiled.string();
  inputs["file_targets"] = targets.layout.destinations;
  const auto timing_input = evidence / "quality-timing-inputs.json";
  const auto timing_path = evidence / "quality-timing-results.json";
  publish(timing_input, inputs);
  json timing{{"input_sha256", io::sha256_hex(io::sha256_file(timing_input))},
              {"epochs_per_trial", 1},
              {"quality_qualified", false}};
  const auto unchanged = [&] {
    compiled_sources.require_unchanged();
    for (const auto& file : admitted)
      file.snapshot.RequireUnchanged(file.path);
  };
  std::array<Job, 2> selected;
  double best = 0.;
  std::optional<double> solo_capacity;
  for (std::size_t p = 0; p < trials.size(); ++p) {
    const auto profile = "L" + std::to_string(p + 1) + "-A1";
    const auto& jobs = trials[p];
    auto& measured = timing["profiles"][profile] = json::object();
    const Job* solo{};
    for (const auto& job : jobs)
      if (job.label.starts_with("solo-") && job.refusal.empty()) {
        solo = &job;
        break;
      }
    REQUIRE(solo);
    std::span<const Job> remaining(jobs);
    while (!remaining.empty()) {
      const auto count = remaining.front().concurrent ? 2U : 1U;
      REQUIRE(remaining.size() >= count);
      const auto group = remaining.first(count);
      if (std::ranges::any_of(group, [](const Job& job) { return !job.refusal.empty(); })) {
        for (const auto& job : group)
          measured[job.label] = {
            {"admitted", false},
            {"reason", job.refusal.empty()
                           ? "paired independent comparison has an incompatible member"
                           : job.refusal}};
      } else {
        unchanged();
        execute(group, inputs, measured, solo->label);
        unchanged();
      }
      publish(timing_path, timing);
      remaining = remaining.subspan(count);
    }
    const auto rate = [&](const Job& job) {
      return measured.at(job.label).at("training_images_per_second").get<double>();
    };
    double solo_sum{};
    std::size_t solo_count{};
    for (const auto& job : jobs)
      if (job.label.starts_with("solo-") && job.refusal.empty()) {
        solo_sum += rate(job);
        ++solo_count;
        if (rate(job) > rate(*solo))
          solo = &job;
      }
    for (const auto& candidate : jobs) {
      if (!candidate.refusal.empty() || r::training_devices(candidate.request).size() < 2 ||
          !measured.at(candidate.label).at("matched_work").get<bool>())
        continue;
      const auto speed = rate(candidate);
      if (speed > best) {
        best = speed;
        selected = {*solo, candidate};
        solo_capacity = solo_count == devices.size() ? std::optional(solo_sum) : std::nullopt;
        inputs["selected_layout"] = {{"profile", profile},
                                     {"solo", solo->label},
                                     {"distributed", candidate.label},
                                     {"training_images_per_second", speed}};
      }
    }
  }
  REQUIRE(best > 0.);
  selected[0].label = "control";
  selected[1].label = "candidate";
  std::array<std::array<Job, 2>, seeds.size()> campaigns;
  for (std::size_t i = 0; i < seeds.size(); ++i)
    for (std::size_t role = 0; role < selected.size(); ++role) {
      auto& job = campaigns[i][role];
      job = selected[role];
      job.request.epochs = epochs;
      job.request.unfreeze_encoder_last_epochs = request.unfreeze_encoder_last_epochs;
      job.request.disable_augmentation_last_epochs = request.disable_augmentation_last_epochs;
      job.request.seed = seeds[i];
      job.request.output_dir = scratch.path() / "paired" / std::to_string(seeds[i]) / job.label;
      inputs["requests"][std::to_string(seeds[i])][job.label] =
          json::parse(r::encode_train_request_json(job.request));
    }
  inputs["timing_results_sha256"] = io::sha256_hex(io::sha256_file(timing_path));
  inputs["quality_trajectories"] = campaigns.size() * selected.size();
  const auto receipt = evidence / "quality-inputs.json";
  publish(receipt, inputs);
  json results{{"input_sha256", io::sha256_hex(io::sha256_file(receipt))},
               {"unqualified",
                {"other timed layouts", "full-split quality", "long-run quality",
                 "held-out segmentation and keypoints", "active BatchNorm alternate scope"}},
               {"paired", json::array()}};
  const auto path = evidence / "quality-results.json";
  for (const auto& jobs : campaigns) {
    auto& sample = results["paired"].emplace_back(json::object());
    for (const auto& job : jobs) {
      unchanged();
      execute({&job, 1}, inputs, sample, "control");
      unchanged();
      publish(path, results);
    }
  }
  qualify(results.at("paired"), results["qualification"], solo_capacity);
  publish(path, results);
}
}  // namespace

#include <catch2/matchers/catch_matchers.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cuda.h>
#include <unistd.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <atomic>
#include <map>
#include <string_view>
#include <cuda_runtime.h>
#include "src/backend/data/compiled/compiled_file_utils.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/gpu/memory/gdr_mapped_buffer.h"
#include "src/frameworks/reflection/reflection_metadata.h"
#if MMLTK_TEST_TORCH_RGB_RESIZE
#include "src/backend/models/rfdetr/augmentation/gpu_augment_cuda.h"
#endif
#include <array>
#include <chrono>
#include <cerrno>
#include <set>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <memory>
#include <numeric>
#include <optional>
#include <random>
#include <sstream>
#include <thread>
#include <ctime>
#include "src/backend/data/detail/tensor_integrity.h"
#include "src/backend/data/detail/disk_ring.h"
#include <vector>
#include <fcntl.h>
#include <linux/falloc.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include "src/backend/data/compiled/compiled_migration.h"
#include "src/backend/data/compiled/compiled_block_target.h"
#include "src/backend/data/compiled/compiled_object_manifest.h"
#include "src/backend/data/loading/file_dma_reader.h"
#include "src/backend/data/compiled/compiled_dataset.h"
#include "src/backend/data/compiled/compiled_tensor_format.h"
#include "src/backend/data/compiler/compile_output_options.h"
#include "src/backend/data/loading/compiled_slice.h"
#include "src/backend/data/loading/compiled_source_reader.h"
#include "src/backend/data/loading/compiled_transfer.h"
#include "src/backend/data/loading/data_loading_options.h"
#include "src/frameworks/gpu/image/image_geometry.h"
#include "src/frameworks/gpu/memory/device_dma_pool.h"
#include "src/frameworks/gpu/memory/dma_backing.h"
#include "src/frameworks/gpu/memory/dma_capability.h"
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <utility>
#include "src/backend/data/tests/test_fixture.h"
#include "src/common/io/file_digest.h"
#include "src/common/io/file_memory.h"
#include "src/common/io/staging_directory.h"
#include "src/common/types/cancellation_observation.h"
#include "src/frameworks/gpu/image/image_buffer.h"
#include "src/frameworks/gpu/memory/device_dma_session.h"
#include "src/test_support/filesystem_test_utils.hpp"
namespace mmltk::backend::data {
namespace {
namespace gpu = frameworks::gpu;
namespace fs = std::filesystem;
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
struct PhysicalDataset {
 gpu::DeviceDmaSession& session = gpu::DeviceDmaSession::Application();
 mmltk::testsupport::ScopedTempDir root{"dma-payload"};
 testsupport::FixtureSpec spec{.root_dir = (root.path() / "source").string(), .width = 432, .height = 432, .num_images = 128};
 testsupport::PhysicalTargets targets;
 CompileOutputOptions& layout = targets.layout;
 explicit PhysicalDataset(bool raw = false, int side = 432, int samples = 128) : targets(raw, root.path()) {
  spec.width = spec.height = side;
  spec.num_images = samples;
  spec.background_images = std::min(spec.background_images, samples / 2);
  testsupport::create_compiled_fixture(spec, true);
 }
 gpu::DeviceDmaPool& pool(unsigned id) {
  auto* pool = session.Find(id);
  if (!pool) throw std::runtime_error("missing physical device source pool " + std::to_string(id));
  return *pool;
 }
 std::shared_ptr<const tensor::Object> publish(unsigned first, unsigned count, common::concurrency::CancellationObservation stop = {}, const MigrationProgress& progress = {}) const {
  auto config = layout;
  config.shards = count;
  config.destinations.assign(layout.destinations.begin() + first, layout.destinations.begin() + first + count);
  const std::array sources{CompiledSplitSource{"train", testsupport::compiled_bin_path(spec)}};
  const auto directory = root.path() / (std::to_string(first) + "-" + std::to_string(count));
  const auto report = migrate_compiled_dataset(sources, directory, config, stop, progress);
  REQUIRE(report.images == static_cast<std::uint64_t>(spec.num_images));
  const auto object = tensor::Object::open(directory / "train.bin");
  REQUIRE(object->manifest().members.size() == count);
  return object;
 }
};
Json receipt(const FileDmaReader& reader, const tensor::Object& object, const gpu::DeviceDmaPool& pool) {
 const auto& id = reader.capability().identity;
 Json targets = Json::array();
 for (unsigned i = 0; i < object.manifest().members.size(); ++i) {
  const auto& block = object.shard(i).file;
  const auto& member = block.identity();
  struct stat st{};
  REQUIRE(::fstat(block.descriptor(), &st) == 0);
  const auto dev = block.raw() ? st.st_rdev : st.st_dev;
  const auto sysfs = std::string("/sys/dev/") + (block.raw() ? "char/" : "block/") + std::to_string(major(dev)) + ":" + std::to_string(minor(dev));
  targets.push_back(
   {{"path", block.path().string()}, {"topology", block.raw() ? block.raw_controller() : fs::canonical(sysfs).string()}, {"uuid", tensor::uuid_text(member.filesystem)},
    {"shard", tensor::uuid_text(member.shard)}, {"bytes", member.bytes}, {"base", member.base}});
 }
 return {
  {"object", id.object}, {"generation", id.generation}, {"package", id.package}, {"application", id.application}, {"runtime", id.runtime}, {"trial", id.trial}, {"boot", id.boot},
  {"producer", id.producer}, {"format", id.negotiated_format}, {"gpu", id.gpu_uuid}, {"pci", id.pci}, {"mount", id.mount}, {"targets", targets}, {"pool_epoch", pool.backing().epoch},
  {"arena_inode", pool.backing().inode}, {"resident", pool.backing().resident_bytes}
 };
}
constexpr gpu::DmaCompletion guard_complete{.original = true, .visible = true, .valid_payload = true};
gpu::DeviceDmaPool::Lease hold_guard(gpu::DeviceDmaPool& pool) {
 auto writer = pool.Reserve(
  {.key = {.object = {8}, .generation = 1, .useful_bytes = 4096},
   .view = {{gpu::SourceLayout::Numeric, gpu::SourceChannels::Scalar, gpu::SourceElement::U8, 4096, 1, 4096}, 0, 4096},
   .padded_bytes = 4096,
   .producer = gpu::DmaProducer::Cuda});
 REQUIRE(writer);
 const auto guard = writer.Submit();
 REQUIRE(cuMemsetD8(guard.address, 0xa5, 4096) == CUDA_SUCCESS);
 REQUIRE(cuCtxSynchronize() == CUDA_SUCCESS);
 return writer.PublishAndRead(guard_complete);
}
struct GuardedDataset final {
 PhysicalDataset dataset;
 const std::shared_ptr<const tensor::Object> object;
 gpu::DeviceDmaPool& pool;
 gpu::DeviceDmaPool::Lease guard;
 explicit GuardedDataset(bool raw = false, int side = 432) : dataset(raw, side, 4), object(dataset.publish(0, 1)), pool(dataset.pool(0)) {
  pool.context().Bind();
  guard = hold_guard(pool);
 }
};
void check_guard(gpu::DeviceDmaPool::Lease held) {
 const auto read = held.Submit();
 std::array<unsigned char, 4096> bytes{};
 REQUIRE(cuMemcpyDtoH(bytes.data(), read.address, bytes.size()) == CUDA_SUCCESS);
 held.Complete(guard_complete);
 REQUIRE(std::ranges::all_of(bytes, [](auto value) { return value == 0xa5; }));
}
void probe(PhysicalDataset& fixture, std::shared_ptr<const tensor::Object> object, unsigned ordinal) {
 auto& pool = fixture.pool(ordinal);
 pool.context().Bind();
 auto held = hold_guard(pool);
 REQUIRE_THROWS(FileDmaReader(object, pool, "invalid", {.depth = 33}));
 REQUIRE_THROWS(FileDmaReader(object, pool, "invalid", {.chunk = 6}));
 const std::array draws{TensorDraw{11}, TensorDraw{0}, TensorDraw{11}, TensorDraw{1, tensor::Payload::Numeric}, TensorDraw{1, tensor::Payload::Semantics}};
 for (const auto& options : {DiskQueue{1, 65536}, DiskQueue{32, 4194304}}) {
  FileDmaReader reader(object, pool, "physical-transfer-check", options);
  std::array<TensorFragment, 8> output{};
  REQUIRE_THROWS(reader.read(draws, output));
  for (unsigned pass = 0; pass < 2; ++pass) {
   const auto report = reader.probe(draws);
   REQUIRE(report.draws == draws.size());
   REQUIRE(report.cache_hits == 0);
   REQUIRE(report.physical >= 4);
   REQUIRE(report.useful == 2 * object->select(0).image.useful + object->select(1).targets.useful + object->select(1).semantics.useful);
   auto result = receipt(reader, *object, pool);
   result.update({{"pass", pass}, {"physical", report.physical}, {"verified", report.useful}, {"padded", report.padded}, {"guard_slot", held.grant().ticket.slot}});
   std::cout << result.dump() << '\n';
  }
  std::stop_source stopped;
  stopped.request_stop();
  REQUIRE_THROWS(reader.probe(draws, stopped.get_token()));
  REQUIRE(reader.probe(draws).draws == draws.size());
  REQUIRE_FALSE(gpu::evaluate_dma(reader.capability(),
   gpu::DmaEvidence{.identity = reader.capability().identity, .installed = true, .fixture_only = true, .physical_transfer = true, .visible = true, .final_release = true, .exact_result = true}, true,
   false)
    .admitted);
  const gpu::DmaEvidence forged{
   .identity = reader.capability().identity,
   .installed = true,
   .physical_transfer = true,
   .visible = true,
   .final_release = true,
   .exact_result = true,
   .all_consumers = true,
   .explicit_raw_authority = true
  };
  (void)gpu::evaluate_dma(reader.capability(), forged, true, false);
  REQUIRE_THROWS(reader.qualify());
  REQUIRE_THROWS(reader.read(draws, output));
 }
 check_guard(std::move(held));
}
TEST_CASE("Verified files register actual file objects, grant bounds and independent target selections", "[dma_file][dma_format]") {
 PhysicalDataset fixture;
 for (unsigned count : {1, 2, 3, 4}) {
  const auto object = fixture.publish(0, count);
  for (unsigned ordinal = 0; ordinal < 2; ++ordinal) probe(fixture, object, ordinal);
 }
}
TEST_CASE("Partial file registration unwinds its own ring without losing an active grant", "[dma_file][dma_fault]") {
 GuardedDataset source;
 auto& [fixture, object, pool, guard] = source;
 const auto ticket = guard.grant().ticket;
 FileDmaReader active(object, pool, "registration-custody");
 const std::array draw{TensorDraw{1}};
 REQUIRE(active.probe(draw).verified == 1);
 const auto rings = [] {
  unsigned count = 0;
  for (const auto& fd : fs::directory_iterator("/proc/self/fd")) {
   std::error_code error;
   if (fs::read_symlink(fd.path(), error).string().contains("io_uring") && !error) ++count;
  }
  return count;
 };
 const auto before = rings();
 REQUIRE(before > 0);
 // The kernel returns the successful prefix when the second target fd
 // fails lookup. The first pair already belongs to this separate ring.
 std::array<common::io::FileHandle, 2> files{object->shard(0).file.open_direct(), common::io::FileHandle{}};
 const auto pinned = common::io::FileSnapshot::Read(files.front().get());
 REQUIRE(pinned == object->manifest().members.front().file);
 REQUIRE_THROWS_WITH(detail::register_disk_files(files, pool, 2), "incomplete tensor DMA-BUF registration: 1 of 2");
 REQUIRE(rings() == before);
 CHECK(common::io::FileSnapshot::Read(files.front().get()) == pinned);
 REQUIRE(pool.Acquire(ticket));
 REQUIRE(active.probe(draw).verified == 1);
 check_guard(std::move(guard));
}
// The independent consumer executes another padded SHA on the exact grants
// after the original producer and verification stream have retired.
void physical_consumer(bool raw, int side) {
 GuardedDataset source(raw, side);
 auto& [fixture, object, pool, guard] = source;
 const auto guard_ticket = guard.grant().ticket;
 REQUIRE(object->shard(0).file.raw() == raw);
 if (raw) {
  REQUIRE(object->shard(0).file.path() == fixture.layout.destinations.front());
  REQUIRE_FALSE(object->shard(0).file.raw_controller().empty());
 }
 const auto image = object->select(3).image;
 const auto parts = static_cast<unsigned>((image.padded + gpu::kDmaSlotBytes - 1) / gpu::kDmaSlotBytes);
 REQUIRE(parts == (side == 432 ? 1 : 2));
 struct Trace {
  unsigned issued{}, settled{}, count{};
  std::array<gpu::DmaGrant, gpu::kDmaSlots> grants{};
 } trace;
 DiskQueue options{};
 options.observation = {&trace, [](void* data, DiskTransferObservation::Phase phase, unsigned requests, unsigned) noexcept {
  auto& t = *static_cast<Trace*>(data);
  (phase == DiskTransferObservation::Phase::Submitted ? t.issued : t.settled) += requests;
 }, [](void* data, const gpu::DmaGrant& grant) noexcept {
  auto& t = *static_cast<Trace*>(data);
  if (t.count < t.grants.size()) t.grants[t.count++] = grant;
 }};
 FileDmaReader reader(object, pool, FileDmaReader::application_consumer, options);
 const std::array draws{TensorDraw{3}, TensorDraw{3}};
 const auto cold = reader.probe(draws);
 REQUIRE(cold.draws == 2);
 REQUIRE(cold.repeats == 1);
 REQUIRE(cold.verified == 1);
 REQUIRE(cold.padded == image.padded);
 REQUIRE(trace.issued == cold.physical);
 REQUIRE(trace.issued > 0);
 REQUIRE(trace.settled == trace.issued);
 REQUIRE(trace.count == parts);
 gpu::ImageStream stream(pool.context());
 auto native = reinterpret_cast<CUstream>(stream.native_handle());
 CUdeviceptr status{};
 REQUIRE(cuMemAlloc(&status, sizeof(unsigned)) == CUDA_SUCCESS);
 const auto consume = [&](std::span<TensorFragment> fragments) {
  detail::IntegrityWave wave{};
  wave.count = 1;
  wave.jobs[0].count = parts;
  std::ranges::copy(image.digest, wave.jobs[0].digest);
  for (unsigned i = 0; i < parts; ++i) {
   auto& lease = fragments[i].lease;
   REQUIRE(lease);
   std::optional<gpu::DmaAccess> access;
   while (!access) {
    const auto observed = pool.progress();
    access = lease.TrySubmitDeferred();
    if (!access) REQUIRE(pool.WaitProgress(observed));
   }
   const auto& grant = access->grant;
   REQUIRE(grant.request.key.digest == image.digest);
   REQUIRE(grant.request.key.manifest == object->manifest().control.checksum);
   REQUIRE(grant.request.key.extent == image.offset + i * gpu::kDmaSlotBytes);
   REQUIRE(grant.request.padded_bytes <= gpu::kDmaSlotBytes - grant.offset);
   wave.fragments[i] = {reinterpret_cast<const std::uint32_t*>(access->address), grant.request.padded_bytes};
  }
  REQUIRE(cuMemsetD32Async(status, 0, 1, native) == CUDA_SUCCESS);
  REQUIRE(detail::verify_integrity(wave, reinterpret_cast<std::uint32_t*>(status), reinterpret_cast<cudaStream_t>(native)) == cudaSuccess);
  for (auto& fragment : fragments) fragment.lease.CompleteAfter(native, {.original = true, .visible = true, .valid_payload = true});
  stream.Synchronize();
  unsigned verified{};
  REQUIRE(cuMemcpyDtoH(&verified, status, sizeof(verified)) == CUDA_SUCCESS);
  REQUIRE(verified == 1);
  return verified;
 };
 std::array<TensorFragment, 2 * gpu::kDmaSlots> output{};
 for (unsigned i = 0; i < parts; ++i) {
  const auto ticket = trace.grants[i].ticket;
  auto retired = pool.BeginEdit(ticket);
  REQUIRE(retired.ready());
  retired = {};
  output[i].lease = pool.Acquire(ticket);
 }
 const auto result = consume(std::span(output).first(parts));
 check_guard(std::move(guard));
 unsigned released = 0;
 for (unsigned i = 0; i < parts; ++i) {
  const auto& grant = trace.grants[i];
  auto retired = pool.BeginEdit(grant.ticket);
  REQUIRE(retired.ready());
  ++released;
  REQUIRE(grant.request.producer == (raw ? gpu::DmaProducer::RawRegion : gpu::DmaProducer::File));
  REQUIRE(grant.request.key.object == object->manifest().members.front().shard);
  auto evidence = receipt(reader, *object, pool);
  evidence.update({{"guard_slot", guard_ticket.slot}, {"guard_preserved", true}, {"arena_offset", grant.arena_offset()}, {"visible", cold.verified == 1}, {"consumer_sha", result}, {"raw", raw}});
  evidence.update(
   {{"slot", grant.ticket.slot}, {"range", grant.ticket.range}, {"ticket", grant.ticket.generation}, {"offset", grant.request.key.extent}, {"bytes", grant.request.padded_bytes},
    {"requests", trace.issued}, {"settled", trace.settled}, {"verified", cold.verified}, {"sha256", common::io::sha256_hex(image.digest)}, {"released", retired.ready()}});
  std::cout << evidence.dump() << '\n';
 }
 if (raw) {
  // The raw check is a physical observation only. It neither installs
  // application authority nor unlinks an endpoint during the file-loss case.
  REQUIRE(cuMemFree(status) == CUDA_SUCCESS);
  return;
 }
 REQUIRE(released == parts);
 REQUIRE(result == 1);
 REQUIRE_THROWS(reader.read(draws, output));
 reader.qualify();
 if (parts == 2) {
  std::array<gpu::DeviceDmaPool::Lease, gpu::kDmaSlots - 1> occupied;
  for (auto& slot : occupied) {
   slot = pool.Reserve(trace.grants[0].request);
   REQUIRE(slot);
  }
  const auto observed = pool.progress();
  const auto blocked = reader.read(draws, output);
  REQUIRE(blocked.draws == 0);
  REQUIRE(blocked.fragments == 0);
  REQUIRE(blocked.physical == 0);
  REQUIRE(pool.progress() == observed);
  occupied.back() = {};
  REQUIRE(pool.WaitProgress(observed));
  trace.count = 0;
  const auto resumed = reader.read(draws, output);
  REQUIRE(resumed.draws == draws.size());
  REQUIRE(resumed.physical > 0);
  REQUIRE(trace.count == parts);
  REQUIRE(resumed.repeats == 1);
  output = {};
  // Invalidate the cached first part to force the next read to replace
  // the entire extent, including the still matching last fragment.
  auto edited = pool.BeginEdit(trace.grants[0].ticket);
  REQUIRE(edited.ready());
  (void)edited.Submit();
  edited.Complete({.original = true, .visible = true, .valid_payload = true});
 }
 const auto first = reader.read(draws, output);
 REQUIRE(first.verified == 1);
 REQUIRE(first.repeats == 1);
 REQUIRE(first.fragments == parts * 2);
 for (unsigned i = 0; i < parts; ++i) {
  const auto& grant = output[i].lease.grant();
  REQUIRE(grant.ticket == output[parts + i].lease.grant().ticket);
  auto stale = grant.request;
  stale.key.manifest[0] ^= 1;
  REQUIRE_FALSE(pool.Cached(stale));
 }
 std::array<TensorFragment, 2 * gpu::kDmaSlots> cached{};
 const auto hit = reader.read(draws, cached);
 REQUIRE(hit.physical == 0);
 REQUIRE(hit.cache_hits == parts);
 REQUIRE(hit.repeats == 1);
 for (unsigned i = 0; i < parts; ++i) REQUIRE(output[i].lease.grant().ticket == cached[i].lease.grant().ticket);
 const auto ticket = output[0].lease.grant().ticket;
 REQUIRE(consume(std::span(output).first(parts)) == 1);
 auto editor = pool.BeginEdit(ticket);
 REQUIRE(editor);
 REQUIRE_FALSE(editor.ready());
 output = {};
 cached = {};
 REQUIRE(editor.WaitReady());
 (void)editor.Submit();
 editor.Complete({.original = true, .visible = true, .valid_payload = true});
 REQUIRE(reader.read(draws, output).physical > 0);
 REQUIRE(cuMemFree(status) == CUDA_SUCCESS);
 const auto path = object->manifest().paths.front();
 REQUIRE(fs::remove(path));
 REQUIRE_THROWS(reader.read(draws, cached));
 REQUIRE(reader.capability().state == gpu::DmaState::Revoked);
 REQUIRE_THROWS(reader.read(draws, cached));
}
TEST_CASE("Physical SHA consumer retires exact single and fragmented tensor grants", "[dma_file]") { physical_consumer(false, GENERATE(432, 1024)); }
TEST_CASE("Authorized raw SHA consumer retires exact single and fragmented tensor grants", "[dma_raw]") { physical_consumer(true, GENERATE(432, 1024)); }
TEST_CASE("A physically impossible image fails before any file request", "[dma_file]") {
 PhysicalDataset fixture(false, 3072, 2);
 const auto object = fixture.publish(0, 1);
 REQUIRE(object->select(0).image.padded > gpu::kDmaSourceBytes);
 bool submitted = false;
 DiskQueue options{};
 options.observation = {&submitted, [](void* data, DiskTransferObservation::Phase, unsigned, unsigned) noexcept { *static_cast<bool*>(data) = true; }};
 FileDmaReader reader(object, fixture.pool(0), "oversized-image", options);
 REQUIRE_THROWS(reader.probe(std::array{TensorDraw{0}}));
 REQUIRE_FALSE(submitted);
}
TEST_CASE("A removed member wins over simultaneous stop during physical drainage", "[dma_file]") {
 PhysicalDataset fixture;
 const auto object = fixture.publish(0, 1);
 struct Change {
  fs::path member;
  std::stop_source stop{};
  int removed = -1;
 } change{object->manifest().paths.front()};
 DiskQueue options{};
 options.observation = {&change, [](void* data, DiskTransferObservation::Phase phase, unsigned, unsigned) noexcept {
  auto& removed_member = *static_cast<Change*>(data);
  if (phase != DiskTransferObservation::Phase::Submitted) return;
  removed_member.removed = ::unlink(removed_member.member.c_str());
  removed_member.stop.request_stop();
 }};
 FileDmaReader reader(object, fixture.pool(0), "removed-while-stopping", options);
 REQUIRE_THROWS(reader.probe(std::array{TensorDraw{0}}, change.stop.get_token()));
 REQUIRE(change.removed == 0);
 REQUIRE(reader.capability().state == gpu::DmaState::Revoked);
 REQUIRE_THROWS(reader.probe(std::array{TensorDraw{0}}));
}
TEST_CASE("A partial or interrupted submission retains the exact sparse target prefix", "[dma_file]") {
 using Observation = DiskTransferObservation;
 using Edge = Observation::Edge;
 const std::uint64_t targets = 0b10110;
 auto pending = targets;
 std::array<Edge, 5> edges{};
 unsigned observations{};
 const auto record = [&](unsigned index, Edge edge) noexcept {
  if (index < edges.size()) edges[index] = edge;
  ++observations;
 };
 Observation::attempt(pending, 1, record);
 CHECK(pending == 0b10100);
 CHECK(observations == 3);
 CHECK(edges[1] == Edge::Submitted);
 CHECK(edges[2] == Edge::Partial);
 CHECK(edges[4] == Edge::Partial);
 Observation::attempt(pending, -EINTR, record);
 CHECK(pending == 0b10100);
 CHECK(edges[1] == Edge::Submitted);
 CHECK(edges[2] == Edge::Retry);
 CHECK(edges[4] == Edge::Retry);
 SECTION("remainder accepted") {
  Observation::attempt(pending, 2, record);
  CHECK(pending == 0);
  CHECK(edges[2] == Edge::Submitted);
  CHECK(edges[4] == Edge::Submitted);
  Observation::incomplete(0b10000, pending, record);
  CHECK(edges[4] == Edge::Unresolved);
  CHECK(edges[2] == Edge::Submitted);
 }
 SECTION("remaining enter failed without a CQE") {
  Observation::attempt(pending, GENERATE(0, -EIO), record);
  CHECK(edges[2] == Edge::SubmissionFailed);
  CHECK(edges[4] == Edge::SubmissionFailed);
  Observation::incomplete(targets, pending, record);
  CHECK(edges[1] == Edge::Unresolved);
  CHECK(edges[2] == Edge::Unsubmitted);
  CHECK(edges[4] == Edge::Unsubmitted);
 }
 CHECK(edges[0] == Edge::Queued);
 CHECK(edges[3] == Edge::Queued);
}
TEST_CASE("Original and cancellation completions retire independently before a new read", "[dma_file]") {
 PhysicalDataset fixture;
 const auto object = fixture.publish(0, 1);
 auto& pool = fixture.pool(0);
 using Observation = DiskTransferObservation;
 using Edge = Observation::Edge;
 struct StopRequest {
  std::stop_source stop;
  unsigned issued{}, originals{}, cancellations{};
  bool enabled = true;
  std::array<Observation::Stamp, 1024> stamps{};
  unsigned count{};
 } request;
 DiskQueue options{.depth = 32, .chunk = 65536};
 options.observation = {&request, [](void* context, DiskTransferObservation::Phase phase, unsigned originals, unsigned cancellations) noexcept {
  auto& cancellation = *static_cast<StopRequest*>(context);
  if (!cancellation.enabled) return;
  if (phase == DiskTransferObservation::Phase::Submitted) {
   cancellation.issued += originals;
   cancellation.stop.request_stop();
  } else {
   cancellation.originals += originals;
   cancellation.cancellations += cancellations;
  }
 }};
 options.observation.timing = [](void* context, Observation::Stamp stamp) noexcept {
  auto& cancellation = *static_cast<StopRequest*>(context);
  if (!cancellation.enabled) return;
  const auto index = cancellation.count++;
  if (index < cancellation.stamps.size()) cancellation.stamps[index] = stamp;
 };
 FileDmaReader reader(object, pool, "physical-cancellation", options);
 const std::array draws{TensorDraw{5}, TensorDraw{1}, TensorDraw{2}};
 REQUIRE_THROWS(reader.probe(draws, request.stop.get_token()));
 REQUIRE(request.issued > 0);
 REQUIRE(request.originals == request.issued);
 REQUIRE(request.cancellations == request.issued);
 REQUIRE(request.count <= request.stamps.size());
 std::map<std::uint64_t, Observation::Stamp> submissions;
 std::set<std::uint64_t> completions;
 std::map<std::pair<unsigned, unsigned>, Observation::Stamp> ranges;
 for (const auto& stamp : std::span(request.stamps).first(request.count)) {
  CAPTURE(stamp.draw, stamp.offset, stamp.bytes, stamp.user_data, stamp.result, stamp.cancellation);
  const auto key = std::pair{stamp.draw, stamp.offset};
  if (stamp.edge == Edge::Queued) {
   REQUIRE(ranges.emplace(key, stamp).second);
   continue;
  }
  REQUIRE(ranges.contains(key));
  const auto& range = ranges.at(key);
  CHECK(stamp.bytes == range.bytes);
  CHECK(stamp.shard == range.shard);
  CHECK(stamp.file_offset == range.file_offset);
  CHECK(stamp.at >= range.at);
  if (stamp.edge == Edge::Retry || stamp.edge == Edge::Partial) continue;
  REQUIRE(stamp.user_data > 0);
  if (stamp.edge == Edge::Submitted) {
   REQUIRE(stamp.result > 0);
   REQUIRE(submissions.emplace(stamp.user_data, stamp).second);
   continue;
  }
  REQUIRE(submissions.contains(stamp.user_data));
  const auto& actual = submissions.at(stamp.user_data);
  REQUIRE(completions.insert(stamp.user_data).second);
  CHECK(stamp.cancellation == actual.cancellation);
  CHECK(stamp.draw == actual.draw);
  CHECK(stamp.offset == actual.offset);
  CHECK(stamp.at >= actual.at);
  if (stamp.cancellation) {
   CHECK(stamp.edge == Edge::Cancelled);
   CHECK((stamp.result == 0 || stamp.result == -ENOENT || stamp.result == -EALREADY));
  } else {
   CHECK(stamp.edge == Edge::Original);
   CHECK((stamp.result == static_cast<int>(stamp.bytes) || stamp.result == -ECANCELED));
  }
 }
 CHECK(ranges.size() == request.issued);
 CHECK(submissions.size() == request.issued + request.cancellations);
 CHECK(completions.size() == submissions.size());
 request.enabled = false;
 REQUIRE(reader.probe(draws).draws == draws.size());
}
TEST_CASE("Metadata-only reopen and DMA integrity distinguish fragments, holes and altered payload", "[dma_file]") {
 PhysicalDataset fixture;
 const auto controllers = GENERATE(1U, 2U);
 const auto object = fixture.publish(0, controllers);
 auto manifest = object->manifest();
 const auto extent = object->select(2).image;
 const auto path = manifest.paths.at(extent.shard);
 fs::permissions(path, fs::perms::owner_write, fs::perm_options::add);
 common::io::FileHandle file(::open(path.c_str(), O_RDWR | O_NOFOLLOW | O_CLOEXEC));
 REQUIRE(file.get() >= 0);
 const auto offset = extent.offset + PAGE_SIZE;
 std::array<std::uint8_t, PAGE_SIZE> page{};
 file.pread_all(page.data(), page.size(), offset);
 bool usable = false, corrupted = false;
 SECTION("fragmented materialized data") {
  REQUIRE(::fallocate(file.get(), FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE, offset, page.size()) == 0);
  file.sync_data();
  file.pwrite_all(page.data(), page.size(), offset);
  file.sync_data();
  // Count extents only. Physical addresses never enter the reader.
  fiemap count{};
  count.fm_length = FIEMAP_MAX_OFFSET;
  count.fm_flags = FIEMAP_FLAG_SYNC;
  REQUIRE(::ioctl(file.get(), FS_IOC_FIEMAP, &count) == 0);
  REQUIRE(count.fm_mapped_extents > 1);
  usable = true;
 }
 SECTION("hole inside one checked grant") { REQUIRE(::fallocate(file.get(), FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE, offset, page.size()) == 0); }
 SECTION("one corrupted byte in one selected payload") {
  corrupted = true;
  page.front() ^= 1;
  file.pwrite_all(page.data(), page.size(), offset);
 }
 file.sync_data();
 // Keep the original payload digest and name the new fixture inode state
 // explicitly. Opening must consult only the index, even for damaged data.
 manifest.members.at(extent.shard).file = common::io::FileSnapshot::Read(file.get(), path);
 const auto bytes = manifest.encode();
 const auto directory = fixture.root.path() / "damaged";
 fs::create_directory(directory);
 std::ofstream(directory / tensor::coordinator_name, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
 fs::create_symlink(tensor::coordinator_name, directory / "train.bin");
 auto reopened = tensor::Object::open(directory / "train.bin");
 struct CompletionCounts {
  std::atomic<unsigned> issued{}, settled{};
 } counts;
 DiskQueue queue{};
 queue.observation = {&counts, [](void* context, DiskTransferObservation::Phase phase, unsigned originals, unsigned) noexcept {
  auto& totals = *static_cast<CompletionCounts*>(context);
  (phase == DiskTransferObservation::Phase::Submitted ? totals.issued : totals.settled) += originals;
 }};
 FileDmaReader reader(reopened, fixture.pool(0), "physical-integrity", queue);
 REQUIRE(reader.probe(std::array{TensorDraw{1}}).draws == 1);
 std::vector<TensorDraw> selected{TensorDraw{2}};
 if (controllers > 1) {
  unsigned other{};
  while (other < object->membership().slots && object->select(other).image.shard == extent.shard) ++other;
  REQUIRE(other < object->membership().slots);
  // Place the valid sibling first so its independent work must be joined
  // even when the other worker observes the corrupted payload.
  selected.insert(selected.begin(), TensorDraw{other});
 }
 counts.issued = counts.settled = 0;
 if (usable)
  REQUIRE(reader.probe(selected).draws == selected.size());
 else {
  if (corrupted)
   REQUIRE_THROWS_WITH(reader.probe(selected), Catch::Matchers::ContainsSubstring("tensor payload SHA-256 differs"));
  else
   REQUIRE_THROWS(reader.probe(selected));
  REQUIRE(reader.capability().state == gpu::DmaState::Revoked);
 }
 CHECK(counts.issued.load() >= controllers);
 CHECK(counts.settled.load() == counts.issued.load());
}
TEST_CASE("Hole, short tail and removal invalidate only the affected physical reader", "[dma_file]") {
 PhysicalDataset fixture;
 const auto object = fixture.publish(0, 1);
 auto& pool = fixture.pool(0);
 FileDmaReader reader(object, pool, "immutable-generation");
 const auto file = object->manifest().paths.front();
 const std::array draw{TensorDraw{1}};
 REQUIRE(reader.probe(draw).physical > 0);
 SECTION("hole") {
  fs::permissions(file, fs::perms::owner_write, fs::perm_options::add);
  const common::io::FileHandle writable(::open(file.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW));
  REQUIRE(::fallocate(writable.get(), FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE, object->select(1).image.offset, PAGE_SIZE) == 0);
 }
 SECTION("tail") {
  fs::permissions(file, fs::perms::owner_write, fs::perm_options::add);
  fs::resize_file(file, fs::file_size(file) - 1);
 }
 SECTION("removal") { REQUIRE(fs::remove(file)); }
 REQUIRE_THROWS(reader.probe(draw));
 REQUIRE_THROWS(tensor::Object::open(fixture.root.path() / "0-1/train.bin"));
 REQUIRE(pool.available());
}
TEST_CASE("Dedicated raw generations retain prior partitions after an aborted append and reopen", "[dma_raw]") {
 PhysicalDataset fixture(true);
 std::vector<std::uint64_t> append;
 {
  const tensor::Destinations admitted(fixture.layout);
  admitted.check();
  const auto journal = fixture.root.path() / "train.bin";
  CHECK(admitted.journal(1, journal, -1).path == journal);
  for (const auto& target : admitted.targets()) append.push_back(target.base);
 }
 auto first = fixture.publish(0, fixture.layout.shards);
 REQUIRE(first->manifest().members.size() == append.size());
 for (unsigned i = 0; i < append.size(); ++i) REQUIRE(first->manifest().members[i].base == append[i]);
 std::atomic<bool> cancel{};
 REQUIRE_THROWS(fixture.publish(0, fixture.layout.shards, common::concurrency::CancellationObservation::Atomic(cancel), {.verified = [&](auto done, auto) { cancel = done > 1; }}));
 const auto replacement = fixture.publish(0, fixture.layout.shards);
 REQUIRE(first->manifest().control.generation + 1 == replacement->manifest().control.generation);
 for (unsigned i = 0; i < fixture.layout.shards; ++i) {
  const auto& prior = first->manifest().members[i];
  REQUIRE(prior.base + prior.bytes < replacement->manifest().members[i].base);
 }
 probe(fixture, first, 0);
 probe(fixture, replacement, 1);
}
std::uint64_t thread_cpu_ns() noexcept {
 timespec now{};
 if (::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now)) return 0;
 return static_cast<std::uint64_t>(now.tv_sec) * 1000000000ULL + now.tv_nsec;
}
#if MMLTK_TEST_TORCH_RGB_RESIZE
// Sampling never enters the resource protocol. Recording is bounded and
// allocation-free on CUDA callbacks, with all analysis after both streams.
struct SliceTrace final {
 using Event = gpu::SliceObservation::Event;
 struct Record {
  Event event{};
  Clock::time_point time{};
  gpu::DmaTicket ticket{};
  unsigned offset{}, useful{}, padded{};
  bool cache{};
  std::chrono::nanoseconds wait{};
 };
 struct Assignment {
  unsigned controller{}, preferred{}, rank{}, shard{};
  int device{};
  std::uint64_t sample{};
  unsigned physical{};
 };
 std::array<Record, 2048> records{};
 std::array<Assignment, 256> assignments{};
 std::atomic<unsigned> used{}, scheduled{}, pins{}, imports{};
 std::atomic<std::uint64_t> disk_bytes{}, padded{}, requests{}, hits{}, repeats{}, issuer_ns{}, controller_cpu{}, verifications{};
 void reset() {
  used = scheduled = 0;
  disk_bytes = padded = requests = hits = repeats = issuer_ns = controller_cpu = verifications = 0;
 }
 static void sample(void* context, Event event, const gpu::DmaGrant* grant, std::chrono::nanoseconds elapsed) noexcept {
  auto& trace = *static_cast<SliceTrace*>(context);
  if (event == Event::GdrPinned) ++trace.pins;
  if (event == Event::ContextImported) ++trace.imports;
  const auto index = trace.used.fetch_add(1);
  if (index >= trace.records.size()) return;
  auto& entry = trace.records[index];
  entry = {event, Clock::now()};
  if (grant) {
   entry.ticket = grant->ticket;
   entry.offset = grant->offset;
   entry.useful = grant->request.key.useful_bytes;
   entry.padded = grant->request.padded_bytes;
   entry.cache = grant->request.cache;
  }
  entry.wait = elapsed;
 }
 DiskQueue queue() {
  DiskQueue queue{};
  auto& observation = queue.observation;
  observation.context = this;
  observation.cpu_clock = thread_cpu_ns;
  observation.issued = [](void* context, const TensorRead& result, std::chrono::nanoseconds wait) noexcept {
   auto& trace = *static_cast<SliceTrace*>(context);
   trace.disk_bytes += result.useful;
   trace.padded += result.padded;
   trace.requests += result.physical;
   trace.hits += result.cache_hits;
   trace.repeats += result.repeats;
   trace.issuer_ns += wait.count();
   trace.controller_cpu += result.controller_cpu_ns;
   trace.verifications += result.verification_batches;
  };
  observation.assignment = [](void* context, unsigned controller, unsigned preferred, unsigned rank, unsigned shard, int device, std::uint64_t sample, unsigned physical) noexcept {
   auto& trace = *static_cast<SliceTrace*>(context);
   const auto index = trace.scheduled.fetch_add(1);
   if (index < trace.assignments.size()) trace.assignments[index] = {controller, preferred, rank, shard, device, sample, physical};
  };
  return queue;
 }
 Json statistics(const gpu::DmaBacking& backing, Clock::time_point start, double seconds) const {
  REQUIRE(used.load() <= records.size());
  REQUIRE(scheduled.load() <= assignments.size());
  unsigned group{}, callback{}, retired{};
  std::uint64_t mutex{};
  std::array<std::uint64_t, gpu::kDmaSlots> initial{}, resident{}, peak_resident{};
  unsigned evictions{};
  std::array<std::uint64_t, gpu::kDmaSlots> useful{}, allocated{}, peak{}, peak_useful{};
  struct Active {
   unsigned readers{}, pending{};
   Clock::time_point acquired{}, published{};
  };
  std::map<std::uint64_t, Active> active;
  std::vector<std::int64_t> final_ns, arrival_ns, submission_ns, ready_ns;
  Json placement = Json::array();
  for (unsigned i = 0; i < scheduled; ++i) {
   const auto& a = assignments[i];
   placement.push_back({{"controller", a.controller}, {"preferred_gpu", a.preferred}, {"rank", a.rank}, {"shard", a.shard}, {"gpu", a.device}, {"sample", a.sample}, {"issued", a.physical}});
  }
  for (unsigned i = 0; i < used; ++i) {
   const auto& r = records[i];
   mutex += r.wait.count();
   group += r.event == Event::GroupPressure;
   callback += r.event == Event::CallbackPressure;
   if (!r.ticket.generation) continue;
   REQUIRE(r.ticket.epoch == backing.epoch);
   const auto slot = r.ticket.slot;
   REQUIRE(slot < gpu::kDmaSlots);
   REQUIRE(r.padded <= gpu::kDmaSlotBytes - r.offset);
   if (r.event == Event::Resident || (r.event == Event::Published && r.cache)) {
    if (r.event == Event::Resident) initial[slot] += r.padded;
    resident[slot] += r.padded;
    peak_resident[slot] = std::max(peak_resident[slot], resident[slot]);
   } else if (r.event == Event::Evicted) {
    REQUIRE(resident[slot] >= r.padded);
    resident[slot] -= r.padded;
    ++evictions;
   }
   auto& state = active[r.ticket.generation];
   if (r.event == Event::Acquired && !state.pending++ && !state.readers) {
    state.acquired = r.time;
    state.published = {};
    useful[slot] += r.useful;
    allocated[slot] += r.padded;
    peak[slot] = std::max(peak[slot], allocated[slot]);
    peak_useful[slot] = std::max(peak_useful[slot], useful[slot]);
   } else if (r.event == Event::Published) {
    state.published = r.time;
   } else if (r.event == Event::Submitted) {
    if (state.pending) --state.pending;
    ++state.readers;
   } else if (r.event == Event::Consumer) {
    submission_ns.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(r.time - state.acquired).count());
    if (state.published != Clock::time_point{}) ready_ns.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(r.time - state.published).count());
    arrival_ns.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(r.time - start).count());
   } else if (r.event == Event::Retired) {
    REQUIRE(state.readers > 0);
    ++retired;
    if (--state.readers == 0 && !state.pending) {
     useful[slot] -= r.useful;
     allocated[slot] -= r.padded;
     final_ns.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(r.time - state.acquired).count());
    }
   }
  }
  REQUIRE(retired == arrival_ns.size());
  REQUIRE_FALSE(final_ns.empty());
  for (unsigned i = 0; i < gpu::kDmaSlots; ++i) {
   CHECK(peak_resident[i] <= gpu::kDmaSlotBytes);
   CHECK(peak[i] <= gpu::kDmaSlotBytes);
   CHECK(allocated[i] == 0);
  }
  return {
   {"initial_clean_resident_bytes", initial}, {"final_clean_resident_bytes", resident}, {"peak_clean_resident_bytes", peak_resident}, {"evictions", evictions},
   {"controller_queue_wait_ns", issuer_ns.load()}, {"controller_worker_cpu_ns", controller_cpu.load()}, {"active_slot_peak_useful", peak_useful}, {"active_slot_peak_padded", peak},
   {"group_pressure", group}, {"callback_pressure", callback}, {"mutex_wait_ns", mutex}, {"window_to_host_consumer_ns", arrival_ns}, {"acquisition_to_host_consumer_ns", submission_ns},
   {"disk_publication_to_host_consumer_ns", ready_ns}, {"acquisition_to_final_stream_callback_ns", final_ns}, {"assignments", placement}, {"disk_useful", disk_bytes.load()},
   {"disk_padded", padded.load()}, {"disk_requests", requests.load()}, {"verification_launches", verifications.load()}, {"cache_hits", hits.load()}, {"repeat_aliases", repeats.load()},
   {"disk_GB_s", static_cast<double>(disk_bytes.load()) / seconds * 1e-9}, {"disk_Gb_s", static_cast<double>(disk_bytes.load()) / seconds * 8e-9}
  };
 }
};
struct NormalizationRun final {
 static constexpr unsigned count = 16;
 const CompiledDataset& source;
 gpu::DeviceDmaPool& pool;
 CompiledSourceReader reader;
 gpu::ImageStream stream;
 DiskResources prepared;
 std::size_t stride{};
 std::unique_ptr<float, decltype(&cudaFree)> output{nullptr, &cudaFree};
 std::vector<float> cpu;
 std::array<cudaEvent_t, 2 * count + 1> timing{};
 std::array<std::uintptr_t, count> pointers{};
 std::array<std::int64_t, count> producer_ns{};
 std::uint64_t cpu_ns{};
 explicit NormalizationRun(const CompiledDataset& dataset, gpu::DeviceDmaPool& parent, SourceTransfer route, DiskQueue queue)
     : source(dataset),
       pool(parent),
       reader(source, pool, data_loading_options(route), queue),
       stream(pool.context()),
       prepared(reader.resources()),
       stride(source.header().image_stride / sizeof(float)),
       cpu(count * stride) {
  REQUIRE(reader.actual() == route);
  float* allocation = nullptr;
  REQUIRE(cudaMalloc(&allocation, cpu.size() * sizeof(float)) == cudaSuccess);
  output.reset(allocation);
  for (auto& event : timing) REQUIRE(cudaEventCreate(&event) == cudaSuccess);
 }
 ~NormalizationRun() {
  for (auto event : timing)
   if (event) (void)cudaEventDestroy(event);
 }
 void run(std::span<const std::uint32_t> order) {
  pool.context().Bind();
  const auto start = Clock::now();
  const auto initial = thread_cpu_ns();
  if (!initial) throw std::runtime_error("missing benchmark CPU clock");
  const auto native = reinterpret_cast<cudaStream_t>(stream.native_handle());
  gpu::ensure_cuda_ok(cudaEventRecord(timing.back(), native), "time producer start");
  reader.images(order, native, [&](std::size_t i, const CompiledSlice& slice) {
   namespace model = mmltk::backend::models::rfdetr;
   if (slice.sample != order[i] || !slice.fragments[0]) throw std::runtime_error("changed compiled benchmark draw");
   pointers[i] = reinterpret_cast<std::uintptr_t>(slice.fragments[0]);
   producer_ns[i] = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
   gpu::ensure_cuda_ok(cudaEventRecord(timing[2 * i], native), "time normalization input");
   model::normalize_gpu_batch(nullptr, output.get() + i * stride, 1, 1, source.header().image_height, source.header().image_width, model::GpuPreprocessOutputType::Float32, native, slice);
   gpu::ensure_cuda_ok(cudaEventRecord(timing[2 * i + 1], native), "time normalization output");
  });
  stream.Synchronize();
  cpu_ns = thread_cpu_ns() - initial;
 }
 Json report(const gpu::DmaBacking& identity) {
  REQUIRE(pool.backing() == identity);
  REQUIRE(prepared == reader.resources());
  std::array<float, count> milliseconds{}, ready_ms{}, complete_ms{};
  for (unsigned i = 0; i < count; ++i) {
   REQUIRE(cudaEventElapsedTime(&ready_ms[i], timing.back(), timing[2 * i]) == cudaSuccess);
   REQUIRE(cudaEventElapsedTime(&complete_ms[i], timing.back(), timing[2 * i + 1]) == cudaSuccess);
  }
  for (unsigned i = 0; i < count; ++i) REQUIRE(cudaEventElapsedTime(&milliseconds[i], timing[2 * i], timing[2 * i + 1]) == cudaSuccess);
  REQUIRE(cudaMemcpy(cpu.data(), output.get(), cpu.size() * sizeof(float), cudaMemcpyDeviceToHost) == cudaSuccess);
  const auto digest = common::io::sha256_bytes({reinterpret_cast<const std::uint8_t*>(cpu.data()), cpu.size() * sizeof(float)});
  const auto after = reader.resources();
  return {
   {"fp32_sha256", common::io::sha256_hex(digest)}, {"consumer_cpu_ns", cpu_ns}, {"host_window_to_normalization_enqueue_ns", producer_ns}, {"gpu_window_to_input_ready_ms", ready_ms},
   {"gpu_window_to_normalization_complete_ms", complete_ms}, {"model_normalization_ms", milliseconds}, {"source_addresses", pointers},
   {"output_address", reinterpret_cast<std::uintptr_t>(output.get())}, {"final_output_bytes", cpu.size() * sizeof(float)}, {"validation_readback_outside_window", cpu.size() * sizeof(float)},
   {"timing_event_count", timing.size()}, {"registrations", prepared.registrations}, {"mapped_status_bytes", prepared.status_bytes},
   {"warm_registrations", after.registrations - prepared.registrations}, {"warm_status_allocations", after.status_allocations - prepared.status_allocations},
   {"warm_raw_host_allocations", after.raw_host_allocations - prepared.raw_host_allocations}, {"warm_streams", after.streams - prepared.streams}, {"warm_events", after.events - prepared.events}
  };
 }
};
void compare_consumers(bool raw) {
 PhysicalDataset fixture(raw, 432, 96);
 const auto object = fixture.publish(0, fixture.layout.shards);
 CompiledSources sources;
 const auto source = CompiledDataset::open(sources.select(object->path()));
 sources.require_unchanged();
 using Run = NormalizationRun;
 for (int ordinal = 0; ordinal < 2; ++ordinal) {
  auto& owner = fixture.pool(ordinal);
  owner.context().Bind();
  const auto backing = owner.backing();
  auto trace = std::make_shared<SliceTrace>();
  auto mapping = owner.ImportContext(owner.context(), {trace, SliceTrace::sample});
  std::array<std::string, 4> expected;
  for (const auto selection : {SourceTransfer::H2d, SourceTransfer::DmaRequired, SourceTransfer::GdrCopy}) {
   const auto label = std::string(frameworks::reflection::enum_name(selection));
   try {
    CompiledTransferWindow transfers;
    Run primary(source, *mapping, selection, trace->queue());
    Run contender(source, *mapping, selection, trace->queue());
    std::array<std::uint32_t, Run::count> order{};
    std::mt19937 rng(1199);
    std::iota(order.begin(), order.end(), 0U);
    primary.run(order);
    contender.run(order);
    const auto initial_pins = trace->pins.load(), initial_imports = trace->imports.load();
    REQUIRE(initial_imports == 1);
    REQUIRE(initial_pins == (selection == SourceTransfer::GdrCopy ? 1U : 0U));
    for (unsigned scenario = 0; scenario < 4; ++scenario) {
     const bool concurrent = scenario == 3;
     if (scenario != 2) {
      std::iota(order.begin(), order.end(), 16U * (scenario + 1));
      if (scenario) std::shuffle(order.begin(), order.end(), rng);
     }
     const std::array<std::string_view, 4> phases{"cold_range", "shuffled_miss", "cached_repeat", "competing"};
     trace->reset();
     mapping->ObserveResidency();
     const auto initial_host = transfers.counts().host.load();
     const auto start = Clock::now();
     std::future<void> second;
     if (concurrent) second = std::async(std::launch::async, [&] { contender.run(order); });
     primary.run(order);
     if (concurrent) second.get();
     const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
     const auto draws = order.size() * (1 + static_cast<unsigned>(concurrent));
     auto stats = trace->statistics(backing, start, seconds);
     CHECK(trace->pins.load() == initial_pins);
     CHECK(trace->imports.load() == initial_imports);
     stats.update(
      {{"initial_gdr_pins", initial_pins}, {"initial_context_imports", initial_imports}, {"warm_gdr_pins", trace->pins.load() - initial_pins},
       {"warm_context_imports", trace->imports.load() - initial_imports}});
     const auto first = primary.report(backing);
     const auto digest = first.at("fp32_sha256").get<std::string>();
     if (selection == SourceTransfer::H2d) expected[scenario] = digest;
     CHECK(digest == expected[scenario]);
     stats["primary"] = first;
     if (concurrent) {
      const auto other = contender.report(backing);
      CHECK(other.at("fp32_sha256") == digest);
      stats["competitor"] = other;
     }
     if (selection == SourceTransfer::DmaRequired) {
      if (scenario == 2) {
       CHECK(trace->disk_bytes.load() == 0);
       CHECK(trace->hits.load() == draws);
      } else
       CHECK(trace->disk_bytes.load() > 0);
     } else
      CHECK(trace->disk_bytes.load() == 0);
     const auto logical = draws * source.header().image_stride;
     stats.update(
      {{"benchmark", "compiled_slice_fp32"}, {"scenario", phases[scenario]}, {"draws", order}, {"route", label}, {"raw", raw}, {"device", ordinal}, {"pool_epoch", backing.epoch},
       {"handle_inode", backing.inode}, {"resident_bytes", backing.resident_bytes}, {"object", tensor::uuid_text(object->manifest().control.object)},
       {"generation", object->manifest().control.generation}, {"seconds", seconds}, {"images_per_second", static_cast<double>(draws) / seconds}, {"logical_bytes", logical},
       {"host_image_bytes", transfers.counts().host.load() - initial_host}});
     std::cout << stats.dump() << '\n';
    }
   } catch (const gpu::GdrTransportUnavailable& error) {
    REQUIRE(selection == SourceTransfer::GdrCopy);
    std::cout << Json{{"benchmark", "compiled_slice_fp32"}, {"device", ordinal}, {"route", label}, {"unqualified", error.what()}}.dump() << '\n';
    FAIL_CHECK("required fixed-allocation GDRCopy comparison unavailable: " << error.what());
   }
  }
 }
}
TEST_CASE("Exact file draws share persistent ranges through matched FP32 normalization", "[dma_file][compiled_consumers][dma_consumers]") { compare_consumers(false); }
TEST_CASE("Enrolled raw draws share persistent ranges through matched FP32 normalization", "[dma_raw][compiled_consumers][dma_consumers]") { compare_consumers(true); }
#endif
constexpr std::uint64_t baseline = 1'125'000'000, stretch = 1'750'000'000;
struct DiskTimeline {
 using Edge = DiskTransferObservation::Edge;
 using Time = Clock::time_point;
 struct Chunk {
  Time queued{}, submitted{}, completed{};
  unsigned size{}, shard{};
  std::uint64_t file_offset{}, user_data{};
 };
 struct Request {
  static constexpr auto max_chunks = (gpu::kDmaSlotBytes + 65535) / 65536;
  std::array<Chunk, max_chunks> chunks{};
  unsigned count{}, queued{}, submitted{}, completed{}, retries{}, partial{};
  Time visible{}, verified{}, published{};
  std::uint64_t sha{};
 };
 std::array<Request, detail::IntegrityWave::capacity> jobs{};
 unsigned chunk{};
 bool active{}, overflow{}, invalid{};
 static void observe(void* context, DiskTransferObservation::Stamp stamp) noexcept {
  auto& self = *static_cast<DiskTimeline*>(context);
  if (!self.active) return;
  if (stamp.draw >= self.jobs.size()) {
   self.overflow = true;
   return;
  }
  auto& job = self.jobs[stamp.draw];
  const auto index = stamp.offset / self.chunk;
  if (index >= job.chunks.size()) {
   self.overflow = true;
   return;
  }
  auto& part = job.chunks[index];
  const auto record = [&](Time& at) {
   if (at != Time{}) self.invalid = true;
   at = stamp.at;
  };
  if (stamp.cancellation || stamp.offset % self.chunk ||
      (stamp.edge != Edge::Queued && stamp.bytes && (stamp.bytes != part.size || stamp.shard != part.shard || stamp.file_offset != part.file_offset)))
   self.invalid = true;
  switch (stamp.edge) {
   case Edge::Queued:
    if (index != job.count++) self.invalid = true;
    part.size = stamp.bytes;
    part.shard = stamp.shard;
    part.file_offset = stamp.file_offset;
    record(part.queued);
    job.queued += stamp.bytes;
    break;
   case Edge::Submitted:
    if (!part.size || !stamp.user_data || stamp.result <= 0) self.invalid = true;
    part.user_data = stamp.user_data;
    record(part.submitted);
    ++job.submitted;
    break;
   case Edge::Original:
    if (stamp.result != static_cast<int>(part.size) || !part.user_data || stamp.user_data != part.user_data) self.invalid = true;
    record(part.completed);
    ++job.completed;
    break;
   case Edge::Retry: ++job.retries; break;
   case Edge::Partial: ++job.partial; break;
   case Edge::SubmissionFailed:
   case Edge::Unresolved:
   case Edge::Unsubmitted:
   case Edge::Unmatched:
   case Edge::Cancelled: self.invalid = true; break;
   case Edge::Visible: record(job.visible); break;
   case Edge::Verified:
    record(job.verified);
    job.sha = stamp.sha_gpu_ns;
    break;
   case Edge::Published: record(job.published); break;
  }
 }
};
struct Window {
 std::uint64_t cpu{}, controller_cpu{}, peak_bytes{}, depth{}, waits{}, verified{}, launches{}, registrations{}, allocations{}, status_bytes{};
 std::uint64_t bytes{}, padded{}, operations{}, samples{}, queue{}, retries{}, partial{}, verification{}, publication{}, sha{}, exceeded{}, overflow{}, capacity_ns{};
 std::array<std::uint64_t, 6> intervals{};
 struct Distribution {
  std::vector<std::uint64_t> ns;
  explicit Distribution(unsigned capacity) { ns.reserve(capacity); }
  void append(std::uint64_t elapsed, std::uint64_t& excess) {
   if (ns.size() == ns.capacity())
    ++excess;
   else
    ns.push_back(elapsed);
  }
  Json report() {
   std::ranges::sort(ns);
   if (ns.empty()) throw std::runtime_error("unmet storage interval: no verified GPU completions");
   const auto us = [&](unsigned p) { return static_cast<double>(ns[(ns.size() - 1) * p / 100]) / 1e3; };
   return {{"samples", ns.size()}, {"p50_us", us(50)}, {"p95_us", us(95)}, {"p99_us", us(99)}, {"max_us", us(100)}};
  }
 };
 // Sized before the synchronized start, including the smallest chunk at over
 // 7 GB/s per controller. Incomplete observations cannot qualify a window.
 Distribution latency{262144}, chunks{8388608};
 double rate() const { return static_cast<double>(bytes) / 60; }
 void include(DiskTimeline::Request& job, Clock::time_point start, std::uint64_t useful, std::uint64_t physical) {
  if (!job.count || job.queued != physical || job.count != job.completed || job.submitted != job.completed || job.visible > job.verified || job.verified > job.published ||
      job.chunks[0].submitted < start)
   throw std::runtime_error("incomplete physical DMA request observation");
  const bool inside = job.published < start + 60s;
  for (unsigned i = 0; i < job.count; ++i) {
   auto& part = job.chunks[i];
   if (part.queued == DiskTimeline::Time{} || part.submitted < part.queued || part.completed < part.submitted || job.visible < part.completed)
    throw std::runtime_error("inconsistent physical DMA chunk observation");
   if (inside) {
    chunks.append(std::chrono::duration_cast<std::chrono::nanoseconds>(part.completed - part.submitted).count(), overflow);
    queue += std::chrono::duration_cast<std::chrono::nanoseconds>(part.submitted - part.queued).count();
   }
  }
  if (inside) {
   const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(job.visible - job.chunks[0].submitted).count();
   latency.append(elapsed, overflow);
   exceeded += static_cast<std::uint64_t>(elapsed) > useful * 1'000'000'000ULL / baseline;
   intervals[(job.published - start) / 10s] += useful;
   verification += std::chrono::duration_cast<std::chrono::nanoseconds>(job.verified - job.visible).count();
   publication += std::chrono::duration_cast<std::chrono::nanoseconds>(job.published - job.verified).count();
   sha += job.sha;
   retries += job.retries;
   partial += job.partial;
   bytes += useful;
   padded += physical;
   operations += job.count;
   ++samples;
  }
  job = {};
 }
 Json statistics() {
  return {
   {"useful", bytes}, {"padded", padded}, {"padding", padded - bytes}, {"operations", operations}, {"images", samples}, {"verified_per_10s", intervals}, {"bytes_per_second", rate()},
   {"warm_file_registrations", registrations}, {"warm_status_allocations", allocations}, {"status_bytes", status_bytes}, {"thread_cpu_ns", cpu}, {"controller_worker_cpu_ns", controller_cpu},
   {"issuer_and_controller_cpu_ns", cpu + controller_cpu}, {"cpu_cores", static_cast<double>(cpu + controller_cpu) / 60e9}, {"Gb_per_second", rate() * 8e-9}, {"GB_per_second", rate() * 1e-9},
   {"peak_submitted_bytes", peak_bytes}, {"peak_submitted_requests", depth}, {"capacity_waits", waits}, {"gpu_verified", verified}, {"gpu_launches", launches}, {"sha256_gpu_ns", sha},
   {"source_capacity_ns", capacity_ns}, {"chunk_queue_ns_sum", queue}, {"visible_to_verified_ns_sum", verification}, {"verified_to_publication_ns_sum", publication},
   {"controller_dispatch_ns", dispatch}, {"interrupted_submissions", retries}, {"partial_submission_deferrals", partial}, {"observation_overflow", overflow}, {"target_exceedances", exceeded},
   {"submission_to_visible", latency.report()}, {"chunk_submission_to_cqe", chunks.report()}, {"baseline", baseline}, {"stretch", stretch}, {"stretch_fraction", rate() / stretch}
  };
 }
 std::uint64_t dispatch{};
};
TEST_CASE("Only complete, unique disk requests account useful bytes at publication", "[dma_file]") {
 using Edge = DiskTransferObservation::Edge;
 auto observation = std::make_unique<DiskTimeline>();
 observation->chunk = 65536;
 observation->active = true;
 const auto start = Clock::now();
 const auto emit = [&](Edge edge, unsigned offset, int result = 0, std::uint64_t id = 1) {
  DiskTimeline::observe(observation.get(), {.edge = edge, .at = start + 1ms, .offset = offset, .bytes = 65536, .result = result, .shard = 1, .file_offset = 4096 + offset, .user_data = id});
 };
 emit(Edge::Queued, 0);
 emit(Edge::Queued, 65536);
 emit(Edge::Submitted, 0, 1);
 emit(Edge::Partial, 65536, 1, 2);
 emit(Edge::Retry, 65536, -EINTR, 2);
 emit(Edge::Submitted, 65536, 1, 2);
 emit(Edge::Original, 65536, 65536, 2);
 auto& job = observation->jobs.front();
 CHECK_FALSE(observation->invalid);
 CHECK(job.completed == 1);
 CHECK(job.retries == 1);
 CHECK(job.partial == 1);
 SECTION("duplicate CQE") {
  emit(Edge::Original, 65536, 65536, 2);
  CHECK(observation->invalid);
 }
 SECTION("foreign CQE") {
  emit(Edge::Original, 0, 65536, 2);
  CHECK(observation->invalid);
 }
 SECTION("failed CQE") {
  emit(Edge::Original, 0, -EIO);
  CHECK(observation->invalid);
 }
 SECTION("unmatched CQE") {
  emit(Edge::Unmatched, 0, -ECANCELED, 137);
  CHECK(observation->invalid);
 }
 SECTION("bounded instrumentation") {
  emit(Edge::Original, DiskTimeline::Request::max_chunks * 65536, 65536);
  CHECK(observation->overflow);
 }
 SECTION("unresolved submission is not a CQE") {
  emit(Edge::Unresolved, 0);
  CHECK(observation->invalid);
  CHECK(job.completed == 1);
 }
 SECTION("missing and complete accounting") {
  Window measured;
  CHECK_THROWS(measured.include(job, start, 120000, 131072));
  CHECK(measured.bytes == 0);
  emit(Edge::Original, 0, 65536);
  CHECK_THROWS(measured.include(job, start, 120000, 131072));
  DiskTimeline::observe(observation.get(), {.edge = Edge::Visible, .at = start + 2ms});
  DiskTimeline::observe(observation.get(), {.edge = Edge::Verified, .at = start + 3ms, .sha_gpu_ns = 700});
  DiskTimeline::observe(observation.get(), {.edge = Edge::Published, .at = start + 4ms});
  REQUIRE_FALSE(observation->invalid);
  measured.include(job, start, 120000, 131072);
  CHECK_THROWS(measured.include(job, start, 120000, 131072));
  CHECK(measured.operations == 2);
  CHECK(measured.samples == 1);
  CHECK(measured.bytes == 120000);
  CHECK(measured.padded == 131072);
  CHECK(measured.sha == 700);
 }
}
struct Measurement {
 gpu::DeviceDmaPool* source{};
 std::unique_ptr<DiskTimeline> timeline = std::make_unique<DiskTimeline>();
 std::unique_ptr<FileDmaReader> reader;
 Json identity;
 fs::path controller;
 std::vector<TensorDraw> schedule;
 std::array<TensorFragment, detail::IntegrityWave::capacity> fragments{};
 std::uint64_t useful{}, physical{};
 unsigned depth{}, chunk{};
 TensorRead prefix(FileDmaReader& candidate, std::span<const TensorDraw> draws, Window* window = nullptr) {
  for (;;) {
   const auto observed = source->progress();
   auto report = candidate.read(draws, fragments);
   if (report.draws) {
    if (report.verified != report.draws || report.draws != report.fragments || report.cache_hits || report.repeats || !report.physical || report.cancellations ||
        report.useful != useful * report.draws || report.padded != physical * report.draws)
     throw std::runtime_error("reused, unverified or incomplete physical DMA payload");
    for (unsigned i = 0; i < report.fragments; ++i) {
     auto& fragment = fragments[i];
     if (!fragment.lease || fragment.relative || fragment.draw != i || fragment.payload != tensor::Payload::Image || fragment.lease.grant().request.key.useful_bytes != useful)
      throw std::runtime_error("disk image grant does not match scheduled request");
     fragment = {};
    }
    return report;
   }
   const auto waiting = Clock::now();
   if (!source->WaitProgress(observed)) throw std::runtime_error("DMA capacity lost");
   if (window) {
    ++window->waits;
    window->capacity_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - waiting).count();
   }
  }
 }
 TensorRead pass(FileDmaReader& candidate) {
  TensorRead total{};
  for (unsigned batch = 0; batch < schedule.size(); batch += 32) {
   auto remaining = std::span(schedule).subspan(batch, 32);
   while (!remaining.empty()) {
    const auto report = prefix(candidate, remaining);
    total.useful += report.useful;
    total.physical += report.physical;
    remaining = remaining.subspan(report.draws);
   }
  }
  return total;
 }
 explicit Measurement(PhysicalDataset& fixture, unsigned drive, std::uint64_t expected) : useful(expected) {
  const auto object = fixture.publish(drive, 1);
  auto& pool = fixture.pool(drive / 2);
  pool.context().Bind();
  source = &pool;
  const auto side = static_cast<unsigned>(fixture.spec.width);
  REQUIRE(object->manifest().control.version == 13);
  REQUIRE(object->membership().slots == 128);
  REQUIRE(useful == 3ULL * side * side * sizeof(float));
  for (std::uint32_t i = 0; i < object->membership().slots; ++i) {
   const auto selected = object->select(i);
   const auto& sample = selected.sample;
   REQUIRE(sample.width == side);
   REQUIRE(sample.height == side);
   REQUIRE(sample.channels == 3);
   REQUIRE(sample.dtype == static_cast<unsigned>(tensor::Type::Float32));
   REQUIRE(sample.layout == 1);
   REQUIRE(sample.row_stride == side * sizeof(float));
   REQUIRE(sample.plane_stride == side * sample.row_stride);
   REQUIRE(selected.image.useful == useful);
   REQUIRE(selected.image.padded <= gpu::kDmaSlotBytes);
   REQUIRE(selected.image.digest != tensor::Digest{});
   if (!i) physical = selected.image.padded;
   REQUIRE(selected.image.padded == physical);
   schedule.push_back({i, tensor::Payload::Image});
  }
  auto held = hold_guard(pool);
  double best = 0;
  for (const auto block : {65536U, 262144U, 1048576U, 4194304U})
   for (const auto requests : {1U, 4U, 8U, 16U, 32U}) {
    auto candidate = std::make_unique<FileDmaReader>(
     object, pool, FileDmaReader::application_consumer, DiskQueue{requests, block, false, {.context = timeline.get(), .cpu_clock = thread_cpu_ns, .timing = DiskTimeline::observe}});
    candidate->qualify();
    const auto begin = Clock::now();
    const auto sweep = pass(*candidate);
    const auto elapsed = std::chrono::duration<double>(Clock::now() - begin).count();
    const auto speed = static_cast<double>(sweep.useful) / elapsed;
    std::cout << Json{{"sweep", drive}, {"depth", requests}, {"chunk", block}, {"seconds", elapsed}, {"useful", sweep.useful}, {"operations", sweep.physical}}.dump() << '\n';
    if (speed > best) {
     best = speed;
     depth = requests;
     chunk = block;
     reader = std::move(candidate);
    }
   }
  check_guard(std::move(held));
  REQUIRE(reader);
  timeline->chunk = chunk;
  identity = receipt(*reader, *object, pool);
  identity.update(
   {{"stored_layout", "v13 planar RGB float32"}, {"width", side}, {"height", side}, {"useful_per_image", useful}, {"padded_per_image", physical},
    {"goal_ms", static_cast<double>(useful) * 1000.0 / baseline}, {"queue_depth", depth}, {"chunk", chunk}, {"cache", false}});
  controller = fs::path(identity.at("targets").at(0).at("topology").get<std::string>()).parent_path().parent_path();
 }
 Json telemetry() const {
  Json result = Json::object();
  const auto read = [&](const fs::path& path) {
   std::string text;
   if (std::getline(std::ifstream(path), text)) result[path.string()] = text;
  };
  read(controller / "state");
  read(fs::path(identity.at("targets").at(0).at("topology").get<std::string>()) / "stat");
  std::error_code error;
  for (const auto& directory : fs::directory_iterator(controller, error))
   if (directory.path().filename().native().starts_with("hwmon")) read(directory.path() / "temp1_input");
  return result;
 }
 Window run(Clock::time_point start, bool shuffle, unsigned seed) {
  std::mt19937 rng(seed);
  auto draws = schedule;
  if (shuffle) std::shuffle(draws.begin(), draws.end(), rng);
  Window result;
  timeline->active = true;
  std::size_t position = 0;
  std::this_thread::sleep_until(start);
  const auto resources = reader->resources();
  const auto cpu_start = thread_cpu_ns();
  if (!cpu_start) throw std::runtime_error("missing disk worker CPU clock");
  while (Clock::now() < start + 60s) {
   const auto remaining = 32 - (position % 32);
   const auto report = prefix(*reader, std::span(draws).subspan(position, remaining), &result);
   if (timeline->overflow || timeline->invalid) throw std::runtime_error("disk timing overflow or duplicate/malformed completion");
   if (!report.controller_cpu_ns) throw std::runtime_error("missing controller CPU clock");
   result.controller_cpu += report.controller_cpu_ns;
   result.dispatch += report.controller_wait.count();
   const auto operations = result.operations;
   const auto prior = result.samples;
   for (unsigned i = 0; i < report.draws; ++i) result.include(timeline->jobs[i], start, useful, physical);
   position += report.draws;
   if (position == draws.size()) {
    position = 0;
    if (shuffle) std::shuffle(draws.begin(), draws.end(), rng);
   }
   if (result.samples == prior) break;
   if (result.samples - prior != report.draws || result.operations - operations != report.physical) throw std::runtime_error("inconsistent disk completions");
   result.peak_bytes = std::max(result.peak_bytes, report.peak_bytes);
   result.depth = std::max<std::uint64_t>(result.depth, report.peak_depth);
   result.verified += report.verified;
   result.launches += report.verification_batches;
  }
  timeline->active = false;
  result.cpu = thread_cpu_ns() - cpu_start;
  const auto after = reader->resources();
  if (after != resources) throw std::runtime_error("warm disk DMA resources changed");
  result.registrations = after.registrations - resources.registrations;
  result.allocations = after.status_allocations - resources.status_allocations;
  result.status_bytes = after.status_bytes;
  return result;
 }
};
TEST_CASE("Completed GPU tensor bandwidth over matched sequential and shuffled windows", "[dma_throughput]") {
 const auto side = GENERATE(432, 480, 720, 960);
 const std::uint64_t expected = side == 480 ? 2'764'800 : side == 720 ? 6'220'800 : side == 960 ? 11'059'200 : 2'239'488;
 PhysicalDataset fixture(false, side);
 std::vector<Measurement> drives;
 drives.reserve(4);
 for (unsigned drive = 0; drive < 4; ++drive) drives.emplace_back(fixture, drive, expected);
 for (bool shuffle : {false, true})
  for (unsigned cohort = 0; cohort <= 4; ++cohort) {
   const unsigned first = cohort == 4 ? 0 : cohort;
   const unsigned count = cohort == 4 ? 4 : 1;
   std::array<std::array<double, 3>, 5> rates{};
   for (unsigned i = first; i < first + count; ++i) {
    auto& target = drives[i];
    for (unsigned warm = 0; warm < 20; ++warm) REQUIRE(target.pass(*target.reader).useful == expected * target.schedule.size());
    std::cout << target.identity.dump() << '\n';
   }
   for (unsigned window = 0; window < 3; ++window) {
    std::vector<std::future<Window>> samples;
    Json before = Json::array();
    for (unsigned i = first; i < first + count; ++i) before.push_back(drives[i].telemetry());
    const auto start = Clock::now() + 100ms;
    for (unsigned i = first; i < first + count; ++i) samples.emplace_back(std::async(std::launch::async, &Measurement::run, &drives[i], start, shuffle, window * 4 + i));
    std::array<double, 2> gpu_rates{};
    for (unsigned i = first; i < first + count; ++i) {
     auto sample = samples[i - first].get();
     rates[i][window] = sample.rate();
     rates[4][window] += sample.rate();
     gpu_rates[i / 2] += sample.rate();
     std::cout<<Json{{"drive",i},{"stored_side",side},{"useful_per_image",expected},{"goal_ms",static_cast<double>(expected)*1000.0/baseline},{"window",window},{"concurrency",count},{"shuffle",shuffle},{"seconds",60},{"before",before.at(i-first)},
      {"after",drives[i].telemetry()},{"completions",sample.statistics()}}.dump()<<'\n';
     CHECK(sample.overflow == 0);
     CHECK(sample.sha > 0);
     CHECK(sample.rate() >= static_cast<double>(baseline));
    }
    std::cout << Json{{"window", window}, {"useful_per_image", expected}, {"concurrency", count}, {"shuffle", shuffle}, {"gpu_bytes_per_second", gpu_rates}, {"aggregate", rates[4][window]}}.dump()
              << std::endl;
    CHECK(rates[4][window] >= static_cast<double>(count * baseline));
   }
   for (unsigned i = 0; i < rates.size(); ++i) {
    if (i < 4 && (i < first || i >= first + count)) continue;
    std::ranges::sort(rates[i]);
    std::cout << Json{{"drive", i == 4 ? "aggregate" : std::to_string(i)}, {"concurrency", count}, {"shuffle", shuffle}, {"median_bytes_per_second", rates[i][1]}}.dump() << '\n';
   }
  }
}
}  // namespace
}  // namespace mmltk::backend::data

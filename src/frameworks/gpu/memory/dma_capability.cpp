#include "platform/gpu-dma/usb/usb_vram_uapi.h"
#include "platform/gpu-dma/nvme/nvme_vram_uapi.h"
#include "dma_capability.h"
#include "device_dma_pool.h"
#include "detail/dma_receipt_watch.h"
#include "src/frameworks/serialization/reflected_json.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cuda.h>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <system_error>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <map>
#include <mutex>
#include <thread>
#include <poll.h>
#include <sys/eventfd.h>
#include <sstream>
#include <sys/sysmacros.h>
#include "src/common/io/file_digest.h"
#include "src/common/io/scoped_fd.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/process/subprocess_utils.h"
namespace mmltk::frameworks::gpu {
namespace {
namespace fs = std::filesystem;
std::string trusted_file(const fs::path& path, std::size_t maximum = 16384U, common::io::FileSnapshot* source = nullptr) {
 struct stat info{};
 if (::lstat(path.c_str(), &info) || !S_ISREG(info.st_mode) || info.st_uid || (info.st_mode & 0022) || fs::canonical(path) != path) throw std::runtime_error("untrusted DMA receipt " + path.string());
 std::string result;
 const auto snapshot = common::io::FileSnapshot::ReadContents(path, result, maximum);
 // Bind the ownership and mode check to the generation that supplied the bytes.
 if (snapshot.device != info.st_dev || snapshot.inode != info.st_ino || snapshot.changed_seconds != info.st_ctim.tv_sec || snapshot.changed_nanoseconds != info.st_ctim.tv_nsec)
  throw std::runtime_error("DMA receipt changed during admission " + path.string());
 if (source) *source = snapshot;
 return result;
}
std::string text(const fs::path& path) {
 std::ifstream stream(path);
 std::string result;
 if (!(stream >> result)) throw std::runtime_error("missing DMA identity " + path.string());
 return result;
}
struct RuntimePayload final {
 static constexpr auto path = "/usr/share/mmltk/nvidia-payload.json";
 static constexpr auto probe = "/opt/nvidia/libexec/mmltk-nccl-check";
 common::io::FileSnapshot source;
 nlohmann::json record = nlohmann::json::parse(trusted_file(path, 64U << 20, &source));
 const nlohmann::json& probe_digest() const { return record.at("artifacts").at(probe); }
};
const RuntimePayload& runtime_payload() {
 static const RuntimePayload payload{};
 payload.source.RequireUnchanged(RuntimePayload::path);
 if (payload.record.at("selection_sha256") != MMLTK_DMA_DONOR) throw std::runtime_error("wrong runtime payload");
 const auto& nccl = payload.record.at("nccl");
 if (nccl.at("probe") != RuntimePayload::probe || payload.probe_digest() != nccl.at("probe_sha256")) throw std::runtime_error("wrong publication probe selection");
 return payload;
}
std::string runtime_identity(const nlohmann::json& manifest) {
 const auto& record = runtime_payload().record;
 const auto& nccl = record.at("nccl");
 if (manifest.at("nccl") != nccl || record.at("artifacts").at(nccl.at("path").get<std::string>()) != nccl.at("sha256"))
  throw std::runtime_error("distributed NCCL package differs from the selected object");
 std::ifstream maps("/proc/self/maps");
 std::map<std::string, common::io::FileSnapshot> selected;
 common::io::Sha256Hasher digest;
 for (std::string line; std::getline(maps, line);) {
  std::istringstream fields(line);
  std::string range, protection, offset, path;
  unsigned major_id{}, minor_id{};
  char separator{};
  std::uint64_t inode{};
  if (!(fields >> range >> protection >> offset >> std::hex >> major_id >> separator >> minor_id >> std::dec >> inode >> path) || protection.find('x') == std::string::npos || !path.starts_with('/'))
   continue;
  const auto file = fs::path(path).filename().string();
  if (!record.at("artifacts").contains(path) && !file.starts_with("libtorch") && !file.starts_with("libc10") && !file.starts_with("libnccl.so") && !file.starts_with("libnvinfer") &&
      !file.starts_with("libcudart.so"))
   continue;
  if (file.starts_with("libnccl.so") && nccl.at("path") != path) throw std::runtime_error("substituted NCCL mapping " + path);
  const auto snapshot = common::io::FileSnapshot::Read(path);
  if (snapshot.inode != inode || snapshot.device != makedev(major_id, minor_id) || !record.at("artifacts").contains(path)) throw std::runtime_error("substituted GPU mapping " + path);
  selected.emplace(path, snapshot);
 }
 if (selected.empty()) throw std::runtime_error("no loaded GPU payload");
 static std::mutex guard;
 static std::map<std::string, common::io::FileSnapshot> verified;
 std::scoped_lock lock(guard);
 for (const auto& [path, snapshot] : selected) {
  const auto hash = common::io::parse_sha256_hex(record.at("artifacts").at(path).get<std::string>());
  if (!verified.contains(path) || verified.at(path) != snapshot) {
   if (common::io::sha256_file(path) != hash) throw std::runtime_error("changed GPU runtime " + path);
   snapshot.RequireUnchanged(path);
   verified[path] = snapshot;
  }
  digest.Update(hash);
 }
 return common::io::sha256_hex(digest.Finish());
}
void require_live_module(const std::string& name, const nlohmann::json& module, const std::string& version) {
 const auto path = fs::path("/sys/module") / name;
 std::ifstream notes(path / "notes/.note.gnu.build-id", std::ios::binary);
 std::array<std::uint8_t, 1024> bytes{};
 notes.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
 if (!notes.eof() || !notes.gcount() || module.at("note") != common::io::sha256_hex(common::io::sha256_bytes({bytes.data(), static_cast<std::size_t>(notes.gcount())})) ||
     text(path / "version") != version)
  throw std::runtime_error("live DMA module identity changed");
}
bool complete(const DmaIdentity& id) {
 if (id.package.size() != 64 || id.application.size() != 64 || id.runtime.size() != 64 || id.trial.empty() || id.boot.empty() || id.gpu_uuid.empty() || id.pci.empty() || id.producer.empty() ||
     id.consumers.empty() || id.topology.empty())
  return false;
 switch (id.route) {
  case DmaRoute::File:
  case DmaRoute::RawRegion: return !id.filesystem.empty() && !id.mount.empty() && !id.object.empty() && id.generation;
  case DmaRoute::Usb:
  case DmaRoute::Desktop: return !id.negotiated_format.empty() && !id.graphics_session.empty();
  case DmaRoute::Memory:
  case DmaRoute::PeerWrite: return true;
 }
 return false;
}
bool has_source_capacity(const DmaCapability& device) { return device.slot_count == kDmaSlots && device.slot_bytes == kDmaSlotBytes && device.resident_bytes >= kDmaSourceBytes; }
bool complete_evidence(const DmaEvidence& proof) {
 return proof.installed && !proof.fixture_only && complete(proof.identity) && proof.physical_transfer && proof.visible && proof.final_release && proof.exact_result && proof.all_consumers &&
        (proof.identity.route != DmaRoute::RawRegion || proof.explicit_raw_authority) && (!proof.identity.unlock || proof.unlock_boot_verified);
}
bool is_capture_route(DmaRoute route) { return route == DmaRoute::Usb || route == DmaRoute::Desktop; }
bool valid_capture_evidence(const DmaEvidence& proof) {
 return is_capture_route(proof.identity.route) && complete_evidence(proof) && !proof.identity.unlock && !proof.explicit_raw_authority && !proof.unlock_boot_verified;
}
bool usable_capture_exporter(const DmaCapability& device) { return device.state == DmaState::CheckPending && device.identity.route == DmaRoute::Memory && has_source_capacity(device); }
void set_capture_route(DmaIdentity& id, DmaRoute route, std::string graphics, std::string consumers, std::string negotiated = {}) {
 id.route = route;
 id.graphics_session = std::move(graphics);
 id.consumers = std::move(consumers);
 id.negotiated_format = std::move(negotiated);
}
}  // namespace
// The validator can call _Exit on unsafe scratch. Keep it isolated from application mappings.
void qualify_peer_publication(int source, int destination) {
 const auto& payload = runtime_payload();
 constexpr auto path = RuntimePayload::probe;
 common::io::ScopedFd executable(::open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
 if (executable.get() < 0) throw std::runtime_error("missing CUDA publication validator");
 const auto digests = common::io::try_file_digests(path, false);
 if (!digests || payload.probe_digest() != common::io::sha256_hex(digests->sha256)) throw std::runtime_error("substituted CUDA publication validator");
 const auto require_current = [&] {
  payload.source.RequireUnchanged(RuntimePayload::path);
  digests->snapshot.RequireUnchanged(executable.get(), path);
 };
 process::ArgvBuffer args({path, std::to_string(source), std::to_string(destination), "0"});
 require_current();
 const auto result = process::run_captured_child_process("CUDA publication CHECK", "publication validator", [&](int output, int errors) {
  process::prepare_captured_output_child(output, errors);
  ::fexecve(executable.get(), args.data(), environ);
  process::fail_child_setup(errors, process::ChildSetupStage::Exec);
 }, {}, std::chrono::seconds(90), -1, false);
 if (result.setup_failure) throw std::runtime_error(process::format_child_setup_failure(*result.setup_failure, "CUDA publication CHECK"));
 if (!WIFEXITED(result.status) || WEXITSTATUS(result.status) != 0) {
  const auto reason = WIFSIGNALED(result.status) ? "signal " + std::to_string(WTERMSIG(result.status)) : "exit " + std::to_string(WEXITSTATUS(result.status));
  throw std::runtime_error("CUDA publication CHECK " + reason + " " + result.output);
 }
 require_current();
}
DmaAdmission evaluate_dma(DmaCapability live, const std::optional<DmaEvidence>& verified, bool strict, bool active) {
 const auto& id = live.identity;
 const bool usable = live.state == DmaState::CheckPending || live.state == DmaState::Qualified;
 const bool match = usable && has_source_capacity(live) && verified && complete_evidence(*verified) && verified->identity == id;
 if (match) {
  live.state = DmaState::Qualified;
  live.reason.clear();
 } else {
  if (active || live.state == DmaState::Qualified || (verified && verified->identity != id))
   live.state = DmaState::Revoked;
  else if (usable && strict)
   live.state = DmaState::Refused;
  if (live.reason.empty()) live.reason = "current route lacks exact end-to-end DMA evidence";
 }
 return {std::move(live), match, !match && !strict && !active};
}
namespace {
const char* capture_receipt(DmaRoute route) {
 if (route == DmaRoute::Memory) return "/host/run/mmltk-dma/verified.json";
 if (route == DmaRoute::Usb) return "/host/run/mmltk-dma/usb.json";
 if (route == DmaRoute::Desktop) return "/host/run/mmltk-dma/desktop.json";
 throw std::invalid_argument("expected capture route");
}
void require_committed(DmaRoute route) {
 const auto* pending = route == DmaRoute::Usb ? "/host/var/lib/mmltk-dma/pending-usb.json" : "/host/var/lib/mmltk-dma/pending-desktop.json";
 struct stat state{};
 if (::lstat(pending, &state) == 0 || errno != ENOENT) throw std::runtime_error("capture confirmation pending or uncertain");
}
}  // namespace
CaptureReceipt committed_capture(DmaRoute route) {
 if (!is_capture_route(route)) throw std::invalid_argument("expected capture route");
 require_committed(route);
 CaptureReceipt receipt;
 const auto path = capture_receipt(route);
 const auto envelope = nlohmann::json::parse(trusted_file(path, 16384, &receipt.publication));
 receipt.nonce = envelope.at("nonce").get<std::string>();
 receipt.evidence = serialization::decode_reflected_json<DmaEvidence>(envelope.at("evidence").dump(), {16384, 256});
 const auto& proof = receipt.evidence;
 const auto& id = proof.identity;
 if (receipt.nonce.size() != 36 || envelope.size() != 2 || id.route != route || !valid_capture_evidence(proof)) throw std::runtime_error("incomplete or foreign capture confirmation");
 const auto boot = nlohmann::json::parse(trusted_file(capture_receipt(DmaRoute::Memory), 16384, &receipt.boot));
 if (boot.at("boot") != id.boot || boot.at("package") != id.package || boot.at("trial") != id.trial || boot.at("selection") != MMLTK_DMA_SELECTION || boot.at("action") != "verify" ||
     id.boot != text("/proc/sys/kernel/random/boot_id"))
  throw std::runtime_error("capture boot confirmation changed");
 receipt.publication.RequireUnchanged(path);
 require_committed(route);
 return receipt;
}
bool CaptureReceipt::matches_exporter(const DmaCapability& device) const {
 if (!usable_capture_exporter(device) || !valid_capture_evidence(evidence)) return false;
 const auto& id = evidence.identity;
 auto expected = device.identity;
 set_capture_route(expected, id.route, id.graphics_session, id.consumers, id.negotiated_format);
 // USB has a separate authenticated producer. Desktop uses the exporter itself.
 if (id.route == DmaRoute::Usb) expected.producer = id.producer;
 return expected == id;
}
bool CaptureReceipt::current(const CaptureGraphics& graphics) const noexcept {
 if (graphics.identity.empty() || !graphics.withdrawn.stop_possible() || graphics.withdrawn.stop_requested() || graphics.identity != evidence.identity.graphics_session) return false;
 try {
  publication.RequireUnchanged(capture_receipt(evidence.identity.route));
  boot.RequireUnchanged(capture_receipt(DmaRoute::Memory));
  require_committed(evidence.identity.route);
  return !graphics.withdrawn.stop_requested();
 } catch (...) { return false; }
}
struct CaptureDmaProof::State {
 detail::DmaReceiptWatch receipt;
 CaptureGraphics graphics;
 int exporter;
 common::io::ScopedFd interrupt;
 std::jthread watcher;
 State(DmaRoute route, CaptureGraphics surface, int fd) : receipt(capture_receipt(route)), graphics(std::move(surface)), exporter(fd), interrupt(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {
  if (interrupt.get() < 0 || exporter < 0 || !graphics.withdrawn.stop_possible()) throw std::runtime_error("capture revocation unavailable");
 }
 bool current() const noexcept {
  pollfd event{exporter, POLLIN, 0};
  return !graphics.withdrawn.stop_requested() && !receipt.changed() && ::poll(&event, 1, 0) == 0;
 }
};
CaptureDmaProof::CaptureDmaProof(DmaRoute route, CaptureGraphics surface, int fd) : state_(std::make_shared<State>(route, std::move(surface), fd)) {}
const std::string& CaptureDmaProof::graphics() const noexcept { return state_->graphics.identity; }
bool CaptureDmaProof::current() const noexcept { return state_->current(); }
void CaptureDmaProof::Observe(std::function<void()> lose) {
 auto* state = state_.get();
 state->watcher = std::jthread([state, lose = std::move(lose)](std::stop_token stop) {
  const auto wake = [state] {
   while (::eventfd_write(state->interrupt.get(), 1) < 0 && errno == EINTR) {}
  };
  std::stop_callback done(stop, wake);
  std::stop_callback changed(state->graphics.withdrawn, wake);
  pollfd events[] = {{state->receipt.descriptor(), POLLIN, 0}, {state->exporter, POLLIN, 0}, {state->interrupt.get(), POLLIN, 0}};
  int status;
  do { status = ::poll(events, 3, -1); } while (status < 0 && errno == EINTR);
  if (!stop.stop_requested()) lose();
 });
}
CaptureQualification::CaptureQualification(CaptureGraphics graphics) : graphics_(std::move(graphics)), signal_(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {
 if (signal_.get() < 0) throw std::system_error(errno, std::generic_category(), "capture qualification event");
 if (graphics_.identity.empty() || !current()) throw std::runtime_error("capture requires a current presentation session");
}
bool CaptureQualification::current() const noexcept { return finished_.load() != -1 && graphics_.withdrawn.stop_possible() && !graphics_.withdrawn.stop_requested(); }
void CaptureQualification::begin(DeviceDmaPool& pool, DmaCapability live, DmaRoute route, std::string consumers) {
 if (pool_ || !current() || !usable_capture_exporter(live) || !is_capture_route(route)) throw std::runtime_error("production capture requires the current verified exporter");
 proof_.emplace(DmaRoute::Memory, graphics_, pool.revocation_fd());
 identity_ = std::move(live.identity);
 set_capture_route(identity_, route, graphics_.identity, std::move(consumers));
 if (route == DmaRoute::Usb) identity_.producer = verified_dma_producer(route);
 pool_ = &pool;
}
void CaptureQualification::bind(std::string negotiated) {
 if (!proof_ || !proof_->current() || negotiated.empty() || negotiated.size() > 256 || (!identity_.negotiated_format.empty() && negotiated != identity_.negotiated_format))
  throw std::runtime_error("capture qualification lost its admitted mode or exporter");
 identity_.negotiated_format = std::move(negotiated);
}
void CaptureQualification::signal() noexcept {
 while (::eventfd_write(signal_.get(), 1) < 0 && errno == EINTR) {}
}
std::shared_ptr<CaptureRead> CaptureQualification::select(DeviceDmaPool* pool, CaptureProduct product) {
 if (!pool || !product.session || !product.generation || !product.ordinal || !product.model || !product.revision || !current() || finished_.load() || outstanding_.load() || (pool_ && pool != pool_))
  return {};
 auto read = std::make_shared<CaptureRead>(CaptureRead::Selection{}, product);
 auto run = shared_from_this();
 std::uint64_t idle = 0;
 if (!outstanding_.compare_exchange_strong(idle, product.revision)) return {};
 // Only the winning checkout owns the claim its destructor may abandon.
 selected_pool_.store(pool);
 read->run_ = std::move(run);
 return read;
}
CaptureRead::~CaptureRead() {
 if (!run_ || run_->released_.load()) return;
 // A discarded candidate can be superseded before native publication.
 // A committed candidate lost without physical completion cannot.
 if (committed_.load())
  run_->finish(false);
 else {
  run_->outstanding_.store(0);
  if (run_->finished_.load()) run_->signal();
 }
}
void CaptureRead::committed(CaptureProduct product) noexcept {
 if (product != product_)
  run_->finish(false);
 else
  committed_.store(true, std::memory_order_release);
}
void CaptureRead::released(std::uint64_t revision, bool success) noexcept {
 if (run_->released_.load()) return;
 if (!success || product_.revision != revision || !committed_.load(std::memory_order_acquire)) {
  run_->finish(false);
  return;
 }
 run_->released_.store(product_.session, std::memory_order_release);
 run_->signal();
}
void CaptureQualification::retire(std::uint64_t session, bool clean) noexcept {
 if (!clean || !session) return finish(false);
 retired_.store(session, std::memory_order_release);
 signal();
}
void CaptureQualification::finish(bool clean) noexcept {
 if (!clean)
  finished_.store(-1);
 else {
  int pending = 0;
  finished_.compare_exchange_strong(pending, 1);
 }
 signal();
}
void CaptureQualification::await_stop(std::stop_token stop, std::chrono::milliseconds timeout) {
 using namespace std::chrono;
 std::stop_callback cancel(stop, [this] { finish(false); });
 std::stop_callback withdraw(graphics_.withdrawn, [this] { finish(false); });
 auto deadline = steady_clock::now() + timeout;
 bool settling = false;
 for (;;) {
  const int finished = finished_.load(std::memory_order_acquire);
  if (finished < 0 || stop.stop_requested() || !current()) throw std::runtime_error("Capture verification cancelled or physical settlement failed");
  if (finished > 0) {
   const auto session = retired_.load(std::memory_order_acquire);
   const auto released = released_.load(std::memory_order_acquire);
   if (!outstanding_.load() || (session && released && session != released)) {
    finish(false);
    throw std::runtime_error("No matching analyzed capture was presented");
   }
   if (session && released && steady_clock::now() < deadline) return;
   if (!settling) deadline = std::min(deadline, steady_clock::now() + seconds(30));
   settling = true;
  }
  const auto remaining = ceil<milliseconds>(deadline - steady_clock::now());
  pollfd event{signal_.get(), POLLIN, 0};
  const auto status = remaining.count() > 0 ? ::poll(&event, 1, static_cast<int>(std::min(remaining, milliseconds(600000)).count())) : 0;
  if (status < 0 && errno == EINTR) continue;
  if (status <= 0 || !(event.revents & POLLIN)) {
   finish(false);
   throw std::runtime_error("Capture verification expired or lost its settlement signal");
  }
  eventfd_t value;
  while (::eventfd_read(signal_.get(), &value) < 0 && errno == EINTR) {}
 }
}
DmaEvidence CaptureQualification::result(const std::string& session) const {
 if (finished_.load(std::memory_order_acquire) != 1 || !retired_.load(std::memory_order_acquire) || released_.load(std::memory_order_acquire) != retired_.load() || !proof_ || !proof_->current() ||
     session != graphics_.identity || !complete(identity_) || !pool_ || selected_pool_.load() != pool_)
  throw std::runtime_error("capture requires a matched analyzed result, graphics release and clean stop in this session");
 auto live = pool_->Recheck();
 set_capture_route(live.identity, identity_.route, session, identity_.consumers, identity_.negotiated_format);
 if (identity_.route == DmaRoute::Usb) live.identity.producer = verified_dma_producer(identity_.route);
 DmaEvidence evidence{.identity = identity_, .installed = true, .physical_transfer = true, .visible = true, .final_release = true, .exact_result = true, .all_consumers = true};
 if (!evaluate_dma(std::move(live), evidence, true, true).admitted || !proof_->current()) throw std::runtime_error("capture exporter or producer changed before confirmation");
 return evidence;
}
DmaAdmission inspect_capture_dma(DmaCapability live, DmaRoute route, std::string graphics, std::string consumers, std::string negotiated, bool strict, bool active) {
 if (!is_capture_route(route)) throw std::invalid_argument("expected capture route");
 auto& id = live.identity;
 set_capture_route(id, route, std::move(graphics), std::move(consumers), std::move(negotiated));
 std::optional<DmaEvidence> proof;
 try {
  if (live.state != DmaState::CheckPending) throw std::runtime_error(live.reason.empty() ? "capture exporter unavailable" : live.reason);
  if (route == DmaRoute::Usb) id.producer = verified_dma_producer(route);
  if (id.graphics_session.empty()) throw std::runtime_error("capture graphics session unavailable");
  auto candidate = committed_capture(route).evidence;
  if (id.negotiated_format.empty() && !active) {
   // Only nominate a candidate. The actual producer must bind the full
   // mode before any stream is accepted.
   id.negotiated_format = candidate.identity.negotiated_format;
  }
  if (candidate.identity != id) live.reason = "changed capture package, device, topology, mode, graphics session or consumers";
  proof.emplace(std::move(candidate));
 } catch (const std::exception& error) { live.reason = std::string(error.what()).substr(0, 512); }
 return evaluate_dma(std::move(live), proof, strict, active);
}
std::string verified_dma_producer(DmaRoute route) {
 const auto receipt = nlohmann::json::parse(trusted_file("/host/run/mmltk-dma/verified.json"));
 const auto bytes = trusted_file("/host/usr/local/lib/mmltk-dma/manifest.json", 32U << 20);
 const auto manifest = nlohmann::json::parse(bytes);
 const auto package = common::io::sha256_hex(common::io::sha256_bytes({reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()}));
 utsname kernel{};
 if (::uname(&kernel) || receipt.at("boot") != text("/proc/sys/kernel/random/boot_id") || receipt.at("kernel") != std::string(kernel.release) || receipt.at("package") != package ||
     trusted_file("/host/var/lib/mmltk-dma/enrolled", 65) != package + "\n" || manifest.at("selection") != MMLTK_DMA_SELECTION || receipt.at("selection") != MMLTK_DMA_SELECTION ||
     manifest.at("files").at("kernel.notes") != receipt.at("kernel_notes"))
  throw std::runtime_error("DMA package or boot changed");
 if (route == DmaRoute::File) {
  if (receipt.at("file_uapi") != MMLTK_FILE_DMA_UAPI || manifest.at("files").at("io_uring.h") != MMLTK_FILE_DMA_UAPI) throw std::runtime_error("unverified file DMA UAPI");
  return receipt.at("kernel_notes").get<std::string>() + "/" + MMLTK_FILE_DMA_UAPI;
 }
 if (route != DmaRoute::RawRegion && route != DmaRoute::Usb) throw std::invalid_argument("expected installed DMA producer");
 const bool usb = route == DmaRoute::Usb;
 const auto name = usb ? "usb_vram" : "nvme_vram";
 const auto abi = usb ? USB_VRAM_ABI : NVME_VRAM_ABI;
 const auto uapi = usb ? MMLTK_USB_DMA_UAPI : MMLTK_RAW_DMA_UAPI;
 const auto& module = manifest.at("producers").at(name);
 if (module.at("abi") != abi || module != receipt.at("producers").at(name) || module.at("uapi") != uapi) throw std::runtime_error(std::string("unverified DMA producer ") + name);
 require_live_module(name, module, std::to_string(abi));
 return module.at("note").get<std::string>() + "/" + uapi;
}
std::string_view dma_package_selection() noexcept { return MMLTK_DMA_SELECTION; }
DmaCapability inspect_dma_exporter(int device) {
 DmaCapability result;
 auto& id = result.identity;
 try {
  CUuuid uuid{};
  ensure_cuda_driver_ok(cuDeviceGetUuid(&uuid, device), "GPU DMA UUID");
  id.gpu_uuid = "GPU-";
  for (unsigned i = 0; i < 16; ++i) {
   if (i == 4 || i == 6 || i == 8 || i == 10) id.gpu_uuid += '-';
   id.gpu_uuid += std::format("{:02x}", static_cast<unsigned char>(uuid.bytes[i]));
  }
  std::array<char, 32> pci{};
  ensure_cuda_driver_ok(cuDeviceGetPCIBusId(pci.data(), static_cast<int>(pci.size()), device), "GPU DMA PCI");
  id.pci = pci.data();
  std::ranges::transform(id.pci, id.pci.begin(), [](unsigned char value) { return static_cast<char>(std::tolower(value)); });
  id.boot = text("/proc/sys/kernel/random/boot_id");
  const fs::path root("/host");
  const auto enrolled = root / "var/lib/mmltk-dma/enrolled";
  if (!fs::exists(enrolled)) {
   result.reason = "no enrolled GPU DMA package";
   return result;
  }
  result.state = DmaState::Installed;
  id.package = trusted_file(enrolled, 65);
  if (id.package.size() != 65 || id.package.back() != '\n') throw std::runtime_error("invalid GPU DMA enrollment");
  id.package.pop_back();
  const auto verification = root / "run/mmltk-dma/verified.json";
  if (!fs::exists(verification)) {
   result.reason = "live exporter verification pending";
   return result;
  }
  const auto receipt = nlohmann::json::parse(trusted_file(verification));
  const auto manifest_bytes = trusted_file(root / "usr/local/lib/mmltk-dma/manifest.json", 32U << 20);
  const auto manifest = nlohmann::json::parse(manifest_bytes);
  const auto state = root / "var/lib/mmltk-dma";
  const auto active = nlohmann::json::parse(trusted_file(state / "active.json"));
  const auto trial = nlohmann::json::parse(trusted_file(state / "trial.json"));
  id.trial = receipt.at("trial").get<std::string>();
  id.unlock = fs::exists("/sys/module/gpu_unlock");
  std::ifstream notes_file("/sys/kernel/notes", std::ios::binary);
  std::array<std::uint8_t, 65536> kernel{};
  notes_file.read(reinterpret_cast<char*>(kernel.data()), kernel.size());
  if (!notes_file.eof() || !notes_file.gcount() || receipt.at("kernel_notes") != common::io::sha256_hex(common::io::sha256_bytes({kernel.data(), static_cast<std::size_t>(notes_file.gcount())})) ||
      manifest.at("files").at("kernel.notes") != receipt.at("kernel_notes") || manifest.at("modules") != receipt.at("modules") || manifest.at("selection") != MMLTK_DMA_SELECTION ||
      receipt.at("selection") != MMLTK_DMA_SELECTION ||
      common::io::sha256_hex(common::io::sha256_bytes({reinterpret_cast<const std::uint8_t*>(manifest_bytes.data()), manifest_bytes.size()})) != id.package || id.unlock ||
      receipt.at("unlock") != false || trial.at("nonce") != id.trial || active.at("nonce") != id.trial || active.at("package") != id.package || trial.at("package") != id.package ||
      active.at("boot") != id.boot || (fs::exists(state / "closed.json") && nlohmann::json::parse(trusted_file(state / "closed.json")).at("nonce") == id.trial))
   throw std::runtime_error("changed DMA selection, kernel or trial");
  const auto& target = receipt.at("devices").at(id.pci);
  utsname system{};
  if (::uname(&system) || receipt.at("schema") != 1 || receipt.at("action") != "verify" || receipt.at("package") != id.package || receipt.at("kernel") != std::string(system.release) ||
      receipt.at("boot") != id.boot || receipt.at("driver") != MMLTK_DMA_DRIVER || receipt.at("uapi") != MMLTK_DMA_UAPI || receipt.at("donor") != MMLTK_DMA_DONOR ||
      text("/usr/share/mmltk/nvidia-selection.sha256") != MMLTK_DMA_DONOR || target.at("uuid") != id.gpu_uuid || target.at("bar_bytes").get<std::uint64_t>() < kDmaSourceBytes)
   throw std::runtime_error("DMA boot, driver, UAPI, donor or physical GPU changed");
  const auto device_path = fs::path("/sys/bus/pci/devices") / id.pci;
  std::ifstream resources(device_path / "resource");
  std::string bar0;
  std::getline(resources, bar0);
  std::uint64_t first{}, last{};
  const auto domain = device_path / "iommu_group";
  if (!(resources >> std::hex >> first >> last) || !first || last < first || first != target.at("bar_start").get<std::uint64_t>() || last - first + 1 != target.at("bar_bytes").get<std::uint64_t>() ||
      (fs::exists(domain) ? text(domain / "type") : "none") != target.at("domain").get<std::string>())
   throw std::runtime_error("DMA PCI BAR or IOMMU domain changed");
  for (const auto& [name, module] : receipt.at("modules").items()) {
   if (name != "nvidia" && name != "nvidia_modeset" && name != "nvidia_uvm" && name != "nvidia_drm") throw std::runtime_error("unknown DMA module");
   require_live_module(name, module, MMLTK_DMA_DRIVER);
  }
  if (receipt.at("modules").size() != 4) throw std::runtime_error("incomplete GPU DMA module set");
  const auto application = fs::canonical("/proc/self/exe");
  static const auto application_file = common::io::FileSnapshot::Read(application);
  static const auto application_hash = common::io::sha256_hex(common::io::sha256_file(application));
  application_file.RequireUnchanged(application);
  id.application = application_hash;
  id.producer = MMLTK_DMA_DRIVER;
  id.runtime = runtime_identity(manifest);
  id.topology = std::format("{}:{}:{}:{}", id.pci, target.at("bar_start").get<std::uint64_t>(), target.at("bar_bytes").get<std::uint64_t>(), target.at("domain").get<std::string>());
  result.state = DmaState::CheckPending;
 } catch (const std::exception& error) {
  result.state = DmaState::Refused;
  result.reason = std::string(error.what()).substr(0, 512);
 }
 return result;
}
}  // namespace mmltk::frameworks::gpu

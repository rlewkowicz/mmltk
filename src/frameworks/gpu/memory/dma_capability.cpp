#include "usb/usb_vram_uapi.h"
#include "nvme/nvme_vram_uapi.h"
#include "dma_capability.h"
#include "device_dma_pool.h"
#include "detail/dma_receipt_watch.h"
#include "frameworks/serialization/reflected_json.h"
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
#include "common/io/poll.h"
#include <sys/eventfd.h>
#include <sstream>
#include <sys/sysmacros.h>
#include "common/io/file_digest.h"
#include "common/io/scoped_fd.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/process/subprocess_utils.h"

namespace mmltk::frameworks::gpu {
namespace {
/// Provides path validation for receipts, loaded artifacts and device topology.
namespace fs = std::filesystem;

/// Reads a bounded root-owned receipt and rejects noncanonical paths, group or public write access
/// and file changes.
std::string trusted_file(const fs::path& path, std::size_t maximum = 16384U,
                         common::io::FileSnapshot* source = nullptr) {
  struct stat info{};
  if (::lstat(path.c_str(), &info) || !S_ISREG(info.st_mode) || info.st_uid ||
      (info.st_mode & 0022) || fs::canonical(path) != path)
    throw std::runtime_error("untrusted DMA receipt " + path.string());
  std::string result;
  const auto snapshot = common::io::FileSnapshot::ReadContents(path, result, maximum);
  // Bind the ownership and mode check to the generation that supplied the bytes.
  if (snapshot.device != info.st_dev || snapshot.inode != info.st_ino ||
      snapshot.changed_seconds != info.st_ctim.tv_sec ||
      snapshot.changed_nanoseconds != info.st_ctim.tv_nsec)
    throw std::runtime_error("DMA receipt changed during admission " + path.string());
  if (source)
    *source = snapshot;
  return result;
}

/// Reads the first identity token from a system file or throws if absent.
std::string text(const fs::path& path) {
  std::ifstream stream(path);
  std::string result;
  if (!(stream >> result))
    throw std::runtime_error("missing DMA identity " + path.string());
  return result;
}

/// Caches the selected GPU runtime inventory and the file generation supplying it.
struct RuntimePayload final {
  /// Canonical path to the installed GPU payload manifest.
  static constexpr auto path = "/usr/share/mmltk/nvidia-payload.json";
  /// Selected standalone executable for validating peer publication.
  static constexpr auto probe = "/opt/nvidia/libexec/mmltk-nccl-check";
  /// Anchors later checks to the original manifest generation.
  common::io::FileSnapshot source;
  /// Parsed inventory of packaged libraries, artifacts and validator selection.
  nlohmann::json record;
  /// Hexadecimal SHA-256 digest of the complete manifest bytes.
  std::string identity;

  /// Reads at most 64 MiB of trusted inventory and derives its runtime identity.
  RuntimePayload() {
    const auto bytes = trusted_file(path, 64U << 20, &source);
    record = nlohmann::json::parse(bytes);
    identity = common::io::sha256_hex(common::io::sha256_bytes(
        {reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()}));
  }

  /// Borrows the validator digest listed under the selected artifact path.
  const nlohmann::json& probe_digest() const { return record.at("artifacts").at(probe); }
};

/// Rechecks cached manifest identity, donor selection and validator consistency before reuse.
const RuntimePayload& runtime_payload() {
  static const RuntimePayload payload{};
  payload.source.RequireUnchanged(RuntimePayload::path);
  if (payload.record.at("selection_sha256") != MMLTK_DMA_DONOR)
    throw std::runtime_error("wrong runtime payload");
  const auto& nccl = payload.record.at("nccl");
  if (nccl.at("probe") != RuntimePayload::probe ||
      payload.probe_digest() != nccl.at("probe_sha256"))
    throw std::runtime_error("wrong publication probe selection");
  return payload;
}

/// Checks loaded GPU mappings against the selected inventory and returns its stable digest.
std::string runtime_identity() {
  const auto& payload = runtime_payload();
  const auto& record = payload.record;
  const auto& nccl = record.at("nccl");
  if (record.at("artifacts").at(nccl.at("path").get<std::string>()) != nccl.at("sha256"))
    throw std::runtime_error("distributed NCCL package differs from the selected object");
  std::ifstream maps("/proc/self/maps");
  std::map<std::string, common::io::FileSnapshot> selected;
  for (std::string line; std::getline(maps, line);) {
    std::istringstream fields(line);
    std::string range, protection, offset, path;
    unsigned major_id{}, minor_id{};
    char separator{};
    std::uint64_t inode{};
    if (!(fields >> range >> protection >> offset >> std::hex >> major_id >> separator >>
          minor_id >> std::dec >> inode >> path) ||
        protection.find('x') == std::string::npos || !path.starts_with('/'))
      continue;
    const auto file = fs::path(path).filename().string();
    if (!record.at("artifacts").contains(path) && !file.starts_with("libtorch") &&
        !file.starts_with("libc10") && !file.starts_with("libnccl.so") &&
        !file.starts_with("libnvinfer") && !file.starts_with("libcudart.so"))
      continue;
    if (file.starts_with("libnccl.so") && nccl.at("path") != path)
      throw std::runtime_error("substituted NCCL mapping " + path);
    const auto snapshot = common::io::FileSnapshot::Read(path);
    if (snapshot.inode != inode || snapshot.device != makedev(major_id, minor_id) ||
        !record.at("artifacts").contains(path))
      throw std::runtime_error("substituted GPU mapping " + path);
    selected.emplace(path, snapshot);
  }
  if (selected.empty())
    throw std::runtime_error("no loaded GPU payload");
  static std::mutex guard;
  static std::map<std::string, common::io::FileSnapshot> verified;
  std::scoped_lock lock(guard);
  for (const auto& [path, snapshot] : selected) {
    const auto hash =
        common::io::parse_sha256_hex(record.at("artifacts").at(path).get<std::string>());
    if (!verified.contains(path) || verified.at(path) != snapshot) {
      if (common::io::sha256_file(path) != hash)
        throw std::runtime_error("changed GPU runtime " + path);
      snapshot.RequireUnchanged(path);
      verified[path] = snapshot;
    }
  }
  // Lazy loading changes the mapped subset, not the selected runtime. Each
  // observed mapping remains checked above against this immutable inventory.
  return payload.identity;
}

/// Requires the loaded module's build note and version to match enrollment.
void require_live_module(const std::string& name, const nlohmann::json& module,
                         const std::string& version) {
  const auto path = fs::path("/sys/module") / name;
  std::ifstream notes(path / "notes/.note.gnu.build-id", std::ios::binary);
  std::array<std::uint8_t, 1024> bytes{};
  notes.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  if (!notes.eof() || !notes.gcount() ||
      module.at("note") != common::io::sha256_hex(common::io::sha256_bytes(
                               {bytes.data(), static_cast<std::size_t>(notes.gcount())})) ||
      text(path / "version") != version)
    throw std::runtime_error("live DMA module identity changed");
}

/// Checks common identity fields and the additional evidence required by each route.
bool complete(const DmaIdentity& id) {
  if (id.application.size() != 64 || id.runtime.size() != 64 || id.boot.empty() ||
      id.gpu_uuid.empty() || id.pci.empty() || id.producer.empty() || id.consumers.empty() ||
      id.topology.empty())
    return false;
  switch (id.route) {
    case DmaRoute::File:
    case DmaRoute::RawRegion:
      return !id.filesystem.empty() && !id.mount.empty() && !id.object.empty() && id.generation;
    case DmaRoute::Usb:
    case DmaRoute::Desktop:
      return !id.negotiated_format.empty() && !id.graphics_session.empty();
    case DmaRoute::Memory:
    case DmaRoute::PeerWrite:
      return true;
  }
  return false;
}

/// Requires the fixed slot geometry and enough resident bytes for all payloads.
bool has_source_capacity(const DmaCapability& device) {
  return device.slot_count == kDmaSlots && device.slot_bytes == kDmaSlotBytes &&
         device.resident_bytes >= kDmaSourceBytes;
}

/// Rejects synthetic, partial or unauthorized evidence and mismatched boot verification.
bool complete_evidence(const DmaEvidence& proof) {
  return proof.installed && !proof.fixture_only && complete(proof.identity) &&
         proof.physical_transfer && proof.visible && proof.final_release && proof.exact_result &&
         proof.all_consumers &&
         (proof.identity.route != DmaRoute::RawRegion || proof.explicit_raw_authority) &&
         (proof.identity.unlock == proof.unlock_boot_verified);
}

/// Identifies routes that need a negotiated capture mode and graphics session.
bool is_capture_route(DmaRoute route) {
  return route == DmaRoute::Usb || route == DmaRoute::Desktop;
}

/// Requires complete physical capture evidence without unrelated raw-storage authority.
bool valid_capture_evidence(const DmaEvidence& proof) {
  return is_capture_route(proof.identity.route) && complete_evidence(proof) &&
         !proof.explicit_raw_authority;
}

/// Accepts a provisional memory exporter only with the full source arena present.
bool usable_capture_exporter(const DmaCapability& device) {
  return device.state == DmaState::CheckPending && device.identity.route == DmaRoute::Memory &&
         has_source_capacity(device);
}

/// Specializes exporter identity with capture route, graphics session, consumers and mode.
void set_capture_route(DmaIdentity& id, DmaRoute route, std::string graphics, std::string consumers,
                       std::string negotiated = {}) {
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
  if (executable.get() < 0)
    throw std::runtime_error("missing CUDA publication validator");
  const auto digests = common::io::try_file_digests(path, false);
  if (!digests || payload.probe_digest() != common::io::sha256_hex(digests->sha256))
    throw std::runtime_error("substituted CUDA publication validator");
  const auto require_current = [&] {
    payload.source.RequireUnchanged(RuntimePayload::path);
    digests->snapshot.RequireUnchanged(executable.get(), path);
  };
  process::ArgvBuffer args({path, std::to_string(source), std::to_string(destination), "0"});
  require_current();
  const auto result = process::run_captured_child_process(
      "CUDA publication CHECK", "publication validator", process::captured_exec([&](int) noexcept {
        ::fexecve(executable.get(), args.data(), environ);
      }),
      {}, std::chrono::seconds(90), -1, false);
  if (result.setup_failure)
    throw std::runtime_error(
        process::format_child_setup_failure(*result.setup_failure, "CUDA publication CHECK"));
  if (!WIFEXITED(result.status) || WEXITSTATUS(result.status) != 0) {
    const auto reason = WIFSIGNALED(result.status)
                            ? "signal " + std::to_string(WTERMSIG(result.status))
                            : "exit " + std::to_string(WEXITSTATUS(result.status));
    throw std::runtime_error("CUDA publication CHECK " + reason + " " + result.output);
  }
  require_current();
}

DmaAdmission evaluate_dma(DmaCapability live, const std::optional<DmaEvidence>& verified,
                          bool strict, bool active) {
  const auto& id = live.identity;
  const bool usable = live.state == DmaState::CheckPending || live.state == DmaState::Qualified;
  const bool match = usable && has_source_capacity(live) && verified &&
                     complete_evidence(*verified) && verified->identity == id;
  if (match) {
    live.state = DmaState::Qualified;
    live.reason.clear();
  } else {
    if (active || live.state == DmaState::Qualified || (verified && verified->identity != id))
      live.state = DmaState::Revoked;
    else if (usable && strict)
      live.state = DmaState::Refused;
    if (live.reason.empty())
      live.reason = "current route lacks exact end-to-end DMA evidence";
  }
  return {std::move(live), match, !match && !strict && !active};
}

namespace {
/// Selects the host receipt path for boot verification or a supported capture route.
const char* capture_receipt(DmaRoute route) {
  if (route == DmaRoute::Memory)
    return "/host/run/mmltk-dma/verified.json";
  if (route == DmaRoute::Usb)
    return "/host/run/mmltk-dma/usb.json";
  if (route == DmaRoute::Desktop)
    return "/host/run/mmltk-dma/desktop.json";
  throw std::invalid_argument("expected capture route");
}

/// Rejects confirmation while a pending record exists or its absence cannot be established.
void require_committed(DmaRoute route) {
  const auto* pending = route == DmaRoute::Usb ? "/host/var/lib/mmltk-dma/pending-usb.json"
                                               : "/host/var/lib/mmltk-dma/pending-desktop.json";
  struct stat state{};
  if (::lstat(pending, &state) == 0 || errno != ENOENT)
    throw std::runtime_error("capture confirmation pending or uncertain");
}
}  // namespace

CaptureReceipt committed_capture(DmaRoute route) {
  if (!is_capture_route(route))
    throw std::invalid_argument("expected capture route");
  require_committed(route);
  CaptureReceipt receipt;
  const auto path = capture_receipt(route);
  const auto envelope = nlohmann::json::parse(trusted_file(path, 16384, &receipt.publication));
  receipt.nonce = envelope.at("nonce").get<std::string>();
  receipt.evidence = serialization::decode_reflected_json<DmaEvidence>(
      envelope.at("evidence").dump(), {16384, 256});
  const auto& proof = receipt.evidence;
  const auto& id = proof.identity;
  if (receipt.nonce.size() != 36 || envelope.size() != 2 || id.route != route ||
      !valid_capture_evidence(proof))
    throw std::runtime_error("incomplete or foreign capture confirmation");
  const auto boot =
      nlohmann::json::parse(trusted_file(capture_receipt(DmaRoute::Memory), 16384, &receipt.boot));
  if (boot.at("boot") != id.boot || boot.at("package") != id.package ||
      boot.at("trial") != id.trial || boot.at("selection") != MMLTK_DMA_SELECTION ||
      boot.at("action") != "verify" || boot.at("unlock") != id.unlock ||
      id.boot != text("/proc/sys/kernel/random/boot_id"))
    throw std::runtime_error("capture boot confirmation changed");
  receipt.publication.RequireUnchanged(path);
  require_committed(route);
  return receipt;
}

bool CaptureReceipt::matches_exporter(const DmaCapability& device) const {
  if (!usable_capture_exporter(device) || !valid_capture_evidence(evidence))
    return false;
  const auto& id = evidence.identity;
  auto expected = device.identity;
  set_capture_route(expected, id.route, id.graphics_session, id.consumers, id.negotiated_format);
  // USB has a separate authenticated producer. Desktop uses the exporter itself.
  if (id.route == DmaRoute::Usb)
    expected.producer = id.producer;
  return expected == id;
}

bool CaptureReceipt::current(const CaptureGraphics& graphics) const noexcept {
  if (graphics.identity.empty() || !graphics.withdrawn.stop_possible() ||
      graphics.withdrawn.stop_requested() ||
      graphics.identity != evidence.identity.graphics_session)
    return false;
  try {
    publication.RequireUnchanged(capture_receipt(evidence.identity.route));
    boot.RequireUnchanged(capture_receipt(DmaRoute::Memory));
    require_committed(evidence.identity.route);
    return !graphics.withdrawn.stop_requested();
  } catch (...) {
    return false;
  }
}

/// Watches exporter and graphics lifetime independently of the capture producer.
struct CaptureDmaProof::State {
  /// Retains the graphics session identity and withdrawal signal.
  CaptureGraphics graphics;
  /// Borrows the pool's revocation descriptor for the duration of observation.
  int exporter;
  /// Wakes the descriptor wait on graphics withdrawal or watcher shutdown.
  common::io::ScopedFd interrupt;
  /// Delivers loss notification outside the producer's capture loop.
  std::jthread watcher;

  /// Requires a usable exporter descriptor, cancellable graphics session and interrupt event.
  State(CaptureGraphics surface, int fd)
      : graphics(std::move(surface)),
        exporter(fd),
        interrupt(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {
    if (interrupt.get() < 0 || exporter < 0 || !graphics.withdrawn.stop_possible())
      throw std::runtime_error("capture revocation unavailable");
  }

  /// Returns false on withdrawal, exporter activity or descriptor polling failure.
  bool current() const noexcept {
    pollfd event{exporter, POLLIN, 0};
    return !graphics.withdrawn.stop_requested() && ::poll(&event, 1, 0) == 0;
  }
};

CaptureDmaProof::CaptureDmaProof(CaptureGraphics surface, int fd)
    : state_(std::make_shared<State>(std::move(surface), fd)) {
}

const std::string& CaptureDmaProof::graphics() const noexcept {
  return state_->graphics.identity;
}

bool CaptureDmaProof::current() const noexcept {
  return state_->current();
}

void CaptureDmaProof::Observe(std::function<void()> lose) {
  auto* state = state_.get();
  state->watcher = std::jthread([state, lose = std::move(lose)](std::stop_token stop) {
    const auto wake = [state] {
      while (::eventfd_write(state->interrupt.get(), 1) < 0 && errno == EINTR) {
      }
    };
    std::stop_callback done(stop, wake);
    std::stop_callback changed(state->graphics.withdrawn, wake);
    pollfd events[] = {{state->exporter, POLLIN, 0}, {state->interrupt.get(), POLLIN, 0}};
    static_cast<void>(mmltk::common::io::poll_descriptors(events));
    if (!stop.stop_requested())
      lose();
  });
}

CaptureQualification::CaptureQualification(CaptureGraphics graphics)
    : graphics_(std::move(graphics)), signal_(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {
  if (signal_.get() < 0)
    throw std::system_error(errno, std::generic_category(), "capture qualification event");
  if (graphics_.identity.empty() || !current())
    throw std::runtime_error("capture requires a current presentation session");
}

bool CaptureQualification::current() const noexcept {
  return finished_.load() != -1 && graphics_.withdrawn.stop_possible() &&
         !graphics_.withdrawn.stop_requested();
}

void CaptureQualification::begin(DeviceDmaPool& pool, DmaCapability live, DmaRoute route,
                                 std::string consumers) {
  if (pool_ || !current() || !usable_capture_exporter(live) || !is_capture_route(route))
    throw std::runtime_error("production capture requires the current verified exporter");
  proof_.emplace(graphics_, pool.revocation_fd());
  identity_ = std::move(live.identity);
  set_capture_route(identity_, route, graphics_.identity, std::move(consumers));
  if (route == DmaRoute::Usb)
    identity_.producer = live_dma_producer(route);
  pool_ = &pool;
}

void CaptureQualification::bind(std::string negotiated) {
  if (!proof_ || !proof_->current() || negotiated.empty() || negotiated.size() > 256 ||
      (!identity_.negotiated_format.empty() && negotiated != identity_.negotiated_format))
    throw std::runtime_error("capture qualification lost its admitted mode or exporter");
  identity_.negotiated_format = std::move(negotiated);
}

void CaptureQualification::signal() noexcept {
  while (::eventfd_write(signal_.get(), 1) < 0 && errno == EINTR) {
  }
}

std::shared_ptr<CaptureRead> CaptureQualification::select(DeviceDmaPool* pool,
                                                          CaptureProduct product) {
  if (!pool || !product.session || !product.generation || !product.ordinal || !product.model ||
      !product.revision || !current() || finished_.load() || outstanding_.load() ||
      (pool_ && pool != pool_))
    return {};
  auto read = std::make_shared<CaptureRead>(CaptureRead::Selection{}, product);
  auto run = shared_from_this();
  std::uint64_t idle = 0;
  if (!outstanding_.compare_exchange_strong(idle, product.revision))
    return {};
  // Only the winning checkout owns the claim its destructor may abandon.
  selected_pool_.store(pool);
  read->run_ = std::move(run);
  return read;
}

CaptureRead::~CaptureRead() {
  if (!run_ || run_->released_.load())
    return;
  // A discarded candidate can be superseded before native publication.
  // A committed candidate lost without physical completion cannot.
  if (committed_.load())
    run_->finish(false);
  else {
    run_->outstanding_.store(0);
    if (run_->finished_.load())
      run_->signal();
  }
}

void CaptureRead::committed(CaptureProduct product) noexcept {
  if (product != product_)
    run_->finish(false);
  else
    committed_.store(true, std::memory_order_release);
}

void CaptureRead::released(std::uint64_t revision, bool success) noexcept {
  if (run_->released_.load())
    return;
  if (!success || product_.revision != revision || !committed_.load(std::memory_order_acquire)) {
    run_->finish(false);
    return;
  }
  run_->released_.store(product_.session, std::memory_order_release);
  run_->signal();
}

void CaptureQualification::retire(std::uint64_t session, bool clean) noexcept {
  if (!clean || !session)
    return finish(false);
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
  /// Provides monotonic clock and duration conversions for qualification deadlines.
  using namespace std::chrono;
  std::stop_callback cancel(stop, [this] { finish(false); });
  std::stop_callback withdraw(graphics_.withdrawn, [this] { finish(false); });
  auto deadline = steady_clock::now() + timeout;
  bool settling = false;
  for (;;) {
    const int finished = finished_.load(std::memory_order_acquire);
    if (finished < 0 || stop.stop_requested() || !current())
      throw std::runtime_error("Capture verification cancelled or physical settlement failed");
    if (finished > 0) {
      const auto session = retired_.load(std::memory_order_acquire);
      const auto released = released_.load(std::memory_order_acquire);
      if (!outstanding_.load() || (session && released && session != released)) {
        finish(false);
        throw std::runtime_error("No matching analyzed capture was presented");
      }
      if (session && released && steady_clock::now() < deadline)
        return;
      if (!settling)
        deadline = std::min(deadline, steady_clock::now() + seconds(30));
      settling = true;
    }
    const auto remaining = ceil<milliseconds>(deadline - steady_clock::now());
    pollfd event{signal_.get(), POLLIN, 0};
    const auto status =
        remaining.count() > 0
            ? ::poll(&event, 1, static_cast<int>(std::min(remaining, milliseconds(600000)).count()))
            : 0;
    if (status < 0 && errno == EINTR)
      continue;
    if (status <= 0 || !(event.revents & POLLIN)) {
      finish(false);
      throw std::runtime_error("Capture verification expired or lost its settlement signal");
    }
    eventfd_t value;
    while (::eventfd_read(signal_.get(), &value) < 0 && errno == EINTR) {
    }
  }
}

DmaEvidence CaptureQualification::result(const std::string& session) const {
  if (finished_.load(std::memory_order_acquire) != 1 || !retired_.load(std::memory_order_acquire) ||
      released_.load(std::memory_order_acquire) != retired_.load() || !proof_ ||
      !proof_->current() || session != graphics_.identity || !complete(identity_) || !pool_ ||
      selected_pool_.load() != pool_)
    throw std::runtime_error(
        "capture requires a matched analyzed result, graphics release and clean stop in this "
        "session");
  auto live = pool_->Recheck();
  set_capture_route(live.identity, identity_.route, session, identity_.consumers,
                    identity_.negotiated_format);
  if (identity_.route == DmaRoute::Usb)
    live.identity.producer = live_dma_producer(identity_.route);
  DmaEvidence evidence{.identity = identity_,
                       .installed = true,
                       .physical_transfer = true,
                       .visible = true,
                       .final_release = true,
                       .exact_result = true,
                       .all_consumers = true,
                       .unlock_boot_verified = identity_.unlock};
  if (!evaluate_dma(std::move(live), evidence, true, true).admitted || !proof_->current())
    throw std::runtime_error("capture exporter or producer changed before confirmation");
  return evidence;
}

DmaAdmission inspect_capture_dma(DmaCapability live, DmaRoute route, std::string graphics,
                                 std::string consumers, std::string negotiated, bool strict,
                                 bool active) {
  if (!is_capture_route(route))
    throw std::invalid_argument("expected capture route");
  auto& id = live.identity;
  set_capture_route(id, route, std::move(graphics), std::move(consumers), std::move(negotiated));
  try {
    if (live.state != DmaState::CheckPending || !has_source_capacity(live))
      throw std::runtime_error(live.reason.empty() ? "capture exporter unavailable" : live.reason);
    if (route == DmaRoute::Usb)
      id.producer = live_dma_producer(route);
    if (id.graphics_session.empty())
      throw std::runtime_error("capture graphics session unavailable");
    return {std::move(live), true, false};
  } catch (const std::exception& error) {
    live.reason = std::string(error.what()).substr(0, 512);
  }
  return evaluate_dma(std::move(live), {}, strict, active);
}

std::string live_dma_producer(DmaRoute route) {
  if (route == DmaRoute::File) {
    // The io_uring registration itself is the feature probe. A stock kernel can
    // decline it before a read is issued, allowing the caller to use host I/O.
    utsname kernel{};
    if (::uname(&kernel))
      throw std::system_error(errno, std::generic_category(), "identify file DMA kernel");
    return std::string(kernel.release) + "/" + MMLTK_FILE_DMA_UAPI;
  }
  if (route != DmaRoute::RawRegion && route != DmaRoute::Usb)
    throw std::invalid_argument("expected DMA producer");
  if (route == DmaRoute::Usb) {
    const auto version = text("/sys/module/usb_vram/version");
    if (version != std::to_string(USB_VRAM_ABI))
      throw std::runtime_error("USB DMA driver ABI mismatch");
    return version + "/" + MMLTK_USB_DMA_UAPI;
  }
  // Raw partition writes still require the enrolled producer and explicit target authority.
  const auto bytes = trusted_file("/host/usr/local/lib/mmltk-dma/manifest.json", 32U << 20);
  const auto package = common::io::sha256_hex(common::io::sha256_bytes(
      {reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()}));
  const auto manifest = nlohmann::json::parse(bytes);
  const auto& module = manifest.at("producers").at("nvme_vram");
  if (trusted_file("/host/var/lib/mmltk-dma/enrolled", 65) != package + "\n" ||
      manifest.at("selection") != MMLTK_DMA_SELECTION || module.at("abi") != NVME_VRAM_ABI ||
      module.at("uapi") != MMLTK_RAW_DMA_UAPI)
    throw std::runtime_error("raw DMA producer mismatch");
  require_live_module("nvme_vram", module, std::to_string(NVME_VRAM_ABI));
  return module.at("note").get<std::string>() + "/" + MMLTK_RAW_DMA_UAPI;
}

std::string_view dma_package_selection() noexcept {
  return MMLTK_DMA_SELECTION;
}

DmaCapability inspect_dma_exporter(int device) {
  DmaCapability result;
  auto& id = result.identity;
  try {
    CUuuid uuid{};
    ensure_cuda_driver_ok(cuDeviceGetUuid(&uuid, device), "GPU DMA UUID");
    id.gpu_uuid = "GPU-";
    for (unsigned i = 0; i < 16; ++i) {
      if (i == 4 || i == 6 || i == 8 || i == 10)
        id.gpu_uuid += '-';
      id.gpu_uuid += std::format("{:02x}", static_cast<unsigned char>(uuid.bytes[i]));
    }
    std::array<char, 32> pci{};
    ensure_cuda_driver_ok(cuDeviceGetPCIBusId(pci.data(), static_cast<int>(pci.size()), device),
                          "GPU DMA PCI");
    id.pci = pci.data();
    std::ranges::transform(id.pci, id.pci.begin(), [](unsigned char value) {
      return static_cast<char>(std::tolower(value));
    });
    id.boot = text("/proc/sys/kernel/random/boot_id");
    // A version file alone cannot prove that an allocation will export. The
    // owning pool tries the real import and can fall back before sharing it.
    if (!fs::exists("/sys/module/nvidia_drm/parameters/peer_vidmem_dmabuf")) {
      result.reason = "NVIDIA DRM peer memory export unavailable";
      return result;
    }
    id.producer = text(dma_exporter_version);
    const auto device_path = fs::path("/sys/bus/pci/devices") / id.pci;
    std::ifstream resources(device_path / "resource");
    std::string bar0;
    std::getline(resources, bar0);
    std::uint64_t first{}, last{};
    if (!(resources >> std::hex >> first >> last) || !first || last < first ||
        last - first + 1 < kDmaSourceBytes)
      throw std::runtime_error("GPU BAR has insufficient DMA capacity");
    const auto domain = device_path / "iommu_group";
    id.topology = std::format("{}:{}:{}:{}", id.pci, first, last - first + 1,
                              fs::exists(domain) ? text(domain / "type") : "none");
    const auto application = fs::canonical("/proc/self/exe");
    static const auto application_file = common::io::FileSnapshot::Read(application);
    static const auto application_hash =
        common::io::sha256_hex(common::io::sha256_file(application));
    application_file.RequireUnchanged(application);
    id.application = application_hash;
    id.runtime = runtime_identity();
    result.state = DmaState::CheckPending;
  } catch (const std::exception& error) {
    result.state = DmaState::Refused;
    result.reason = std::string(error.what()).substr(0, 512);
  }
  return result;
}
}  // namespace mmltk::frameworks::gpu

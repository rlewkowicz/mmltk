#include "platform/gpu-dma/usb/usb_vram_uapi.h"
#include "platform/gpu-dma/nvme/nvme_vram_uapi.h"
#include "dma_capability.h"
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
 if (::lstat(path.c_str(), &info) || !S_ISREG(info.st_mode) || info.st_uid || (info.st_mode & 0022) || fs::canonical(path) != path)
  throw std::runtime_error("untrusted DMA receipt " + path.string());
 std::string result;
 const auto snapshot = common::io::FileSnapshot::ReadContents(path, result, maximum);
 // Bind the ownership and mode check to the generation that supplied the bytes.
 if (snapshot.device != info.st_dev || snapshot.inode != info.st_ino ||
     snapshot.changed_seconds != info.st_ctim.tv_sec || snapshot.changed_nanoseconds != info.st_ctim.tv_nsec)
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
 if (nccl.at("probe") != RuntimePayload::probe || payload.probe_digest() != nccl.at("probe_sha256"))
  throw std::runtime_error("wrong publication probe selection");
 return payload;
}
std::string runtime_identity(const nlohmann::json& manifest) {
 const auto& record = runtime_payload().record;
 const auto& nccl = record.at("nccl");
 if (manifest.at("nccl")!=nccl || record.at("artifacts").at(nccl.at("path").get<std::string>())!=nccl.at("sha256"))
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
  if (!(fields >> range >> protection >> offset >> std::hex >> major_id >> separator >> minor_id >> std::dec >> inode >> path)
      || protection.find('x') == std::string::npos || !path.starts_with('/')) continue;
  const auto file = fs::path(path).filename().string();
  if (!record.at("artifacts").contains(path) && !file.starts_with("libtorch") && !file.starts_with("libc10") &&
      !file.starts_with("libnccl.so") && !file.starts_with("libnvinfer") && !file.starts_with("libcudart.so")) continue;
  if (file.starts_with("libnccl.so") && nccl.at("path")!=path) throw std::runtime_error("substituted NCCL mapping " + path);
  const auto snapshot = common::io::FileSnapshot::Read(path);
  if (snapshot.inode != inode || snapshot.device != makedev(major_id, minor_id) || !record.at("artifacts").contains(path))
   throw std::runtime_error("substituted GPU mapping " + path);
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
     text(path / "version") != version) throw std::runtime_error("live DMA module identity changed");
}
bool complete(const DmaIdentity& id) {
 if (id.package.size() != 64 || id.application.size() != 64 || id.runtime.size() != 64 || id.trial.empty() || id.boot.empty() || id.gpu_uuid.empty() || id.pci.empty() ||
     id.producer.empty() || id.consumers.empty() || id.topology.empty()) return false;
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
}  // namespace
// The validator can call _Exit on unsafe scratch. Keep it isolated from application mappings.
void qualify_peer_publication(int source, int destination) {
 const auto& payload = runtime_payload();
 constexpr auto path = RuntimePayload::probe;
 common::io::ScopedFd executable(::open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
 if (executable.get() < 0) throw std::runtime_error("missing CUDA publication validator");
 const auto digests = common::io::try_file_digests(path, false);
 if (!digests || payload.probe_digest() != common::io::sha256_hex(digests->sha256))
  throw std::runtime_error("substituted CUDA publication validator");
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
 const bool match = usable && live.slot_count == kDmaSlots && live.slot_bytes == kDmaSlotBytes && live.resident_bytes >= kDmaSourceBytes &&
  verified && verified->installed && !verified->fixture_only && verified->identity == id && complete(id) &&
  verified->physical_transfer && verified->visible && verified->final_release && verified->exact_result && verified->all_consumers &&
  (id.route != DmaRoute::RawRegion || verified->explicit_raw_authority) && (!id.unlock || verified->unlock_boot_verified);
 if (match) {
  live.state = DmaState::Qualified;
  live.reason.clear();
 } else {
  if (active || live.state == DmaState::Qualified || (verified && verified->identity != id)) live.state = DmaState::Revoked;
  else if (usable && strict) live.state = DmaState::Refused;
  if (live.reason.empty()) live.reason = "current route lacks exact end-to-end DMA evidence";
 }
 return {std::move(live), match, !match && !strict && !active};
}
namespace {
const char* capture_receipt(DmaRoute route) {
 if (route==DmaRoute::Usb) return "/host/run/mmltk-dma/usb.json";
 if (route==DmaRoute::Desktop) return "/host/run/mmltk-dma/desktop.json";
 throw std::invalid_argument("expected capture route");
}
}
struct CaptureDmaProof::State {
 detail::DmaReceiptWatch receipt;
 CaptureGraphics graphics;
 int exporter;
 common::io::ScopedFd interrupt;
 std::jthread watcher;
 State(DmaRoute route,CaptureGraphics surface,int fd)
  :receipt(capture_receipt(route)),graphics(std::move(surface)),exporter(fd),interrupt(::eventfd(0,EFD_CLOEXEC|EFD_NONBLOCK)) {
  if (interrupt.get()<0 || exporter<0 || !graphics.withdrawn.stop_possible()) throw std::runtime_error("capture revocation unavailable");
 }
 bool current() const noexcept {
  pollfd event{exporter,POLLIN,0};
  return !graphics.withdrawn.stop_requested() && !receipt.changed() && ::poll(&event,1,0)==0;
 }
};
CaptureDmaProof::CaptureDmaProof(DmaRoute route,CaptureGraphics surface,int fd)
 :state_(std::make_shared<State>(route,std::move(surface),fd)) {}
const std::string& CaptureDmaProof::graphics() const noexcept {return state_->graphics.identity;}
bool CaptureDmaProof::current() const noexcept { return state_->current(); }
void CaptureDmaProof::Observe(std::function<void()> lose) {
 auto* state=state_.get();
 state->watcher=std::jthread([state,lose=std::move(lose)](std::stop_token stop) {
  const auto wake=[state] { while (::eventfd_write(state->interrupt.get(),1)<0 && errno==EINTR) {} };
  std::stop_callback done(stop,wake);
  std::stop_callback changed(state->graphics.withdrawn,wake);
  pollfd events[]={{state->receipt.descriptor(),POLLIN,0},{state->exporter,POLLIN,0},{state->interrupt.get(),POLLIN,0}};
  int status;
  do {status=::poll(events,3,-1);} while(status<0 && errno==EINTR);
  if (!stop.stop_requested()) lose();
 });
}
DmaAdmission inspect_capture_dma(DmaCapability live, DmaRoute route, std::string graphics, std::string consumers,
 std::string negotiated, bool strict, bool active) {
 if (route!=DmaRoute::Usb && route!=DmaRoute::Desktop) throw std::invalid_argument("expected capture route");
 auto& id=live.identity;
 id.route=route;
 id.graphics_session=std::move(graphics);
 id.consumers=std::move(consumers);
 id.negotiated_format=std::move(negotiated);
 std::optional<DmaEvidence> proof;
 try {
  if (live.state!=DmaState::CheckPending) throw std::runtime_error(live.reason.empty()?"capture exporter unavailable":live.reason);
  if (route==DmaRoute::Usb) id.producer=verified_dma_producer(route);
  if (id.graphics_session.empty()) throw std::runtime_error("capture graphics session unavailable");
  const auto path=capture_receipt(route);
  auto candidate=serialization::decode_reflected_json<DmaEvidence>(trusted_file(path),{16384,256});
  if (candidate.fixture_only || !candidate.installed) throw std::runtime_error("capture proof is a fixture or is not installed");
  if (candidate.identity.route!=route) throw std::runtime_error("capture proof belongs to a different producer");
  if (id.negotiated_format.empty() && !active) {
   // Only nominate a candidate. The actual producer must bind the full
   // mode before any stream is accepted.
   id.negotiated_format=candidate.identity.negotiated_format;
  }
  if (candidate.identity!=id) live.reason="changed capture package, device, topology, mode, graphics session or consumers";
  else if (!candidate.physical_transfer || !candidate.visible || !candidate.final_release ||
           !candidate.exact_result || !candidate.all_consumers) live.reason="incomplete capture transfer, visibility, result or retirement proof";
  proof.emplace(std::move(candidate));
 } catch (const std::exception& error) {
  live.reason=std::string(error.what()).substr(0,512);
 }
 return evaluate_dma(std::move(live),proof,strict,active);
}
std::string verified_dma_producer(DmaRoute route) {
 const auto receipt = nlohmann::json::parse(trusted_file("/host/run/mmltk-dma/verified.json"));
 const auto bytes = trusted_file("/host/usr/local/lib/mmltk-dma/manifest.json", 32U << 20);
 const auto manifest = nlohmann::json::parse(bytes);
 const auto package = common::io::sha256_hex(common::io::sha256_bytes({reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()}));
 utsname kernel{};
 if (::uname(&kernel) || receipt.at("boot") != text("/proc/sys/kernel/random/boot_id") || receipt.at("kernel") != std::string(kernel.release) ||
     receipt.at("package") != package || trusted_file("/host/var/lib/mmltk-dma/enrolled",65) != package + "\n" ||
     manifest.at("selection") != MMLTK_DMA_SELECTION || receipt.at("selection") != MMLTK_DMA_SELECTION ||
     manifest.at("files").at("kernel.notes") != receipt.at("kernel_notes")) throw std::runtime_error("DMA package or boot changed");
 if (route == DmaRoute::File) {
  if (receipt.at("file_uapi") != MMLTK_FILE_DMA_UAPI || manifest.at("files").at("io_uring.h") != MMLTK_FILE_DMA_UAPI)
   throw std::runtime_error("unverified file DMA UAPI");
  return receipt.at("kernel_notes").get<std::string>() + "/" + MMLTK_FILE_DMA_UAPI;
 }
 if (route != DmaRoute::RawRegion && route != DmaRoute::Usb) throw std::invalid_argument("expected installed DMA producer");
 const bool usb = route == DmaRoute::Usb;
 const auto name = usb ? "usb_vram" : "nvme_vram";
 const auto abi = usb ? USB_VRAM_ABI : NVME_VRAM_ABI;
 const auto uapi = usb ? MMLTK_USB_DMA_UAPI : MMLTK_RAW_DMA_UAPI;
 const auto& module = manifest.at("producers").at(name);
 if (module.at("abi") != abi || module != receipt.at("producers").at(name) || module.at("uapi") != uapi)
  throw std::runtime_error(std::string("unverified DMA producer ") + name);
 require_live_module(name, module, std::to_string(abi));
 return module.at("note").get<std::string>() + "/" + uapi;
}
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
  if (!notes_file.eof() || !notes_file.gcount() || receipt.at("kernel_notes") !=
       common::io::sha256_hex(common::io::sha256_bytes({kernel.data(), static_cast<std::size_t>(notes_file.gcount())})) ||
      manifest.at("files").at("kernel.notes") != receipt.at("kernel_notes") || manifest.at("modules") != receipt.at("modules") ||
      manifest.at("selection") != MMLTK_DMA_SELECTION || receipt.at("selection") != MMLTK_DMA_SELECTION ||
      common::io::sha256_hex(common::io::sha256_bytes({reinterpret_cast<const std::uint8_t*>(manifest_bytes.data()), manifest_bytes.size()})) != id.package ||
      id.unlock || receipt.at("unlock") != false || trial.at("nonce") != id.trial || active.at("nonce") != id.trial ||
      active.at("package") != id.package || trial.at("package") != id.package || active.at("boot") != id.boot ||
      (fs::exists(state / "closed.json") && nlohmann::json::parse(trusted_file(state / "closed.json")).at("nonce") == id.trial))
   throw std::runtime_error("changed DMA selection, kernel or trial");
  const auto& target = receipt.at("devices").at(id.pci);
  utsname system{};
  if (::uname(&system) || receipt.at("schema") != 1 || receipt.at("action") != "verify" || receipt.at("package") != id.package || receipt.at("kernel") != std::string(system.release) ||
      receipt.at("boot") != id.boot || receipt.at("driver") != MMLTK_DMA_DRIVER || receipt.at("uapi") != MMLTK_DMA_UAPI ||
      receipt.at("donor") != MMLTK_DMA_DONOR || text("/usr/share/mmltk/nvidia-selection.sha256") != MMLTK_DMA_DONOR ||
      target.at("uuid") != id.gpu_uuid || target.at("bar_bytes").get<std::uint64_t>() < kDmaSourceBytes)
   throw std::runtime_error("DMA boot, driver, UAPI, donor or physical GPU changed");
  const auto device_path = fs::path("/sys/bus/pci/devices") / id.pci;
  std::ifstream resources(device_path / "resource");
  std::string bar0;
  std::getline(resources, bar0);
  std::uint64_t first{}, last{};
  const auto domain = device_path / "iommu_group";
  if (!(resources >> std::hex >> first >> last) || !first || last < first || first != target.at("bar_start").get<std::uint64_t>() ||
      last - first + 1 != target.at("bar_bytes").get<std::uint64_t>() ||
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
  id.topology = std::format("{}:{}:{}:{}", id.pci, target.at("bar_start").get<std::uint64_t>(),
     target.at("bar_bytes").get<std::uint64_t>(), target.at("domain").get<std::string>());
  result.state = DmaState::CheckPending;
 } catch (const std::exception& error) {
  result.state = DmaState::Refused;
  result.reason = std::string(error.what()).substr(0, 512);
 }
 return result;
}
}  // namespace mmltk::frameworks::gpu

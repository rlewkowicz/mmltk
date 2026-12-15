#include "src/backend/data/loading/file_dma_reader.h"
#include "src/backend/data/detail/disk_ring.h"
#include "src/common/io/file_memory.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <format>
#include <linux/io_uring.h>
#include <optional>
#include <mutex>
#include <latch>
#include "src/frameworks/gpu/cuda/device_execution.h"
#include "src/common/concurrency/worker_pool.h"
#include <cstring>
#include "src/backend/data/compiled/compiled_dataset.h"
#include "src/backend/data/compiled/compiled_file_layout.h"
#include "src/backend/data/compiled/compiled_tensor_format.h"
#include <poll.h>
#include <stdexcept>
#include <system_error>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <vector>
#include "platform/gpu-dma/nvme/nvme_vram_uapi.h"
#include "src/backend/data/detail/tensor_integrity.h"
#include "src/common/io/scoped_fd.h"
#include "src/frameworks/gpu/cuda/cuda_context_scope.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/gpu/image/image_buffer.h"
#include "src/frameworks/gpu/memory/pinned_host_buffer.h"
namespace mmltk::backend::data {
namespace {
namespace gpu = frameworks::gpu;
using common::io::ScopedFd;
using common::io::FileHandle;
using common::io::errno_error;
using gpu::ensure_cuda_driver_ok;
using Wave = detail::IntegrityWave;
constexpr unsigned maximum_depth = NVME_VRAM_DEPTH;

struct SourceCapacity final : std::invalid_argument {
 SourceCapacity():std::invalid_argument("compiled working set exceeds available source windows") {}
};
// One record per dispatched wave. Workers publish before any failure
// cleanup can make a derivative revocation visible to another controller.
struct FirstCause {
 std::mutex mutex;
 std::exception_ptr failure;
 bool cancelled{};
 void record(std::exception_ptr error=std::current_exception()) noexcept {
  bool stopped=false;
  try { std::rethrow_exception(error); } catch (const ReadCancelled&) { stopped=true; } catch (...) {}
  std::lock_guard lock(mutex);
  if (!failure || (cancelled && !stopped)) {
   failure=std::move(error);
   cancelled=stopped;
  }
 }
};
struct Operation final {
 unsigned shard{};
 std::uint64_t offset{};
 std::uint32_t destination{}, size{}, registration{};
};
struct Mapping final {
 void* address = MAP_FAILED;
 std::size_t size{};
 void map(int fd, std::size_t bytes, off_t offset) {
  size = bytes;
  address = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, offset);
  if (address == MAP_FAILED) throw errno_error("map tensor io_uring");
 }
 template<typename T = unsigned> T* at(unsigned offset) const noexcept { return reinterpret_cast<T*>(static_cast<char*>(address) + offset); }
 ~Mapping() { if (address != MAP_FAILED) ::munmap(address, size); }
};
// One issuer, one reaper. Submit up to depth fixed reads, leaving room for
// a distinct cancellation for each of them and both sets of CQEs.
}  // namespace
namespace detail {
class DiskRing final {
public:
 DiskRing(std::span<const FileHandle> files, int arena, unsigned depth) {
  fd_.reset(static_cast<int>(::syscall(SYS_io_uring_setup, 2U * depth, &p_)));
  if (fd_.get() < 0 || wake_.get() < 0) throw errno_error("create tensor io_uring");
  if (!(p_.features & IORING_FEAT_SINGLE_MMAP) || !(p_.features & IORING_FEAT_NODROP) || p_.flags & IORING_SETUP_IOPOLL ||
       p_.sq_entries < depth * 2 || p_.cq_entries < depth * 2) throw std::runtime_error("unsupported tensor completion ring");
  control_.map(fd_.get(), std::max(p_.sq_off.array + p_.sq_entries * sizeof(unsigned), p_.cq_off.cqes + p_.cq_entries * sizeof(io_uring_cqe)), IORING_OFF_SQ_RING);
  entries_.map(fd_.get(), p_.sq_entries * sizeof(io_uring_sqe), IORING_OFF_SQES);
  io_uring_rsrc_register sparse{};
  sparse.nr = static_cast<unsigned>(files.size());
  sparse.flags = IORING_RSRC_REGISTER_SPARSE;
  if (::syscall(SYS_io_uring_register, fd_.get(), IORING_REGISTER_BUFFERS2, &sparse, sizeof(sparse))) throw errno_error("allocate tensor registration table");
  std::array<io_uring_regbuf_desc,kMaxTensorShards> descriptors{};
  for (unsigned i=0;i<sparse.nr;++i) {
   descriptors[i].type=IO_REGBUF_TYPE_DMABUF;
   descriptors[i].dmabuf_fd=arena;
   descriptors[i].target_fd=files[i].get();
  }
  io_uring_rsrc_update2 update{};
  update.nr=sparse.nr;
  update.flags=IORING_RSRC_UPDATE_EXTENDED;
  update.data=reinterpret_cast<std::uintptr_t>(descriptors.data());
  const auto count=::syscall(SYS_io_uring_register, fd_.get(), IORING_REGISTER_BUFFERS_UPDATE, &update, sizeof(update));
  if (count<0) throw errno_error("register tensor file and DMA-BUF pairs");
  if (static_cast<unsigned>(count)!=sparse.nr) throw std::runtime_error(std::format("incomplete tensor DMA-BUF registration: {} of {}",count,sparse.nr));
 }
 [[nodiscard]] bool settled() const noexcept { return settled_; }
 void run(std::span<const FileHandle> files, std::span<const Operation> ops, TensorRead& result, std::stop_token stop, const DiskTransferObservation& observation, int receipt,FirstCause& cause) {
  eventfd_t stale{};
  while (::eventfd_read(wake_.get(), &stale) < 0 && errno == EINTR) {}
  std::stop_callback interrupt(stop,[this]() noexcept {
   while (::eventfd_write(wake_.get(),1) < 0 && errno == EINTR) {}
  });
  if (stop.stop_requested()) throw ReadCancelled();
  const auto count=static_cast<unsigned>(ops.size());
  std::uint64_t originals=(1ULL << count)-1, cancellations=0;
  for (unsigned i=0;i<count;++i) {
   auto& entry=next();
   const auto& op=ops[i];
   entry.opcode=IORING_OP_READ_FIXED;
   entry.fd=files[op.shard].get();
   entry.off=op.offset;
   entry.addr=op.destination;
   entry.len=op.size;
   entry.buf_index=static_cast<__u16>(op.registration);
   entry.user_data=i+1;
  }
  settled_=false;
  flush(count);
  const auto prior=result.cancellations;
  if (observation.report) observation.report(observation.context,DiskTransferObservation::Phase::Submitted,count,0);
  bool cancelled=false;
  int failure=0;
  const auto failed=[&](int error) {
   failure=error;
   cause.record(std::make_exception_ptr(std::system_error(error,std::generic_category(),"short or failed tensor DMA read")));
  };
  auto* cqes=control_.at<io_uring_cqe>(p_.cq_off.cqes);
  try {
  while (originals || cancellations) {
   if (!cancelled && (failure || stop.stop_requested())) {
    cancelled=true;
    cancellations=originals;
    for (unsigned i=0;i<count;++i) if ((cancellations>>i)&1) {
     auto& entry=next();
     entry.opcode=IORING_OP_ASYNC_CANCEL;
     entry.fd=-1;
     entry.addr=i+1;
     entry.user_data=i+1+maximum_depth;
    }
    const auto submitted=static_cast<unsigned>(std::popcount(cancellations));
    result.cancellations+=submitted;
    flush(submitted);
   }
   auto head=load(p_.cq_off.head);
   const auto tail=load(p_.cq_off.tail);
   if (tail==head) {
    pollfd events[]={{fd_.get(),POLLIN,0},{wake_.get(),POLLIN,0},{receipt,POLLIN,0}};
    if (::poll(events,cancelled?1:3,-1) < 0) {
     if (errno == EINTR) continue;
     throw errno_error("wait for tensor completions");
    }
    if (events[2].revents && !failure) failed(ENODEV);
    if (events[0].revents & (POLLERR|POLLHUP|POLLNVAL)) throw std::runtime_error("lost tensor completion ring");
    continue;
   }
   while (head!=tail) {
    const auto& cqe=cqes[head++ & (p_.cq_entries-1)];
    const bool abort=cqe.user_data>maximum_depth;
    const auto id=cqe.user_data-1-(abort ? maximum_depth : 0);
    auto& mask=abort?cancellations:originals;
    if (id>=count || !(mask & (1ULL<<id)) || cqe.flags & IORING_CQE_F_MORE) throw std::runtime_error("unrecognized tensor completion");
    mask &= ~(1ULL<<id);
    if (!failure && !abort && !(cancelled && cqe.res==-ECANCELED) && cqe.res!=static_cast<int>(ops[id].size)) failed(cqe.res<0?-cqe.res:EIO);
   }
   store(p_.cq_off.head,head);
  }
  } catch (...) {
   if (failure) throw std::system_error(failure,std::generic_category(),"tensor DMA failed before drainage");
   throw;
  }
  settled_=true;
  if (observation.report) observation.report(observation.context,DiskTransferObservation::Phase::Settled,count,result.cancellations-prior);
  if (failure) throw std::system_error(failure,std::generic_category(),"short or failed tensor DMA read");
  if (cancelled || stop.stop_requested()) throw ReadCancelled();
 }
private:
 [[nodiscard]] unsigned load(unsigned offset) const { return std::atomic_ref(*control_.at(offset)).load(std::memory_order_acquire); }
 void store(unsigned offset,unsigned n) { std::atomic_ref(*control_.at(offset)).store(n,std::memory_order_release); }
 io_uring_sqe& next() {
  const auto index=tail_++ & (p_.sq_entries-1);
  control_.at(p_.sq_off.array)[index]=index;
  auto& entry=entries_.at<io_uring_sqe>(0)[index];
  entry={};
  return entry;
 }
 void flush(unsigned count) {
  store(p_.sq_off.tail,tail_);
  while (count) {
   const auto n=::syscall(SYS_io_uring_enter,fd_.get(),count,0,0,nullptr,0);
   if (n<0 && errno==EINTR) continue;
   if (n<0) throw errno_error("submit tensor DMA requests");
   if (!n || static_cast<unsigned>(n)>count) throw std::runtime_error("lost tensor DMA submissions");
   count-=static_cast<unsigned>(n);
  }
 }
 ScopedFd fd_,wake_{::eventfd(0,EFD_CLOEXEC|EFD_NONBLOCK)};
 Mapping control_,entries_;
 io_uring_params p_{};
 unsigned tail_{};
 bool settled_=true;
};
std::shared_ptr<DiskRing> register_disk_files(std::span<const FileHandle> files,gpu::DeviceDmaPool& pool,unsigned depth) {
 if (files.empty() || files.size()>kMaxTensorShards || !depth || depth>maximum_depth)
  throw std::invalid_argument("invalid tensor registration dimensions");
 return std::make_shared<DiskRing>(files,pool.registration_fd(),depth);
}
}  // namespace detail
namespace {
const tensor::Extent& extent(const tensor::Selection& selected, tensor::Payload payload) {
 switch (payload) {
  case tensor::Payload::Image: return selected.image;
  case tensor::Payload::Numeric: return selected.targets;
  case tensor::Payload::Semantics: return selected.semantics;
 }
 throw std::invalid_argument("unknown tensor payload");
}
constexpr auto drive_count=gpu::DeviceDmaPool::kControllers;
using Worker=common::concurrency::WorkerPool;
// One issuing worker for each used physical controller in this process.
// The controller charge itself belongs to the shared parent across exec.
Worker& drive_worker(unsigned drive,unsigned preferred) {
 static std::array<std::once_flag,drive_count> startup;
 static std::array<std::unique_ptr<Worker>,drive_count> workers;
 std::call_once(startup.at(drive),[&] {
  const auto execution=gpu::resolve_device_execution(static_cast<int>(preferred),common::system::NumaTopology::Capture());
  workers[drive]=std::make_unique<Worker>(1,execution.placement.cpus,std::format("disk{}-gpu{}",drive,preferred),maximum_depth,&execution.placement,true);
 });
 return *workers[drive];
}
struct Verification final {
 CUdeviceptr mapped_results{};
 std::unique_ptr<gpu::PinnedHostBuffer> status;
 std::unique_ptr<gpu::ImageStream> stream;
 std::optional<gpu::DeviceContext> context;
 std::uintptr_t event{};
 ~Verification() { if (event) context->DestroyEvent(event); }
};
struct Route final {
 std::shared_ptr<Route> quarantine;
 std::shared_ptr<const tensor::Object> object;
 std::vector<FileHandle> files;
 std::array<std::shared_ptr<detail::DiskRing>,drive_count> rings;
 std::mutex failure_mutex;
 // Only an uncertain stream enters terminal custody. The ordinary
 // registration is host-only and may retire on any issuing thread.
 std::array<std::unique_ptr<Verification>,drive_count> uncertain;
};
void register_raw(int fd, int arena, const std::string& pci) {
 unsigned domain{}, bus{}, device{}, function{};
 if (std::sscanf(pci.c_str(),"%x:%x:%x.%x",&domain,&bus,&device,&function)!=4 || device>31 || function>7) throw std::runtime_error("invalid CUDA PCI identity");
 nvme_vram_mapping request{arena,domain,bus,device*8+function,gpu::kDmaSourceBytes};
 if (::ioctl(fd,NVME_VRAM_MAP,&request)) throw errno_error("map dedicated NVMe tensor ranges");
}
}  // namespace
struct FileDmaReader::State final {
 std::shared_ptr<const tensor::Object> object;
 gpu::DeviceDmaPool& pool;
 DiskQueue options;
 DiskResources resources{};
 std::array<unsigned,kMaxTensorShards> controllers{};
 gpu::DmaCapability live;
 std::shared_ptr<Route> route=std::make_shared<Route>();

 std::array<std::unique_ptr<Verification>,drive_count> checks;
 std::array<Worker*,drive_count> workers{};
 std::array<unsigned,kMaxTensorShards> registration{};
 bool flush{},raw{};
 std::atomic<bool> admitted{},revoked{};
 explicit State(std::shared_ptr<const tensor::Object> owner, gpu::DeviceDmaPool& source, std::string consumers, DiskQueue config)
  : object(std::move(owner)), pool(source), options(config), live(source.Recheck()) {
  if (!object || consumers.empty() || consumers.size()>256 || !options.depth || options.depth>maximum_depth ||
      !std::has_single_bit(options.chunk) || options.chunk < 65536 || options.chunk > NVME_VRAM_MAX) throw std::invalid_argument("invalid disk DMA configuration");
  if (!pool.available() || pool.backing().resident_bytes > 1ULL<<30) throw std::runtime_error("unavailable DMA backing");
  route->object=object;
  const auto& manifest=object->manifest();
  auto& id=live.identity;
  raw=manifest.control.backend==CompileBackend::RawRegion;
  id.route=raw?gpu::DmaRoute::RawRegion:gpu::DmaRoute::File;
  id.producer=gpu::disk_dma_producer(id.route);
  id.object=tensor::uuid_text(manifest.control.object)+"/"+common::io::sha256_hex(manifest.control.checksum);
  id.generation=manifest.control.generation;
  id.consumers=std::move(consumers);
  id.negotiated_format=std::format("tensor-v{}-{}-{}-{}",manifest.control.version,tensor::split_name(object->split()),options.depth,options.chunk);
  live.state=gpu::DmaState::CheckPending;
  live.reason="disk DMA requires physical transfer and consumer evidence";
  const auto arena=pool.registration_fd();
  common::io::Sha256Hasher mounts,filesystems;
  route->files.reserve(manifest.members.size());
  for (unsigned i=0;i<manifest.members.size();++i) {
   auto& file=route->files.emplace_back(object->shard(i).file.open_direct());
   const auto& member=manifest.members[i];
   if (gpu::kDmaSlotBytes % member.alignment || options.chunk % member.alignment)
    throw std::runtime_error("unsupported direct tensor grant alignment");
   struct statx status{};
   if (::statx(file.get(),"",AT_EMPTY_PATH,STATX_BASIC_STATS|STATX_MNT_ID,&status) || !(status.stx_mask & STATX_MNT_ID))
    throw errno_error("identify tensor mount");
   filesystems.Update(member.filesystem);
   const auto device=raw?makedev(status.stx_rdev_major,status.stx_rdev_minor):makedev(status.stx_dev_major,status.stx_dev_minor);
   const auto location=std::format("/sys/dev/{}/{}:{}",raw?"char":"block",major(device),minor(device));
   const auto topology=std::format("{}:{}:{};",raw?object->shard(i).file.raw_controller():std::filesystem::canonical(location).string(),status.stx_mnt_id,status.stx_ino);
   // All namespaces and partitions on a device charge its PCI function.
   auto path=std::filesystem::canonical(location);
   if (std::filesystem::exists(path/"partition")) path=path.parent_path();
   std::string controller;
   if (raw) {
    const auto id=object->shard(i).file.raw_controller();
    controller=id.substr(0,id.find(":ns"));
   } else {
    const auto bus=path.parent_path().parent_path();
    if (bus.filename()!="nvme") throw std::runtime_error("regular tensor requires an identified physical NVMe controller");
    controller=bus.parent_path().filename().string();
   }
   controllers[i]=pool.disk_owner().RegisterDrive(common::io::sha256_bytes({reinterpret_cast<const std::uint8_t*>(controller.data()),controller.size()}));
   mounts.Update({reinterpret_cast<const std::uint8_t*>(topology.data()),topology.size()});
   if (raw) { register_raw(file.get(),arena,id.pci); ++resources.registrations; }
  }
  for (unsigned drive=0;drive<drive_count;++drive) {
   std::vector<FileHandle> files;
   for (unsigned i=0;i<route->files.size();++i) if (controllers[i]==drive) {
    registration[i]=static_cast<unsigned>(files.size());
    files.emplace_back(std::move(route->files[i]));
   }
   if (files.empty()) continue;
   workers[drive]=&drive_worker(drive,pool.disk_owner().PreferredDevice(drive));
   if (!raw) {
    route->rings[drive]=detail::register_disk_files(files,pool,options.depth);
    resources.registrations+=static_cast<unsigned>(files.size());
   }
   for (unsigned i=0;i<route->files.size();++i) if (controllers[i]==drive)
    route->files[i]=std::move(files[registration[i]]);
  }
  id.filesystem=common::io::sha256_hex(filesystems.Finish());
  id.mount=common::io::sha256_hex(mounts.Finish());
  bound([&] {
   int ordering{}, visibility{};
   const auto device=pool.context().device();
   ensure_cuda_driver_ok(cuDeviceGetAttribute(&ordering,CU_DEVICE_ATTRIBUTE_GPU_DIRECT_RDMA_WRITES_ORDERING,device),"disk DMA write ordering");
   flush=ordering < CU_GPU_DIRECT_RDMA_WRITES_ORDERING_OWNER;
   if (flush) {
    ensure_cuda_driver_ok(cuDeviceGetAttribute(&visibility,CU_DEVICE_ATTRIBUTE_GPU_DIRECT_RDMA_FLUSH_WRITES_OPTIONS,device),"disk DMA flush options");
    if (!(visibility & CU_FLUSH_GPU_DIRECT_RDMA_WRITES_OPTION_HOST)) throw std::runtime_error("no supported external DMA visibility operation");
   }
   for (unsigned drive=0;drive<drive_count;++drive) if (workers[drive]) {
   auto& verification=checks[drive];
   verification=std::make_unique<Verification>();
   verification->context.emplace(pool.context());
   verification->event=verification->context->CreateEvent();
   ++resources.events;
   verification->stream=std::make_unique<gpu::ImageStream>(pool.context());
   ++resources.streams;
   verification->status=gpu::PinnedHostBuffer::ForCurrentDevice(false,{}, {},+[](void* address,std::size_t bytes,unsigned flags){
    return cuMemHostRegister(address,bytes,flags|CU_MEMHOSTREGISTER_DEVICEMAP);
   });
   verification->status->ensure_bytes(Wave::capacity*sizeof(std::uint32_t));
   ++resources.status_allocations;
   resources.status_bytes+=verification->status->capacity_bytes();
   ensure_cuda_driver_ok(cuMemHostGetDevicePointer(&verification->mapped_results,verification->status->data(),0),"map compact GPU integrity results");
   }
  });
 }
 void retain_uncertain(unsigned drive) noexcept {
  pool.Quarantine();
  std::lock_guard lock(route->failure_mutex);
  if (checks[drive]) route->uncertain[drive]=std::move(checks[drive]);
  route->quarantine=route;
 }
 template<class Work>
 void bound(Work&& work,unsigned drive=drive_count,FirstCause* cause=nullptr) {
  // Keep custody here until Run has reported both the operation and the
  // context restoration. No revocation is published by the scope itself.
  gpu::CudaContextScope scope({nullptr,nullptr});
  std::exception_ptr primary;
  try {
   scope.Run([&] {
    try { pool.context().Bind(); work(); }
    catch (...) { primary=std::current_exception(); if (cause) cause->record(primary); }
   });
  } catch (...) {
   if (cause) cause->record();
   if (scope.terminal()) {
    if (drive<drive_count) retain_uncertain(drive);
    else for (unsigned i=0;i<drive_count;++i) retain_uncertain(i);
   }
   if (!primary) throw;
  }
  if (primary) std::rethrow_exception(primary);
 }
 void settle_pending(unsigned drive,bool& pending,FirstCause* cause=nullptr) noexcept {
  auto& verification=checks[drive];
  if (!pending || !verification) return;
  try { bound([&] { verification->stream->Synchronize(); pending=false; },drive,cause); }
  catch (...) { retain_uncertain(drive); }
 }
 void revoke() noexcept { admitted=false; if (!revoked.exchange(true)) live.state=gpu::DmaState::Revoked; }
 void recheck() const {
  for (unsigned i=0;i<route->files.size();++i) check(i);
 }
 void check(unsigned shard) const {
  (void)pool.registration_fd();
  const auto& file=object->shard(shard).file;
  file.require_unchanged();
  if (!raw) file.identity().file.RequireUnchanged(route->files[shard].get(),file.path());
 }
 void transfer(std::span<const Operation> ops, TensorRead& stats, std::stop_token stop,FirstCause& cause) {
  if (stop.stop_requested()) throw ReadCancelled();
  (void)pool.registration_fd();
  std::uint64_t bytes{};
  for (const auto& op:ops) bytes=raw?std::max<std::uint64_t>(bytes,op.size):bytes+op.size;
  stats.peak_bytes=std::max(stats.peak_bytes,bytes);
  stats.peak_depth=std::max(stats.peak_depth,raw?1U:static_cast<unsigned>(ops.size()));
  auto& ring=route->rings[controllers[ops.front().shard]];
  struct Charge final {
   gpu::DeviceDmaPool& pool;
   const std::shared_ptr<detail::DiskRing>& ring;
   gpu::DeviceDmaPool::DiskLoads charges{};
   bool acquired{};
   ~Charge() {
    if (!acquired) return;
    if (ring && !ring->settled()) pool.Quarantine();
    else pool.ReturnCharge(charges);
   }
  } ticket{pool.disk_owner(),ring};
  for (const auto& op:ops) {
   auto& load=ticket.charges.at(controllers.at(op.shard));
   ++load.depth;
   load.bytes+=op.size;
  }
  for (;;) {
   const auto observed=ticket.pool.progress();
   if (ticket.pool.TryCharge(ticket.charges)) { ticket.acquired=true; break; }
   if (!ticket.pool.WaitProgress(observed,stop)) {
    if (stop.stop_requested()) throw ReadCancelled();
    throw std::runtime_error("disk DMA controller budget unavailable");
   }
  }
  try {
  if (ring) ring->run(route->files,ops,stats,stop,options.observation,pool.revocation_fd(),cause);
  else for (const auto& op:ops) {
   if (stop.stop_requested()) throw ReadCancelled();
   nvme_vram_read request{op.offset,op.destination,op.size,0};
   // The dedicated driver returns only after the controller retires its
   // command. Cancellation prevents subsequent submissions.
   const auto& observer=options.observation;
   if (observer.report) observer.report(observer.context,DiskTransferObservation::Phase::Submitted,1,0);
   const auto result=::ioctl(route->files[op.shard].get(),NVME_VRAM_READ,&request);
   const auto error=errno;
   if (result) cause.record(std::make_exception_ptr(std::system_error(error,std::generic_category(),"dedicated NVMe tensor DMA")));
   if (observer.report) observer.report(observer.context,DiskTransferObservation::Phase::Settled,1,0);
   if (result) throw std::system_error(error,std::generic_category(),"dedicated NVMe tensor DMA");
  }
  } catch (...) { cause.record(); throw; }
  stats.physical+=static_cast<unsigned>(ops.size());
 }
 gpu::DmaRequest request(const tensor::Selection& selection, tensor::Payload payload, std::uint32_t relative, bool cache) const {
  const auto& source=extent(selection,payload);
  const auto& member=object->manifest().members.at(source.shard);
  const auto size=static_cast<std::uint32_t>(std::min<std::uint64_t>(gpu::kDmaSlotBytes,source.padded-relative));
  const auto useful=static_cast<std::uint32_t>(std::min<std::uint64_t>(size,source.useful-relative));
  gpu::SourceImageLayout layout{gpu::SourceLayout::Numeric,gpu::SourceChannels::Scalar,gpu::SourceElement::U8,useful,1,useful};
  if (payload==tensor::Payload::Image && source.padded<=gpu::kDmaSlotBytes) {
   const auto& sample=selection.sample;
   layout={gpu::SourceLayout::Planar,gpu::SourceChannels::Rgb,gpu::SourceElement::F32,sample.width,sample.height,
    static_cast<std::uint32_t>(sample.row_stride),static_cast<std::uint32_t>(sample.plane_stride)};
  }
  if (payload==tensor::Payload::Image && source.padded>gpu::kDmaSlotBytes)
   layout={gpu::SourceLayout::Numeric,gpu::SourceChannels::Scalar,gpu::SourceElement::F32,useful/4,1,useful};
  const auto sample=payload==tensor::Payload::Semantics?0:selection.sample.sample_id;
  return {{member.shard,object->manifest().control.generation,sample,source.offset+relative,static_cast<std::uint32_t>(selection.location.split),useful,object->manifest().control.checksum,source.digest},
   {layout,0,useful},size,member.alignment,raw?gpu::DmaProducer::RawRegion:gpu::DmaProducer::File,cache};
 }
 TensorRead execute(std::span<const TensorDraw> draws, std::span<TensorFragment> output, std::stop_token stop, bool cache,bool together=false) {
  try { return transfer_prefix(draws,output,stop,cache,together); }
  catch (const SourceCapacity&) { throw; }
  catch (const ReadCancelled&) {
   try { recheck(); } catch (...) { revoke(); throw; }
   throw;
  }
  catch (...) { revoke(); throw; }
 }
 TensorRead transfer_prefix(std::span<const TensorDraw> draws, std::span<TensorFragment> output, std::stop_token stop, bool cache,bool together=false) {
  if (revoked || !pool.available()) throw std::runtime_error("disk DMA route revoked");
  std::array<TensorFragment,Wave::ranges> staging{};
  std::array<unsigned,Wave::ranges> shards{}, aliases{};
  std::array<bool,Wave::ranges> writers{},submitted{};
  std::array<bool,kMaxTensorShards> touched{};
  Wave wave{};
  TensorRead stats;
  const auto limit=std::min(output.size(),staging.size());
  std::array<gpu::DeviceDmaPool::Lease,gpu::kDmaSlots> simultaneous{};
  gpu::DeviceDmaPool::Admission grouped{};
  if (together) {
   std::array<gpu::DmaRequest,gpu::kDmaSlots> group{};
   unsigned count{},parts{};
   std::array<unsigned,gpu::kDmaSlots> lengths{};
   for (const auto& draw:draws) {
    const auto selection=object->select(draw.sample);
    const auto& source=extent(selection,draw.payload);
    if (!source.useful) throw std::invalid_argument("invalid simultaneous extent");
    if (parts==lengths.size()) throw SourceCapacity{};
    lengths[parts++]=static_cast<unsigned>((source.padded+gpu::kDmaSlotBytes-1)/gpu::kDmaSlotBytes);
    for (std::uint64_t offset=0;offset<source.padded;offset+=gpu::kDmaSlotBytes) {
     if (count==group.size() || count==limit) throw SourceCapacity{};
     group[count++]=request(selection,draw.payload,static_cast<unsigned>(offset),cache);
    }
   }
   grouped=pool.AcquireGroup(std::span(group).first(count),std::span(simultaneous).first(count),std::span(lengths).first(parts),std::span(writers).first(count));
   if (grouped==gpu::DeviceDmaPool::Admission::Impossible) throw SourceCapacity{};
   if (grouped==gpu::DeviceDmaPool::Admission::Pressure) return stats;
  }
  for (unsigned i=0;i<std::min<std::size_t>(draws.size(),Wave::capacity);++i) {
   if (stop.stop_requested()) throw ReadCancelled();
   const auto selected=object->select(draws[i].sample);
   const auto payload=draws[i].payload;
   const auto& source=extent(selected,payload);
   if (!source.useful || source.padded>gpu::kDmaSourceBytes) throw std::runtime_error("tensor extent exceeds the physical source cap");
   const auto first=stats.fragments;
   const auto count=static_cast<unsigned>((source.padded+gpu::kDmaSlotBytes-1)/gpu::kDmaSlotBytes);
   if (count>limit-first) {
    if (!first) throw std::invalid_argument("fragment output cannot hold the first tensor extent");
    break;
   }
   if (!touched[source.shard]) check(source.shard);
   touched[source.shard]=true;
   std::array<gpu::DmaRequest,gpu::kDmaSlots> specs{};
   for (unsigned part=0;part<count;++part) {
    auto& fragment=staging[first+part];
    fragment.draw=i;
    fragment.sample=selected.sample;
    fragment.payload=payload;
    fragment.relative=part*gpu::kDmaSlotBytes;
    specs[part]=request(selected,payload,fragment.relative,cache);
    shards[first+part]=source.shard;
   }
   // A hit or repeat is a complete extent, never a mix of verified and
   // newly written fragments. Keep the first draw pinned through publication.
   for (unsigned j=0;!together && j+count<=first;++j) {
    unsigned part=0;
    while (part<count && staging[j+part].lease && staging[j+part].lease.grant().request==specs[part]) ++part;
    if (part!=count) continue;
    for (part=0;part<count;++part) aliases[first+part]=j+part+1;
    ++stats.repeats;
    break;
   }
   if (!aliases[first]) {
    std::array<gpu::DeviceDmaPool::Lease,gpu::kDmaSlots> leases{};
    const auto admitted_group=together?grouped:pool.AcquireGroup(std::span(specs).first(count),std::span(leases).first(count));
    using Admission=gpu::DeviceDmaPool::Admission;
    if (admitted_group==Admission::Impossible) {
     if (first) break;
     throw SourceCapacity{};
    }
    if (admitted_group==Admission::Pressure) break;
    if (together?!writers[first]:admitted_group==Admission::Cached) stats.cache_hits+=count;
    for (unsigned part=0;part<count;++part) {
     staging[first+part].lease=std::move(together?simultaneous[first+part]:leases[part]);
     if (!together) writers[first+part]=admitted_group==Admission::Write;
    }
   }
   stats.fragments+=count;
   if (writers[first]) {
    auto& job=wave.jobs[wave.count++];
    job.first=first;
    job.count=count;
    std::ranges::copy(source.digest,job.digest);
    stats.padded+=source.padded;
    stats.useful+=source.useful;
   }
   if (options.observation.assignment) {
    const auto controller=controllers.at(source.shard);
    options.observation.assignment(options.observation.context,controller,pool.disk_owner().PreferredDevice(controller),options.rank,source.shard,pool.context().device(),draws[i].sample,
     writers[first]?static_cast<std::uint32_t>(source.padded):0);
   }
   ++stats.draws;
  }
  if (stats.draws==0 && !pool.available()) throw std::runtime_error("source pool lost during reservation");
  FirstCause cause;
  const auto process=[&](unsigned drive,TensorRead& local) {
  auto& verification=checks[drive];
  if (!verification || revoked || !pool.available()) throw std::runtime_error("disk controller revoked");
  Wave work{};
  for (unsigned j=0;j<wave.count;++j) if (controllers[shards[wave.jobs[j].first]]==drive)
   work.jobs[work.count++]=wave.jobs[j];
  bool integrity_pending=false, recorded=false;
  unsigned launched=0;
  auto* verified=static_cast<std::uint32_t*>(verification->status->data());
  std::fill_n(verified,work.count,0U);
  const auto await_verification=[&] {
   if (!integrity_pending) return;
   bound([&] {
    recorded=false;
    ensure_cuda_driver_ok(cuEventSynchronize(reinterpret_cast<CUevent>(verification->event)),"retire GPU tensor verification");
    integrity_pending=false;
    if (!std::all_of(verified,verified+launched,[](auto value) { return value==1; }))
     throw std::runtime_error("tensor payload SHA-256 differs");
    local.verified=launched;
   },drive,&cause);
  };
  try {
   std::array<Operation,maximum_depth> ops{};
   unsigned queued=0, ready=0;
   for (unsigned i=0;i<stats.fragments;++i) if (writers[i] && controllers[shards[i]]==drive) {
    const auto access=staging[i].lease.Submit();
    submitted[i]=true;
    const auto& grant=access.grant;
    const auto& spec=grant.request;
    const auto& member=object->manifest().members[shards[i]];
    const auto base=grant.arena_offset();
    if (grant.ticket.slot>=gpu::kDmaSlots || grant.offset>gpu::kDmaSlotBytes-spec.padded_bytes ||
        base%spec.alignment || spec.key.extent%spec.alignment || spec.key.object!=member.shard ||
        access.dma_buf!=pool.registration_fd()) throw std::runtime_error("tensor destination mapping changed");
    (void)tensor::extent_end(spec.key.extent,spec.padded_bytes,member.bytes);
    for (unsigned j=0;j<i;++j) if (writers[j]) {
     const auto& other=staging[j].lease.grant();
     if (other.arena_offset()<base+spec.padded_bytes && base<other.arena_offset()+other.request.padded_bytes)
      throw std::runtime_error("overlapping tensor destination grants");
    }
    work.fragments[i]={reinterpret_cast<const std::uint32_t*>(access.address),spec.padded_bytes};
    for (unsigned offset=0;offset<spec.padded_bytes;) {
     const auto bytes=std::min(options.chunk,spec.padded_bytes-offset);
     if (!grant.contains(offset,bytes) || bytes % member.alignment) throw std::runtime_error("DMA request exceeds tensor grant");
     ops[queued++]={shards[i],spec.key.extent+offset,base+offset,bytes,registration[shards[i]]};
     offset+=bytes;
     if (queued==options.depth) { transfer({ops.data(),queued},local,stop,cause); queued=0; }
    }
    const auto& job=work.jobs[ready];
    if (i+1!=job.first+job.count) continue;
    // Combine small disjoint reads, then overlap verification with
    // subsequent groups. Only the final event needs a host wait.
    ++ready;
    if (ready<work.count && ready-launched<Wave::batch) continue;
    if (queued) { transfer({ops.data(),queued},local,stop,cause); queued=0; }
    bound([&] {
     if (flush) ensure_cuda_driver_ok(cuFlushGPUDirectRDMAWrites(CU_FLUSH_GPU_DIRECT_RDMA_WRITES_TARGET_CURRENT_CTX,
      CU_FLUSH_GPU_DIRECT_RDMA_WRITES_TO_OWNER),"make tensor DMA writes visible");
     Wave batch=work;
     batch.count=ready-launched;
     std::copy_n(work.jobs+launched,batch.count,batch.jobs);
     recorded=false;
     integrity_pending=true;
     gpu::ensure_cuda_ok(detail::verify_integrity(batch,reinterpret_cast<std::uint32_t*>(verification->mapped_results)+launched,
       reinterpret_cast<cudaStream_t>(verification->stream->native_handle())),"verify GPU tensor SHA-256");
     verification->stream->Record(verification->event);
     recorded=true;
     launched=ready;
     ++local.verification_batches;
    },drive,&cause);
   }
   await_verification();
   if (launched!=work.count) throw std::runtime_error("incomplete tensor verification wave");
  } catch (...) {
   auto primary=std::current_exception();
   cause.record(primary);
   bool cancelled=false;
   try { throw; } catch (const ReadCancelled&) { cancelled=true; } catch (...) {}
   if (integrity_pending && recorded && verification) {
    try { await_verification(); }
    catch (...) { if (cancelled) primary=std::current_exception(); }
   }
   settle_pending(drive,integrity_pending,&cause);
   const auto& ring=route->rings[drive];
   const bool lost=ring && !ring->settled();
   if (lost || integrity_pending) {
    // Uncertain external completion requires process-lifetime custody of
    // the ring and registered file objects, independent of CUDA retirement.
    retain_uncertain(drive);
   }
   std::rethrow_exception(primary);
  }
  };
  // The borrowed records are bounded by the same four controller identities.
  // Each worker owns a distinct ring, verification stream and grant subset.
  // Always join all submissions, including an enqueue failure part way through.
  struct Dispatch {
   const decltype(process)& issue;
   const DiskTransferObservation& observation;
   std::array<TensorRead,drive_count> results{};
   std::array<std::chrono::steady_clock::time_point,drive_count> queued{};
   std::latch done{drive_count};
   FirstCause& cause;
   static void run(void* opaque,std::size_t index) noexcept {
    auto& work=*static_cast<Dispatch*>(opaque);
    if (work.queued[index]!=std::chrono::steady_clock::time_point{})
     work.results[index].controller_wait=std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-work.queued[index]);
    const auto start=work.observation.cpu_clock?work.observation.cpu_clock():0;
    try { work.issue(static_cast<unsigned>(index),work.results[index]); }
    catch (...) { work.cause.record(); }
    if (work.observation.cpu_clock) work.results[index].controller_cpu_ns=work.observation.cpu_clock()-start;
    work.done.count_down();
   }
  } dispatch{.issue=process,.observation=options.observation,.cause=cause};
  std::array<std::optional<Worker::BorrowedTask>,drive_count> tasks{};
  std::array<bool,drive_count> active{};
  for (unsigned j=0;j<wave.count;++j) active[controllers[shards[wave.jobs[j].first]]]=true;
  try {
   for (unsigned drive=0;drive<drive_count;++drive) {
    if (active[drive]) {
     try {
      if (options.observation.issued) dispatch.queued[drive]=std::chrono::steady_clock::now();
      workers[drive]->enqueue_borrowed(tasks[drive].emplace(&dispatch,drive,Dispatch::run));
      continue;
     } catch (...) { cause.record(); }
    }
    dispatch.done.count_down();
   }
   dispatch.done.wait();
   for (const auto& result:dispatch.results) {
    stats.controller_wait+=result.controller_wait;
    stats.controller_cpu_ns+=result.controller_cpu_ns;
    stats.peak_bytes+=result.peak_bytes;
    stats.peak_depth+=result.peak_depth;
    stats.physical+=result.physical;
    stats.verified+=result.verified;
    stats.verification_batches+=result.verification_batches;
    stats.cancellations+=result.cancellations;
   }
   if (cause.failure) std::rethrow_exception(cause.failure);
   if (revoked || !pool.available()) throw std::runtime_error("disk DMA lost before publication");
   for (unsigned i=0;i<touched.size();++i) if (touched[i]) check(i);
   if (stop.stop_requested()) throw ReadCancelled();
   for (unsigned i=0;i<stats.fragments;++i) {
    auto& lease=staging[i].lease;
    if (writers[i]) {
     submitted[i]=false;
     lease=lease.PublishAndRead({.original=true,.visible=true,.valid_payload=true});
    } else if (aliases[i]) {
     lease=pool.Acquire(staging[aliases[i]-1].lease.grant().ticket);
     if (!lease) throw std::runtime_error("tensor alias lost its published grant");
    }
   }
   for (unsigned i=0;i<stats.fragments;++i) {
    if (admitted) staging[i].lease.RetainRegistration(route);
    if (writers[i] && options.observation.verified)
     options.observation.verified(options.observation.context,staging[i].lease.grant());
    output[i]=std::move(staging[i]);
   }
   return stats;
  } catch (...) {
   const auto primary=std::current_exception();
   for (unsigned i=0;i<stats.fragments;++i) if (submitted[i]) {
    auto& lease=staging[i].lease;
    if (!pool.available()) lease.Quarantine();
    else try { lease.Complete({true,stats.cancellations!=0,true,false,false}); } catch (...) { pool.Quarantine(); }
   }

   std::rethrow_exception(primary);
  }
 }
};
FileDmaReader::FileDmaReader(std::shared_ptr<const tensor::Object> object, gpu::DeviceDmaPool& pool, std::string consumers, DiskQueue options)
 : state_(std::make_unique<State>(std::move(object),pool,std::move(consumers),options)) {}
FileDmaReader::~FileDmaReader()=default;
DiskResources FileDmaReader::resources() const noexcept { return state_->resources; }
const gpu::DmaCapability& FileDmaReader::capability() const noexcept { return state_->live; }
void FileDmaReader::require_admitted() const {
 if (!state_->admitted || state_->revoked) throw std::runtime_error("disk DMA admission lost");
 try { state_->recheck(); }
 catch (...) { state_->revoke(); throw; }
}
TensorRead FileDmaReader::probe(std::span<const TensorDraw> draws, std::stop_token stop) {
 std::array<TensorFragment,Wave::ranges> grants{};
 return state_->execute(draws,grants,stop,false);
}
void FileDmaReader::qualify(std::stop_token stop) {
 auto& state=*state_;
 const auto& identity=state.live.identity;
 if (identity.unlock) throw std::runtime_error("disk DMA requires separate unlock authority");
 // Each held raw registration was opened through BlockTarget::open_direct.
 // Its enrollment hash, partition identity and append-only generation were
 // checked before NVME_VRAM_PIN and NVME_VRAM_MAP. Recheck every enrolled
 // endpoint, independently of physical GPU verification below.
 if (state.raw) {
  if (state.route->files.empty() || state.resources.registrations!=state.route->files.size())
   throw std::runtime_error("incomplete raw endpoint authority");
  state.recheck();
 }
 if (state.admitted) throw std::logic_error("disk consumer already qualified");
 if (identity.consumers!="compiled-cuda-ranges-v1") throw std::invalid_argument("unknown application disk reader");
 const auto& object=*state.object;
 std::array<bool,kMaxTensorShards> seen{};
 unsigned required{},consumed{};

 for (unsigned slot=0;slot<object.membership().slots;++slot) {
  const auto& location=object.manifest().locations.at(object.membership().first+slot);
  if (seen.at(location.shard) || !object.entry(slot).eligible()) continue;
  seen.at(location.shard)=true;
  for (const auto payload:{tensor::Payload::Image,tensor::Payload::Numeric,tensor::Payload::Semantics}) {
   ++required;
   const TensorDraw draw{slot,payload};
   std::array<TensorFragment,gpu::kDmaSlots> row{};
   TensorRead issued;
   do {
    const auto progress=state.pool.progress();
    issued=state.execute({&draw,1},row,stop,false);
    if (issued.draws) break;
    if (!state.pool.WaitProgress(progress,stop)) {
     if (!state.pool.available()) throw std::runtime_error("disk qualification revoked");
     throw ReadCancelled();
    }
   } while (true);
   if (issued.draws!=1 || !issued.physical || issued.verified!=1 || issued.cancellations)
    throw std::runtime_error("disk DMA qualification did not retire a cold physical read");
   const auto selected=object.select(slot);
   const auto& source=extent(selected,payload);
   Wave wave{};
   wave.count=1;
   auto& job=wave.jobs[0];
   job.count=issued.fragments;
   std::ranges::copy(source.digest,job.digest);
   const auto drive=state.controllers.at(source.shard);
   auto& verification=state.checks[drive];
   const auto native=reinterpret_cast<CUstream>(verification->stream->native_handle());
   auto* result=static_cast<std::uint32_t*>(verification->status->data());
   *result=0;
   std::array<gpu::DeviceDmaPool::Lease*,gpu::kDmaSlots> readers{};
   std::array<gpu::DmaAccess,gpu::kDmaSlots> access{};
   for (unsigned i=0;i<issued.fragments;++i) {
    row[i].lease.RetainRegistration(state.route);
    readers[i]=&row[i].lease;
   }
   if (!state.pool.SubmitReaders(std::span(readers).first(issued.fragments),std::span(access).first(issued.fragments),stop)) throw ReadCancelled();
   for (unsigned i=0;i<issued.fragments;++i)
    wave.fragments[i]={reinterpret_cast<const std::uint32_t*>(access[i].address),access[i].grant.request.padded_bytes};
   // This is a second independent submission through the published CUDA
   // reader, after the external writer and producer verifier have retired.
   bool pending=false;
   try {
    state.bound([&] {
    pending=true;
    gpu::ensure_cuda_ok(detail::verify_integrity(wave,reinterpret_cast<std::uint32_t*>(verification->mapped_results),reinterpret_cast<cudaStream_t>(native)),
                        "consume published disk DMA ranges");
    for (unsigned i=0;i<issued.fragments;++i)
     row[i].lease.CompleteAfter(native,{.original=true,.visible=true,.valid_payload=true});
    verification->stream->Synchronize();
    pending=false;
    },drive);
   } catch (...) {
    state.settle_pending(drive,pending);
    state.revoke();
    throw;
   }
   if (*result!=1 || !state.pool.available()) throw std::runtime_error("disk DMA reader integrity or retirement failed");
   if (stop.stop_requested()) throw ReadCancelled();
   ++consumed;
  }
 }
 if (!required || required!=consumed) throw std::runtime_error("no complete physical disk consumer evidence");
 const gpu::DmaEvidence proof{.identity=identity,.installed=state.live.state==gpu::DmaState::CheckPending,.physical_transfer=consumed!=0,
  .visible=consumed==required,.final_release=state.pool.available(),.exact_result=consumed==required,.all_consumers=consumed==required,.explicit_raw_authority=state.raw};
 if (stop.stop_requested()) throw ReadCancelled();
 try {
 state.recheck();
 if (state.pool.Recheck().state==gpu::DmaState::Revoked || gpu::disk_dma_producer(state.live.identity.route)!=state.live.identity.producer)
  state.live.state=gpu::DmaState::Revoked;
 auto result=gpu::evaluate_dma(state.live,proof,true,false);
 state.live=std::move(result.capability);
 state.admitted=result.admitted;
 } catch (...) { state.revoke(); throw; }
 if (!state.admitted) throw std::runtime_error(state.live.reason);
}
TensorRead FileDmaReader::read(std::span<const TensorDraw> draws, std::span<TensorFragment> output, std::stop_token stop) {
 if (!state_->admitted) throw std::runtime_error("tensor read requires qualified disk DMA");
 return state_->execute(draws,output,stop,state_->options.cache);
}
TensorRead FileDmaReader::read_group(std::span<const TensorDraw> draws,std::span<TensorFragment> output,std::stop_token stop) {
 if (!state_->admitted) throw std::runtime_error("tensor read requires qualified disk DMA");
 return state_->execute(draws,output,stop,state_->options.cache,true);
}
std::atomic<std::shared_ptr<CompiledTransferWindow::Counts>> CompiledTransferWindow::active_{};
CompiledTransferWindow::CompiledTransferWindow():counts_(std::make_shared<Counts>()) {
 std::shared_ptr<Counts> empty;
 if (!active_.compare_exchange_strong(empty,counts_)) throw std::logic_error("overlapping compiled transfer benchmark windows");
}
CompiledTransferWindow::~CompiledTransferWindow() { active_.store({}); }
struct CompiledSourceReader::State final {
 const CompiledDataset& source;
 gpu::DeviceDmaPool& pool;
 SourceTransfer actual;
 std::string reason;
 std::unique_ptr<FileDmaReader> disk;
 std::shared_ptr<CompiledTransferWindow::Counts> counts;
 DiskTransferObservation observation;
 std::stop_token operation;
 std::mutex issuer;
 std::vector<float> raw;
 State(const CompiledDataset& dataset,gpu::DeviceDmaPool& backing,DataLoadingOptions loading,DiskQueue queue,std::stop_token stop)
  : source(dataset),pool(backing),actual(loading.comparison()),
    counts(queue.counters ? std::move(queue.counters) : CompiledTransferWindow::active_.load()), observation(queue.observation),operation(stop) {
  if (!loading.valid_source_transfer()) throw std::invalid_argument("invalid compiled source transfer choice");
  if (!pool.available()) throw std::runtime_error("compiled source pool revoked");
  const bool strict=loading.source_transfer==SourceTransfer::DmaRequired;
  if (strict || loading.source_transfer==SourceTransfer::Auto) {
   if (!source.object()) reason="format 12 requires legacy transfer";
   else if (pool.capability().identity.unlock) reason="unverified unlock boot for this application";
   else if (pool.backing().kind!=gpu::SourceBacking::ExporterDmaBuf) {
    reason=pool.capability().reason;
    if (reason.empty()) reason="no verified DMA exporter at application startup";
   }
   else {
    // Only setup failures are eligible for explained Auto compatibility.
    // After the first qualification submission no data error is retried.
    try { disk=std::make_unique<FileDmaReader>(source.object(),pool,"compiled-cuda-ranges-v1",queue); }
    catch (const std::exception& error) {
     if (strict || !pool.available() || stop.stop_requested()) throw;
     reason=error.what();
    }
    if (disk) {
     disk->qualify(stop);
     actual=SourceTransfer::DmaRequired;
     return;
    }
   }
   if (strict) throw std::runtime_error("required disk DMA unavailable: "+reason);
  }
  if (source.raw()) raw.resize(source.header().image_stride/sizeof(float));
  if (actual==SourceTransfer::GdrCopy) pool.PrepareGdr();
  else if (actual!=SourceTransfer::H2d) throw std::invalid_argument("invalid legacy source preference");
 }
 // The legacy writer and its sole reader share an exclusive grant. It is
 // never published as clean file-DMA cache content.
 TensorRead legacy(std::span<const TensorDraw> draws,std::span<TensorFragment> fragments,bool together) {
  std::array<gpu::DmaRequest,gpu::kDmaSlots> requests{};
  std::array<gpu::DeviceDmaPool::Lease,gpu::kDmaSlots> leases{};
  TensorRead result;
  for (const auto& draw:draws) {
   if (draw.payload!=tensor::Payload::Image || draw.sample>=source.slot_count() || !source.eligible(draw.sample))
    throw std::invalid_argument("invalid legacy compiled image selection");
   const auto length=source.header().image_stride;
   if (!length || length>gpu::kDmaSourceBytes || length%sizeof(float)) throw std::invalid_argument("legacy image exceeds source cap");
   if ((length+gpu::kDmaSlotBytes-1)/gpu::kDmaSlotBytes>requests.size()-result.fragments) {
    if (together) throw SourceCapacity{};
    break;
   }
   for (unsigned offset=0;offset<length;offset+=gpu::kDmaSlotBytes) {
    const auto bytes=static_cast<unsigned>(std::min<std::size_t>(length-offset,gpu::kDmaSlotBytes));
    auto& fragment=fragments[result.fragments];
    fragment.relative=offset;
    fragment.draw=result.draws;
    requests[result.fragments++]=legacy_request(bytes,draw.sample,offset);
   }
   ++result.draws;
   if (!together) break;
  }
  const auto admission=pool.AcquireGroup(std::span(requests).first(result.fragments),std::span(leases).first(result.fragments));
  if (admission==gpu::DeviceDmaPool::Admission::Impossible) throw SourceCapacity{};
  if (admission==gpu::DeviceDmaPool::Admission::Pressure) return {};
  for (unsigned i=0;i<result.fragments;++i) fragments[i].lease=std::move(leases[i]);
  return result;
 }
 using Use=std::function_ref<void(std::span<const CompiledSlice>)>;
 unsigned wave(std::span<const TensorDraw> draws,cudaStream_t stream,Use consume,std::stop_token stop,bool together,bool speculative) {
  if (!stop.stop_possible()) stop=operation;
  if (draws.empty() || draws.size()>capacity) throw std::invalid_argument("invalid compiled source wave");
  std::array<TensorFragment,Wave::ranges> fragments{};
  TensorRead result;
  for (;;) {
   if (stop.stop_requested()) throw ReadCancelled();
   const auto observed=pool.progress();
   try {
    if (disk) result=together?disk->read_group(draws,fragments,stop):disk->read(draws,fragments,stop);
    else result=legacy(draws,fragments,together);
   } catch (const SourceCapacity&) {
    if (speculative) return 0;
    throw;
   }
   if (observation.issued) observation.issued(observation.context,result,result.controller_wait);
   if (counts && disk) {
    (source.raw()?counts->raw:counts->file)+=result.padded;
    counts->physical+=result.physical;
    counts->hits+=result.cache_hits;
    counts->aliases+=result.repeats;
   }
   if (speculative && (!together || !result.draws)) return result.draws;
   if (result.draws) break;
   if (!pool.WaitProgress(observed,stop)) {
    if (stop.stop_requested()) throw ReadCancelled();
    throw std::runtime_error("compiled source revoked during pressure");
   }
  }
  std::array<CompiledSlice,capacity> slices{};
  std::array<gpu::DeviceDmaPool::Lease*,Wave::ranges> leases{};
  std::array<gpu::DmaAccess,Wave::ranges> access{};
  for (unsigned i=0;i<result.fragments;++i) {
   auto& fragment=fragments[i];
   const auto& key=fragment.lease.grant().request.key;
   const auto& draw=draws[fragment.draw];
   auto& slice=slices[fragment.draw];
   if (fragment.relative!=slice.bytes || (draw.payload!=tensor::Payload::Semantics && key.sample!=draw.sample) || !key.useful_bytes ||
       fragment.relative/gpu::kDmaSlotBytes>=gpu::kDmaSlots || (slice.generation && key.generation!=slice.generation))
    throw std::runtime_error("disjoint compiled image range mismatch");
   slice.sample=draw.sample;
   slice.generation=key.generation;
   slice.bytes+=key.useful_bytes;
   if (draw.payload==tensor::Payload::Image) {
    slice.row_stride=source.header().image_width*sizeof(float);
    slice.plane_stride=slice.row_stride*source.header().image_height;
    if (disk && (slice.row_stride!=fragment.sample.row_stride || slice.plane_stride!=fragment.sample.plane_stride)) throw std::runtime_error("compiled image stride mismatch");
   }
   leases[i]=&fragment.lease;
  }
  for (unsigned i=0;i<result.draws;++i) {
   const auto expected=draws[i].payload==tensor::Payload::Image ? source.header().image_stride : extent(source.object()->select(draws[i].sample),draws[i].payload).useful;
   if (slices[i].bytes!=expected) throw std::runtime_error("compiled range length differs from declared extent");
  }
  if (!pool.SubmitReaders(std::span(leases).first(result.fragments),std::span(access).first(result.fragments),stop)) throw ReadCancelled();
  std::exception_ptr primary;
  try {
   std::span<const float> host;
   std::unique_lock lock(issuer,std::defer_lock);
   if (!disk && source.raw()) lock.lock();
   for (unsigned i=0;i<result.fragments;++i) {
    const auto& fragment=fragments[i];
    auto& slice=slices[fragment.draw];
    auto* destination=reinterpret_cast<std::uint8_t*>(access[i].address);
    slice.fragments[fragment.relative/gpu::kDmaSlotBytes]=destination;
    if (!disk) {
     if (!fragment.relative) host=source.cpu_pixels(static_cast<unsigned>(slice.sample),raw,stop);
     if (host.empty()) throw ReadCancelled();
     auto bytes=std::as_bytes(host).subspan(fragment.relative,access[i].grant.request.key.useful_bytes);
     if (actual==SourceTransfer::GdrCopy) leases[i]->WriteGdr(0,bytes);
     else {
      gpu::ensure_cuda_ok(cudaMemcpyAsync(destination,bytes.data(),bytes.size(),cudaMemcpyHostToDevice,stream),"legacy compiled range H2D");
      if (source.raw()) gpu::ensure_cuda_ok(cudaStreamSynchronize(stream),"reuse raw CPU read buffer");
     }
     if (counts) counts->host+=bytes.size();
    }
   }
   if (lock.owns_lock()) lock.unlock();
   if (observation.issued) for (unsigned i=0;i<result.fragments;++i) pool.ObserveConsumer(access[i].grant);
   consume(std::span(slices).first(result.draws));
  } catch (...) { primary=std::current_exception(); }
  try {
   if (!stream) gpu::ensure_cuda_ok(cudaStreamSynchronize(stream),"default-stream compiled reader completion");
   for (unsigned i=0;i<result.fragments;++i) {
    const gpu::DmaCompletion done{.original=true,.visible=true,.valid_payload=disk!=nullptr};
    if (stream) leases[i]->CompleteAfter(reinterpret_cast<CUstream>(stream),done);
    else leases[i]->Complete(done);
   }
  } catch (...) {
   const auto settlement=std::current_exception();
   pool.Quarantine();
   if (!primary) throw;
   try { std::rethrow_exception(primary); }
   catch (const ReadCancelled&) { std::rethrow_exception(settlement); }
   catch (...) {}
  }
  if (primary) std::rethrow_exception(primary);
  return result.draws;
 }
};
void CompiledSourceReader::annotations(std::uint64_t sample, std::optional<std::uint64_t> donor, bool semantics, cudaStream_t stream,
                                       std::function_ref<void(const AnnotationSlices&)> consume, std::stop_token stop) {
 std::array<TensorDraw, 3> draws{{{sample, tensor::Payload::Numeric}}};
 unsigned count = 1;
 if (donor) draws[count++] = {*donor, tensor::Payload::Numeric};
 if (semantics) draws[count++] = {sample, tensor::Payload::Semantics};
 together(std::span(draws).first(count), stream, [&](std::span<const CompiledSlice> slices) {
  const auto& object = source().object();
  if (!object) throw std::runtime_error("stale numeric source");
  const auto generation = object->manifest().control.generation;
  const auto numeric = [&](const CompiledSlice& slice, const tensor::Selection& selected) -> NumericSlice {
   if (slice.generation != generation || slice.sample != selected.sample.sample_id) throw std::runtime_error("stale numeric source");
   const auto& row = selected.numeric.source;
   const auto layout = annotation_layout(row.instances, row.runs, row.joints);
   constexpr auto header = tensor::width<tensor::NumericIdentity>();
   if (slice.bytes != selected.targets.useful || slice.bytes != header + layout.used_bytes || !slice.complete())
    throw std::runtime_error("invalid numeric annotation projection");
   return {slice, header, static_cast<unsigned>(header + layout.run_offset), static_cast<unsigned>(header + layout.joint_span_offset),
           static_cast<unsigned>(header + layout.joint_offset), row.instances, row.runs, row.joints};
  };
  const auto selected = object->select(sample);
  AnnotationSlices views{.source = numeric(slices.front(), selected)};
  if (donor) views.donor = *donor == sample ? views.source : numeric(slices[1], object->select(*donor));
  if (semantics) {
   const auto& table = slices.back();
   views.semantics = {table, tensor::semantic_layout, source().header().num_classes};
   if (table.generation != generation || table.sample != sample) throw std::runtime_error("stale semantic source");
   if (table.bytes != selected.semantics.useful || !views.semantics.valid()) throw std::runtime_error("invalid semantic annotation projection");
  }
  consume(views);
 }, stop);
}
void CompiledSourceReader::copy_output(const CompiledSlice& slice,std::span<float> destination,cudaStream_t stream) {
 if (destination.size_bytes()!=slice.bytes || !slice.bytes || slice.bytes>gpu::kDmaSourceBytes) throw std::invalid_argument("invalid retained image output size");
 for (unsigned offset=0;offset<slice.bytes;offset+=gpu::kDmaSlotBytes)
  gpu::ensure_cuda_ok(cudaMemcpyAsync(destination.data()+offset/sizeof(float),slice.fragments[offset/gpu::kDmaSlotBytes],
   std::min(slice.bytes-offset,gpu::kDmaSlotBytes),cudaMemcpyDeviceToDevice,stream),"retain compiled image output");
}
gpu::DmaRequest CompiledSourceReader::legacy_request(unsigned bytes,std::uint64_t sample,unsigned offset) {
 return {{.generation=1,.sample=sample,.extent=offset,.useful_bytes=bytes},
  {{gpu::SourceLayout::Numeric,gpu::SourceChannels::Scalar,gpu::SourceElement::F32,bytes/4,1,bytes},0,bytes},(bytes+15U)&~15U,16,gpu::DmaProducer::Cuda,false};
}
CompiledSourceReader::CompiledSourceReader(const CompiledDataset& source,gpu::DeviceDmaPool& pool,DataLoadingOptions loading,DiskQueue queue,std::stop_token stop)
 : state_(std::make_unique<State>(source,pool,loading,queue,stop)) {
 if (auto& counts=state_->counts) {
  if (state_->disk) ++(source.raw()?counts->raw_readers:counts->file_readers);
  else ++(actual()==SourceTransfer::GdrCopy?counts->gdr_readers:counts->h2d_readers);
  if (!reason().empty()) ++counts->compatibility;
 }
}
void CompiledSourceReader::observe_host_ingress(std::size_t bytes) const noexcept {
 if (state_->counts) state_->counts->host+=bytes;
}
CompiledSourceReader::~CompiledSourceReader()=default;
const gpu::DmaBacking& CompiledSourceReader::backing() const noexcept { return state_->pool.backing(); }
void CompiledSourceReader::require_available() const {
 if (!state_->pool.available()) throw std::runtime_error("compiled source pool revoked");
 if (state_->disk) state_->disk->require_admitted();
}
SourceTransfer CompiledSourceReader::actual() const noexcept { return state_->actual; }
const std::string& CompiledSourceReader::reason() const noexcept { return state_->reason; }
const CompiledDataset& CompiledSourceReader::source() const noexcept { return state_->source; }
DiskResources CompiledSourceReader::resources() const noexcept {
 if (state_->disk) return state_->disk->resources();
 return {.raw_host_bytes=state_->raw.capacity()*sizeof(float),.raw_host_allocations=static_cast<unsigned>(state_->raw.capacity()!=0)};
}
void CompiledSourceReader::prefetch(std::span<const TensorDraw> draws,std::stop_token stop) {
 if (!state_->disk || draws.empty()) return;
 (void)state_->wave(draws.first(std::min<std::size_t>(draws.size(),capacity)),nullptr,[](std::span<const CompiledSlice>){},stop,false,true);
}
void CompiledSourceReader::visit(std::span<const TensorDraw> draws,cudaStream_t stream,Visitor consume,std::stop_token stop) {
 std::size_t first{};
 while (!draws.empty()) {
  const auto consumed=state_->wave(draws.first(std::min<std::size_t>(draws.size(),capacity)),stream,[&](std::span<const CompiledSlice> wave) {
   for (unsigned i=0;i<wave.size();++i) consume(first+i,wave[i]);
  },stop,false,false);
  first+=consumed;
  draws=draws.subspan(consumed);
 }
}
void CompiledSourceReader::images(std::span<const std::uint32_t> samples,cudaStream_t stream,Visitor consume,std::stop_token stop) {
 std::array<TensorDraw,capacity> draws{};
 for (std::size_t first=0;first<samples.size();) {
  const auto count=std::min(draws.size(),samples.size()-first);
  for (unsigned i=0;i<count;++i) draws[i]={samples[first+i],tensor::Payload::Image};
  visit(std::span(draws).first(count),stream,[&](std::size_t i,const CompiledSlice& slice){consume(first+i,slice);},stop);
  first+=count;
 }
}
void CompiledSourceReader::together(std::span<const TensorDraw> draws,cudaStream_t stream,State::Use consume,std::stop_token stop) {
 (void)group(draws,stream,consume,stop,false);
}
unsigned CompiledSourceReader::prefix(std::span<const TensorDraw> draws,cudaStream_t stream,State::Use consume,std::stop_token stop) {
 return group(draws,stream,consume,stop,true);
}
unsigned CompiledSourceReader::group(std::span<const TensorDraw> draws,cudaStream_t stream,State::Use consume,std::stop_token stop,bool optional) {
 if (draws.empty() || draws.size()>capacity) throw std::invalid_argument("invalid simultaneous draw count");
 std::array<TensorDraw,capacity> unique{};
 std::array<unsigned,capacity> index{};
 unsigned count{};
 for (unsigned i=0;i<draws.size();++i) {
  unsigned match{};
  while (match<count) {
   if (unique[match].payload==draws[i].payload && (unique[match].sample==draws[i].sample ||
       (state_->disk && draws[i].payload==tensor::Payload::Semantics &&
        source().object()->select(draws[i].sample).semantics==source().object()->select(unique[match].sample).semantics))) break;
   ++match;
  }
  if (match==count) unique[count++]=draws[i];
  index[i]=match;
 }
 for (;;) {
 const auto issued=state_->wave(std::span(unique).first(count),stream,[&](std::span<const CompiledSlice> slices) {
  if (slices.size()!=count) throw std::runtime_error("incomplete simultaneous source group");
  if (count==draws.size()) return consume(slices);
  std::array<CompiledSlice,capacity> alias{};
  for (unsigned i=0;i<draws.size();++i) { alias[i]=slices[index[i]]; alias[i].sample=draws[i].sample; }
  consume(std::span(alias).first(draws.size()));
 },stop,true,optional && count>1);
 if (issued) {
  if (state_->counts) state_->counts->aliases+=draws.size()-count;
  return static_cast<unsigned>(draws.size());
 }
 --count;
 draws=draws.first(static_cast<std::size_t>(std::ranges::find(index,count)-index.begin()));
 }
}
}  // namespace mmltk::backend::data

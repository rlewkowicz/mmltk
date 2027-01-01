#include "device_dma_buffer.h"
#include "pinned_host_buffer.h"
#include "pch_std.h"
#include "gdr_mapped_buffer.h"
#include "pch_linux.h"
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/sysmacros.h>
#include <vulkan/vulkan.h>
#include "uapi/nv_drm_common_ioctl.h"
#include "frameworks/gpu/cuda/cuda_context_scope.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/cuda/opaque_cuda_memory.h"
#include "frameworks/gpu/image/device_context.h"
#include "dma_capability.h"
#include "virtual_device_allocation.h"

namespace mmltk::frameworks::gpu {
namespace {
/// Owns import and export descriptors across partial initialization and cleanup.
using common::io::ScopedFd;
/// Provides filesystem traversal for matching render nodes to PCI devices.
namespace fs = std::filesystem;
/// Requires storage and bidirectional transfer support for exported Vulkan buffers.
constexpr VkBufferUsageFlags kUsage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
/// Selects DMA-BUF sharing for the Vulkan allocation.
constexpr auto kHandle = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
// Grant admission ends at kDmaSourceBytes even when the last GDR page
// is only half used. Extra allocator granularity remains unmapped.
/// GDR mapping granularity in bytes for the fixed source arena.
constexpr auto kPage = GdrMappedBuffer::mapping_alignment;
/// Rounds the payload extent to full mapping pages while keeping the tail outside grants.
constexpr auto kMapped = (kDmaSourceBytes + kPage - 1) / kPage * kPage;

/// Rejects a failed DMA admission condition with its supplied diagnostic.
void require(bool value, const char* reason) {
  if (!value)
    throw std::runtime_error(reason);
}

/// Propagates driver failures with CUDA status and operation context.
void check_driver(CUresult result, const char* operation) {
  if (result != CUDA_SUCCESS)
    throw CudaError(static_cast<cudaError_t>(result), operation);
}

/// Raises a diagnostic identifying the failed Vulkan operation and result.
void check(VkResult status, const char* name) {
  if (status != VK_SUCCESS)
    throw std::runtime_error(std::format("GPU DMA {} failed ({})", name, static_cast<int>(status)));
}

/// Zero-initializes a Vulkan request and sets its structure discriminator.
template <class T>
T structure(VkStructureType type) {
  T result{};
  result.sType = type;
  return result;
}

/// Reports a failed device control request with the original system error.
void checked_ioctl(int fd, unsigned long request, void* argument, const char* operation) {
  if (::ioctl(fd, request, argument) < 0)
    throw std::system_error(errno, std::generic_category(), operation);
}

/// Opens a render character device and verifies its PCI identity through sysfs.
ScopedFd render_node(const std::string& pci) {
  for (auto& entry : fs::directory_iterator("/sys/class/drm")) {
    const auto name = entry.path().filename().string();
    if (!name.starts_with("renderD") || fs::canonical(entry.path() / "device").filename() != pci)
      continue;
    ScopedFd render(::open(("/dev/dri/" + name).c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW));
    struct stat info{};
    if (render.get() >= 0 && !::fstat(render.get(), &info) && S_ISCHR(info.st_mode) &&
        fs::canonical(
            std::format("/sys/dev/char/{}:{}/device", major(info.st_rdev), minor(info.st_rdev)))
                .filename() == pci)
      return render;
  }
  throw std::runtime_error("no matching DRM render node for " + pci);
}

/// Imports PRIME storage and requires the expected local or foreign NVIDIA object type.
void import_checked(int render, int fd, std::uint32_t& gem, bool foreign) {
  drm_prime_handle prime{0, 0, fd};
  checked_ioctl(render, DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime, "DMA-BUF PRIME import");
  gem = prime.handle;
  drm_nvidia_gem_identify_object_params object{gem, NV_GEM_OBJECT_UNKNOWN};
  static_assert(sizeof(object) == 8 && sizeof(drm_nvidia_gem_export_nvkms_memory_params) == 24);
  checked_ioctl(render, DRM_IOCTL_NVIDIA_GEM_IDENTIFY_OBJECT, &object, "NVIDIA GEM identify");
  require(object.object_type == (foreign ? NV_GEM_OBJECT_DMABUF : NV_GEM_OBJECT_NVKMS),
          foreign ? "unproved foreign DMA-BUF mapping"
                  : "DMA descriptor is not a local NVIDIA NVKMS object");
}

/// Exports a checked GEM object into a fresh opaque descriptor for CUDA import.
ScopedFd export_memory(int render, std::uint32_t gem, bool foreign) {
  ScopedFd opaque(::open("/dev/nvidiactl", O_RDWR | O_CLOEXEC));
  require(opaque.get() >= 0, "cannot open empty RM descriptor");

  // NvKmsExportMemoryParams from the pinned adapter. Export into a fresh RM
  // descriptor; the PRIME descriptor continues to identify the same backing.
  /// Matches the fixed driver argument layout for exporting memory.
  struct ExportParameters {
    /// Supplies the fresh NVIDIA control descriptor that receives the export.
    int memory_fd;
  } params{opaque.get()};

  static_assert(sizeof(params) == 4);
  drm_nvidia_gem_export_nvkms_memory_params target{gem, 0, reinterpret_cast<std::uint64_t>(&params),
                                                   sizeof(params)};
  static_assert(sizeof(drm_nvidia_gem_export_dmabuf_memory_params) == sizeof(target));
  checked_ioctl(render,
                foreign ? DRM_IOCTL_NVIDIA_GEM_EXPORT_DMABUF_MEMORY
                        : DRM_IOCTL_NVIDIA_GEM_EXPORT_NVKMS_MEMORY,
                &target, foreign ? "export foreign write mapping" : "export local NVKMS memory");
  return opaque;
}
}  // namespace

void require_local_dma_buffer(const std::string& pci, int descriptor) {
  auto render = render_node(pci);
  std::uint32_t gem{};
  import_checked(render.get(), descriptor, gem, false);
  // Closing our independent DRM file releases this temporary GEM handle.
}

ScopedFd export_dma_memory(const std::string& pci, int descriptor, bool foreign_write) {
  auto render = render_node(pci);
  std::uint32_t gem{};
  import_checked(render.get(), descriptor, gem, foreign_write);
  return export_memory(render.get(), gem, foreign_write);
}

/// Retains physical arena resources together across initialization, operation and failed cleanup.
struct DeviceDmaBuffer::State final {
  /// Describes the allocation shared by every validated borrower.
  DmaBacking identity{};
  /// Retains additional pool resources whose safe release depends on this arena.
  std::shared_ptr<void> quarantine;
  /// Records successful cleanup to make repeated close requests harmless.
  bool closed{};
  /// Owns the device binding used to establish and tear down CUDA access.
  std::optional<DeviceContext> context;
  /// Vulkan instance used to locate the exporting device.
  VkInstance instance{};
  /// Logical device responsible for the local Vulkan export.
  VkDevice device{};
  /// Fixed-size storage and transfer buffer bound to exportable memory.
  VkBuffer buffer{};
  /// Device-local memory retained by the original exporter.
  VkDeviceMemory allocation{};
  /// Owns the command buffer used for the initial foreign ownership transfer.
  VkCommandPool commands{};
  /// Signals completion of the Vulkan queue ownership release.
  VkFence handoff{};
  /// Prevents destruction when the initial ownership transfer remains unproved.
  bool pending{};
  /// Owns the shareable arena descriptor for local or borrowed backing.
  ScopedFd dma;
  /// Keeps the selected DRM render file open while its GEM handle exists.
  ScopedFd render;
  /// Render-file handle for the imported local or foreign PRIME object.
  std::uint32_t gem{};
  /// CUDA external memory retained until the mapped address has been released.
  CUexternalMemory memory{};
  /// Sender event following payload and generation writes on a peer stream.
  CUevent publication{};
  /// Pinned host word used to verify the receiver's observed publication.
  std::unique_ptr<PinnedHostBuffer> observation;
  /// Beginning of the CUDA-visible range containing every payload slot.
  CUdeviceptr base{};
  /// Owns a shareable CUDA virtual allocation for the non-exporter path.
  VirtualDeviceAllocation legacy;
  /// Optional fixed GDR registration for CPU writes to the arena.
  std::unique_ptr<GdrMappedBuffer> gdr;
  /// Serializes first successful registration of the shared mapping.
  std::once_flag pin;

  /// Creates or imports CUDA backing and validates its inode, extent and page alignment.
  void OpenLegacy(bool borrowed) {
    int fd = -1;
    const auto result = legacy.OpenShared(context->device(), kDmaSourceBytes, dma.get(), fd);
    if (!borrowed)
      dma.reset(fd);
    check_driver(result, "open fixed CUDA source allocation");
    base = legacy.data();
    struct stat info{};
    require(dma.get() >= 0 && !::fcntl(dma.get(), F_SETFD, FD_CLOEXEC) &&
                !::fstat(dma.get(), &info) && info.st_ino &&
                VirtualDeviceAllocation::CheckedAddress(base, kDmaSourceBytes, 0, kDmaSourceBytes,
                                                        4096),
            "invalid CUDA source allocation handle");
    if (!borrowed) {
      require(::getrandom(&identity.epoch, sizeof(identity.epoch), 0) == sizeof(identity.epoch) &&
                  identity.epoch,
              "CUDA source epoch unavailable");
      identity.kind = SourceBacking::CudaAllocation;
      identity.inode = info.st_ino;
      identity.alignment = 4096;
      identity.resident_bytes = legacy.resident_bytes();
    }
    require(identity.inode == info.st_ino && !identity.usage && !identity.dedicated &&
                identity.alignment == 4096 && identity.resident_bytes == legacy.resident_bytes(),
            "substituted or invalid CUDA source allocation");
  }

  /// Exports device-local non-host-visible Vulkan storage after transferring ownership to the
  /// foreign queue family.
  void Allocate(const std::string& pci) {
    auto app = structure<VkApplicationInfo>(VK_STRUCTURE_TYPE_APPLICATION_INFO);
    app.apiVersion = VK_API_VERSION_1_1;
    auto create = structure<VkInstanceCreateInfo>(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
    create.pApplicationInfo = &app;
    check(vkCreateInstance(&create, nullptr, &instance), "create instance");
    std::uint32_t count{};
    check(vkEnumeratePhysicalDevices(instance, &count, nullptr), "device count");
    std::vector<VkPhysicalDevice> devices(count);
    check(vkEnumeratePhysicalDevices(instance, &count, devices.data()), "enumerate devices");
    VkPhysicalDevice selected{};
    std::array<std::uint8_t, VK_UUID_SIZE> selected_driver{};
    for (auto physical : devices) {
      auto bus = structure<VkPhysicalDevicePCIBusInfoPropertiesEXT>(
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT);
      auto identifier =
          structure<VkPhysicalDeviceIDProperties>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES);
      auto properties =
          structure<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2);
      properties.pNext = &identifier;
      identifier.pNext = &bus;
      vkGetPhysicalDeviceProperties2(physical, &properties);
      if (std::memcmp(identifier.deviceUUID, identity.uuid.data(), identity.uuid.size()) ||
          std::format("{:04x}:{:02x}:{:02x}.{}", bus.pciDomain, bus.pciBus, bus.pciDevice,
                      bus.pciFunction) != pci)
        continue;
      require(properties.properties.limits.maxStorageBufferRange >= kMapped &&
                  properties.properties.limits.minStorageBufferOffsetAlignment &&
                  kDmaSlotBytes % properties.properties.limits.minStorageBufferOffsetAlignment == 0,
              "insufficient Vulkan DMA storage-buffer range or alignment");
      if (selected) {
        // Multiple ICD manifests can enumerate the same physical GPU through the
        // same driver build. They do not represent another source-storage owner.
        require(!std::memcmp(selected_driver.data(), identifier.driverUUID, selected_driver.size()),
                "ambiguous Vulkan driver builds for the DMA GPU");
        continue;
      }
      selected = physical;
      std::memcpy(selected_driver.data(), identifier.driverUUID, selected_driver.size());
    }
    require(selected, "no matching Vulkan DMA UUID and PCI function");
    const char* extensions[] = {
      VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
      VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME, VK_EXT_PCI_BUS_INFO_EXTENSION_NAME};
    check(vkEnumerateDeviceExtensionProperties(selected, nullptr, &count, nullptr),
          "extension count");
    std::vector<VkExtensionProperties> supported(count);
    check(vkEnumerateDeviceExtensionProperties(selected, nullptr, &count, supported.data()),
          "extensions");
    for (auto name : extensions)
      require(std::ranges::any_of(
                  supported,
                  [name](const auto& item) { return std::strcmp(name, item.extensionName) == 0; }),
              name);
    auto query = structure<VkPhysicalDeviceExternalBufferInfo>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO);
    query.usage = kUsage;
    query.handleType = kHandle;
    auto support =
        structure<VkExternalBufferProperties>(VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES);
    vkGetPhysicalDeviceExternalBufferProperties(selected, &query, &support);
    const auto& external = support.externalMemoryProperties;
    require((external.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) &&
                (external.compatibleHandleTypes & kHandle),
            "device cannot export DMA-BUF storage and transfer buffers");
    vkGetPhysicalDeviceQueueFamilyProperties(selected, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(selected, &count, families.data());
    const auto family = std::ranges::find_if(families, [](const auto& item) {
      return item.queueCount && (item.queueFlags & VK_QUEUE_TRANSFER_BIT);
    });
    require(family != families.end(), "missing DMA transfer family");
    auto queue = structure<VkDeviceQueueCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
    queue.queueFamilyIndex = static_cast<std::uint32_t>(family - families.begin());
    queue.queueCount = 1;
    const float priority = 1;
    queue.pQueuePriorities = &priority;
    auto device_info = structure<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
    device_info.queueCreateInfoCount = 1;
    device_info.pQueueCreateInfos = &queue;
    device_info.enabledExtensionCount = std::size(extensions);
    device_info.ppEnabledExtensionNames = extensions;
    check(vkCreateDevice(selected, &device_info, nullptr, &device), "create device");
    auto mode = structure<VkExternalMemoryBufferCreateInfo>(
        VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO);
    mode.handleTypes = kHandle;
    auto info = structure<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
    info.pNext = &mode;
    info.size = kMapped;
    info.usage = kUsage;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    check(vkCreateBuffer(device, &info, nullptr, &buffer), "create source buffer");
    auto requirements = structure<VkMemoryRequirements2>(VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2);
    auto dedicated =
        structure<VkMemoryDedicatedRequirements>(VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS);
    requirements.pNext = &dedicated;
    auto request = structure<VkBufferMemoryRequirementsInfo2>(
        VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2);
    request.buffer = buffer;
    vkGetBufferMemoryRequirements2(device, &request, &requirements);
    const auto& limits = requirements.memoryRequirements;
    require(limits.size >= kMapped && limits.size <= (1ULL << 30) && limits.alignment,
            "invalid or unsupported DMA backing size");
    VkPhysicalDeviceMemoryProperties types{};
    vkGetPhysicalDeviceMemoryProperties(selected, &types);
    std::uint32_t type = 0;
    for (; type < types.memoryTypeCount; ++type) {
      const auto flags = types.memoryTypes[type].propertyFlags;
      if ((limits.memoryTypeBits & (1U << type)) && (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
          !(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
        break;
    }
    require(type < types.memoryTypeCount, "no device-local non-host-visible DMA backing");
    identity.memory_type = type;
    identity.resident_bytes = limits.size;
    identity.alignment = limits.alignment;
    identity.usage = kUsage;
    // Physical allocation is independent. Vulkan's dedicated binding applies
    // only when required by the external buffer or by this device.
    identity.dedicated =
        dedicated.requiresDedicatedAllocation ||
        (external.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT);
    auto binding =
        structure<VkMemoryDedicatedAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO);
    binding.buffer = buffer;
    auto external_info =
        structure<VkExportMemoryAllocateInfo>(VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO);
    external_info.handleTypes = kHandle;
    if (identity.dedicated)
      external_info.pNext = &binding;
    auto allocation_info = structure<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    allocation_info.pNext = &external_info;
    allocation_info.memoryTypeIndex = type;
    allocation_info.allocationSize = limits.size;
    check(vkAllocateMemory(device, &allocation_info, nullptr, &allocation),
          "allocate source arena");
    check(vkBindBufferMemory(device, buffer, allocation, 0), "bind source arena");
    ReleaseForeign(queue.queueFamilyIndex);
    auto get =
        reinterpret_cast<PFN_vkGetMemoryFdKHR>(vkGetDeviceProcAddr(device, "vkGetMemoryFdKHR"));
    require(get, "vkGetMemoryFdKHR unavailable");
    auto handle = structure<VkMemoryGetFdInfoKHR>(VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR);
    handle.handleType = kHandle;
    handle.memory = allocation;
    int fd = -1;
    check(get(device, &handle, &fd), "export DMA-BUF");
    dma.reset(fd);
    require(::fcntl(fd, F_SETFD, FD_CLOEXEC) == 0, "DMA descriptor is not close-on-exec");
    require(::getrandom(&identity.epoch, sizeof(identity.epoch), 0) == sizeof(identity.epoch) &&
                identity.epoch,
            "DMA epoch generation failed");
  }

  /// Submits the initial ownership barrier and waits up to ten seconds for its fence.
  void ReleaseForeign(std::uint32_t family) {
    VkQueue queue{};
    vkGetDeviceQueue(device, family, 0, &queue);
    auto pool = structure<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
    pool.queueFamilyIndex = family;
    check(vkCreateCommandPool(device, &pool, nullptr, &commands), "create handoff pool");
    auto request =
        structure<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
    request.commandBufferCount = 1;
    request.commandPool = commands;
    VkCommandBuffer command{};
    check(vkAllocateCommandBuffers(device, &request, &command), "allocate ownership transfer");
    auto begin = structure<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
    check(vkBeginCommandBuffer(command, &begin), "begin ownership transfer");
    auto barrier = structure<VkBufferMemoryBarrier>(VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER);
    barrier.srcQueueFamilyIndex = family;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
    barrier.buffer = buffer;
    barrier.size = kMapped;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 1, &barrier, 0,
                         nullptr);
    check(vkEndCommandBuffer(command), "finish ownership transfer");
    auto fence = structure<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
    check(vkCreateFence(device, &fence, nullptr, &handoff), "create handoff fence");
    auto submit = structure<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &command;
    pending = true;
    check(vkQueueSubmit(queue, 1, &submit, handoff), "submit ownership transfer");
    check(vkWaitForFences(device, 1, &handoff, VK_TRUE, 10000000000ULL),
          "wait for initial ownership transfer");
    pending = false;
  }

  /// Checks descriptor identity, size, exporter and device before admitting a CUDA mapping.
  void Import(const std::string& pci, bool borrower, bool foreign) {
    struct stat info{};
    require(
        !::fstat(dma.get(), &info) && info.st_ino && (!borrower || identity.inode == info.st_ino),
        "substituted DMA descriptor");
    identity.inode = info.st_ino;
    const auto length = ::lseek(dma.get(), 0, SEEK_END);
    require(length > 0 && !::lseek(dma.get(), 0, SEEK_SET) &&
                static_cast<std::uint64_t>(length) == identity.resident_bytes,
            "wrong DMA-BUF extent");
    std::ifstream details("/proc/self/fdinfo/" + std::to_string(dma.get()));
    std::string line;
    bool exporter = false;
    while (std::getline(details, line))
      if (line == "exp_name:\tnvidia_drm" || line == "exp_name:\tnvidia-drm")
        exporter = true;
    require(exporter, "descriptor is not a peer video-memory DMA-BUF");
    render = render_node(pci);
    import_checked(render.get(), dma.get(), gem, foreign);
    auto opaque = export_memory(render.get(), gem, foreign);
    // The pinned RM adapter exports a fresh non-dedicated opaque CUDA handle
    // regardless of how Vulkan bound its own export allocation.
    check_driver(import_opaque_cuda_memory(opaque, identity.resident_bytes, false, memory),
                 "import RM opaque FD");
    CUDA_EXTERNAL_MEMORY_BUFFER_DESC mapping{};
    require(identity.resident_bytes >= kMapped, "DMA backing cannot hold the fixed CUDA mapping");
    mapping.size = kMapped;
    check_driver(cuExternalMemoryGetMappedBuffer(&base, memory, &mapping), "map DMA source arena");
    int ordinal = -1;
    CUmemorytype kind{};
    check_driver(cuPointerGetAttribute(&ordinal, CU_POINTER_ATTRIBUTE_DEVICE_ORDINAL, base),
                 "DMA address ordinal");
    check_driver(cuPointerGetAttribute(&kind, CU_POINTER_ATTRIBUTE_MEMORY_TYPE, base),
                 "DMA address type");
    require(ordinal == context->device() && kind == CU_MEMORYTYPE_DEVICE &&
                VirtualDeviceAllocation::CheckedAddress(base, kDmaSourceBytes, 0, kDmaSourceBytes,
                                                        4096),
            "invalid CUDA device mapping");
  }

  /// Releases dependent host, CUDA, DRM and Vulkan resources in order and stops at failure.
  void Release() {
    if (observation) {
      check_driver(observation->ReleaseSettled(), "retire peer observation");
      observation.reset();
    }
    if (gdr) {
      gdr->close();
      gdr.reset();
    }
    if (!legacy.empty()) {
      context->Bind();
      check_driver(legacy.Release(), "release fixed CUDA source allocation");
      base = 0;
    }
    if (memory) {
      context->Bind();
      if (publication)
        check_driver(cuEventDestroy(publication), "retire peer publication event");
      publication = nullptr;
      if (base)
        check_driver(cuMemFree(base), "retire CUDA DMA mapping");
      base = 0;
      check_driver(cuDestroyExternalMemory(memory), "retire CUDA DMA memory");
      memory = nullptr;
    }
    if (gem) {
      drm_gem_close close{gem, 0};
      checked_ioctl(render.get(), DRM_IOCTL_GEM_CLOSE, &close, "close DMA GEM");
      gem = 0;
    }
    render.reset();
    dma.reset();
    if (handoff)
      vkDestroyFence(device, handoff, nullptr);
    if (commands)
      vkDestroyCommandPool(device, commands, nullptr);
    if (buffer)
      vkDestroyBuffer(device, buffer, nullptr);
    if (allocation)
      vkFreeMemory(device, allocation, nullptr);
    if (device)
      vkDestroyDevice(device, nullptr);
    if (instance)
      vkDestroyInstance(instance, nullptr);
  }
};

DeviceDmaBuffer::DeviceDmaBuffer() : state_(std::make_shared<State>()) {
}

void DeviceDmaBuffer::Open(int device, const DmaCapability& capability, const DmaBacking* borrowed,
                           ScopedFd descriptor, const DeviceContext* context, bool foreign_write) {
  const bool legacy = borrowed ? borrowed->kind == SourceBacking::CudaAllocation
                               : capability.state != DmaState::CheckPending;
  require(legacy || capability.state == DmaState::CheckPending, "unverified DMA exporter");
  require(!foreign_write || (borrowed && !legacy && context), "invalid foreign write backing");
  auto& state = *state_;
  CudaContextScope scope({nullptr, nullptr});
  try {
    scope.Run([&] {
      if (foreign_write) {
        state.observation = PinnedHostBuffer::ForCurrentDevice();
        state.observation->ensure_bytes(sizeof(std::uint64_t));
      }
      if (context)
        state.context.emplace(*context);
      else
        state.context.emplace(device, cuda_image_copy_backend(), DeviceContextMode::PrimaryInterop);
      state.context->Bind();
      CUuuid uuid{};
      check_driver(cuDeviceGetUuid(&uuid, device), "GPU DMA import UUID");
      require(state.context->device() == device, "wrong DMA import context");
      if (borrowed) {
        state.identity = *borrowed;
        require(state.identity.version == DmaBacking{}.version && state.identity.dedicated <= 1 &&
                    state.identity.epoch && state.identity.alignment &&
                    (legacy || (state.identity.kind == SourceBacking::ExporterDmaBuf &&
                                state.identity.usage == kUsage)) &&
                    state.identity.resident_bytes >= kDmaSourceBytes &&
                    state.identity.resident_bytes <= (1ULL << 30) &&
                    (foreign_write ==
                     bool(std::memcmp(uuid.bytes, borrowed->uuid.data(), borrowed->uuid.size()))),
                "foreign or invalid DMA backing");
        state.dma = std::move(descriptor);
      } else {
        std::memcpy(state.identity.uuid.data(), uuid.bytes, state.identity.uuid.size());
        if (!legacy)
          state.Allocate(capability.identity.pci);
      }
      if (legacy)
        state.OpenLegacy(borrowed != nullptr);
      else
        state.Import(capability.identity.pci, borrowed != nullptr, foreign_write);
      if (foreign_write)
        check_driver(cuEventCreate(&state.publication, CU_EVENT_DISABLE_TIMING),
                     "create peer publication event");
    });
  } catch (...) {
    if (scope.status() != CUDA_SUCCESS)
      Quarantine(static_cast<cudaError_t>(scope.status()));
    throw;
  }
}

bool DeviceDmaBuffer::PrepareGdr() {
  auto& state = *state_;
  bool installed = false;
  std::call_once(state.pin, [&] {
    CudaContextScope scope({nullptr, nullptr});
    try {
      scope.Run([&] {
        state.context->Bind();
        CUcontext context{};
        check_driver(cuCtxGetCurrent(&context), "fixed GDR context");
        state.gdr = std::make_unique<GdrMappedBuffer>(context);
        state.gdr->pin_fixed(state.base, kMapped);
        installed = true;
      });
    } catch (const std::exception& error) {
      if (scope.status() != CUDA_SUCCESS)
        Quarantine(static_cast<cudaError_t>(scope.status()));
      try {
        if (state.gdr)
          state.gdr->close();
        state.gdr.reset();
      } catch (...) {
        Quarantine(cudaErrorUnknown);
      }
      throw GdrTransportUnavailable(
          std::string("cannot pin selected fixed source backing for GDRCopy: ") + error.what());
    }
  });
  return installed;
}

void DeviceDmaBuffer::WriteGdr(std::uint32_t offset, std::span<const std::byte> bytes,
                               std::chrono::nanoseconds* wait) {
  if (!state_->gdr || !state_->gdr->write(offset, bytes, {}, wait))
    throw GdrTransportUnavailable("fixed GDR mapping unavailable");
}

void DeviceDmaBuffer::Retain(std::shared_ptr<void> resources) noexcept {
  state_->quarantine = std::move(resources);
}

bool DeviceDmaBuffer::Close() noexcept {
  if (state_->closed)
    return available();
  if (state_->pending)
    Quarantine(cudaErrorUnknown);
  if (available()) {
    CudaContextScope scope({nullptr, nullptr});
    try {
      scope.Run([&] { state_->Release(); });
      state_->closed = true;
    } catch (const CudaError& error) {
      Quarantine(error.status());
    } catch (...) {
      Quarantine(scope.status() == CUDA_SUCCESS ? cudaErrorUnknown
                                                : static_cast<cudaError_t>(scope.status()));
    }
  }
  return available();
}

DeviceDmaBuffer::~DeviceDmaBuffer() noexcept {
  if (!Close())
    std::move(terminal_.lease).Install(TerminalCudaCustody::Share(std::move(state_)), Failure());
}

void DeviceDmaBuffer::Quarantine(cudaError_t cause) noexcept {
  terminal_.owner.CloseAdmission(cause);
}

bool DeviceDmaBuffer::available() const noexcept {
  return terminal_.owner.admission_open();
}

const DmaBacking& DeviceDmaBuffer::backing() const noexcept {
  return state_->identity;
}

std::size_t dma_buffer_mapping_bytes() noexcept {
  return kMapped;
}

int DeviceDmaBuffer::descriptor() const noexcept {
  return state_->dma.get();
}

const DeviceContext& DeviceDmaBuffer::context() const {
  return state_->context.value();
}

std::uint64_t* DeviceDmaBuffer::PublicationObservation() const noexcept {
  return static_cast<std::uint64_t*>(state_->observation->data());
}

CUevent DeviceDmaBuffer::PublicationEvent() const noexcept {
  return state_->publication;
}

CUdeviceptr DeviceDmaBuffer::PublicationWord(std::uint32_t index) const noexcept {
  // The tail lives strictly beyond every payload and within the original
  // page-rounded allocation. This space is never grantable to readers.
  constexpr std::size_t width = sizeof(std::uint64_t);
  constexpr auto words = kDmaSlots * kDmaRangesPerSlot;
  static_assert(words * width <= kMapped - kDmaSourceBytes);
  if (!available() || backing().kind != SourceBacking::ExporterDmaBuf ||
      backing().resident_bytes < kMapped || index >= words)
    return 0;
  return VirtualDeviceAllocation::CheckedAddress(state_->base, kMapped,
                                                 kDmaSourceBytes + width * index, width, width);
}

CUdeviceptr DeviceDmaBuffer::Address(std::uint32_t slot, std::uint32_t offset, std::uint32_t bytes,
                                     std::uint32_t alignment) const noexcept {
  if (!available() || slot >= kDmaSlots || offset >= kDmaSlotBytes ||
      bytes > kDmaSlotBytes - offset)
    return 0;
  return VirtualDeviceAllocation::CheckedAddress(state_->base, kDmaSourceBytes,
                                                 slot * kDmaSlotBytes + offset, bytes, alignment);
}
}  // namespace mmltk::frameworks::gpu

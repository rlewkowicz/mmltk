// Isolated Vulkan transfer probe helpers. DMA_BUF only; no host payload map.
// All submitted commands use a <=2s fence timeout and an active-run deadline.
// EXTERNAL denotes source-local CUDA; FOREIGN denotes a different GPU.
// Cross-device imports and concurrent CUDA polling depend on the patched driver.
#pragma once
#include <vulkan/vulkan.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>
#include <chrono>
#include <algorithm>
#include <unistd.h>

struct PublicationProgress {
    const char* phase = "arguments";
    const char* source_pci = "";
    const char* destination_pci = "";
    bool vulkan_submitted = false;
    bool cuda_submitted = false;
    bool any_work_submitted = false;
    bool allocation_created = false;
    bool cleanup_complete = true;
};
inline PublicationProgress publication_progress;

inline void publication_cleanup_evidence() {
    const auto& p = publication_progress;
    printf("PUBLICATION_CLEANUP {\"phase\":\"%s\",\"source_pci\":\"%s\",\"destination_pci\":\"%s\","
           "\"work_submitted\":%s,\"vulkan_work_submitted\":%s,\"cuda_work_submitted\":%s,"
           "\"any_work_submitted\":%s,\"allocation_created\":%s,\"cleanup_complete\":%s}\n",
           p.phase, p.source_pci, p.destination_pci, (p.vulkan_submitted || p.cuda_submitted) ? "true" : "false",
           p.vulkan_submitted ? "true" : "false", p.cuda_submitted ? "true" : "false",
           p.any_work_submitted ? "true" : "false", p.allocation_created ? "true" : "false",
           p.cleanup_complete ? "true" : "false");
}

inline void publication_vk_check(VkResult result, const char* call) {
    if (result != VK_SUCCESS)
        throw std::runtime_error(std::string(call) + ": VkResult=" + std::to_string(result));
}
#define PUBLICATION_VK(call) publication_vk_check((call), #call)

[[noreturn]] inline void publication_unsafe(const char* why) {
    publication_progress.cleanup_complete = false;
    publication_cleanup_evidence();
    fprintf(stderr, "COPY_ENGINE_PUBLICATION_UNSAFE cleanup_complete=false reason=%s\n", why);
    fflush(nullptr);
    std::_Exit(4); // Do not free allocations beneath work of unknown completion.
}

struct CopyEngineVk {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = UINT32_MAX;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize allocation_bytes = 0;
    VkDeviceSize buffer_bytes = 0;
    VkMemoryPropertyFlags memory_flags = 0;
    bool dedicated = false;
    bool foreign = false;
    uint32_t external_family = VK_QUEUE_FAMILY_FOREIGN_EXT;
    VkQueueFlags queue_flags = 0;
    std::string pci_address;
    VkBuffer peer_buffer = VK_NULL_HANDLE;
    VkDeviceMemory peer_memory = VK_NULL_HANDLE;
    VkMemoryPropertyFlags peer_memory_flags = 0;
    bool peer_owned = false;
    bool pending = false;
    std::chrono::steady_clock::time_point deadline{};
    PFN_vkGetMemoryFdKHR get_fd = nullptr;
    PFN_vkGetMemoryFdPropertiesKHR get_fd_properties = nullptr;

    void open(const std::string& pci, bool logical_device = true) {
        pci_address = pci;
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.apiVersion = VK_API_VERSION_1_2;
        app.pApplicationName = "copy-engine-publication";
        VkInstanceCreateInfo create{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        create.pApplicationInfo = &app;
        PUBLICATION_VK(vkCreateInstance(&create, nullptr, &instance));
        uint32_t count = 0;
        PUBLICATION_VK(vkEnumeratePhysicalDevices(instance, &count, nullptr));
        std::vector<VkPhysicalDevice> devices(count);
        PUBLICATION_VK(vkEnumeratePhysicalDevices(instance, &count, devices.data()));
        unsigned matches = 0;
        for (auto candidate : devices) {
            VkPhysicalDevicePCIBusInfoPropertiesEXT bus{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT};
            VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
            properties.pNext = &bus;
            vkGetPhysicalDeviceProperties2(candidate, &properties);
            char address[32];
            snprintf(address, sizeof address, "%04x:%02x:%02x.%x", bus.pciDomain, bus.pciBus,
                     bus.pciDevice, bus.pciFunction);
            if (properties.properties.vendorID == 0x10de && pci == address) {
                physical = candidate;
                ++matches;
            }
        }
        if (matches != 1) throw std::runtime_error("Need one Vulkan enumeration for " + pci + "; select one NVIDIA ICD");
        if (!logical_device) return;
        const char* wanted[] = {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
            VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME};
        PUBLICATION_VK(vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, nullptr));
        std::vector<VkExtensionProperties> extensions(count);
        PUBLICATION_VK(vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, extensions.data()));
        for (const char* name : wanted) {
            bool found = false;
            for (const auto& item : extensions) found |= strcmp(name, item.extensionName) == 0;
            if (!found) throw std::runtime_error(std::string("Missing Vulkan extension ") + name);
        }
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families.data());
        for (uint32_t i = 0; i < count; ++i) {
            const auto flags = families[i].queueFlags;
            if (families[i].queueCount && (flags & VK_QUEUE_TRANSFER_BIT) &&
                !(flags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))) {
                family = i;
                queue_flags = flags;
                break;
            }
        }
        if (family == UINT32_MAX) throw std::runtime_error("No dedicated Vulkan transfer-only queue; no CE fallback");
        printf("PUBLICATION_VULKAN_QUEUE pci=%s family=%u flags=%u transfer_only=true\n",
               pci.c_str(), family, queue_flags);
        float priority = 1;
        VkDeviceQueueCreateInfo queue_info{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        queue_info.queueFamilyIndex = family;
        queue_info.queueCount = 1;
        queue_info.pQueuePriorities = &priority;
        VkDeviceCreateInfo device_info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        device_info.queueCreateInfoCount = 1;
        device_info.pQueueCreateInfos = &queue_info;
        device_info.enabledExtensionCount = 3;
        device_info.ppEnabledExtensionNames = wanted;
        PUBLICATION_VK(vkCreateDevice(physical, &device_info, nullptr, &device));
        vkGetDeviceQueue(device, family, 0, &queue);
        VkCommandPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pool_info.queueFamilyIndex = family;
        PUBLICATION_VK(vkCreateCommandPool(device, &pool_info, nullptr, &pool));
        get_fd = reinterpret_cast<PFN_vkGetMemoryFdKHR>(vkGetDeviceProcAddr(device, "vkGetMemoryFdKHR"));
        get_fd_properties = reinterpret_cast<PFN_vkGetMemoryFdPropertiesKHR>(vkGetDeviceProcAddr(device, "vkGetMemoryFdPropertiesKHR"));
        if (!get_fd || !get_fd_properties) throw std::runtime_error("Missing Vulkan fd entry points");
    }

    bool query_exports(const std::string& pci, VkBufferUsageFlags usage,
                       VkExternalMemoryHandleTypeFlags types = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT) {
        bool supported = true;
        for (const auto type : {VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT}) {
            if (!(types & type)) continue;
            VkPhysicalDeviceExternalBufferInfo query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO};
            query.usage = usage;
            query.handleType = type;
            VkExternalBufferProperties properties{VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
            vkGetPhysicalDeviceExternalBufferProperties(physical, &query, &properties);
            const auto& external = properties.externalMemoryProperties;
            printf("PUBLICATION_EXPORT_QUERY {\"pci\":\"%s\",\"usage\":%u,\"handle_type\":%u,"
                   "\"features\":%u,\"compatible_handle_types\":%u,\"export_from_imported_handle_types\":%u}\n",
                   pci.c_str(), usage, static_cast<unsigned>(type), external.externalMemoryFeatures,
                   external.compatibleHandleTypes, external.exportFromImportedHandleTypes);
            if (!(external.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) ||
                (external.compatibleHandleTypes & types) != types)
                supported = false;
        }
        return supported;
    }

    void allocate(VkDeviceSize bytes) {
        constexpr VkExternalMemoryHandleTypeFlags types = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        constexpr VkBufferUsageFlags usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        publication_progress.phase = "export_capability_query";
        if (!query_exports(pci_address, usage, types))
            throw std::runtime_error("DMA_BUF-only export is not supported/compatible");
        publication_progress.phase = "buffer_create";
        VkExternalMemoryBufferCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
        external.handleTypes = types;
        VkBufferCreateInfo create{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        create.pNext = &external;
        create.size = bytes;
        create.usage = usage;
        PUBLICATION_VK(vkCreateBuffer(device, &create, nullptr, &buffer));
        VkMemoryDedicatedRequirements dedicated_req{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
        VkMemoryRequirements2 requirements{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
        requirements.pNext = &dedicated_req;
        VkBufferMemoryRequirementsInfo2 info{VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2};
        info.buffer = buffer;
        vkGetBufferMemoryRequirements2(device, &info, &requirements);
        VkPhysicalDeviceMemoryProperties properties{};
        vkGetPhysicalDeviceMemoryProperties(physical, &properties);
        uint32_t type_index = UINT32_MAX;
        for (uint32_t i = 0; i < properties.memoryTypeCount; ++i) {
            const auto flags = properties.memoryTypes[i].propertyFlags;
            if ((requirements.memoryRequirements.memoryTypeBits & (1u << i)) &&
                (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) && !(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
                type_index = i;
                memory_flags = flags;
                break;
            }
        }
        if (type_index == UINT32_MAX) throw std::runtime_error("No strictly device-local, non-host-visible Vulkan memory");
        VkPhysicalDeviceExternalBufferInfo external_query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO};
        external_query.usage = usage;
        external_query.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkExternalBufferProperties external_properties{VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
        vkGetPhysicalDeviceExternalBufferProperties(physical, &external_query, &external_properties);
        dedicated = dedicated_req.requiresDedicatedAllocation ||
            (external_properties.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT);
        VkMemoryDedicatedAllocateInfo dedicate{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        dedicate.buffer = buffer;
        VkExportMemoryAllocateInfo exports{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
        exports.handleTypes = types;
        exports.pNext = dedicated ? &dedicate : nullptr;
        VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocation.pNext = &exports;
        allocation.allocationSize = requirements.memoryRequirements.size;
        allocation.memoryTypeIndex = type_index;
        publication_progress.phase = "memory_allocate";
        PUBLICATION_VK(vkAllocateMemory(device, &allocation, nullptr, &memory));
        publication_progress.allocation_created = true;
        publication_progress.phase = "memory_bind";
        PUBLICATION_VK(vkBindBufferMemory(device, buffer, memory, 0));
        allocation_bytes = allocation.allocationSize;
        buffer_bytes = bytes;
    }

    VkCommandBuffer begin() {
        VkCommandBufferAllocateInfo allocate{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        allocate.commandPool = pool;
        allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocate.commandBufferCount = 1;
        VkCommandBuffer commands = VK_NULL_HANDLE;
        PUBLICATION_VK(vkAllocateCommandBuffers(device, &allocate, &commands));
        VkCommandBufferBeginInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        PUBLICATION_VK(vkBeginCommandBuffer(commands, &info));
        return commands;
    }

    void finish(VkCommandBuffer commands) {
        PUBLICATION_VK(vkEndCommandBuffer(commands));
        VkFenceCreateInfo create{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VkFence fence = VK_NULL_HANDLE;
        PUBLICATION_VK(vkCreateFence(device, &create, nullptr, &fence));
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &commands;
        // Set before calling submit: a failed or stuck driver call is not proof
        // that the hardware accepted no work.
        publication_progress.vulkan_submitted = true;
        publication_progress.any_work_submitted = true;
        pending = true;
        if (vkQueueSubmit(queue, 1, &submit, fence) != VK_SUCCESS) publication_unsafe("Vulkan queue submission failed");
        uint64_t timeout = 2000000000ULL;
        if (deadline != std::chrono::steady_clock::time_point{}) {
            const auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - std::chrono::steady_clock::now()).count();
            if (remaining <= 0) publication_unsafe("Vulkan exceeded active 12-second host deadline");
            timeout = std::min(timeout, static_cast<uint64_t>(remaining));
        }
        if (vkWaitForFences(device, 1, &fence, VK_TRUE, timeout) != VK_SUCCESS)
            publication_unsafe("Vulkan completion failed or exceeded bounded fence wait");
        pending = false;
        vkDestroyFence(device, fence, nullptr);
        vkFreeCommandBuffers(device, pool, 1, &commands);
    }

    void initialize(uint32_t poison, VkDeviceSize tail_offset) {
        auto commands = begin();
        vkCmdFillBuffer(commands, buffer, 0, buffer_bytes, poison);
        VkMemoryBarrier order{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        order.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        order.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 1, &order, 0, nullptr, 0, nullptr);
        vkCmdFillBuffer(commands, buffer, tail_offset, sizeof(uint64_t), 0);
        finish(commands);
    }

    void barrier(VkCommandBuffer commands, VkBuffer target, uint32_t from, uint32_t to,
                 VkAccessFlags before, VkAccessFlags after,
                 VkPipelineStageFlags source_stage, VkPipelineStageFlags destination_stage) {
        VkBufferMemoryBarrier order{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        order.buffer = target;
        order.offset = 0;
        order.size = VK_WHOLE_SIZE;
        order.srcQueueFamilyIndex = from;
        order.dstQueueFamilyIndex = to;
        order.srcAccessMask = before;
        order.dstAccessMask = after;
        vkCmdPipelineBarrier(commands, source_stage, destination_stage, 0, 0, nullptr, 1, &order, 0, nullptr);
    }

    void handoff(bool release, uint32_t remote_family) {
        auto commands = begin();
        barrier(commands, buffer, release ? family : remote_family, release ? remote_family : family,
                release ? VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT : 0,
                release ? 0 : VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT,
                release ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                release ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT);
        finish(commands);
        foreign = release;
        external_family = remote_family;
    }

    // Import aliases the destination owner's allocation. The descriptor is
    // duplicated so failure handling cannot close the owner's retained fd.
    void import_peer(int owner_fd, VkDeviceSize bytes, VkDeviceSize owner_allocation, bool owner_dedicated) {
        constexpr auto type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        constexpr VkBufferUsageFlags usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VkPhysicalDeviceExternalBufferInfo query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO};
        query.usage = usage;
        query.handleType = type;
        VkExternalBufferProperties external_properties{VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
        vkGetPhysicalDeviceExternalBufferProperties(physical, &query, &external_properties);
        const auto& properties = external_properties.externalMemoryProperties;
        printf("PUBLICATION_IMPORT_QUERY pci=%s features=%u compatible_handle_types=%u\n",
               pci_address.c_str(), properties.externalMemoryFeatures, properties.compatibleHandleTypes);
        if (!(properties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) ||
            !(properties.compatibleHandleTypes & type))
            throw std::runtime_error("DMA_BUF-only destination import is not advertised");
        VkMemoryFdPropertiesKHR fd_properties{VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
        PUBLICATION_VK(get_fd_properties(device, type, owner_fd, &fd_properties));
        VkExternalMemoryBufferCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
        external.handleTypes = type;
        VkBufferCreateInfo create{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        create.pNext = &external;
        create.size = bytes;
        create.usage = usage;
        PUBLICATION_VK(vkCreateBuffer(device, &create, nullptr, &peer_buffer));
        VkMemoryDedicatedRequirements dedicated_req{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
        VkMemoryRequirements2 requirements{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
        requirements.pNext = &dedicated_req;
        VkBufferMemoryRequirementsInfo2 info{VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2};
        info.buffer = peer_buffer;
        vkGetBufferMemoryRequirements2(device, &info, &requirements);
        const uint32_t bits = requirements.memoryRequirements.memoryTypeBits & fd_properties.memoryTypeBits;
        if (!bits || requirements.memoryRequirements.size > owner_allocation)
            throw std::runtime_error("Foreign DMA_BUF has no compatible type/size; no allocation fallback");
        VkPhysicalDeviceMemoryProperties memory_properties{};
        vkGetPhysicalDeviceMemoryProperties(physical, &memory_properties);
        uint32_t type_index = UINT32_MAX;
        for (uint32_t i = 0; i < memory_properties.memoryTypeCount; ++i) {
            const auto flags = memory_properties.memoryTypes[i].propertyFlags;
            if ((bits & (1u << i)) && (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
                !(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) { type_index = i; break; }
        }
        // Importing another GPU's fixed VRAM does not create new payload
        // storage. Other compatible importer type flags describe its aperture.
        if (type_index == UINT32_MAX) type_index = static_cast<uint32_t>(__builtin_ctz(bits));
        peer_memory_flags = memory_properties.memoryTypes[type_index].propertyFlags;
        VkMemoryDedicatedAllocateInfo dedicate{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        dedicate.buffer = peer_buffer;
        VkImportMemoryFdInfoKHR import{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR};
        import.handleType = type;
        import.fd = dup(owner_fd);
        if (import.fd < 0) throw std::runtime_error("dup destination DMA_BUF failed");
        if (owner_dedicated || dedicated_req.requiresDedicatedAllocation ||
            (properties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT)) import.pNext = &dedicate;
        VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocation.pNext = &import;
        allocation.allocationSize = owner_allocation;
        allocation.memoryTypeIndex = type_index;
        const VkResult imported = vkAllocateMemory(device, &allocation, nullptr, &peer_memory);
        if (imported != VK_SUCCESS) { ::close(import.fd); publication_vk_check(imported, "vkAllocateMemory DMA_BUF import"); }
        // The driver owns import.fd after successful allocation.
        PUBLICATION_VK(vkBindBufferMemory(device, peer_buffer, peer_memory, 0));
    }

    void publish(VkDeviceSize payload_offset, VkDeviceSize payload_bytes, VkDeviceSize tail_offset,
                 bool include_payload) {
        if (!foreign || external_family != VK_QUEUE_FAMILY_EXTERNAL || !peer_buffer || peer_owned)
            throw std::runtime_error("Unexpected source/destination ownership state before CE publication");
        auto commands = begin();
        barrier(commands, buffer, VK_QUEUE_FAMILY_EXTERNAL, family, 0, VK_ACCESS_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        barrier(commands, peer_buffer, VK_QUEUE_FAMILY_FOREIGN_EXT, family, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        if (include_payload) {
            const VkBufferCopy payload{payload_offset, payload_offset, payload_bytes};
            vkCmdCopyBuffer(commands, buffer, peer_buffer, 1, &payload);
            // Transfer execution+memory dependency: all prior payload writes
            // precede the following tail copy in the SAME queue/allocation.
            barrier(commands, peer_buffer, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        }
        const VkBufferCopy tail{tail_offset, tail_offset, sizeof(uint64_t)};
        vkCmdCopyBuffer(commands, buffer, peer_buffer, 1, &tail);
        barrier(commands, peer_buffer, family, VK_QUEUE_FAMILY_FOREIGN_EXT, VK_ACCESS_TRANSFER_WRITE_BIT, 0,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
        barrier(commands, buffer, family, VK_QUEUE_FAMILY_EXTERNAL, VK_ACCESS_TRANSFER_READ_BIT, 0,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
        finish(commands);
        // Both allocations were explicitly released before fence completion.
    }

    int export_fd(VkExternalMemoryHandleTypeFlagBits type) {
        VkMemoryGetFdInfoKHR info{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
        info.memory = memory;
        info.handleType = type;
        int fd = -1;
        PUBLICATION_VK(get_fd(device, &info, &fd));
        return fd;
    }

    void close() {
        if (pending || peer_owned) publication_unsafe("Vulkan work or ownership remains uncertain during cleanup");
        if (peer_buffer) vkDestroyBuffer(device, peer_buffer, nullptr);
        if (peer_memory) vkFreeMemory(device, peer_memory, nullptr);
        peer_buffer = VK_NULL_HANDLE;
        peer_memory = VK_NULL_HANDLE;
        if (foreign) handoff(false, external_family);
        if (buffer) vkDestroyBuffer(device, buffer, nullptr);
        if (memory) vkFreeMemory(device, memory, nullptr);
        if (pool) vkDestroyCommandPool(device, pool, nullptr);
        if (device) vkDestroyDevice(device, nullptr);
        if (instance) vkDestroyInstance(instance, nullptr);
        *this = CopyEngineVk{};
    }
};

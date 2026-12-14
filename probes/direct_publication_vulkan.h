// Minimal, bounded version of the pinned vramshare Vulkan allocation helpers.
// This driver's query does not advertise combined DMA_BUF/OPAQUE_FD export.
// Export DMA_BUF only; both CUDA mappings are obtained through DRM/RM objects.
// This header never maps payload memory on the host or allocates host staging.
#pragma once
#include <vulkan/vulkan.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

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
    fprintf(stderr, "DIRECT_PUBLICATION_UNSAFE cleanup_complete=false reason=%s\n", why);
    fflush(nullptr);
    std::_Exit(4); // Do not free allocations beneath work of unknown completion.
}

struct PublicationVk {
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
    PFN_vkGetMemoryFdKHR get_fd = nullptr;

    void open(const std::string& pci, bool logical_device = true) {
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.apiVersion = VK_API_VERSION_1_2;
        app.pApplicationName = "direct-write-publication";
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
        for (uint32_t i = 0; i < count; ++i)
            if (families[i].queueCount && (families[i].queueFlags & VK_QUEUE_TRANSFER_BIT)) { family = i; break; }
        if (family == UINT32_MAX) throw std::runtime_error("No Vulkan transfer queue");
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
        if (!get_fd) throw std::runtime_error("Missing vkGetMemoryFdKHR");
    }

    bool query_exports(const std::string& pci, VkBufferUsageFlags usage,
                       VkExternalMemoryHandleTypeFlags types = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT |
                                                              VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT) {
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
        if (!query_exports(publication_progress.destination_pci, usage, types))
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
        dedicated = dedicated_req.requiresDedicatedAllocation;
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
        if (vkQueueSubmit(queue, 1, &submit, fence) != VK_SUCCESS) publication_unsafe("Vulkan queue submission failed");
        if (vkWaitForFences(device, 1, &fence, VK_TRUE, 2000000000ULL) != VK_SUCCESS)
            publication_unsafe("Vulkan completion failed or exceeded 2 seconds");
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

    void handoff(bool release) {
        auto commands = begin();
        VkBufferMemoryBarrier barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        barrier.buffer = buffer;
        barrier.offset = 0;
        barrier.size = VK_WHOLE_SIZE;
        barrier.srcQueueFamilyIndex = release ? family : VK_QUEUE_FAMILY_FOREIGN_EXT;
        barrier.dstQueueFamilyIndex = release ? VK_QUEUE_FAMILY_FOREIGN_EXT : family;
        barrier.srcAccessMask = release ? VK_ACCESS_TRANSFER_WRITE_BIT : 0;
        barrier.dstAccessMask = release ? 0 : VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(commands, release ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             release ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 1, &barrier, 0, nullptr);
        finish(commands);
        foreign = release;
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
        if (foreign) handoff(false);
        if (buffer) vkDestroyBuffer(device, buffer, nullptr);
        if (memory) vkFreeMemory(device, memory, nullptr);
        if (pool) vkDestroyCommandPool(device, pool, nullptr);
        if (device) vkDestroyDevice(device, nullptr);
        if (instance) vkDestroyInstance(instance, nullptr);
        *this = PublicationVk{};
    }
};

// Include after the pinned Vulkan helpers. A storage/capture controller is a
// foreign device, not another queue using the same Vulkan device/driver UUID.
#pragma once
static void foreign_require(bool condition, const char* message) {
    if (!condition) { fprintf(stderr, "Foreign DMA setup refused: %s\n", message); std::exit(3); }
}
static void open_foreign_gpu(Gpu& gpu) {
    const char* extensions[] = {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME, VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME};
    uint32_t count = 0;
    VK(vkEnumerateDeviceExtensionProperties(gpu.pd, nullptr, &count, nullptr));
    std::vector<VkExtensionProperties> available(count);
    VK(vkEnumerateDeviceExtensionProperties(gpu.pd, nullptr, &count, available.data()));
    for (const auto* wanted : extensions) {
        bool found = false;
        for (const auto& item : available) found |= strcmp(item.extensionName, wanted) == 0;
        foreign_require(found, wanted);
    }
    VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    properties.pNext = &gpu.pci;
    vkGetPhysicalDeviceProperties2(gpu.pd, &properties);
    gpu.name = properties.properties.deviceName;
    vkGetPhysicalDeviceMemoryProperties(gpu.pd, &gpu.mp);
    vkGetPhysicalDeviceQueueFamilyProperties(gpu.pd, &count, nullptr);
    std::vector<VkQueueFamilyProperties> queues(count);
    vkGetPhysicalDeviceQueueFamilyProperties(gpu.pd, &count, queues.data());
    gpu.qf = UINT32_MAX;
    for (uint32_t i = 0; i < count; ++i) {
        if (queues[i].queueFlags & VK_QUEUE_TRANSFER_BIT) { gpu.qf = i; break; }
    }
    foreign_require(gpu.qf != UINT32_MAX, "No transfer queue");
    VkPhysicalDeviceExternalBufferInfo external{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO};
    external.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    external.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkExternalBufferProperties support{VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
    vkGetPhysicalDeviceExternalBufferProperties(gpu.pd, &external, &support);
    foreign_require(support.externalMemoryProperties.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT,
                    "DMA-BUF transfer buffers are not exportable");
    float priority = 1;
    VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    queue.queueFamilyIndex = gpu.qf; queue.queueCount = 1; queue.pQueuePriorities = &priority;
    VkDeviceCreateInfo create{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    create.queueCreateInfoCount = 1; create.pQueueCreateInfos = &queue;
    create.enabledExtensionCount = 3; create.ppEnabledExtensionNames = extensions;
    VK(vkCreateDevice(gpu.pd, &create, nullptr, &gpu.dev));
    vkGetDeviceQueue(gpu.dev, gpu.qf, 0, &gpu.q);
    VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO}; pool.queueFamilyIndex = gpu.qf;
    VK(vkCreateCommandPool(gpu.dev, &pool, nullptr, &gpu.pool));
    gpu.getFd = reinterpret_cast<PFN_vkGetMemoryFdKHR>(vkGetDeviceProcAddr(gpu.dev, "vkGetMemoryFdKHR"));
    foreign_require(gpu.getFd != nullptr, "Missing vkGetMemoryFdKHR");
}
static Buf allocate_foreign_vram(Gpu& gpu, VkDeviceSize bytes) {
    Buf buffer;
    buffer.b = make_buffer(gpu, bytes, true);
    VkMemoryRequirements requirements;
    vkGetBufferMemoryRequirements(gpu.dev, buffer.b, &requirements);
    buffer.type = pick_type(gpu, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    foreign_require(buffer.type != UINT32_MAX, "No strictly device-local, non-host-visible memory type");
    VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedicated.buffer = buffer.b;
    VkExportMemoryAllocateInfo export_info{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
    export_info.pNext = &dedicated; export_info.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocation.pNext = &export_info; allocation.allocationSize = requirements.size; allocation.memoryTypeIndex = buffer.type;
    VK(vkAllocateMemory(gpu.dev, &allocation, nullptr, &buffer.m));
    VK(vkBindBufferMemory(gpu.dev, buffer.b, buffer.m, 0));
    return buffer;
}
static void handoff_foreign_buffer(Gpu& gpu, Buf& buffer, bool release) {
    auto commands = begin(gpu);
    VkBufferMemoryBarrier barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    barrier.buffer = buffer.b; barrier.offset = 0; barrier.size = VK_WHOLE_SIZE;
    barrier.srcQueueFamilyIndex = release ? gpu.qf : VK_QUEUE_FAMILY_FOREIGN_EXT;
    barrier.dstQueueFamilyIndex = release ? VK_QUEUE_FAMILY_FOREIGN_EXT : gpu.qf;
    barrier.srcAccessMask = release ? VK_ACCESS_TRANSFER_WRITE_BIT : 0;
    barrier.dstAccessMask = release ? 0 : VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(commands, release ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         release ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 1, &barrier, 0, nullptr);
    finish(gpu, commands);
}

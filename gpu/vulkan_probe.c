/* SPDX-License-Identifier: MIT
 * Standalone capability + device-local -> staging transfer verification.
 * Uses the official Vulkan headers. No AMD command decoding is implemented.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#define FUNCTIONS(X) \
 X(vkCreateInstance) X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) \
 X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceMemoryProperties) \
 X(vkGetPhysicalDeviceFeatures) X(vkGetPhysicalDeviceQueueFamilyProperties) \
 X(vkEnumerateDeviceExtensionProperties) X(vkCreateDevice) X(vkDestroyDevice) \
 X(vkGetDeviceQueue) X(vkCreateBuffer) X(vkDestroyBuffer) \
 X(vkGetBufferMemoryRequirements) X(vkAllocateMemory) X(vkFreeMemory) \
 X(vkBindBufferMemory) X(vkCreateCommandPool) X(vkDestroyCommandPool) \
 X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) \
 X(vkCmdFillBuffer) X(vkCmdPipelineBarrier) X(vkCmdCopyBuffer) \
 X(vkCreateFence) X(vkDestroyFence) X(vkQueueSubmit) X(vkWaitForFences) \
 X(vkMapMemory) X(vkUnmapMemory)
#define DECLARE(name) static PFN_##name name;
FUNCTIONS(DECLARE)
#undef DECLARE

static void check(VkResult result, const char *operation)
{
    if (result != VK_SUCCESS) {
        fprintf(stderr, "%s failed: VkResult=%d\n", operation, result);
        exit(1);
    }
}
#define CHECK(call) check((call), #call)

static void json_string(const char *s)
{
    putchar('"');
    for (; *s; ++s) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { putchar('\\'); putchar(c); }
        else if (c < 32) { printf("\\u%04x", c); }
        else { putchar(c); }
    }
    putchar('"');
}

static uint32_t memory_type(VkPhysicalDeviceMemoryProperties *memory,
                            uint32_t bits, VkMemoryPropertyFlags flags)
{
    for (uint32_t i = 0; i < memory->memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (memory->memoryTypes[i].propertyFlags & flags) == flags) {
            return i;
        }
    }
    fprintf(stderr, "No compatible memory type: flags=%#x bits=%#x\n", flags, bits);
    exit(1);
}

static void make_buffer(VkDevice device, VkPhysicalDeviceMemoryProperties *memory,
                         VkBufferUsageFlags usage, VkMemoryPropertyFlags flags,
                         VkBuffer *buffer, VkDeviceMemory *allocation)
{
    VkBufferCreateInfo info = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = 4096, .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    CHECK(vkCreateBuffer(device, &info, NULL, buffer));
    VkMemoryRequirements requirements;
    vkGetBufferMemoryRequirements(device, *buffer, &requirements);
    VkMemoryAllocateInfo alloc = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = requirements.size,
        .memoryTypeIndex = memory_type(memory, requirements.memoryTypeBits, flags) };
    CHECK(vkAllocateMemory(device, &alloc, NULL, allocation));
    CHECK(vkBindBufferMemory(device, *buffer, *allocation, 0));
}

int main(void)
{
#ifdef _WIN32
    HMODULE loader = LoadLibraryExA("vulkan-1.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!loader) { fprintf(stderr, "Cannot load system Vulkan loader\n"); return 1; }
#define LOAD(name) name = (PFN_##name)(void *)GetProcAddress(loader, #name); \
    if (!name) { fprintf(stderr, "Missing Vulkan entry: %s\n", #name); return 1; }
#else
    void *loader = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!loader) { fprintf(stderr, "Cannot load Vulkan loader\n"); return 1; }
#define LOAD(name) name = (PFN_##name)dlsym(loader, #name); \
    if (!name) { fprintf(stderr, "Missing Vulkan entry: %s\n", #name); return 1; }
#endif
    FUNCTIONS(LOAD)
#undef LOAD
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "ps5lab-capability-probe", .apiVersion = VK_API_VERSION_1_1 };
    VkInstanceCreateInfo instance_info = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app };
    VkInstance instance;
    CHECK(vkCreateInstance(&instance_info, NULL, &instance));
    uint32_t count = 0;
    CHECK(vkEnumeratePhysicalDevices(instance, &count, NULL));
    if (!count || count > 64) { fprintf(stderr, "No usable Vulkan physical device\n"); return 1; }
    VkPhysicalDevice devices[64];
    CHECK(vkEnumeratePhysicalDevices(instance, &count, devices));
    VkPhysicalDevice physical = devices[0];
    VkPhysicalDeviceProperties props;
    for (uint32_t i = 0; i < count; ++i) {
        vkGetPhysicalDeviceProperties(devices[i], &props);
        if (props.vendorID == 0x10de && props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
            physical = devices[i]; break;
        }
    }
    vkGetPhysicalDeviceProperties(physical, &props);
    VkPhysicalDeviceFeatures features;
    vkGetPhysicalDeviceFeatures(physical, &features);
    VkPhysicalDeviceMemoryProperties memory;
    vkGetPhysicalDeviceMemoryProperties(physical, &memory);
    uint32_t queues_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &queues_count, NULL);
    VkQueueFamilyProperties *queues = calloc(queues_count, sizeof(*queues));
    if (!queues) { return 1; }
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &queues_count, queues);
    uint32_t queue_index = UINT32_MAX;
    for (uint32_t i = 0; i < queues_count; ++i) {
        if (queues[i].queueCount && (queues[i].queueFlags & VK_QUEUE_TRANSFER_BIT)) { queue_index = i; break; }
    }
    if (queue_index == UINT32_MAX) { fprintf(stderr, "No transfer queue\n"); return 1; }
    float priority = 1;
    VkDeviceQueueCreateInfo queue_info = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = queue_index, .queueCount = 1, .pQueuePriorities = &priority };
    VkDeviceCreateInfo device_info = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info };
    VkDevice device;
    CHECK(vkCreateDevice(physical, &device_info, NULL, &device));
    VkQueue queue;
    vkGetDeviceQueue(device, queue_index, 0, &queue);
    VkBuffer gpu_buffer, staging;
    VkDeviceMemory gpu_memory, staging_memory;
    make_buffer(device, &memory, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &gpu_buffer, &gpu_memory);
    make_buffer(device, &memory, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                &staging, &staging_memory);
    VkCommandPoolCreateInfo pool_info = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = queue_index };
    VkCommandPool pool;
    CHECK(vkCreateCommandPool(device, &pool_info, NULL, &pool));
    VkCommandBufferAllocateInfo command_info = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    VkCommandBuffer command;
    CHECK(vkAllocateCommandBuffers(device, &command_info, &command));
    VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    CHECK(vkBeginCommandBuffer(command, &begin));
    const uint32_t pattern = 0x13579bdf;
    vkCmdFillBuffer(command, gpu_buffer, 0, 4096, pattern);
    VkBufferMemoryBarrier barrier = { .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = gpu_buffer, .offset = 0, .size = 4096 };
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 1, &barrier, 0, NULL);
    VkBufferCopy copy = { .size = 4096 };
    vkCmdCopyBuffer(command, gpu_buffer, staging, 1, &copy);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    barrier.buffer = staging;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 0, NULL, 1, &barrier, 0, NULL);
    CHECK(vkEndCommandBuffer(command));
    VkFenceCreateInfo fence_info = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence;
    CHECK(vkCreateFence(device, &fence_info, NULL, &fence));
    VkSubmitInfo submit = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1, .pCommandBuffers = &command };
    CHECK(vkQueueSubmit(queue, 1, &submit, fence));
    CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_C(5000000000)));
    void *mapped;
    CHECK(vkMapMemory(device, staging_memory, 0, 4096, 0, &mapped));
    for (uint32_t i = 0; i < 4096 / 4; ++i) {
        if (((uint32_t *)mapped)[i] != pattern) { fprintf(stderr, "GPU readback mismatch at word %u\n", i); return 1; }
    }
    vkUnmapMemory(device, staging_memory);
    uint32_t extension_count = 0;
    CHECK(vkEnumerateDeviceExtensionProperties(physical, NULL, &extension_count, NULL));
    VkExtensionProperties *extensions = calloc(extension_count, sizeof(*extensions));
    if (!extensions) { return 1; }
    CHECK(vkEnumerateDeviceExtensionProperties(physical, NULL, &extension_count, extensions));
    printf("{\n  \"device\": "); json_string(props.deviceName);
    printf(",\n  \"vendor_id\": %u,\n  \"device_id\": %u,\n  \"api_version\": %u,\n", props.vendorID, props.deviceID, props.apiVersion);
    printf("  \"max_memory_allocation_count\": %u,\n  \"non_coherent_atom_size\": %llu,\n", props.limits.maxMemoryAllocationCount, (unsigned long long)props.limits.nonCoherentAtomSize);
    printf("  \"shader_int64_supported\": %s,\n  \"sparse_binding_supported\": %s,\n", features.shaderInt64 ? "true" : "false", features.sparseBinding ? "true" : "false");
    printf("  \"heaps\": [");
    for (uint32_t i = 0; i < memory.memoryHeapCount; ++i) {
        printf("%s{\"size_bytes\":%llu,\"device_local\":%s}", i ? "," : "",
            (unsigned long long)memory.memoryHeaps[i].size,
            memory.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ? "true" : "false");
    }
    printf("],\n  \"memory_types\": [");
    for (uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
        printf("%s{\"heap\":%u,\"flags\":%u}", i ? "," : "", memory.memoryTypes[i].heapIndex, memory.memoryTypes[i].propertyFlags);
    }
    printf("],\n  \"queue_family\": %u,\n  \"queue_flags\": %u,\n  \"extensions_advertised\": [", queue_index, queues[queue_index].queueFlags);
    for (uint32_t i = 0; i < extension_count; ++i) { if (i) putchar(','); json_string(extensions[i].extensionName); }
    printf("],\n  \"gpu_fill_copy_readback_bytes\": 4096,\n  \"verified\": true,\n  \"ps5_commands_tested\": false\n}\n");
    vkDestroyFence(device, fence, NULL);
    vkDestroyCommandPool(device, pool, NULL);
    vkDestroyBuffer(device, staging, NULL); vkFreeMemory(device, staging_memory, NULL);
    vkDestroyBuffer(device, gpu_buffer, NULL); vkFreeMemory(device, gpu_memory, NULL);
    vkDestroyDevice(device, NULL); vkDestroyInstance(instance, NULL);
    free(queues); free(extensions);
#ifdef _WIN32
    FreeLibrary(loader);
#else
    dlclose(loader);
#endif
    return 0;
}

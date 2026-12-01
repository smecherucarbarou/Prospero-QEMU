/* SPDX-License-Identifier: MIT
 * Synchronous, bounded memory backend. Transfer submission and GPU completion
 * are real Vulkan operations. Single caller/thread; no AMD decoder or shaders.
 */
#include "backend.h"
#include "vk_dispatch.h"
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>

#define SLOTS 32
typedef struct {
    VkBuffer buffer;
    VkImage image;
    VkImageLayout image_layout;
    uint32_t width, height;
    bool image_ready;
    VkDeviceMemory memory;
    VkDeviceSize charged;
    GpuGuestRange range;
    uint64_t generation;
    bool live;
} ResourceSlot;

struct GpuBackend {
    VkInstance instance;
    VkPhysicalDevice physical;
    VkDevice device;
    VkQueue queue;
    VkPhysicalDeviceMemoryProperties memory_properties;
    VkCommandPool pool;
    VkCommandBuffer command;
    VkFence fence;
    ResourceSlot staging;
    void *mapped;
    ResourceSlot slots[SLOTS];
    GpuBackendConfig config;
    GpuBackendStats stats;
    bool timed_out;
    bool lost;
    uint32_t max_image_dimension;
};

static GpuResult vk_result(GpuBackend *b, VkResult value)
{
    if (value == VK_SUCCESS) { return GPU_OK; }
    if (value == VK_TIMEOUT) { b->timed_out = true; return GPU_TIMEOUT; }
    if (value == VK_ERROR_DEVICE_LOST) { b->lost = true; return GPU_DEVICE_LOST; }
    if (value == VK_ERROR_OUT_OF_DEVICE_MEMORY || value == VK_ERROR_OUT_OF_HOST_MEMORY) { return GPU_OUT_OF_BUDGET; }
    return GPU_HOST_API_ERROR;
}

static GpuResult usable(GpuBackend *b)
{
    if (!b) { return GPU_INVALID_ARGUMENT; }
    if (b->timed_out) { return GPU_TIMEOUT; }
    return b->lost ? GPU_DEVICE_LOST : GPU_OK;
}

static GpuResult create_buffer(GpuBackend *b, uint64_t size, VkMemoryPropertyFlags flags, ResourceSlot *slot)
{
    VkBufferCreateInfo info = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    GpuResult result = vk_result(b, vkCreateBuffer(b->device, &info, NULL, &slot->buffer));
    if (result != GPU_OK) { return result; }
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(b->device, slot->buffer, &req);
    if (req.size > b->config.budget_bytes - b->stats.committed_bytes) {
        result = GPU_OUT_OF_BUDGET;
        goto fail;
    }
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < b->memory_properties.memoryTypeCount; ++i) {
        if ((req.memoryTypeBits & (1u << i)) &&
            (b->memory_properties.memoryTypes[i].propertyFlags & flags) == flags) { type = i; break; }
    }
    if (type == UINT32_MAX) { result = GPU_HOST_API_ERROR; goto fail; }
    VkMemoryAllocateInfo alloc = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size, .memoryTypeIndex = type };
    result = vk_result(b, vkAllocateMemory(b->device, &alloc, NULL, &slot->memory));
    if (result != GPU_OK) { goto fail; }
    result = vk_result(b, vkBindBufferMemory(b->device, slot->buffer, slot->memory, 0));
    if (result != GPU_OK) { goto fail; }
    slot->charged = req.size;
    b->stats.committed_bytes += req.size;
    if (b->stats.committed_bytes > b->stats.peak_committed_bytes) { b->stats.peak_committed_bytes = b->stats.committed_bytes; }
    slot->live = true;
    return GPU_OK;
fail:
    /* Destroy a bound object before freeing its allocation. */
    vkDestroyBuffer(b->device, slot->buffer, NULL);
    if (slot->memory) { vkFreeMemory(b->device, slot->memory, NULL); }
    slot->buffer = VK_NULL_HANDLE; slot->memory = VK_NULL_HANDLE;
    return result;
}

static void free_slot(GpuBackend *b, ResourceSlot *slot)
{
    if (!slot->live) { return; }
    if (slot->image) { vkDestroyImage(b->device, slot->image, NULL); }
    else { vkDestroyBuffer(b->device, slot->buffer, NULL); }
    vkFreeMemory(b->device, slot->memory, NULL);
    b->stats.committed_bytes -= slot->charged;
    slot->buffer = VK_NULL_HANDLE; slot->memory = VK_NULL_HANDLE;
    slot->image = VK_NULL_HANDLE; slot->image_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    slot->image_ready = false; slot->width = slot->height = 0;
    slot->live = false;
    ++slot->generation;
}

GpuResult gpu_backend_destroy(GpuBackend *b)
{
    if (!b) { return GPU_INVALID_ARGUMENT; }
    /* A timed-out queue can still own resources. Its process must be retired;
     * do not free memory still in flight or fake successful destruction. */
    if (b->timed_out) { return GPU_TIMEOUT; }
    if (b->device) {
        if (b->mapped) { vkUnmapMemory(b->device, b->staging.memory); }
        for (unsigned i = 0; i < SLOTS; ++i) { free_slot(b, &b->slots[i]); }
        free_slot(b, &b->staging);
        if (b->fence) { vkDestroyFence(b->device, b->fence, NULL); }
        if (b->pool) { vkDestroyCommandPool(b->device, b->pool, NULL); }
        vkDestroyDevice(b->device, NULL);
    }
    if (b->instance) { vkDestroyInstance(b->instance, NULL); }
    free(b);
    vklab_unload();
    return GPU_OK;
}

GpuResult gpu_backend_create(const GpuBackendConfig *config, GpuBackend **output)
{
    if (!output || !config || config->budget_bytes < config->staging_bytes || !config->staging_bytes
        || config->staging_bytes % 4 || !config->fence_timeout_ns || config->staging_bytes > 16 * 1024 * 1024) {
        return GPU_INVALID_ARGUMENT;
    }
    if (!vklab_load()) { return GPU_HOST_API_ERROR; }
    GpuBackend *b = calloc(1, sizeof(*b));
    if (!b) { vklab_unload(); return GPU_OUT_OF_BUDGET; }
    b->config = *config;
    for (unsigned i = 0; i < SLOTS; ++i) { b->slots[i].generation = 1; }
    GpuResult result;
#define TRY(call) do { result = vk_result(b, (call)); if (result != GPU_OK) { goto fail; } } while (0)
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "ps5lab-memory-backend", .apiVersion = VK_API_VERSION_1_1 };
    VkInstanceCreateInfo instance = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    TRY(vkCreateInstance(&instance, NULL, &b->instance));
    uint32_t count = 0;
    TRY(vkEnumeratePhysicalDevices(b->instance, &count, NULL));
    if (!count || count > 64) { result = GPU_HOST_API_ERROR; goto fail; }
    VkPhysicalDevice devices[64];
    TRY(vkEnumeratePhysicalDevices(b->instance, &count, devices));
    b->physical = devices[0];
    VkPhysicalDeviceProperties props;
    for (uint32_t i = 0; i < count; ++i) {
        vkGetPhysicalDeviceProperties(devices[i], &props);
        if (props.vendorID == 0x10de && props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
            b->physical = devices[i]; break;
        }
    }
    vkGetPhysicalDeviceProperties(b->physical, &props);
    b->max_image_dimension = props.limits.maxImageDimension2D;
    memcpy(b->stats.device_name, props.deviceName, sizeof(b->stats.device_name));
    vkGetPhysicalDeviceMemoryProperties(b->physical, &b->memory_properties);
    uint32_t queue_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(b->physical, &queue_count, NULL);
    if (!queue_count || queue_count > 64) { result = GPU_HOST_API_ERROR; goto fail; }
    VkQueueFamilyProperties queues[64];
    vkGetPhysicalDeviceQueueFamilyProperties(b->physical, &queue_count, queues);
    uint32_t family = UINT32_MAX;
    for (uint32_t i = 0; i < queue_count; ++i) {
        if (queues[i].queueCount && (queues[i].queueFlags & VK_QUEUE_TRANSFER_BIT)) { family = i; break; }
    }
    if (family == UINT32_MAX) { result = GPU_HOST_API_ERROR; goto fail; }
    float priority = 1;
    VkDeviceQueueCreateInfo queue_info = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority };
    VkDeviceCreateInfo device_info = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info };
    TRY(vkCreateDevice(b->physical, &device_info, NULL, &b->device));
    vkGetDeviceQueue(b->device, family, 0, &b->queue);
    result = create_buffer(b, config->staging_bytes,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &b->staging);
    if (result != GPU_OK) { goto fail; }
    TRY(vkMapMemory(b->device, b->staging.memory, 0, config->staging_bytes, 0, &b->mapped));
    VkCommandPoolCreateInfo pool = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family };
    TRY(vkCreateCommandPool(b->device, &pool, NULL, &b->pool));
    VkCommandBufferAllocateInfo command = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = b->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    TRY(vkAllocateCommandBuffers(b->device, &command, &b->command));
    VkFenceCreateInfo fence = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    TRY(vkCreateFence(b->device, &fence, NULL, &b->fence));
    *output = b;
    return GPU_OK;
fail:
    gpu_backend_destroy(b);
    return result;
#undef TRY
}

static ResourceSlot *lookup(GpuBackend *b, GpuResource handle)
{
    if (handle.id < 1 || handle.id > SLOTS) { return NULL; }
    ResourceSlot *slot = &b->slots[handle.id - 1];
    return slot->live && slot->generation == handle.generation ? slot : NULL;
}

static bool valid_range(GpuGuestRange range)
{
    return range.byte_length && range.byte_length % 4 == 0 && range.guest_physical_base % 4 == 0
        && range.mapping_generation && range.guest_physical_base <= UINT64_MAX - range.byte_length;
}

static bool overlaps(GpuGuestRange a, GpuGuestRange b)
{
    return a.guest_physical_base < b.guest_physical_base + b.byte_length
        && b.guest_physical_base < a.guest_physical_base + a.byte_length;
}

static GpuResult allocate_resource(GpuBackend *b, GpuGuestRange range, GpuResource *output)
{
    GpuResult result = usable(b);
    if (result != GPU_OK) { return result; }
    if (!output || !valid_range(range)) { return GPU_INVALID_ARGUMENT; }
    ResourceSlot *slot = NULL;
    unsigned index = 0;
    for (unsigned i = 0; i < SLOTS; ++i) {
        if (b->slots[i].live && overlaps(range, b->slots[i].range)) { return GPU_INVALID_ADDRESS; }
        if (!b->slots[i].live && !slot) { slot = &b->slots[i]; index = i; }
    }
    if (!slot || range.byte_length > b->config.budget_bytes - b->stats.committed_bytes) { return GPU_OUT_OF_BUDGET; }
    result = create_buffer(b, range.byte_length, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, slot);
    if (result != GPU_OK) { return result; }
    slot->range = range;
    ++b->stats.live_resources;
    *output = (GpuResource){ index + 1, slot->generation };
    return GPU_OK;
}

GpuResult gpu_texture_allocate(GpuBackend *b, GpuGuestRange range, uint32_t width, uint32_t height, GpuResource *output)
{
    GpuResult result=usable(b);
    if (result!=GPU_OK) { return result; }
    if (!output || !valid_range(range) || !width || !height || width>4096 || height>4096
        || width>b->max_image_dimension || height>b->max_image_dimension
        || range.byte_length!=(uint64_t)width*height*4) { return GPU_INVALID_ARGUMENT; }
    if (range.byte_length>b->config.staging_bytes) { return GPU_OUT_OF_BUDGET; }
    VkFormatProperties format;
    vkGetPhysicalDeviceFormatProperties(b->physical,VK_FORMAT_R8G8B8A8_UNORM,&format);
    VkFormatFeatureFlags required=VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    if ((format.optimalTilingFeatures & required)!=required) { return GPU_UNSUPPORTED_FORMAT; }
    ResourceSlot *slot=NULL;unsigned index=0;
    for (unsigned i=0;i<SLOTS;++i) {
        if (b->slots[i].live && overlaps(range,b->slots[i].range)) { return GPU_INVALID_ADDRESS; }
        if (!b->slots[i].live && !slot) { slot=&b->slots[i];index=i; }
    }
    if (!slot) { return GPU_OUT_OF_BUDGET; }
    VkImageCreateInfo info={.sType=VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,.imageType=VK_IMAGE_TYPE_2D,
        .format=VK_FORMAT_R8G8B8A8_UNORM,.extent={width,height,1},.mipLevels=1,.arrayLayers=1,
        .samples=VK_SAMPLE_COUNT_1_BIT,.tiling=VK_IMAGE_TILING_OPTIMAL,
        .usage=VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode=VK_SHARING_MODE_EXCLUSIVE,.initialLayout=VK_IMAGE_LAYOUT_UNDEFINED};
    result=vk_result(b,vkCreateImage(b->device,&info,NULL,&slot->image));
    if (result!=GPU_OK) { return result; }
    VkMemoryRequirements req;vkGetImageMemoryRequirements(b->device,slot->image,&req);
    if (req.size>b->config.budget_bytes-b->stats.committed_bytes) { result=GPU_OUT_OF_BUDGET;goto texture_fail; }
    uint32_t type=UINT32_MAX;
    for (uint32_t i=0;i<b->memory_properties.memoryTypeCount;++i) {
        if ((req.memoryTypeBits & (1u<<i)) && (b->memory_properties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            type=i;break;
        }
    }
    if (type==UINT32_MAX) { result=GPU_HOST_API_ERROR;goto texture_fail; }
    VkMemoryAllocateInfo alloc={.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,.allocationSize=req.size,.memoryTypeIndex=type};
    result=vk_result(b,vkAllocateMemory(b->device,&alloc,NULL,&slot->memory));
    if (result!=GPU_OK) { goto texture_fail; }
    result=vk_result(b,vkBindImageMemory(b->device,slot->image,slot->memory,0));
    if (result!=GPU_OK) { goto texture_fail; }
    slot->range=range;slot->charged=req.size;slot->width=width;slot->height=height;
    slot->image_layout=VK_IMAGE_LAYOUT_UNDEFINED;slot->image_ready=false;slot->live=true;
    b->stats.committed_bytes+=req.size;++b->stats.live_resources;
    if (b->stats.committed_bytes>b->stats.peak_committed_bytes) { b->stats.peak_committed_bytes=b->stats.committed_bytes; }
    *output=(GpuResource){index+1,slot->generation};return GPU_OK;
texture_fail:
    vkDestroyImage(b->device,slot->image,NULL);
    if (slot->memory) { vkFreeMemory(b->device,slot->memory,NULL); }
    slot->image=VK_NULL_HANDLE;slot->memory=VK_NULL_HANDLE;return result;
}

static GpuResult transfer_texture(GpuBackend *b, ResourceSlot *slot, void *bytes, size_t length, size_t pitch, bool upload)
{
    size_t row=(size_t)slot->width*4;
    if (!bytes || pitch<row || (slot->height-1)>(SIZE_MAX-row)/pitch
        || length<(slot->height-1)*pitch+row || (!upload && !slot->image_ready)) { return GPU_INVALID_ARGUMENT; }
    if (upload) {
        for (uint32_t y=0;y<slot->height;++y) { memcpy((unsigned char *)b->mapped+y*row,(unsigned char *)bytes+y*pitch,row); }
    }
#define IMAGE_TRY(call) do { GpuResult r=vk_result(b,(call));if(r!=GPU_OK){return r;} } while(0)
    IMAGE_TRY(vkResetCommandPool(b->device,b->pool,0));IMAGE_TRY(vkResetFences(b->device,1,&b->fence));
    VkCommandBufferBeginInfo begin={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    IMAGE_TRY(vkBeginCommandBuffer(b->command,&begin));
    VkImageLayout target=upload ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    VkImageMemoryBarrier image={.sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask=slot->image_layout==VK_IMAGE_LAYOUT_UNDEFINED ? 0 :
            slot->image_layout==VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL ? VK_ACCESS_TRANSFER_WRITE_BIT : VK_ACCESS_TRANSFER_READ_BIT,
        .dstAccessMask=upload ? VK_ACCESS_TRANSFER_WRITE_BIT : VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout=slot->image_layout,.newLayout=target,.srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,.image=slot->image,
        .subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1}};
    VkBufferMemoryBarrier staging={.sType=VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask=upload ? VK_ACCESS_HOST_WRITE_BIT : VK_ACCESS_HOST_READ_BIT,
        .dstAccessMask=upload ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_TRANSFER_WRITE_BIT,
        .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,
        .buffer=b->staging.buffer,.offset=0,.size=slot->range.byte_length};
    VkPipelineStageFlags source=VK_PIPELINE_STAGE_HOST_BIT | (slot->image_layout==VK_IMAGE_LAYOUT_UNDEFINED ?
        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT);
    vkCmdPipelineBarrier(b->command,source,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,NULL,1,&staging,1,&image);
    VkBufferImageCopy region={.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},
        .imageExtent={slot->width,slot->height,1}};
    if (upload) { vkCmdCopyBufferToImage(b->command,b->staging.buffer,slot->image,target,1,&region); }
    else {
        vkCmdCopyImageToBuffer(b->command,slot->image,target,b->staging.buffer,1,&region);
        staging.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;staging.dstAccessMask=VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(b->command,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,0,NULL,1,&staging,0,NULL);
    }
    IMAGE_TRY(vkEndCommandBuffer(b->command));
    VkSubmitInfo submit={.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO,.commandBufferCount=1,.pCommandBuffers=&b->command};
    IMAGE_TRY(vkQueueSubmit(b->queue,1,&submit,b->fence));
    IMAGE_TRY(vkWaitForFences(b->device,1,&b->fence,VK_TRUE,b->config.fence_timeout_ns));
    slot->image_layout=target;
    if (upload) { slot->image_ready=true;b->stats.uploaded_bytes+=slot->range.byte_length; }
    else {
        for (uint32_t y=0;y<slot->height;++y) { memcpy((unsigned char *)bytes+y*pitch,(unsigned char *)b->mapped+y*row,row); }
        b->stats.readback_bytes+=slot->range.byte_length;
    }
    return GPU_OK;
#undef IMAGE_TRY
}

GpuResult gpu_texture_upload(GpuBackend *b,GpuResource handle,const void *bytes,size_t length,size_t pitch,GpuCompletion *completion)
{
    GpuResult result=usable(b);if(result!=GPU_OK){return result;}
    if(!completion){return GPU_INVALID_ARGUMENT;}
    ResourceSlot *slot=lookup(b,handle);if(!slot){return GPU_STALE_MAPPING;}
    if(!slot->image){return GPU_INVALID_ARGUMENT;}
    result=transfer_texture(b,slot,(void *)bytes,length,pitch,true);
    if(result==GPU_OK){completion->value=++b->stats.completed_token;}return result;
}
GpuResult gpu_texture_readback(GpuBackend *b,GpuResource handle,void *bytes,size_t length,size_t pitch,GpuCompletion dependency)
{
    GpuResult result=usable(b);if(result!=GPU_OK){return result;}
    if(dependency.value>b->stats.completed_token){return GPU_INVALID_ARGUMENT;}
    ResourceSlot *slot=lookup(b,handle);if(!slot){return GPU_STALE_MAPPING;}
    if(!slot->image){return GPU_INVALID_ARGUMENT;}
    return transfer_texture(b,slot,bytes,length,pitch,false);
}

static GpuResult transfer(GpuBackend *b, ResourceSlot *slot, uint64_t offset, void *bytes, size_t length, bool upload)
{
    if (slot->image || !bytes || !length || offset % 4 || length % 4 || offset > slot->range.byte_length
        || length > slot->range.byte_length - offset) { return GPU_INVALID_ARGUMENT; }
    unsigned char *cursor = bytes;
    while (length) {
        size_t chunk = length < b->config.staging_bytes ? length : (size_t)b->config.staging_bytes;
        if (upload) { memcpy(b->mapped, cursor, chunk); }
#define TRANSFER_TRY(call) do { GpuResult r = vk_result(b, (call)); if (r != GPU_OK) { return r; } } while (0)
        TRANSFER_TRY(vkResetCommandPool(b->device, b->pool, 0));
        TRANSFER_TRY(vkResetFences(b->device, 1, &b->fence));
        VkCommandBufferBeginInfo begin = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
        TRANSFER_TRY(vkBeginCommandBuffer(b->command, &begin));
        VkBufferMemoryBarrier barriers[2] = {
            { .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
              .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
              .dstAccessMask = upload ? VK_ACCESS_TRANSFER_WRITE_BIT : VK_ACCESS_TRANSFER_READ_BIT,
              .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
              .buffer = slot->buffer, .offset = offset, .size = chunk },
            { .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
              .srcAccessMask = upload ? VK_ACCESS_HOST_WRITE_BIT : VK_ACCESS_HOST_READ_BIT,
              .dstAccessMask = upload ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_TRANSFER_WRITE_BIT,
              .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
              .buffer = b->staging.buffer, .offset = 0, .size = chunk },
        };
        vkCmdPipelineBarrier(b->command, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 2, barriers, 0, NULL);
        VkBufferCopy copy = { .srcOffset = upload ? 0 : offset, .dstOffset = upload ? offset : 0, .size = chunk };
        vkCmdCopyBuffer(b->command, upload ? b->staging.buffer : slot->buffer,
                       upload ? slot->buffer : b->staging.buffer, 1, &copy);
        if (!upload) {
            barriers[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            barriers[1].dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            vkCmdPipelineBarrier(b->command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                0, 0, NULL, 1, &barriers[1], 0, NULL);
        }
        TRANSFER_TRY(vkEndCommandBuffer(b->command));
        VkSubmitInfo submit = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .commandBufferCount = 1, .pCommandBuffers = &b->command };
        TRANSFER_TRY(vkQueueSubmit(b->queue, 1, &submit, b->fence));
        TRANSFER_TRY(vkWaitForFences(b->device, 1, &b->fence, VK_TRUE, b->config.fence_timeout_ns));
        if (!upload) { memcpy(cursor, b->mapped, chunk); }
        if (upload) { b->stats.uploaded_bytes += chunk; } else { b->stats.readback_bytes += chunk; }
        length -= chunk; offset += chunk; cursor += chunk;
#undef TRANSFER_TRY
    }
    return GPU_OK;
}

static GpuResult upload_resource(GpuBackend *b, GpuResource handle, uint64_t offset,
                                 const void *bytes, size_t length, GpuCompletion *completion)
{
    GpuResult result = usable(b);
    if (result != GPU_OK) { return result; }
    if (!completion) { return GPU_INVALID_ARGUMENT; }
    ResourceSlot *slot = lookup(b, handle);
    if (!slot) { return GPU_STALE_MAPPING; }
    result = transfer(b, slot, offset, (void *)bytes, length, true);
    if (result == GPU_OK) { completion->value = ++b->stats.completed_token; }
    return result;
}

static GpuResult readback_resource(GpuBackend *b, GpuResource handle, uint64_t offset,
                                   void *bytes, size_t length, GpuCompletion dependency)
{
    GpuResult result = usable(b);
    if (result != GPU_OK) { return result; }
    if (dependency.value > b->stats.completed_token) { return GPU_INVALID_ARGUMENT; }
    ResourceSlot *slot = lookup(b, handle);
    return slot ? transfer(b, slot, offset, bytes, length, false) : GPU_STALE_MAPPING;
}

static GpuResult wait_completion(GpuBackend *b, GpuCompletion completion, uint64_t timeout_ns)
{
    GpuResult result = usable(b);
    (void)timeout_ns; /* Work is synchronous and already fence-complete on return. */
    if (result != GPU_OK) { return result; }
    return completion.value <= b->stats.completed_token ? GPU_OK : GPU_INVALID_ARGUMENT;
}

static GpuResult release_resource(GpuBackend *b, GpuResource handle, GpuCompletion last_use)
{
    GpuResult result = usable(b);
    if (result != GPU_OK) { return result; }
    if (last_use.value > b->stats.completed_token) { return GPU_INVALID_ARGUMENT; }
    ResourceSlot *slot = lookup(b, handle);
    if (!slot) { return GPU_STALE_MAPPING; }
    free_slot(b, slot);
    --b->stats.live_resources;
    return GPU_OK;
}

GpuResult gpu_invalidate_range(GpuBackend *b, GpuGuestRange range)
{
    GpuResult result = usable(b);
    if (result != GPU_OK) { return result; }
    if (!valid_range(range)) { return GPU_INVALID_ARGUMENT; }
    /* Generation belongs to the invalidated mapping; never evict a newer one. */
    for (unsigned i = 0; i < SLOTS; ++i) {
        ResourceSlot *slot = &b->slots[i];
        if (slot->live && slot->range.mapping_generation == range.mapping_generation && overlaps(slot->range, range)) {
            free_slot(b, slot);
            --b->stats.live_resources;
        }
    }
    return GPU_OK;
}

GpuResult gpu_backend_stats(GpuBackend *b, GpuBackendStats *output)
{
    if (!b || !output) { return GPU_INVALID_ARGUMENT; }
    *output = b->stats;
    return GPU_OK;
}

const GpuMemoryOperations gpu_vulkan_memory_operations = {
    allocate_resource, upload_resource, readback_resource, wait_completion, release_resource
};

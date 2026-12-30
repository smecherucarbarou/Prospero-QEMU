/*
 * Vulkan declarations for the Prospero backend: the system headers when they
 * are present, else a minimal Vulkan 1.2 ABI.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef PROSPERO_GPU_VK_ABI_H
#define PROSPERO_GPU_VK_ABI_H

#define VK_NO_PROTOTYPES
#if defined(__has_include) && __has_include(<vulkan/vulkan.h>)
#include <vulkan/vulkan.h>
#define PROSPERO_HAVE_OFFICIAL_VK_H 1
#else
#define PROSPERO_HAVE_OFFICIAL_VK_H 0
/* Minimal Vulkan 1.2 ABI fallback when Vulkan SDK headers are absent */
typedef uint32_t VkFlags;
typedef uint32_t VkBool32;
typedef uint64_t VkDeviceSize;
typedef int32_t  VkResult;
typedef int      VkDynamicState;

typedef struct VkInstance_T *VkInstance;
typedef struct VkPhysicalDevice_T *VkPhysicalDevice;
typedef struct VkDevice_T *VkDevice;
typedef struct VkQueue_T *VkQueue;
typedef struct VkCommandPool_T *VkCommandPool;
typedef struct VkCommandBuffer_T *VkCommandBuffer;
typedef struct VkShaderModule_T *VkShaderModule;
typedef struct VkPipelineLayout_T *VkPipelineLayout;
typedef struct VkPipelineCache_T *VkPipelineCache;
typedef struct VkPipeline_T *VkPipeline;
typedef struct VkFence_T *VkFence;
typedef struct VkSemaphore_T *VkSemaphore;
typedef struct VkDescriptorSetLayout_T *VkDescriptorSetLayout;
typedef struct VkDescriptorPool_T *VkDescriptorPool;
typedef struct VkDescriptorSet_T *VkDescriptorSet;
typedef struct VkRenderPass_T *VkRenderPass;
typedef struct VkFramebuffer_T *VkFramebuffer;
typedef struct VkBuffer_T *VkBuffer;
typedef struct VkDeviceMemory_T *VkDeviceMemory;
typedef struct VkImage_T *VkImage;
typedef struct VkImageView_T *VkImageView;
typedef struct VkSampler_T *VkSampler;

#define VK_SUCCESS 0
#define VK_WHOLE_SIZE (~0ULL)
#define VK_MAKE_API_VERSION(v, ma, mi, p) \
    (((uint32_t)(v) << 29) | ((uint32_t)(ma) << 22) | ((uint32_t)(mi) << 12) | (uint32_t)(p))
#define VK_FORMAT_R8G8B8A8_UNORM 37
#define VK_FORMAT_A2B10G10R10_UNORM_PACK32 64
#define VK_FORMAT_R16G16B16A16_UNORM 91
#define VK_FORMAT_D32_SFLOAT_S8_UINT 130
#define VK_IMAGE_LAYOUT_UNDEFINED 0
#define VK_IMAGE_LAYOUT_GENERAL 1
#define VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL 2
#define VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL 3
#define VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL 5
#define VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL 6
#define VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL 7
#define VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER 1
#define VK_DESCRIPTOR_TYPE_STORAGE_IMAGE 3
#define VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER 6
#define VK_DESCRIPTOR_TYPE_STORAGE_BUFFER 7
#define VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC 9
#define VK_SHADER_STAGE_VERTEX_BIT   0x01u
#define VK_SHADER_STAGE_FRAGMENT_BIT 0x10u
#define VK_SHADER_STAGE_COMPUTE_BIT  0x20u
#define VK_SHADER_STAGE_ALL          0x7fffffffu
#define VK_INDEX_TYPE_UINT16 0
#define VK_INDEX_TYPE_UINT32 1
#define VK_SEMAPHORE_TYPE_TIMELINE 1
#define VK_STRUCTURE_TYPE_APPLICATION_INFO                  0
#define VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO              1
#define VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO          2
#define VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO                3
#define VK_STRUCTURE_TYPE_SUBMIT_INFO                       4
#define VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO              5
#define VK_STRUCTURE_TYPE_FENCE_CREATE_INFO                 8
#define VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO             9
#define VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO                12
#define VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO                 14
#define VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO            15
#define VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO         16
#define VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO        17
#define VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO 18
#define VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO 19
#define VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO 20
#define VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO 22
#define VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO 23
#define VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO 24
#define VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO 25
#define VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO 26
#define VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO 27
#define VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO     28
#define VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO      29
#define VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO       30
#define VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO               31
#define VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO 32
#define VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO       33
#define VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO      34
#define VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET              35
#define VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO           37
#define VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO           38
#define VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO          39
#define VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO      40
#define VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO         42
#define VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO            43
#define VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER              45
#define VK_STRUCTURE_TYPE_MEMORY_BARRIER                    46
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES 1000207000
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_BARYCENTRIC_FEATURES_KHR \
    1000203000
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2 1000059006
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT \
    1000237000
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PRIORITY_FEATURES_EXT \
    1000238000
#define VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT 1000238001
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PAGEABLE_DEVICE_LOCAL_MEMORY_FEATURES_EXT \
    1000412000
#define VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO        1000207002
#define VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO    1000207003
#define VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO               1000207004

typedef struct VkApplicationInfo {
    int sType; const void *pNext; const char *pApplicationName;
    uint32_t applicationVersion; const char *pEngineName;
    uint32_t engineVersion; uint32_t apiVersion;
} VkApplicationInfo;
typedef struct VkInstanceCreateInfo {
    int sType; const void *pNext; VkFlags flags;
    const VkApplicationInfo *pApplicationInfo;
    uint32_t enabledLayerCount; const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount; const char *const *ppEnabledExtensionNames;
} VkInstanceCreateInfo;
typedef struct VkDeviceQueueCreateInfo {
    int sType; const void *pNext; VkFlags flags;
    uint32_t queueFamilyIndex; uint32_t queueCount; const float *pQueuePriorities;
} VkDeviceQueueCreateInfo;
typedef struct VkDeviceCreateInfo {
    int sType; const void *pNext; VkFlags flags;
    uint32_t queueCreateInfoCount; const VkDeviceQueueCreateInfo *pQueueCreateInfos;
    uint32_t enabledLayerCount; const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount; const char *const *ppEnabledExtensionNames;
    const void *pEnabledFeatures;
} VkDeviceCreateInfo;
typedef struct VkPhysicalDeviceProperties {
    uint32_t apiVersion, driverVersion, vendorID, deviceID;
    int deviceType; char deviceName[256]; uint8_t pipelineCacheUUID[16];
    uint8_t pad[768];
} VkPhysicalDeviceProperties;
typedef struct VkQueueFamilyProperties {
    VkFlags queueFlags; uint32_t queueCount; uint32_t timestampValidBits;
    uint32_t minImageTransferGranularity[3];
} VkQueueFamilyProperties;
typedef struct VkMemoryType { VkFlags propertyFlags; uint32_t heapIndex; } VkMemoryType;
typedef struct VkMemoryHeap { VkDeviceSize size; VkFlags flags; } VkMemoryHeap;
typedef struct VkPhysicalDeviceMemoryProperties {
    uint32_t memoryTypeCount; VkMemoryType memoryTypes[32];
    uint32_t memoryHeapCount; VkMemoryHeap memoryHeaps[16];
} VkPhysicalDeviceMemoryProperties;
typedef struct VkPhysicalDeviceMemoryProperties2 {
    int sType; void *pNext; VkPhysicalDeviceMemoryProperties memoryProperties;
} VkPhysicalDeviceMemoryProperties2;
typedef struct VkPhysicalDeviceMemoryBudgetPropertiesEXT {
    int sType; void *pNext;
    VkDeviceSize heapBudget[16]; VkDeviceSize heapUsage[16];
} VkPhysicalDeviceMemoryBudgetPropertiesEXT;
typedef struct VkPhysicalDeviceMemoryPriorityFeaturesEXT {
    int sType; void *pNext; VkBool32 memoryPriority;
} VkPhysicalDeviceMemoryPriorityFeaturesEXT;
typedef struct VkPhysicalDevicePageableDeviceLocalMemoryFeaturesEXT {
    int sType; void *pNext; VkBool32 pageableDeviceLocalMemory;
} VkPhysicalDevicePageableDeviceLocalMemoryFeaturesEXT;
typedef struct VkMemoryPriorityAllocateInfoEXT {
    int sType; const void *pNext; float priority;
} VkMemoryPriorityAllocateInfoEXT;
typedef struct VkMemoryRequirements {
    VkDeviceSize size; VkDeviceSize alignment; uint32_t memoryTypeBits;
} VkMemoryRequirements;
typedef struct VkMemoryAllocateInfo {
    int sType; const void *pNext; VkDeviceSize allocationSize; uint32_t memoryTypeIndex;
} VkMemoryAllocateInfo;
typedef struct VkBufferCreateInfo {
    int sType; const void *pNext; VkFlags flags;
    VkDeviceSize size; VkFlags usage; int sharingMode;
    uint32_t queueFamilyIndexCount; const uint32_t *pQueueFamilyIndices;
} VkBufferCreateInfo;
typedef struct VkExtent3D { uint32_t width, height, depth; } VkExtent3D;
typedef struct VkImageCreateInfo {
    int sType; const void *pNext; VkFlags flags;
    int imageType; int format; VkExtent3D extent;
    uint32_t mipLevels; uint32_t arrayLayers; int samples;
    int tiling; VkFlags usage; int sharingMode;
    uint32_t queueFamilyIndexCount; const uint32_t *pQueueFamilyIndices;
    int initialLayout;
} VkImageCreateInfo;
typedef struct VkComponentMapping { int r, g, b, a; } VkComponentMapping;
typedef struct VkImageSubresourceRange {
    VkFlags aspectMask; uint32_t baseMipLevel; uint32_t levelCount;
    uint32_t baseArrayLayer; uint32_t layerCount;
} VkImageSubresourceRange;
typedef struct VkImageViewCreateInfo {
    int sType; const void *pNext; VkFlags flags;
    VkImage image; int viewType; int format;
    VkComponentMapping components; VkImageSubresourceRange subresourceRange;
} VkImageViewCreateInfo;
typedef struct VkSamplerCreateInfo {
    int sType; const void *pNext; VkFlags flags;
    int magFilter; int minFilter; int mipmapMode;
    int addressModeU; int addressModeV; int addressModeW;
    float mipLodBias; VkBool32 anisotropyEnable; float maxAnisotropy;
    VkBool32 compareEnable; int compareOp;
    float minLod; float maxLod; int borderColor; VkBool32 unnormalizedCoordinates;
} VkSamplerCreateInfo;
typedef struct VkDescriptorSetLayoutBinding {
    uint32_t binding; int descriptorType; uint32_t descriptorCount;
    VkFlags stageFlags; const VkSampler *pImmutableSamplers;
} VkDescriptorSetLayoutBinding;
typedef struct VkDescriptorSetLayoutCreateInfo {
    int sType; const void *pNext; VkFlags flags;
    uint32_t bindingCount; const VkDescriptorSetLayoutBinding *pBindings;
} VkDescriptorSetLayoutCreateInfo;
typedef struct VkDescriptorPoolSize { int type; uint32_t descriptorCount; } VkDescriptorPoolSize;
typedef struct VkDescriptorPoolCreateInfo {
    int sType; const void *pNext; VkFlags flags;
    uint32_t maxSets; uint32_t poolSizeCount; const VkDescriptorPoolSize *pPoolSizes;
} VkDescriptorPoolCreateInfo;
typedef struct VkDescriptorSetAllocateInfo {
    int sType; const void *pNext; VkDescriptorPool descriptorPool;
    uint32_t descriptorSetCount; const VkDescriptorSetLayout *pSetLayouts;
} VkDescriptorSetAllocateInfo;
typedef struct VkDescriptorImageInfo {
    VkSampler sampler; VkImageView imageView; int imageLayout;
} VkDescriptorImageInfo;
typedef struct VkDescriptorBufferInfo {
    VkBuffer buffer; VkDeviceSize offset; VkDeviceSize range;
} VkDescriptorBufferInfo;
typedef struct VkWriteDescriptorSet {
    int sType; const void *pNext; VkDescriptorSet dstSet;
    uint32_t dstBinding; uint32_t dstArrayElement; uint32_t descriptorCount;
    int descriptorType; const VkDescriptorImageInfo *pImageInfo;
    const VkDescriptorBufferInfo *pBufferInfo; const void *pTexelBufferView;
} VkWriteDescriptorSet;
typedef struct VkCommandPoolCreateInfo {
    int sType; const void *pNext; VkFlags flags; uint32_t queueFamilyIndex;
} VkCommandPoolCreateInfo;
typedef struct VkCommandBufferAllocateInfo {
    int sType; const void *pNext; VkCommandPool commandPool;
    int level; uint32_t commandBufferCount;
} VkCommandBufferAllocateInfo;
typedef struct VkCommandBufferBeginInfo {
    int sType; const void *pNext; VkFlags flags; const void *pInheritanceInfo;
} VkCommandBufferBeginInfo;
typedef struct VkSubmitInfo {
    int sType; const void *pNext; uint32_t waitSemaphoreCount;
    const VkSemaphore *pWaitSemaphores; const VkFlags *pWaitDstStageMask;
    uint32_t commandBufferCount; const VkCommandBuffer *pCommandBuffers;
    uint32_t signalSemaphoreCount; const VkSemaphore *pSignalSemaphores;
} VkSubmitInfo;
typedef struct VkFenceCreateInfo { int sType; const void *pNext; VkFlags flags; } VkFenceCreateInfo;
typedef struct VkSemaphoreCreateInfo { int sType; const void *pNext; VkFlags flags; } VkSemaphoreCreateInfo;
typedef struct VkSemaphoreTypeCreateInfo {
    int sType; const void *pNext; int semaphoreType; uint64_t initialValue;
} VkSemaphoreTypeCreateInfo;
typedef struct VkTimelineSemaphoreSubmitInfo {
    int sType; const void *pNext; uint32_t waitSemaphoreValueCount;
    const uint64_t *pWaitSemaphoreValues; uint32_t signalSemaphoreValueCount;
    const uint64_t *pSignalSemaphoreValues;
} VkTimelineSemaphoreSubmitInfo;
typedef struct VkSemaphoreWaitInfo {
    int sType; const void *pNext; VkFlags flags; uint32_t semaphoreCount;
    const VkSemaphore *pSemaphores; const uint64_t *pValues;
} VkSemaphoreWaitInfo;
typedef struct VkPhysicalDeviceTimelineSemaphoreFeatures {
    int sType; void *pNext; VkBool32 timelineSemaphore;
} VkPhysicalDeviceTimelineSemaphoreFeatures;
typedef struct VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR {
    int sType; void *pNext; VkBool32 fragmentShaderBarycentric;
} VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR;
typedef struct VkExtensionProperties {
    char extensionName[256]; uint32_t specVersion;
} VkExtensionProperties;
typedef struct VkShaderModuleCreateInfo {
    int sType; const void *pNext; VkFlags flags; size_t codeSize; const uint32_t *pCode;
} VkShaderModuleCreateInfo;
typedef struct VkPipelineCacheCreateInfo {
    int sType; const void *pNext; VkFlags flags; size_t initialDataSize; const void *pInitialData;
} VkPipelineCacheCreateInfo;
typedef struct VkPushConstantRange {
    VkFlags stageFlags; uint32_t offset, size;
} VkPushConstantRange;
typedef struct VkPipelineLayoutCreateInfo {
    int sType; const void *pNext; VkFlags flags;
    uint32_t setLayoutCount; const VkDescriptorSetLayout *pSetLayouts;
    uint32_t pushConstantRangeCount; const void *pPushConstantRanges;
} VkPipelineLayoutCreateInfo;
typedef struct VkPipelineShaderStageCreateInfo {
    int sType; const void *pNext; VkFlags flags; int stage;
    VkShaderModule module; const char *pName; const void *pSpecializationInfo;
} VkPipelineShaderStageCreateInfo;
typedef struct VkComputePipelineCreateInfo {
    int sType; const void *pNext; VkFlags flags;
    VkPipelineShaderStageCreateInfo stage; VkPipelineLayout layout;
    VkPipeline basePipelineHandle; int32_t basePipelineIndex;
} VkComputePipelineCreateInfo;
typedef struct VkAttachmentDescription {
    VkFlags flags; int format; int samples;
    int loadOp; int storeOp; int stencilLoadOp; int stencilStoreOp;
    int initialLayout; int finalLayout;
} VkAttachmentDescription;
typedef struct VkAttachmentReference { uint32_t attachment; int layout; } VkAttachmentReference;
typedef struct VkSubpassDescription {
    VkFlags flags; int pipelineBindPoint;
    uint32_t inputAttachmentCount; const VkAttachmentReference *pInputAttachments;
    uint32_t colorAttachmentCount; const VkAttachmentReference *pColorAttachments;
    const VkAttachmentReference *pResolveAttachments;
    const VkAttachmentReference *pDepthStencilAttachment;
    uint32_t preserveAttachmentCount; const uint32_t *pPreserveAttachments;
} VkSubpassDescription;
typedef struct VkRenderPassCreateInfo {
    int sType; const void *pNext; VkFlags flags;
    uint32_t attachmentCount; const VkAttachmentDescription *pAttachments;
    uint32_t subpassCount; const VkSubpassDescription *pSubpasses;
    uint32_t dependencyCount; const void *pDependencies;
} VkRenderPassCreateInfo;
typedef struct VkFramebufferCreateInfo {
    int sType; const void *pNext; VkFlags flags;
    VkRenderPass renderPass; uint32_t attachmentCount; const VkImageView *pAttachments;
    uint32_t width; uint32_t height; uint32_t layers;
} VkFramebufferCreateInfo;
typedef struct VkPipelineVertexInputStateCreateInfo {
    int sType; const void *pNext; VkFlags flags;
    uint32_t vertexBindingDescriptionCount; const void *pVertexBindingDescriptions;
    uint32_t vertexAttributeDescriptionCount; const void *pVertexAttributeDescriptions;
} VkPipelineVertexInputStateCreateInfo;
typedef struct VkPipelineInputAssemblyStateCreateInfo {
    int sType; const void *pNext; VkFlags flags;
    int topology; VkBool32 primitiveRestartEnable;
} VkPipelineInputAssemblyStateCreateInfo;
typedef struct VkViewport { float x, y, width, height, minDepth, maxDepth; } VkViewport;
typedef struct VkOffset2D { int32_t x, y; } VkOffset2D;
typedef struct VkExtent2D { uint32_t width, height; } VkExtent2D;
typedef struct VkRect2D { VkOffset2D offset; VkExtent2D extent; } VkRect2D;
typedef struct VkPipelineViewportStateCreateInfo {
    int sType; const void *pNext; VkFlags flags;
    uint32_t viewportCount; const VkViewport *pViewports;
    uint32_t scissorCount; const VkRect2D *pScissors;
} VkPipelineViewportStateCreateInfo;
typedef struct VkPipelineRasterizationStateCreateInfo {
    int sType; const void *pNext; VkFlags flags;
    VkBool32 depthClampEnable; VkBool32 rasterizerDiscardEnable;
    int polygonMode; VkFlags cullMode; int frontFace;
    VkBool32 depthBiasEnable; float depthBiasConstantFactor;
    float depthBiasClamp; float depthBiasSlopeFactor; float lineWidth;
} VkPipelineRasterizationStateCreateInfo;
typedef struct VkPipelineMultisampleStateCreateInfo {
    int sType; const void *pNext; VkFlags flags;
    int rasterizationSamples; VkBool32 sampleShadingEnable;
    float minSampleShading; const uint32_t *pSampleMask;
    VkBool32 alphaToCoverageEnable; VkBool32 alphaToOneEnable;
} VkPipelineMultisampleStateCreateInfo;
typedef struct VkStencilOpState {
    int failOp, passOp, depthFailOp, compareOp;
    uint32_t compareMask, writeMask, reference;
} VkStencilOpState;
typedef struct VkPipelineDepthStencilStateCreateInfo {
    int sType; const void *pNext; VkFlags flags;
    VkBool32 depthTestEnable; VkBool32 depthWriteEnable; int depthCompareOp;
    VkBool32 depthBoundsTestEnable; VkBool32 stencilTestEnable;
    VkStencilOpState front, back; float minDepthBounds, maxDepthBounds;
} VkPipelineDepthStencilStateCreateInfo;
typedef struct VkPipelineColorBlendAttachmentState {
    VkBool32 blendEnable;
    int srcColorBlendFactor, dstColorBlendFactor, colorBlendOp;
    int srcAlphaBlendFactor, dstAlphaBlendFactor, alphaBlendOp;
    VkFlags colorWriteMask;
} VkPipelineColorBlendAttachmentState;
typedef struct VkPipelineColorBlendStateCreateInfo {
    int sType; const void *pNext; VkFlags flags;
    VkBool32 logicOpEnable; int logicOp;
    uint32_t attachmentCount; const VkPipelineColorBlendAttachmentState *pAttachments;
    float blendConstants[4];
} VkPipelineColorBlendStateCreateInfo;
typedef struct VkPipelineDynamicStateCreateInfo {
    int sType; const void *pNext; VkFlags flags;
    uint32_t dynamicStateCount; const int *pDynamicStates;
} VkPipelineDynamicStateCreateInfo;
typedef struct VkGraphicsPipelineCreateInfo {
    int sType; const void *pNext; VkFlags flags;
    uint32_t stageCount; const VkPipelineShaderStageCreateInfo *pStages;
    const VkPipelineVertexInputStateCreateInfo *pVertexInputState;
    const VkPipelineInputAssemblyStateCreateInfo *pInputAssemblyState;
    const void *pTessellationState;
    const VkPipelineViewportStateCreateInfo *pViewportState;
    const VkPipelineRasterizationStateCreateInfo *pRasterizationState;
    const VkPipelineMultisampleStateCreateInfo *pMultisampleState;
    const VkPipelineDepthStencilStateCreateInfo *pDepthStencilState;
    const VkPipelineColorBlendStateCreateInfo *pColorBlendState;
    const VkPipelineDynamicStateCreateInfo *pDynamicState;
    VkPipelineLayout layout; VkRenderPass renderPass; uint32_t subpass;
    VkPipeline basePipelineHandle; int32_t basePipelineIndex;
} VkGraphicsPipelineCreateInfo;
typedef union VkClearColorValue {
    float float32[4]; int32_t int32[4]; uint32_t uint32[4];
} VkClearColorValue;
typedef struct VkClearDepthStencilValue { float depth; uint32_t stencil; } VkClearDepthStencilValue;
typedef union VkClearValue {
    VkClearColorValue color; VkClearDepthStencilValue depthStencil;
} VkClearValue;
typedef struct VkRenderPassBeginInfo {
    int sType; const void *pNext; VkRenderPass renderPass;
    VkFramebuffer framebuffer; VkRect2D renderArea;
    uint32_t clearValueCount; const VkClearValue *pClearValues;
} VkRenderPassBeginInfo;
typedef struct VkMemoryBarrier {
    int sType; const void *pNext;
    VkFlags srcAccessMask; VkFlags dstAccessMask;
} VkMemoryBarrier;
typedef struct VkImageMemoryBarrier {
    int sType; const void *pNext;
    VkFlags srcAccessMask; VkFlags dstAccessMask;
    int oldLayout; int newLayout;
    uint32_t srcQueueFamilyIndex; uint32_t dstQueueFamilyIndex;
    VkImage image; VkImageSubresourceRange subresourceRange;
} VkImageMemoryBarrier;
typedef struct VkImageSubresourceLayers {
    VkFlags aspectMask; uint32_t mipLevel;
    uint32_t baseArrayLayer; uint32_t layerCount;
} VkImageSubresourceLayers;
typedef struct VkOffset3D { int32_t x, y, z; } VkOffset3D;
typedef struct VkBufferImageCopy {
    VkDeviceSize bufferOffset; uint32_t bufferRowLength; uint32_t bufferImageHeight;
    VkImageSubresourceLayers imageSubresource;
    VkOffset3D imageOffset; VkExtent3D imageExtent;
} VkBufferImageCopy;

typedef struct VkImageBlit {
    VkImageSubresourceLayers srcSubresource; VkOffset3D srcOffsets[2];
    VkImageSubresourceLayers dstSubresource; VkOffset3D dstOffsets[2];
} VkImageBlit;

typedef struct VkBufferCopy {
    VkDeviceSize srcOffset; VkDeviceSize dstOffset; VkDeviceSize size;
} VkBufferCopy;

typedef void *(*PFN_vkGetInstanceProcAddr)(VkInstance, const char *);
typedef void *(*PFN_vkGetDeviceProcAddr)(VkDevice, const char *);
typedef VkResult (*PFN_vkCreateInstance)(const VkInstanceCreateInfo *, const void *, VkInstance *);
typedef VkResult (*PFN_vkEnumeratePhysicalDevices)(VkInstance, uint32_t *, VkPhysicalDevice *);
typedef VkResult (*PFN_vkEnumerateDeviceExtensionProperties)(VkPhysicalDevice, const char *, uint32_t *, VkExtensionProperties *);
typedef void (*PFN_vkGetPhysicalDeviceProperties)(VkPhysicalDevice, VkPhysicalDeviceProperties *);
typedef void (*PFN_vkGetPhysicalDeviceQueueFamilyProperties)(VkPhysicalDevice, uint32_t *, VkQueueFamilyProperties *);
typedef void (*PFN_vkGetPhysicalDeviceMemoryProperties)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties *);
typedef void (*PFN_vkGetPhysicalDeviceMemoryProperties2)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties2 *);
typedef VkResult (*PFN_vkCreateDevice)(VkPhysicalDevice, const VkDeviceCreateInfo *, const void *, VkDevice *);
typedef void (*PFN_vkGetDeviceQueue)(VkDevice, uint32_t, uint32_t, VkQueue *);
typedef VkResult (*PFN_vkCreateCommandPool)(VkDevice, const VkCommandPoolCreateInfo *, const void *, VkCommandPool *);
typedef VkResult (*PFN_vkAllocateCommandBuffers)(VkDevice, const VkCommandBufferAllocateInfo *, VkCommandBuffer *);
typedef VkResult (*PFN_vkBeginCommandBuffer)(VkCommandBuffer, const VkCommandBufferBeginInfo *);
typedef VkResult (*PFN_vkEndCommandBuffer)(VkCommandBuffer);
typedef void (*PFN_vkCmdBindPipeline)(VkCommandBuffer, int, VkPipeline);
typedef void (*PFN_vkCmdBindDescriptorSets)(VkCommandBuffer, int, VkPipelineLayout, uint32_t, uint32_t, const VkDescriptorSet *, uint32_t, const uint32_t *);
typedef void (*PFN_vkCmdBindIndexBuffer)(VkCommandBuffer, VkBuffer, VkDeviceSize, int);
typedef void (*PFN_vkCmdDispatch)(VkCommandBuffer, uint32_t, uint32_t, uint32_t);
typedef void (*PFN_vkCmdUpdateBuffer)(VkCommandBuffer, VkBuffer, VkDeviceSize,
                                      VkDeviceSize, const void *);
typedef void (*PFN_vkCmdDispatchIndirect)(VkCommandBuffer, VkBuffer, VkDeviceSize);
typedef VkResult (*PFN_vkGetPipelineCacheData)(VkDevice, VkPipelineCache,
                                               size_t *, void *);
typedef void (*PFN_vkCmdPushConstants)(VkCommandBuffer, VkPipelineLayout,
                                       VkFlags, uint32_t, uint32_t,
                                       const void *);
typedef void (*PFN_vkCmdBeginRenderPass)(VkCommandBuffer, const VkRenderPassBeginInfo *, int);
typedef void (*PFN_vkCmdEndRenderPass)(VkCommandBuffer);
typedef void (*PFN_vkCmdSetViewport)(VkCommandBuffer, uint32_t, uint32_t, const VkViewport *);
typedef void (*PFN_vkCmdSetScissor)(VkCommandBuffer, uint32_t, uint32_t, const VkRect2D *);
typedef void (*PFN_vkCmdDraw)(VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t);
typedef void (*PFN_vkCmdDrawIndexed)(VkCommandBuffer, uint32_t, uint32_t, uint32_t, int32_t, uint32_t);
typedef void (*PFN_vkCmdDrawIndirect)(VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t, uint32_t);
typedef void (*PFN_vkCmdDrawIndexedIndirect)(VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t, uint32_t);
typedef void (*PFN_vkCmdDrawIndirectCount)(VkCommandBuffer, VkBuffer, VkDeviceSize, VkBuffer, VkDeviceSize, uint32_t, uint32_t);
typedef void (*PFN_vkCmdDrawIndexedIndirectCount)(VkCommandBuffer, VkBuffer, VkDeviceSize, VkBuffer, VkDeviceSize, uint32_t, uint32_t);
typedef void (*PFN_vkCmdClearColorImage)(VkCommandBuffer, VkImage, int, const VkClearColorValue *, uint32_t, const VkImageSubresourceRange *);
typedef void (*PFN_vkCmdPipelineBarrier)(VkCommandBuffer, VkFlags, VkFlags, VkFlags, uint32_t, const void *, uint32_t, const void *, uint32_t, const VkImageMemoryBarrier *);
typedef void (*PFN_vkCmdCopyBufferToImage)(VkCommandBuffer, VkBuffer, VkImage, int, uint32_t, const VkBufferImageCopy *);
typedef void (*PFN_vkCmdCopyImageToBuffer)(VkCommandBuffer, VkImage, int, VkBuffer, uint32_t, const VkBufferImageCopy *);
typedef void (*PFN_vkCmdBlitImage)(VkCommandBuffer, VkImage, int, VkImage, int, uint32_t, const VkImageBlit *, int);
typedef void (*PFN_vkCmdCopyBuffer)(VkCommandBuffer, VkBuffer, VkBuffer, uint32_t, const VkBufferCopy *);
typedef void (*PFN_vkCmdFillBuffer)(VkCommandBuffer, VkBuffer, VkDeviceSize, VkDeviceSize, uint32_t);
typedef VkResult (*PFN_vkQueueSubmit)(VkQueue, uint32_t, const VkSubmitInfo *, VkFence);
typedef VkResult (*PFN_vkCreateFence)(VkDevice, const VkFenceCreateInfo *, const void *, VkFence *);
typedef VkResult (*PFN_vkResetFences)(VkDevice, uint32_t, const VkFence *);
typedef VkResult (*PFN_vkWaitForFences)(VkDevice, uint32_t, const VkFence *, VkBool32, uint64_t);
typedef VkResult (*PFN_vkCreateSemaphore)(VkDevice, const VkSemaphoreCreateInfo *, const void *, VkSemaphore *);
typedef VkResult (*PFN_vkWaitSemaphores)(VkDevice, const VkSemaphoreWaitInfo *, uint64_t);
typedef VkResult (*PFN_vkGetSemaphoreCounterValue)(VkDevice, VkSemaphore, uint64_t *);
typedef VkResult (*PFN_vkCreateShaderModule)(VkDevice, const VkShaderModuleCreateInfo *, const void *, VkShaderModule *);
typedef void (*PFN_vkDestroyShaderModule)(VkDevice, VkShaderModule, const void *);
typedef VkResult (*PFN_vkCreatePipelineCache)(VkDevice, const VkPipelineCacheCreateInfo *, const void *, VkPipelineCache *);
typedef VkResult (*PFN_vkCreateDescriptorSetLayout)(VkDevice, const VkDescriptorSetLayoutCreateInfo *, const void *, VkDescriptorSetLayout *);
typedef VkResult (*PFN_vkCreateDescriptorPool)(VkDevice, const VkDescriptorPoolCreateInfo *, const void *, VkDescriptorPool *);
typedef VkResult (*PFN_vkAllocateDescriptorSets)(VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *);
typedef void (*PFN_vkUpdateDescriptorSets)(VkDevice, uint32_t, const VkWriteDescriptorSet *, uint32_t, const void *);
typedef VkResult (*PFN_vkCreatePipelineLayout)(VkDevice, const VkPipelineLayoutCreateInfo *, const void *, VkPipelineLayout *);
typedef VkResult (*PFN_vkCreateComputePipelines)(VkDevice, VkPipelineCache, uint32_t, const VkComputePipelineCreateInfo *, const void *, VkPipeline *);
typedef VkResult (*PFN_vkCreateGraphicsPipelines)(VkDevice, VkPipelineCache, uint32_t, const VkGraphicsPipelineCreateInfo *, const void *, VkPipeline *);
typedef void (*PFN_vkDestroyPipeline)(VkDevice, VkPipeline, const void *);
typedef VkResult (*PFN_vkCreateBuffer)(VkDevice, const VkBufferCreateInfo *, const void *, VkBuffer *);
typedef void (*PFN_vkDestroyBuffer)(VkDevice, VkBuffer, const void *);
typedef void (*PFN_vkGetBufferMemoryRequirements)(VkDevice, VkBuffer, VkMemoryRequirements *);
typedef VkResult (*PFN_vkAllocateMemory)(VkDevice, const VkMemoryAllocateInfo *, const void *, VkDeviceMemory *);
typedef void (*PFN_vkFreeMemory)(VkDevice, VkDeviceMemory, const void *);
typedef VkResult (*PFN_vkBindBufferMemory)(VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize);
typedef VkResult (*PFN_vkMapMemory)(VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkFlags, void **);
typedef void (*PFN_vkUnmapMemory)(VkDevice, VkDeviceMemory);
typedef VkResult (*PFN_vkCreateImage)(VkDevice, const VkImageCreateInfo *, const void *, VkImage *);
typedef void (*PFN_vkDestroyImage)(VkDevice, VkImage, const void *);
typedef void (*PFN_vkGetImageMemoryRequirements)(VkDevice, VkImage, VkMemoryRequirements *);
typedef VkResult (*PFN_vkBindImageMemory)(VkDevice, VkImage, VkDeviceMemory, VkDeviceSize);
typedef VkResult (*PFN_vkCreateImageView)(VkDevice, const VkImageViewCreateInfo *, const void *, VkImageView *);
typedef void (*PFN_vkDestroyImageView)(VkDevice, VkImageView, const void *);
typedef VkResult (*PFN_vkCreateSampler)(VkDevice, const VkSamplerCreateInfo *, const void *, VkSampler *);
typedef void (*PFN_vkDestroySampler)(VkDevice, VkSampler, const void *);
typedef VkResult (*PFN_vkCreateRenderPass)(VkDevice, const VkRenderPassCreateInfo *, const void *, VkRenderPass *);
typedef void (*PFN_vkDestroyRenderPass)(VkDevice, VkRenderPass, const void *);
typedef VkResult (*PFN_vkCreateFramebuffer)(VkDevice, const VkFramebufferCreateInfo *, const void *, VkFramebuffer *);
typedef void (*PFN_vkDestroyFramebuffer)(VkDevice, VkFramebuffer, const void *);

typedef struct VkQueryPool_T *VkQueryPool;
typedef struct VkQueryPoolCreateInfo {
    int sType; const void *pNext; VkFlags flags;
    int queryType; uint32_t queryCount; VkFlags pipelineStatistics;
} VkQueryPoolCreateInfo;
typedef VkResult (*PFN_vkCreateQueryPool)(VkDevice, const VkQueryPoolCreateInfo *, const void *, VkQueryPool *);
typedef void (*PFN_vkCmdResetQueryPool)(VkCommandBuffer, VkQueryPool, uint32_t, uint32_t);
typedef void (*PFN_vkCmdBeginQuery)(VkCommandBuffer, VkQueryPool, uint32_t, VkFlags);
typedef void (*PFN_vkCmdEndQuery)(VkCommandBuffer, VkQueryPool, uint32_t);
typedef void (*PFN_vkCmdWriteTimestamp)(VkCommandBuffer, VkFlags, VkQueryPool, uint32_t);
typedef VkResult (*PFN_vkGetQueryPoolResults)(VkDevice, VkQueryPool, uint32_t, uint32_t, size_t, void *, VkDeviceSize, VkFlags);
#endif

/* VK_EXT_external_memory_host, under names of our own. */
typedef struct ProsperoVkExternalBuffer {
    int sType; const void *pNext; VkFlags handleTypes;
} ProsperoVkExternalBuffer;
typedef struct ProsperoVkHostPointerProps {
    int sType; void *pNext; uint32_t memoryTypeBits;
} ProsperoVkHostPointerProps;
typedef struct ProsperoVkImportHost {
    int sType; const void *pNext; int handleType; void *pHostPointer;
} ProsperoVkImportHost;

/* VK_EXT_device_fault and VK_NV_device_diagnostic_checkpoints, likewise. */
typedef struct ProsperoVkFaultFeatures {
    int sType; void *pNext; VkBool32 deviceFault, deviceFaultVendorBinary;
} ProsperoVkFaultFeatures;
/* VK_EXT_subgroup_size_control (core in 1.3) and what 1.1 says of subgroups. */
typedef struct ProsperoVkSubgroupSizeFeatures {
    int sType; void *pNext; VkBool32 subgroupSizeControl, computeFullSubgroups;
} ProsperoVkSubgroupSizeFeatures;
typedef struct ProsperoVkSubgroupSizeProperties {
    int sType; void *pNext;
    uint32_t minSubgroupSize, maxSubgroupSize, maxComputeWorkgroupSubgroups;
    VkFlags requiredSubgroupSizeStages;
} ProsperoVkSubgroupSizeProperties;
typedef struct ProsperoVkSubgroupProperties {
    int sType; void *pNext;
    uint32_t subgroupSize; VkFlags supportedStages, supportedOperations;
    VkBool32 quadOperationsInAllStages;
} ProsperoVkSubgroupProperties;
typedef struct ProsperoVkRequiredSubgroupSize {
    int sType; void *pNext; uint32_t requiredSubgroupSize;
} ProsperoVkRequiredSubgroupSize;
/* VkPhysicalDeviceProperties2 or -Features2, with room for the first part. */
typedef struct ProsperoVkQuery2 {
    int sType; void *pNext; uint64_t data[256];
} ProsperoVkQuery2;
typedef struct ProsperoVkFaultCounts {
    int sType; void *pNext; uint32_t addresses, vendors; uint64_t binary;
} ProsperoVkFaultCounts;
typedef struct ProsperoVkFaultAddress {
    int type; uint64_t address, precision;
} ProsperoVkFaultAddress;
typedef struct ProsperoVkFaultVendor {
    char description[256]; uint64_t code, data;
} ProsperoVkFaultVendor;
typedef struct ProsperoVkFaultInfo {
    int sType; void *pNext; char description[256];
    ProsperoVkFaultAddress *addresses;
    ProsperoVkFaultVendor *vendors;
    void *binary;
} ProsperoVkFaultInfo;
/* VK_EXT_device_address_binding_report, told through VK_EXT_debug_utils. */
typedef struct ProsperoVkBindingFeatures {
    int sType; void *pNext; VkBool32 reportAddressBinding;
} ProsperoVkBindingFeatures;
/* Vulkan 1.1 core: BaseVertex / BaseInstance / DrawIndex in vertex shaders. */
typedef struct ProsperoVkDrawParamsFeatures {
    int sType; void *pNext; VkBool32 shaderDrawParameters;
} ProsperoVkDrawParamsFeatures;
/* Vulkan 1.2 core / VK_KHR_8bit_storage: byte SSBO stores (R8_UNORM direct). */
typedef struct ProsperoVk8BitStorageFeatures {
    int sType; void *pNext;
    VkBool32 storageBuffer8BitAccess;
    VkBool32 uniformAndStorageBuffer8BitAccess;
    VkBool32 storagePushConstant8;
} ProsperoVk8BitStorageFeatures;
/* VK_EXT_primitive_topology_list_restart: restart index on triangle lists. */
typedef struct ProsperoVkListRestartFeatures {
    int sType; void *pNext;
    VkBool32 primitiveTopologyListRestart;
    VkBool32 primitiveTopologyPatchListRestart;
} ProsperoVkListRestartFeatures;
typedef struct ProsperoVkBinding {
    int sType; void *pNext; VkFlags flags; uint64_t base, size; int unbind;
} ProsperoVkBinding;
typedef struct ProsperoVkObject {
    int sType; const void *pNext; int type; uint64_t handle; const char *name;
} ProsperoVkObject;
typedef struct ProsperoVkMessage {
    int sType; const void *pNext; VkFlags flags; const char *id_name;
    int32_t id; const char *text; uint32_t nqueue; const void *queue;
    uint32_t ncmd; const void *cmd; uint32_t nobjects;
    const ProsperoVkObject *objects;
} ProsperoVkMessage;
typedef struct ProsperoVkMessenger {
    int sType; const void *pNext; VkFlags flags, severity, type;
    VkBool32 (*callback)(int, VkFlags, const ProsperoVkMessage *, void *);
    void *opaque;
} ProsperoVkMessenger;
typedef VkResult (*PfnProsperoVkMessenger)(VkInstance,
                                           const ProsperoVkMessenger *,
                                           const void *, uint64_t *);
typedef struct ProsperoVkCheckpoint {
    int sType; void *pNext; int stage; void *marker;
} ProsperoVkCheckpoint;
typedef VkResult (*PfnProsperoVkFaultInfo)(VkDevice, ProsperoVkFaultCounts *,
                                           ProsperoVkFaultInfo *);
typedef void (*PfnProsperoVkSetCheckpoint)(VkCommandBuffer, const void *);
typedef void (*PfnProsperoVkCheckpoints)(VkQueue, uint32_t *,
                                         ProsperoVkCheckpoint *);

typedef VkResult (*PfnProsperoVkSemaphoreValue)(VkDevice, VkSemaphore,
                                                uint64_t *);
typedef VkResult (*PfnProsperoVkHostPointer)(VkDevice, int, const void *,
                                             ProsperoVkHostPointerProps *);

/* Queried through plain arrays so no further structures are needed. */
typedef void (*PfnProsperoVkFeatures)(VkPhysicalDevice, VkBool32 *);
typedef void (*PfnProsperoVkFormatProps)(VkPhysicalDevice, int, uint32_t *);

#endif

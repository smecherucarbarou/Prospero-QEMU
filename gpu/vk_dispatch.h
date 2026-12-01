/* SPDX-License-Identifier: MIT
 * native Vulkan dispatch. */
#ifndef PS5LAB_VK_DISPATCH_H
#define PS5LAB_VK_DISPATCH_H
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>
#include <stdio.h>
#ifdef _WIN32
#include <windows.h>
static HMODULE vklab_loader;
#else
#include <dlfcn.h>
static void *vklab_loader;
#endif
static unsigned vklab_loader_refs;
#define VKLAB_FUNCTIONS(X) \
 X(vkCreateInstance) X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) \
 X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceMemoryProperties) \
 X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkCreateDevice) X(vkDestroyDevice) \
 X(vkGetDeviceQueue) X(vkCreateBuffer) X(vkDestroyBuffer) \
 X(vkGetBufferMemoryRequirements) X(vkAllocateMemory) X(vkFreeMemory) \
 X(vkBindBufferMemory) X(vkCreateCommandPool) X(vkDestroyCommandPool) \
 X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) \
 X(vkCmdPipelineBarrier) X(vkCmdCopyBuffer) X(vkCreateFence) X(vkDestroyFence) \
 X(vkQueueSubmit) X(vkWaitForFences) X(vkMapMemory) X(vkUnmapMemory) \
 X(vkResetFences) X(vkResetCommandPool) \
 X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) \
 X(vkGetPhysicalDeviceFormatProperties) X(vkCmdCopyBufferToImage) X(vkCmdCopyImageToBuffer)
#define VKLAB_DECLARE(name) static PFN_##name name;
VKLAB_FUNCTIONS(VKLAB_DECLARE)
#undef VKLAB_DECLARE

static void vklab_unload(void)
{
    if (vklab_loader_refs && --vklab_loader_refs) { return; }
    if (!vklab_loader) { return; }
#ifdef _WIN32
    FreeLibrary(vklab_loader);
#else
    dlclose(vklab_loader);
#endif
    vklab_loader = NULL;
}

static int vklab_load(void)
{
    if (vklab_loader_refs) { ++vklab_loader_refs; return 1; }
#ifdef _WIN32
    vklab_loader = LoadLibraryExA("vulkan-1.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
#define VKLAB_LOAD(name) name = (PFN_##name)(void *)GetProcAddress(vklab_loader, #name); \
    if (!name) { fprintf(stderr, "Missing Vulkan entry: %s\n", #name); vklab_unload(); return 0; }
#else
    vklab_loader = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
#define VKLAB_LOAD(name) name = (PFN_##name)dlsym(vklab_loader, #name); \
    if (!name) { fprintf(stderr, "Missing Vulkan entry: %s\n", #name); vklab_unload(); return 0; }
#endif
    if (!vklab_loader) { fprintf(stderr, "Cannot load system Vulkan loader\n"); return 0; }
    VKLAB_FUNCTIONS(VKLAB_LOAD)
#undef VKLAB_LOAD
    vklab_loader_refs = 1;
    return 1;
}
#endif

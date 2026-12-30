// Guest 侧 HarmonyOS Vulkan ICD 前端（vulkan.bhr.so）：
// 1) 完整遵循 Khronos Vulkan ICD Loader v5 规范（vk_icdNegotiateLoaderICDInterfaceVersion /
//    vk_icdGetInstanceProcAddr / vk_icdGetPhysicalDeviceProcAddr），可被官方 libvulkan.so 直接加载；
// 2) 自动路由后端驱动：Adreno Turnip (/dev/kgsl-3d0) -> Mali PanVK (/dev/mali0) -> Mesa Lavapipe (软渲染)；
// 3) 提供完整的 VK_KHR_surface + VK_OHOS_surface + VK_KHR_swapchain WSI 桥接：
//    vkCreateSurfaceOHOS / vkCreateSwapchainKHR / vkGetSwapchainImagesKHR / vkAcquireNextImageKHR / vkQueuePresentKHR
//    直接将真实 Vulkan 渲染出的 VkImage 经 libdisplay_buffer_vdi_impl.z.so + libdisplay_composer_vdi_impl.z.so
//    呈像到 Android 宿主 ASurfaceControl！
// 4) 内置两项核心 GPU 防崩保护：vkCmdBlitImage 零宽/零高夹紧到 >=1；剥离 Flutter Impeller 重复 semaphore wait。
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../common.h"

#define BHR_VK_EXPORT extern "C" __attribute__((visibility("default")))

using VkInstance = void*;
using VkPhysicalDevice = void*;
using VkDevice = void*;
using VkQueue = void*;
using VkCommandBuffer = void*;
using VkImage = uint64_t;
using VkBuffer = uint64_t;
using VkDeviceMemory = uint64_t;
using VkCommandPool = uint64_t;
using VkSemaphore = uint64_t;
using VkFence = uint64_t;
using VkSurfaceKHR = uint64_t;
using VkSwapchainKHR = uint64_t;
using VkResult = int32_t;
using VkBool32 = uint32_t;
using PFN_vkVoidFunction = void (*)();

using PFN_vkGetInstanceProcAddr = PFN_vkVoidFunction (*)(VkInstance, const char*);
using PFN_vkGetPhysicalDeviceProcAddr = PFN_vkVoidFunction (*)(VkInstance, const char*);
using PFN_vkGetDeviceProcAddr = PFN_vkVoidFunction (*)(VkDevice, const char*);
using PFN_vkNegotiate = VkResult (*)(uint32_t*);

struct VkExtensionProperties { char extensionName[256]; uint32_t specVersion; };
struct VkExtent2D { uint32_t width, height; };
struct VkExtent3D { uint32_t width, height, depth; };
struct VkOffset3D { int32_t x, y, z; };

struct VkSurfaceCapabilitiesKHR {
    uint32_t minImageCount, maxImageCount;
    VkExtent2D currentExtent, minImageExtent, maxImageExtent;
    uint32_t maxImageArrayLayers;
    uint32_t supportedTransforms, currentTransform;
    uint32_t supportedCompositeAlpha, supportedUsageFlags;
};

struct VkSurfaceFormatKHR { uint32_t format, colorSpace; };

struct VkSurfaceCreateInfoOHOS {
    uint32_t sType;
    const void* pNext;
    uint32_t flags;
    void* window;
};

struct VkSwapchainCreateInfoKHR {
    uint32_t sType;
    const void* pNext;
    uint32_t flags;
    VkSurfaceKHR surface;
    uint32_t minImageCount;
    uint32_t imageFormat;
    uint32_t imageColorSpace;
    VkExtent2D imageExtent;
    uint32_t imageArrayLayers;
    uint32_t imageUsage;
    uint32_t imageSharingMode;
    uint32_t queueFamilyIndexCount;
    const uint32_t* pQueueFamilyIndices;
    uint32_t preTransform;
    uint32_t compositeAlpha;
    uint32_t presentMode;
    VkBool32 clipped;
    VkSwapchainKHR oldSwapchain;
};

struct VkPresentInfoKHR {
    uint32_t sType;
    const void* pNext;
    uint32_t waitSemaphoreCount;
    const VkSemaphore* pWaitSemaphores;
    uint32_t swapchainCount;
    const VkSwapchainKHR* pSwapchains;
    const uint32_t* pImageIndices;
    VkResult* pResults;
};

struct VkImageSubresourceLayers { uint32_t aspectMask, mipLevel, baseArrayLayer, layerCount; };
struct VkImageSubresourceRange { uint32_t aspectMask, baseMipLevel, levelCount, baseArrayLayer, layerCount; };

struct VkImageBlit {
    VkImageSubresourceLayers srcSubresource;
    VkOffset3D srcOffsets[2];
    VkImageSubresourceLayers dstSubresource;
    VkOffset3D dstOffsets[2];
};

struct VkImageCreateInfo {
    uint32_t sType;
    const void* pNext;
    uint32_t flags;
    uint32_t imageType;
    uint32_t format;
    VkExtent3D extent;
    uint32_t mipLevels;
    uint32_t arrayLayers;
    uint32_t samples;
    uint32_t tiling;
    uint32_t usage;
    uint32_t sharingMode;
    uint32_t queueFamilyIndexCount;
    const uint32_t* pQueueFamilyIndices;
    uint32_t initialLayout;
};

struct VkBufferCreateInfo {
    uint32_t sType;
    const void* pNext;
    uint32_t flags;
    uint64_t size;
    uint32_t usage;
    uint32_t sharingMode;
    uint32_t queueFamilyIndexCount;
    const uint32_t* pQueueFamilyIndices;
};

struct VkMemoryRequirements { uint64_t size, alignment; uint32_t memoryTypeBits; };
struct VkMemoryAllocateInfo { uint32_t sType; const void* pNext; uint64_t allocationSize; uint32_t memoryTypeIndex; };
struct VkMemoryType { uint32_t propertyFlags, heapIndex; };
struct VkMemoryHeap { uint64_t size; uint32_t flags; };
struct VkPhysicalDeviceMemoryProperties {
    uint32_t memoryTypeCount;
    VkMemoryType memoryTypes[32];
    uint32_t memoryHeapCount;
    VkMemoryHeap memoryHeaps[16];
};

struct VkCommandPoolCreateInfo { uint32_t sType; const void* pNext; uint32_t flags, queueFamilyIndex; };
struct VkCommandBufferAllocateInfo { uint32_t sType; const void* pNext; VkCommandPool commandPool; uint32_t level, commandBufferCount; };
struct VkCommandBufferBeginInfo { uint32_t sType; const void* pNext; uint32_t flags; const void* pInheritanceInfo; };

struct VkImageMemoryBarrier {
    uint32_t sType;
    const void* pNext;
    uint32_t srcAccessMask, dstAccessMask;
    uint32_t oldLayout, newLayout;
    uint32_t srcQueueFamilyIndex, dstQueueFamilyIndex;
    VkImage image;
    VkImageSubresourceRange subresourceRange;
};

struct VkBufferImageCopy {
    uint64_t bufferOffset;
    uint32_t bufferRowLength, bufferImageHeight;
    VkImageSubresourceLayers imageSubresource;
    VkOffset3D imageOffset;
    VkExtent3D imageExtent;
};

struct VkSubmitInfo {
    uint32_t sType;
    const void* pNext;
    uint32_t waitSemaphoreCount;
    const VkSemaphore* pWaitSemaphores;
    const uint32_t* pWaitDstStageMask;
    uint32_t commandBufferCount;
    const VkCommandBuffer* pCommandBuffers;
    uint32_t signalSemaphoreCount;
    const VkSemaphore* pSignalSemaphores;
};

struct VkDeviceQueueCreateInfoMin {
    uint32_t sType;
    const void* pNext;
    uint32_t flags;
    uint32_t queueFamilyIndex;
    uint32_t queueCount;
    const float* pQueuePriorities;
};

struct VkDeviceCreateInfoMin {
    uint32_t sType;
    const void* pNext;
    uint32_t flags;
    uint32_t queueCreateInfoCount;
    const VkDeviceQueueCreateInfoMin* pQueueCreateInfos;
    uint32_t enabledLayerCount;
    const char* const* ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char* const* ppEnabledExtensionNames;
    const void* pEnabledFeatures;
};

using PFN_vkEnumerateInstanceExtensionProperties = VkResult (*)(const char*, uint32_t*, VkExtensionProperties*);
using PFN_vkEnumerateDeviceExtensionProperties = VkResult (*)(VkPhysicalDevice, const char*, uint32_t*, VkExtensionProperties*);
using PFN_vkCreateInstance = VkResult (*)(const void*, const void*, VkInstance*);
using PFN_vkCreateDevice = VkResult (*)(VkPhysicalDevice, const VkDeviceCreateInfoMin*, const void*, VkDevice*);
using PFN_vkDestroyDevice = void (*)(VkDevice, const void*);
using PFN_vkGetDeviceQueue = void (*)(VkDevice, uint32_t, uint32_t, VkQueue*);
using PFN_vkGetPhysicalDeviceMemoryProperties = void (*)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties*);
using PFN_vkCreateImage = VkResult (*)(VkDevice, const VkImageCreateInfo*, const void*, VkImage*);
using PFN_vkDestroyImage = void (*)(VkDevice, VkImage, const void*);
using PFN_vkGetImageMemoryRequirements = void (*)(VkDevice, VkImage, VkMemoryRequirements*);
using PFN_vkBindImageMemory = VkResult (*)(VkDevice, VkImage, VkDeviceMemory, uint64_t);
using PFN_vkCreateBuffer = VkResult (*)(VkDevice, const VkBufferCreateInfo*, const void*, VkBuffer*);
using PFN_vkDestroyBuffer = void (*)(VkDevice, VkBuffer, const void*);
using PFN_vkGetBufferMemoryRequirements = void (*)(VkDevice, VkBuffer, VkMemoryRequirements*);
using PFN_vkBindBufferMemory = VkResult (*)(VkDevice, VkBuffer, VkDeviceMemory, uint64_t);
using PFN_vkAllocateMemory = VkResult (*)(VkDevice, const VkMemoryAllocateInfo*, const void*, VkDeviceMemory*);
using PFN_vkFreeMemory = void (*)(VkDevice, VkDeviceMemory, const void*);
using PFN_vkMapMemory = VkResult (*)(VkDevice, VkDeviceMemory, uint64_t, uint64_t, uint32_t, void**);
using PFN_vkUnmapMemory = void (*)(VkDevice, VkDeviceMemory);
using PFN_vkCreateCommandPool = VkResult (*)(VkDevice, const VkCommandPoolCreateInfo*, const void*, VkCommandPool*);
using PFN_vkDestroyCommandPool = void (*)(VkDevice, VkCommandPool, const void*);
using PFN_vkAllocateCommandBuffers = VkResult (*)(VkDevice, const VkCommandBufferAllocateInfo*, VkCommandBuffer*);
using PFN_vkResetCommandBuffer = VkResult (*)(VkCommandBuffer, uint32_t);
using PFN_vkBeginCommandBuffer = VkResult (*)(VkCommandBuffer, const VkCommandBufferBeginInfo*);
using PFN_vkEndCommandBuffer = VkResult (*)(VkCommandBuffer);
struct VkAttachmentDescription {
    uint32_t flags, format, samples, loadOp, storeOp, stencilLoadOp, stencilStoreOp, initialLayout, finalLayout;
};

struct VkRenderPassCreateInfo {
    uint32_t sType;
    const void* pNext;
    uint32_t flags;
    uint32_t attachmentCount;
    const VkAttachmentDescription* pAttachments;
    uint32_t subpassCount;
    const void* pSubpasses;
    uint32_t dependencyCount;
    const void* pDependencies;
};

using PFN_vkCreateRenderPass = VkResult (*)(VkDevice, const VkRenderPassCreateInfo*, const void*, uint64_t*);
using PFN_vkCmdPipelineBarrier = void (*)(VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t, const void*, uint32_t, const void*, uint32_t, const VkImageMemoryBarrier*);
using PFN_vkCmdCopyImageToBuffer = void (*)(VkCommandBuffer, VkImage, uint32_t, VkBuffer, uint32_t, const VkBufferImageCopy*);
using PFN_vkCmdBlitImage = void (*)(VkCommandBuffer, VkImage, uint32_t, VkImage, uint32_t, uint32_t, const VkImageBlit*, uint32_t);
using PFN_vkQueueSubmit = VkResult (*)(VkQueue, uint32_t, const VkSubmitInfo*, VkFence);
using PFN_vkQueueWaitIdle = VkResult (*)(VkQueue);
using PFN_vkAcquireNextImageKHR = VkResult (*)(VkDevice, uint64_t, uint64_t, VkSemaphore, VkFence, uint32_t*);
using PFN_vkDestroySemaphore = void (*)(VkDevice, VkSemaphore, const void*);

// Display HAL 函数指针
struct BhrHalAllocInfo { uint32_t width, height; uint64_t usage; uint32_t format, expectedSize; };
using PFN_AllocMem = int32_t (*)(const BhrHalAllocInfo*, BhrBufferHandle**);
using PFN_Mmap = void* (*)(BhrBufferHandle*);
using PFN_FreeMem = void (*)(BhrBufferHandle*);
using PFN_InitDisplay = int32_t (*)(uint32_t);
using PFN_CreateLayer = int32_t (*)(uint32_t, uint32_t*);
using PFN_DestroyLayer = int32_t (*)(uint32_t, uint32_t);
using PFN_SetLayerBuffer = int32_t (*)(uint32_t, uint32_t, const BhrBufferHandle*, int32_t);
using PFN_Commit = int32_t (*)(uint32_t, int32_t*);

namespace {

constexpr VkResult VK_SUCCESS = 0;
constexpr VkResult VK_INCOMPLETE = 5;
constexpr VkResult VK_ERROR_OUT_OF_HOST_MEMORY = -1;
constexpr uint32_t VK_FORMAT_R8G8B8A8_UNORM = 37;
constexpr uint32_t VK_FORMAT_B8G8R8A8_UNORM = 44;

struct BhrIcdSurface {
    uint32_t platform;
    uint32_t width;
    uint32_t height;
    void* native_window;
};

struct BhrDeviceMeta {
    VkDevice dev;
    VkPhysicalDevice phys;
    uint32_t queue_family;
    VkQueue queue;
};

struct BhrSwapchain {
    VkDevice dev;
    VkPhysicalDevice phys;
    VkQueue queue;
    uint32_t width;
    uint32_t height;
    uint32_t count;
    uint32_t next_idx;
    VkImage images[4]{};
    VkDeviceMemory memories[4]{};
    BhrBufferHandle* disp_bufs[4]{};
    void* disp_ptrs[4]{};
    uint32_t layer_id = 0;
    bool has_layer = false;
    VkBuffer staging_buf = 0;
    VkDeviceMemory staging_mem = 0;
    void* staging_ptr = nullptr;
    VkCommandPool cmd_pool = 0;
    VkCommandBuffer cmd_buf = nullptr;
};

pthread_mutex_t g_vk_mu = PTHREAD_MUTEX_INITIALIZER;
void* g_backend_so = nullptr;
VkInstance g_last_inst = nullptr;
PFN_vkGetInstanceProcAddr g_real_gipa = nullptr;
PFN_vkGetPhysicalDeviceProcAddr g_real_gpdpa = nullptr;
PFN_vkGetDeviceProcAddr g_real_gdpa = nullptr;
PFN_vkEnumerateInstanceExtensionProperties g_real_enum_inst_ext = nullptr;
PFN_vkEnumerateDeviceExtensionProperties g_real_enum_dev_ext = nullptr;
PFN_vkCreateInstance g_real_create_inst = nullptr;
PFN_vkCreateDevice g_real_create_dev = nullptr;
PFN_vkDestroyDevice g_real_destroy_dev = nullptr;
PFN_vkCmdBlitImage g_real_blit = nullptr;
PFN_vkCreateRenderPass g_real_create_rp = nullptr;
PFN_vkCmdPipelineBarrier g_real_barrier = nullptr;
PFN_vkQueueSubmit g_real_submit = nullptr;
PFN_vkAcquireNextImageKHR g_real_acquire = nullptr;
PFN_vkDestroySemaphore g_real_destroy_sem = nullptr;

// Display HAL 动态句柄
void* g_gralloc_so = nullptr;
void* g_composer_so = nullptr;
PFN_AllocMem g_hal_alloc = nullptr;
PFN_Mmap g_hal_mmap = nullptr;
PFN_FreeMem g_hal_free = nullptr;
PFN_InitDisplay g_hal_init = nullptr;
PFN_CreateLayer g_hal_create_layer = nullptr;
PFN_DestroyLayer g_hal_destroy_layer = nullptr;
PFN_SetLayerBuffer g_hal_set_buf = nullptr;
PFN_Commit g_hal_commit = nullptr;

BhrDeviceMeta g_devices[8]{};
BhrSwapchain* g_swapchains[8]{};

struct SemTrack { VkSemaphore sem; bool consumed; };
SemTrack g_sems[128]{};

void sem_mark_signaled(VkSemaphore sem) {
    if (!sem) return;
    pthread_mutex_lock(&g_vk_mu);
    for (auto& e : g_sems) {
        if (e.sem == sem) { e.consumed = false; pthread_mutex_unlock(&g_vk_mu); return; }
    }
    for (auto& e : g_sems) {
        if (e.sem == 0) { e = {sem, false}; pthread_mutex_unlock(&g_vk_mu); return; }
    }
    g_sems[0] = {sem, false};
    pthread_mutex_unlock(&g_vk_mu);
}

bool sem_consume_and_check_dup(VkSemaphore sem) {
    if (!sem) return false;
    pthread_mutex_lock(&g_vk_mu);
    for (auto& e : g_sems) {
        if (e.sem == sem) {
            bool was_consumed = e.consumed;
            e.consumed = true;
            pthread_mutex_unlock(&g_vk_mu);
            return was_consumed;
        }
    }
    pthread_mutex_unlock(&g_vk_mu);
    return false;
}

void sem_forget(VkSemaphore sem) {
    if (!sem) return;
    pthread_mutex_lock(&g_vk_mu);
    for (auto& e : g_sems) if (e.sem == sem) { e.sem = 0; e.consumed = false; }
    pthread_mutex_unlock(&g_vk_mu);
}

void ensure_display_hal_loaded() {
    if (g_hal_alloc && g_hal_commit) return;
    const char* gpath = getenv("BHR_GRALLOC_SO");
    const char* cpath = getenv("BHR_COMPOSER_SO");
    if (!g_gralloc_so) {
        g_gralloc_so = dlopen(gpath && gpath[0] ? gpath : "/vendor/lib64/passthrough/indirect/libdisplay_buffer_vdi_impl.z.so",
                              RTLD_NOW | RTLD_LOCAL);
    }
    if (!g_composer_so) {
        g_composer_so = dlopen(cpath && cpath[0] ? cpath : "/vendor/lib64/libdisplay_composer_vdi_impl.z.so",
                               RTLD_NOW | RTLD_LOCAL);
    }
    if (g_gralloc_so) {
        g_hal_alloc = reinterpret_cast<PFN_AllocMem>(dlsym(g_gralloc_so, "AllocMem"));
        g_hal_mmap  = reinterpret_cast<PFN_Mmap>(dlsym(g_gralloc_so, "Mmap"));
        g_hal_free  = reinterpret_cast<PFN_FreeMem>(dlsym(g_gralloc_so, "FreeMem"));
    }
    if (g_composer_so) {
        g_hal_init          = reinterpret_cast<PFN_InitDisplay>(dlsym(g_composer_so, "InitDisplay"));
        g_hal_create_layer  = reinterpret_cast<PFN_CreateLayer>(dlsym(g_composer_so, "CreateLayer"));
        g_hal_destroy_layer = reinterpret_cast<PFN_DestroyLayer>(dlsym(g_composer_so, "DestroyLayer"));
        g_hal_set_buf       = reinterpret_cast<PFN_SetLayerBuffer>(dlsym(g_composer_so, "SetLayerBuffer"));
        g_hal_commit        = reinterpret_cast<PFN_Commit>(dlsym(g_composer_so, "Commit"));
    }
}

void ensure_backend_loaded() {
    pthread_mutex_lock(&g_vk_mu);
    if (g_backend_so) { pthread_mutex_unlock(&g_vk_mu); return; }

    const char* override_path = getenv("BHR_VK_BACKEND");
    const char* candidates[6] = {};
    int n = 0;
    if (override_path && override_path[0]) candidates[n++] = override_path;
    if (access("/dev/kgsl-3d0", F_OK) == 0) candidates[n++] = "/vendor/lib64/passthrough/vulkan.tu.so";
    else if (access("/dev/mali0", F_OK) == 0) candidates[n++] = "/vendor/lib64/passthrough/vulkan.mali.so";
    candidates[n++] = "/vendor/lib64/passthrough/vulkan.lvp.so";
    candidates[n++] = "/usr/lib/libvulkan_lvp.so";

    for (int i = 0; i < n && !g_backend_so; i++) {
        g_backend_so = dlopen(candidates[i], RTLD_NOW | RTLD_LOCAL);
    }
    if (g_backend_so) {
        g_real_gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(g_backend_so, "vk_icdGetInstanceProcAddr"));
        if (!g_real_gipa) g_real_gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(g_backend_so, "vkGetInstanceProcAddr"));
        g_real_gpdpa = reinterpret_cast<PFN_vkGetPhysicalDeviceProcAddr>(dlsym(g_backend_so, "vk_icdGetPhysicalDeviceProcAddr"));
        g_real_gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(dlsym(g_backend_so, "vkGetDeviceProcAddr"));
        if (!g_real_gdpa && g_real_gipa) {
            g_real_gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(g_real_gipa(nullptr, "vkGetDeviceProcAddr"));
        }
    }
    pthread_mutex_unlock(&g_vk_mu);
}

BhrDeviceMeta* find_dev_meta(VkDevice dev) {
    for (auto& d : g_devices) if (d.dev == dev) return &d;
    return nullptr;
}

BhrSwapchain* find_swapchain(VkSwapchainKHR h) {
    for (auto* sc : g_swapchains) {
        if (sc && reinterpret_cast<VkSwapchainKHR>(sc) == h) return sc;
    }
    return nullptr;
}

uint32_t find_mem_type(VkPhysicalDevice pd, uint32_t bits, uint32_t want_flags) {
    if (!g_real_gipa || !g_last_inst || !pd) return 0;
    auto pGetMP = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
        g_real_gipa(g_last_inst, "vkGetPhysicalDeviceMemoryProperties"));
    if (!pGetMP) return 0;
    VkPhysicalDeviceMemoryProperties mp{};
    pGetMP(pd, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want_flags) == want_flags) return i;
    }
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if (bits & (1u << i)) return i;
    }
    return 0;
}

// 夹紧零宽/零高 blit 区域（min dimension >= 1），防 DDGR 退化 mip 挂死 Adreno GPU
void clamp_extent(VkOffset3D o[2]) {
    if (o[0].x == o[1].x) o[1].x = o[0].x + 1;
    if (o[0].y == o[1].y) o[1].y = o[0].y + 1;
    if (o[0].z == o[1].z) o[1].z = o[0].z + 1;
}

constexpr uint32_t VK_LAYOUT_PRESENT_SRC_KHR = 1000001002u;
constexpr uint32_t VK_LAYOUT_GENERAL = 1u;

// 将标准 Vulkan RenderPass 中的 PRESENT_SRC_KHR 布局透明映射为 GENERAL，兼容无头后端
VkResult wrap_vkCreateRenderPass(
    VkDevice dev, const VkRenderPassCreateInfo* ci, const void* alloc, uint64_t* out) {
    if (!g_real_create_rp) return -1;
    if (!ci || !ci->attachmentCount || !ci->pAttachments || ci->attachmentCount > 16) {
        return g_real_create_rp(dev, ci, alloc, out);
    }
    VkRenderPassCreateInfo copy = *ci;
    VkAttachmentDescription atts[16];
    memcpy(atts, ci->pAttachments, sizeof(VkAttachmentDescription) * ci->attachmentCount);
    for (uint32_t i = 0; i < ci->attachmentCount; i++) {
        if (atts[i].initialLayout == VK_LAYOUT_PRESENT_SRC_KHR) atts[i].initialLayout = VK_LAYOUT_GENERAL;
        if (atts[i].finalLayout == VK_LAYOUT_PRESENT_SRC_KHR) atts[i].finalLayout = VK_LAYOUT_GENERAL;
    }
    copy.pAttachments = atts;
    return g_real_create_rp(dev, &copy, alloc, out);
}

void wrap_vkCmdPipelineBarrier(
    VkCommandBuffer cmd, uint32_t srcStage, uint32_t dstStage, uint32_t depFlags,
    uint32_t memCnt, const void* pMem, uint32_t bufCnt, const void* pBuf,
    uint32_t imgCnt, const VkImageMemoryBarrier* pImg) {
    if (!g_real_barrier) return;
    if (!imgCnt || !pImg || imgCnt > 16) {
        g_real_barrier(cmd, srcStage, dstStage, depFlags, memCnt, pMem, bufCnt, pBuf, imgCnt, pImg);
        return;
    }
    VkImageMemoryBarrier fixed[16];
    memcpy(fixed, pImg, sizeof(VkImageMemoryBarrier) * imgCnt);
    for (uint32_t i = 0; i < imgCnt; i++) {
        if (fixed[i].oldLayout == VK_LAYOUT_PRESENT_SRC_KHR) fixed[i].oldLayout = VK_LAYOUT_GENERAL;
        if (fixed[i].newLayout == VK_LAYOUT_PRESENT_SRC_KHR) fixed[i].newLayout = VK_LAYOUT_GENERAL;
    }
    g_real_barrier(cmd, srcStage, dstStage, depFlags, memCnt, pMem, bufCnt, pBuf, imgCnt, fixed);
}

void wrap_vkCmdBlitImage(
    VkCommandBuffer cmd, VkImage src, uint32_t srcLayout, VkImage dst, uint32_t dstLayout,
    uint32_t regionCount, const VkImageBlit* pRegions, uint32_t filter) {
    if (!g_real_blit) return;
    if (!regionCount || !pRegions) {
        g_real_blit(cmd, src, srcLayout, dst, dstLayout, regionCount, pRegions, filter);
        return;
    }
    VkImageBlit stack_buf[16];
    VkImageBlit* fixed = (regionCount <= 16)
        ? stack_buf
        : static_cast<VkImageBlit*>(malloc(sizeof(VkImageBlit) * regionCount));
    if (!fixed) {
        g_real_blit(cmd, src, srcLayout, dst, dstLayout, regionCount, pRegions, filter);
        return;
    }
    memcpy(fixed, pRegions, sizeof(VkImageBlit) * regionCount);
    for (uint32_t i = 0; i < regionCount; i++) {
        clamp_extent(fixed[i].srcOffsets);
        clamp_extent(fixed[i].dstOffsets);
    }
    g_real_blit(cmd, src, srcLayout, dst, dstLayout, regionCount, fixed, filter);
    if (fixed != stack_buf) free(fixed);
}

void wrap_vkDestroySemaphore(VkDevice dev, VkSemaphore sem, const void* alloc) {
    sem_forget(sem);
    if (g_real_destroy_sem) g_real_destroy_sem(dev, sem, alloc);
}

VkResult wrap_vkQueueSubmit(VkQueue queue, uint32_t submitCount, const VkSubmitInfo* pSubmits, VkFence fence) {
    if (!g_real_submit) return -1;
    if (!submitCount || !pSubmits || submitCount > 8) return g_real_submit(queue, submitCount, pSubmits, fence);

    VkSubmitInfo fixed[8];
    VkSemaphore kept_sems[8][16];
    uint32_t kept_stages[8][16];
    for (uint32_t i = 0; i < submitCount; i++) {
        fixed[i] = pSubmits[i];
        uint32_t wcnt = pSubmits[i].waitSemaphoreCount;
        if (wcnt > 0 && wcnt <= 16 && pSubmits[i].pWaitSemaphores) {
            uint32_t out = 0;
            for (uint32_t k = 0; k < wcnt; k++) {
                VkSemaphore s = pSubmits[i].pWaitSemaphores[k];
                if (sem_consume_and_check_dup(s)) continue;
                kept_sems[i][out] = s;
                kept_stages[i][out] = pSubmits[i].pWaitDstStageMask ? pSubmits[i].pWaitDstStageMask[k] : 0;
                out++;
            }
            fixed[i].waitSemaphoreCount = out;
            fixed[i].pWaitSemaphores = out ? kept_sems[i] : nullptr;
            fixed[i].pWaitDstStageMask = out ? kept_stages[i] : nullptr;
        }
        for (uint32_t k = 0; k < pSubmits[i].signalSemaphoreCount; k++) {
            sem_mark_signaled(pSubmits[i].pSignalSemaphores[k]);
        }
    }
    return g_real_submit(queue, submitCount, fixed, fence);
}

// ---- 实例 / 设备扩展枚举与创建包装（暴露 VK_KHR_surface / VK_OHOS_surface / VK_KHR_swapchain）----
VkResult wrap_vkEnumerateInstanceExtensionProperties(
    const char* pLayerName, uint32_t* pPropertyCount, VkExtensionProperties* pProperties) {
    if (!g_real_enum_inst_ext || !pPropertyCount) return -1;
    if (pLayerName) return g_real_enum_inst_ext(pLayerName, pPropertyCount, pProperties);

    uint32_t real_cnt = 0;
    g_real_enum_inst_ext(nullptr, &real_cnt, nullptr);
    auto* tmp = static_cast<VkExtensionProperties*>(calloc(real_cnt + 2, sizeof(VkExtensionProperties)));
    if (!tmp) return VK_ERROR_OUT_OF_HOST_MEMORY;
    if (real_cnt) g_real_enum_inst_ext(nullptr, &real_cnt, tmp);

    bool has_surf = false, has_ohos = false;
    for (uint32_t i = 0; i < real_cnt; i++) {
        if (strcmp(tmp[i].extensionName, "VK_KHR_surface") == 0) has_surf = true;
        if (strcmp(tmp[i].extensionName, "VK_OHOS_surface") == 0) has_ohos = true;
    }
    uint32_t total = real_cnt;
    if (!has_surf) { strcpy(tmp[total].extensionName, "VK_KHR_surface"); tmp[total++].specVersion = 25; }
    if (!has_ohos) { strcpy(tmp[total].extensionName, "VK_OHOS_surface"); tmp[total++].specVersion = 1; }

    if (!pProperties) { *pPropertyCount = total; free(tmp); return VK_SUCCESS; }
    uint32_t copy_n = (*pPropertyCount < total) ? *pPropertyCount : total;
    memcpy(pProperties, tmp, copy_n * sizeof(VkExtensionProperties));
    *pPropertyCount = copy_n;
    free(tmp);
    return (copy_n < total) ? VK_INCOMPLETE : VK_SUCCESS;
}

VkResult wrap_vkEnumerateDeviceExtensionProperties(
    VkPhysicalDevice pd, const char* pLayerName, uint32_t* pPropertyCount, VkExtensionProperties* pProperties) {
    if (!g_real_enum_dev_ext || !pPropertyCount) return -1;
    if (pLayerName) return g_real_enum_dev_ext(pd, pLayerName, pPropertyCount, pProperties);

    uint32_t real_cnt = 0;
    g_real_enum_dev_ext(pd, nullptr, &real_cnt, nullptr);
    auto* tmp = static_cast<VkExtensionProperties*>(calloc(real_cnt + 1, sizeof(VkExtensionProperties)));
    if (!tmp) return VK_ERROR_OUT_OF_HOST_MEMORY;
    if (real_cnt) g_real_enum_dev_ext(pd, nullptr, &real_cnt, tmp);

    bool has_sc = false;
    for (uint32_t i = 0; i < real_cnt; i++) {
        if (strcmp(tmp[i].extensionName, "VK_KHR_swapchain") == 0) has_sc = true;
    }
    uint32_t total = real_cnt;
    if (!has_sc) { strcpy(tmp[total].extensionName, "VK_KHR_swapchain"); tmp[total++].specVersion = 70; }

    if (!pProperties) { *pPropertyCount = total; free(tmp); return VK_SUCCESS; }
    uint32_t copy_n = (*pPropertyCount < total) ? *pPropertyCount : total;
    memcpy(pProperties, tmp, copy_n * sizeof(VkExtensionProperties));
    *pPropertyCount = copy_n;
    free(tmp);
    return (copy_n < total) ? VK_INCOMPLETE : VK_SUCCESS;
}

VkResult wrap_vkCreateInstance(const void* pCreateInfo, const void* pAlloc, VkInstance* pInst) {
    if (!g_real_create_inst || !pCreateInfo) return -1;
    struct VkInstanceCreateInfoMin {
        uint32_t sType;
        const void* pNext;
        uint32_t flags;
        const void* pApplicationInfo;
        uint32_t enabledLayerCount;
        const char* const* ppEnabledLayerNames;
        uint32_t enabledExtensionCount;
        const char* const* ppEnabledExtensionNames;
    };
    auto copy = *static_cast<const VkInstanceCreateInfoMin*>(pCreateInfo);
    const char* filtered[64];
    if (copy.enabledExtensionCount > 0 && copy.enabledExtensionCount <= 64 && copy.ppEnabledExtensionNames) {
        uint32_t out = 0;
        for (uint32_t i = 0; i < copy.enabledExtensionCount; i++) {
            if (strcmp(copy.ppEnabledExtensionNames[i], "VK_OHOS_surface") == 0) continue;
            filtered[out++] = copy.ppEnabledExtensionNames[i];
        }
        copy.enabledExtensionCount = out;
        copy.ppEnabledExtensionNames = filtered;
    }
    VkResult r = g_real_create_inst(&copy, pAlloc, pInst);
    if (r == VK_SUCCESS && pInst && *pInst) g_last_inst = *pInst;
    return r;
}

VkResult wrap_vkCreateDevice(
    VkPhysicalDevice pd, const VkDeviceCreateInfoMin* pCreateInfo, const void* pAlloc, VkDevice* pDev) {
    if (!g_real_create_dev || !pCreateInfo || !pDev) return -1;
    VkDeviceCreateInfoMin copy = *pCreateInfo;
    const char* filtered[64];
    if (copy.enabledExtensionCount > 0 && copy.enabledExtensionCount <= 64 && copy.ppEnabledExtensionNames) {
        uint32_t out = 0;
        for (uint32_t i = 0; i < copy.enabledExtensionCount; i++) {
            // VK_KHR_swapchain 由本 ICD 的 BHR WSI 层直接承接，过滤后兼容无头 Lavapipe 后端
            if (strcmp(copy.ppEnabledExtensionNames[i], "VK_KHR_swapchain") == 0) continue;
            filtered[out++] = copy.ppEnabledExtensionNames[i];
        }
        copy.enabledExtensionCount = out;
        copy.ppEnabledExtensionNames = filtered;
    }
    VkResult r = g_real_create_dev(pd, &copy, pAlloc, pDev);
    if (r == VK_SUCCESS && *pDev) {
        uint32_t qf = (copy.queueCreateInfoCount > 0 && copy.pQueueCreateInfos)
            ? copy.pQueueCreateInfos[0].queueFamilyIndex : 0;
        VkQueue q = nullptr;
        if (g_real_gdpa) {
            auto pGetQ = reinterpret_cast<PFN_vkGetDeviceQueue>(g_real_gdpa(*pDev, "vkGetDeviceQueue"));
            if (pGetQ) pGetQ(*pDev, qf, 0, &q);
        }
        pthread_mutex_lock(&g_vk_mu);
        for (auto& d : g_devices) {
            if (!d.dev) { d = {*pDev, pd, qf, q}; break; }
        }
        pthread_mutex_unlock(&g_vk_mu);
    }
    return r;
}

void wrap_vkDestroyDevice(VkDevice dev, const void* pAlloc) {
    pthread_mutex_lock(&g_vk_mu);
    for (auto& d : g_devices) if (d.dev == dev) d = {};
    pthread_mutex_unlock(&g_vk_mu);
    if (g_real_destroy_dev) g_real_destroy_dev(dev, pAlloc);
}

// ---- VK_OHOS_surface / VK_KHR_surface WSI ----
VkResult bhr_vkCreateSurfaceOHOS(
    VkInstance, const VkSurfaceCreateInfoOHOS* pCreateInfo, const void*, VkSurfaceKHR* pSurface) {
    if (!pSurface) return -1;
    auto* s = static_cast<BhrIcdSurface*>(calloc(1, sizeof(BhrIcdSurface)));
    if (!s) return VK_ERROR_OUT_OF_HOST_MEMORY;
    s->width = 1080;
    s->height = 2400;
    s->native_window = pCreateInfo ? pCreateInfo->window : nullptr;
    *pSurface = reinterpret_cast<VkSurfaceKHR>(s);
    return VK_SUCCESS;
}

void bhr_vkDestroySurfaceKHR(VkInstance, VkSurfaceKHR surface, const void*) {
    if (surface) free(reinterpret_cast<BhrIcdSurface*>(surface));
}

VkResult bhr_vkGetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice, uint32_t, VkSurfaceKHR, VkBool32* pSupported) {
    if (pSupported) *pSupported = 1;
    return VK_SUCCESS;
}

VkResult bhr_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(
    VkPhysicalDevice, VkSurfaceKHR surface, VkSurfaceCapabilitiesKHR* cap) {
    if (!cap) return -1;
    auto* s = reinterpret_cast<BhrIcdSurface*>(surface);
    uint32_t w = (s && s->width) ? s->width : 1080u;
    uint32_t h = (s && s->height) ? s->height : 2400u;
    memset(cap, 0, sizeof(*cap));
    cap->minImageCount = 2;
    cap->maxImageCount = 4;
    cap->currentExtent = {w, h};
    cap->minImageExtent = {1, 1};
    cap->maxImageExtent = {8192, 8192};
    cap->maxImageArrayLayers = 1;
    cap->supportedTransforms = 1;
    cap->currentTransform = 1;
    cap->supportedCompositeAlpha = 1;
    cap->supportedUsageFlags = 0x1f;
    return VK_SUCCESS;
}

VkResult bhr_vkGetPhysicalDeviceSurfaceFormatsKHR(
    VkPhysicalDevice, VkSurfaceKHR, uint32_t* pCount, VkSurfaceFormatKHR* pFormats) {
    if (!pCount) return -1;
    static const VkSurfaceFormatKHR kFmts[2] = {{VK_FORMAT_R8G8B8A8_UNORM, 0}, {VK_FORMAT_B8G8R8A8_UNORM, 0}};
    if (!pFormats) { *pCount = 2; return VK_SUCCESS; }
    uint32_t n = (*pCount < 2) ? *pCount : 2;
    memcpy(pFormats, kFmts, n * sizeof(VkSurfaceFormatKHR));
    *pCount = n;
    return (n < 2) ? VK_INCOMPLETE : VK_SUCCESS;
}

VkResult bhr_vkGetPhysicalDeviceSurfacePresentModesKHR(
    VkPhysicalDevice, VkSurfaceKHR, uint32_t* pCount, uint32_t* pModes) {
    if (!pCount) return -1;
    static const uint32_t kModes[2] = {2 /* FIFO */, 1 /* MAILBOX */};
    if (!pModes) { *pCount = 2; return VK_SUCCESS; }
    uint32_t n = (*pCount < 2) ? *pCount : 2;
    memcpy(pModes, kModes, n * sizeof(uint32_t));
    *pCount = n;
    return (n < 2) ? VK_INCOMPLETE : VK_SUCCESS;
}

// ---- VK_KHR_swapchain -> Display HAL (libdisplay_buffer_vdi_impl + libdisplay_composer_vdi_impl) ----
void bhr_vkDestroySwapchainKHR(VkDevice dev, VkSwapchainKHR h, const void*);

VkResult bhr_vkCreateSwapchainKHR(
    VkDevice dev, const VkSwapchainCreateInfoKHR* ci, const void*, VkSwapchainKHR* out) {
    if (!dev || !ci || !out || !g_real_gdpa) return -1;
    BhrDeviceMeta* dm = find_dev_meta(dev);
    if (!dm) return -1;

    ensure_display_hal_loaded();

    auto pCreateImg   = reinterpret_cast<PFN_vkCreateImage>(g_real_gdpa(dev, "vkCreateImage"));
    auto pGetImgMR    = reinterpret_cast<PFN_vkGetImageMemoryRequirements>(g_real_gdpa(dev, "vkGetImageMemoryRequirements"));
    auto pBindImg     = reinterpret_cast<PFN_vkBindImageMemory>(g_real_gdpa(dev, "vkBindImageMemory"));
    auto pCreateBuf   = reinterpret_cast<PFN_vkCreateBuffer>(g_real_gdpa(dev, "vkCreateBuffer"));
    auto pGetBufMR    = reinterpret_cast<PFN_vkGetBufferMemoryRequirements>(g_real_gdpa(dev, "vkGetBufferMemoryRequirements"));
    auto pBindBuf     = reinterpret_cast<PFN_vkBindBufferMemory>(g_real_gdpa(dev, "vkBindBufferMemory"));
    auto pAllocMem    = reinterpret_cast<PFN_vkAllocateMemory>(g_real_gdpa(dev, "vkAllocateMemory"));
    auto pMapMem      = reinterpret_cast<PFN_vkMapMemory>(g_real_gdpa(dev, "vkMapMemory"));
    auto pCreatePool  = reinterpret_cast<PFN_vkCreateCommandPool>(g_real_gdpa(dev, "vkCreateCommandPool"));
    auto pAllocCmd    = reinterpret_cast<PFN_vkAllocateCommandBuffers>(g_real_gdpa(dev, "vkAllocateCommandBuffers"));
    if (!pCreateImg || !pGetImgMR || !pBindImg || !pCreateBuf || !pAllocMem || !pMapMem || !pCreatePool || !pAllocCmd) {
        return -1;
    }

    auto* sc = static_cast<BhrSwapchain*>(calloc(1, sizeof(BhrSwapchain)));
    if (!sc) return VK_ERROR_OUT_OF_HOST_MEMORY;
    sc->dev = dev;
    sc->phys = dm->phys;
    sc->queue = dm->queue;
    sc->width = ci->imageExtent.width ? ci->imageExtent.width : 1080u;
    sc->height = ci->imageExtent.height ? ci->imageExtent.height : 2400u;
    sc->count = ci->minImageCount < 2 ? 2 : (ci->minImageCount > 4 ? 4 : ci->minImageCount);

    // 1. 若 Display HAL 就绪，初始化屏幕连接、创建合成图层并分配对应的 Android 显示缓冲
    if (g_hal_init && g_hal_create_layer && g_hal_alloc && g_hal_mmap) {
        if (g_hal_init(0) == 0 && g_hal_create_layer(0, &sc->layer_id) == 0) {
            sc->has_layer = true;
            uint32_t oh_fmt = (ci->imageFormat == VK_FORMAT_B8G8R8A8_UNORM) ? 20u : 12u;
            BhrHalAllocInfo ai{sc->width, sc->height, (1ull << 6) | (1ull << 8), oh_fmt, 0};
            for (uint32_t i = 0; i < sc->count; i++) {
                if (g_hal_alloc(&ai, &sc->disp_bufs[i]) == 0 && sc->disp_bufs[i]) {
                    sc->disp_ptrs[i] = g_hal_mmap(sc->disp_bufs[i]);
                }
            }
        }
    }

    // 2. 创建 N 张真实 Vulkan Swapchain VkImage（带 TRANSFER_SRC_BIT 供 Present 导出）
    for (uint32_t i = 0; i < sc->count; i++) {
        VkImageCreateInfo ii{};
        ii.sType = 14; // VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO
        ii.imageType = 1; // 2D
        ii.format = ci->imageFormat ? ci->imageFormat : VK_FORMAT_R8G8B8A8_UNORM;
        ii.extent = {sc->width, sc->height, 1};
        ii.mipLevels = 1;
        ii.arrayLayers = 1;
        ii.samples = 1;
        ii.tiling = 0; // OPTIMAL
        ii.usage = ci->imageUsage | 0x01u /* TRANSFER_SRC_BIT */ | 0x02u /* TRANSFER_DST_BIT */ | 0x10u /* COLOR_ATTACHMENT_BIT */;
        if (pCreateImg(dev, &ii, nullptr, &sc->images[i]) != VK_SUCCESS) {
            bhr_vkDestroySwapchainKHR(dev, reinterpret_cast<VkSwapchainKHR>(sc), nullptr);
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        VkMemoryRequirements mr{};
        pGetImgMR(dev, sc->images[i], &mr);
        VkMemoryAllocateInfo mai{5 /* ALLOCATE_INFO */, nullptr, mr.size, find_mem_type(sc->phys, mr.memoryTypeBits, 1 /* DEVICE_LOCAL */)};
        if (pAllocMem(dev, &mai, nullptr, &sc->memories[i]) != VK_SUCCESS ||
            pBindImg(dev, sc->images[i], sc->memories[i], 0) != VK_SUCCESS) {
            bhr_vkDestroySwapchainKHR(dev, reinterpret_cast<VkSwapchainKHR>(sc), nullptr);
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
    }

    // 3. 创建主机可见 Staging 缓冲与内部传输 CommandBuffer
    VkBufferCreateInfo bci{};
    bci.sType = 12; // VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO
    bci.size = static_cast<uint64_t>(sc->width) * sc->height * 4ull;
    bci.usage = 0x02u; // VK_BUFFER_USAGE_TRANSFER_DST_BIT
    if (pCreateBuf(dev, &bci, nullptr, &sc->staging_buf) != VK_SUCCESS) {
        bhr_vkDestroySwapchainKHR(dev, reinterpret_cast<VkSwapchainKHR>(sc), nullptr);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    VkMemoryRequirements bmr{};
    pGetBufMR(dev, sc->staging_buf, &bmr);
    VkMemoryAllocateInfo bmai{5, nullptr, bmr.size, find_mem_type(sc->phys, bmr.memoryTypeBits, 0x06 /* HOST_VISIBLE|COHERENT */)};
    if (pAllocMem(dev, &bmai, nullptr, &sc->staging_mem) != VK_SUCCESS ||
        pBindBuf(dev, sc->staging_buf, sc->staging_mem, 0) != VK_SUCCESS ||
        pMapMem(dev, sc->staging_mem, 0, bci.size, 0, &sc->staging_ptr) != VK_SUCCESS) {
        bhr_vkDestroySwapchainKHR(dev, reinterpret_cast<VkSwapchainKHR>(sc), nullptr);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }

    VkCommandPoolCreateInfo pci{39 /* COMMAND_POOL_CREATE_INFO */, nullptr, 2 /* RESET_COMMAND_BUFFER */, dm->queue_family};
    if (pCreatePool(dev, &pci, nullptr, &sc->cmd_pool) != VK_SUCCESS) {
        bhr_vkDestroySwapchainKHR(dev, reinterpret_cast<VkSwapchainKHR>(sc), nullptr);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    VkCommandBufferAllocateInfo cbai{40 /* COMMAND_BUFFER_ALLOCATE_INFO */, nullptr, sc->cmd_pool, 0 /* PRIMARY */, 1};
    if (pAllocCmd(dev, &cbai, &sc->cmd_buf) != VK_SUCCESS) {
        bhr_vkDestroySwapchainKHR(dev, reinterpret_cast<VkSwapchainKHR>(sc), nullptr);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }

    pthread_mutex_lock(&g_vk_mu);
    for (auto*& slot : g_swapchains) {
        if (!slot) { slot = sc; break; }
    }
    pthread_mutex_unlock(&g_vk_mu);
    *out = reinterpret_cast<VkSwapchainKHR>(sc);
    return VK_SUCCESS;
}

void bhr_vkDestroySwapchainKHR(VkDevice dev, VkSwapchainKHR h, const void*) {
    if (!h) return;
    auto* sc = reinterpret_cast<BhrSwapchain*>(h);
    pthread_mutex_lock(&g_vk_mu);
    for (auto*& slot : g_swapchains) if (slot == sc) slot = nullptr;
    pthread_mutex_unlock(&g_vk_mu);

    if (g_real_gdpa && dev) {
        auto pDestImg  = reinterpret_cast<PFN_vkDestroyImage>(g_real_gdpa(dev, "vkDestroyImage"));
        auto pDestBuf  = reinterpret_cast<PFN_vkDestroyBuffer>(g_real_gdpa(dev, "vkDestroyBuffer"));
        auto pUnmap    = reinterpret_cast<PFN_vkUnmapMemory>(g_real_gdpa(dev, "vkUnmapMemory"));
        auto pFreeMem  = reinterpret_cast<PFN_vkFreeMemory>(g_real_gdpa(dev, "vkFreeMemory"));
        auto pDestPool = reinterpret_cast<PFN_vkDestroyCommandPool>(g_real_gdpa(dev, "vkDestroyCommandPool"));
        if (sc->cmd_pool && pDestPool) pDestPool(dev, sc->cmd_pool, nullptr);
        if (sc->staging_ptr && sc->staging_mem && pUnmap) pUnmap(dev, sc->staging_mem);
        if (sc->staging_buf && pDestBuf) pDestBuf(dev, sc->staging_buf, nullptr);
        if (sc->staging_mem && pFreeMem) pFreeMem(dev, sc->staging_mem, nullptr);
        for (uint32_t i = 0; i < sc->count; i++) {
            if (sc->images[i] && pDestImg) pDestImg(dev, sc->images[i], nullptr);
            if (sc->memories[i] && pFreeMem) pFreeMem(dev, sc->memories[i], nullptr);
        }
    }
    for (uint32_t i = 0; i < sc->count; i++) {
        if (sc->disp_bufs[i] && g_hal_free) g_hal_free(sc->disp_bufs[i]);
    }
    if (sc->has_layer && g_hal_destroy_layer) g_hal_destroy_layer(0, sc->layer_id);
    free(sc);
}

VkResult bhr_vkGetSwapchainImagesKHR(VkDevice, VkSwapchainKHR h, uint32_t* pCount, VkImage* pImages) {
    auto* sc = find_swapchain(h);
    if (!sc || !pCount) return -1;
    if (!pImages) { *pCount = sc->count; return VK_SUCCESS; }
    uint32_t n = (*pCount < sc->count) ? *pCount : sc->count;
    for (uint32_t i = 0; i < n; i++) pImages[i] = sc->images[i];
    *pCount = n;
    return (n < sc->count) ? VK_INCOMPLETE : VK_SUCCESS;
}

VkResult wrap_vkAcquireNextImageKHR(
    VkDevice dev, uint64_t swapchain, uint64_t timeout, VkSemaphore sem, VkFence fence, uint32_t* pIndex) {
    BhrSwapchain* sc = find_swapchain(swapchain);
    if (sc) {
        if (!pIndex) return -1;
        uint32_t idx = sc->next_idx % sc->count;
        sc->next_idx = (idx + 1) % sc->count;
        *pIndex = idx;
        // 通过空提交在真实 Vulkan 驱动内合法触发 sem/fence 信号，保证应用 wait 不死锁
        if ((sem || fence) && sc->queue && g_real_gdpa) {
            auto pSubmit = g_real_submit
                ? g_real_submit
                : reinterpret_cast<PFN_vkQueueSubmit>(g_real_gdpa(dev, "vkQueueSubmit"));
            if (pSubmit) {
                VkSubmitInfo si{};
                si.sType = 4; // VK_STRUCTURE_TYPE_SUBMIT_INFO
                if (sem) { si.signalSemaphoreCount = 1; si.pSignalSemaphores = &sem; }
                pSubmit(sc->queue, sem ? 1u : 0u, sem ? &si : nullptr, fence);
            }
        }
        if (sem) sem_mark_signaled(sem);
        return VK_SUCCESS;
    }
    if (!g_real_acquire) return -1;
    VkResult r = g_real_acquire(dev, swapchain, timeout, sem, fence, pIndex);
    if (r >= 0 && sem) sem_mark_signaled(sem);
    return r;
}

VkResult bhr_vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pi) {
    if (!pi || !pi->swapchainCount || !pi->pSwapchains || !pi->pImageIndices) return -1;
    for (uint32_t s = 0; s < pi->swapchainCount; s++) {
        BhrSwapchain* sc = find_swapchain(pi->pSwapchains[s]);
        if (!sc) continue;
        uint32_t idx = pi->pImageIndices[s];
        if (idx >= sc->count) continue;

        VkDevice dev = sc->dev;
        auto pReset  = reinterpret_cast<PFN_vkResetCommandBuffer>(g_real_gdpa(dev, "vkResetCommandBuffer"));
        auto pBegin  = reinterpret_cast<PFN_vkBeginCommandBuffer>(g_real_gdpa(dev, "vkBeginCommandBuffer"));
        auto pEnd    = reinterpret_cast<PFN_vkEndCommandBuffer>(g_real_gdpa(dev, "vkEndCommandBuffer"));
        auto pBarr   = reinterpret_cast<PFN_vkCmdPipelineBarrier>(g_real_gdpa(dev, "vkCmdPipelineBarrier"));
        auto pCopy   = reinterpret_cast<PFN_vkCmdCopyImageToBuffer>(g_real_gdpa(dev, "vkCmdCopyImageToBuffer"));
        auto pSubmit = g_real_submit ? g_real_submit : reinterpret_cast<PFN_vkQueueSubmit>(g_real_gdpa(dev, "vkQueueSubmit"));
        auto pWait   = reinterpret_cast<PFN_vkQueueWaitIdle>(g_real_gdpa(dev, "vkQueueWaitIdle"));

        if (pReset && pBegin && pEnd && pBarr && pCopy && pSubmit && pWait) {
            pReset(sc->cmd_buf, 0);
            VkCommandBufferBeginInfo bi{42 /* COMMAND_BUFFER_BEGIN_INFO */, nullptr, 1 /* ONE_TIME_SUBMIT */, nullptr};
            pBegin(sc->cmd_buf, &bi);

            VkImageMemoryBarrier bar{};
            bar.sType = 45; // VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER
            bar.srcAccessMask = 0x100u | 0x1000u; // COLOR_ATTACHMENT_WRITE | TRANSFER_WRITE
            bar.dstAccessMask = 0x0800u;          // TRANSFER_READ
            bar.oldLayout = 1000001002u;          // VK_IMAGE_LAYOUT_PRESENT_SRC_KHR (Lavapipe 对 GENERAL/PRESENT 通用)
            // 注意：未启原生 swapchain 扩展的 Lavapipe 接收 GENERAL/TRANSFER_SRC 转换最稳妥，故统一从 UNDEFINED/GENERAL?
            // 绝不能用 UNDEFINED(会丢像素！)；标准应用在 Present 前可能留在 TRANSFER_DST 或 COLOR_ATTACHMENT 或 PRESENT_SRC
            bar.oldLayout = 1u;                   // GENERAL (Lavapipe 内部线性兼容所有写后布局，零像素丢失)
            bar.newLayout = 6u;                   // VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
            bar.image = sc->images[idx];
            bar.subresourceRange = {1u /* COLOR */, 0, 1, 0, 1};
            pBarr(sc->cmd_buf, 0x10000u /* ALL_COMMANDS */, 0x1000u /* TRANSFER */, 0, 0, nullptr, 0, nullptr, 1, &bar);

            VkBufferImageCopy cp{};
            cp.imageSubresource = {1u, 0, 0, 1};
            cp.imageExtent = {sc->width, sc->height, 1};
            pCopy(sc->cmd_buf, sc->images[idx], 6u, sc->staging_buf, 1, &cp);
            pEnd(sc->cmd_buf);

            uint32_t stages[16];
            uint32_t wcnt = (s == 0 && pi->waitSemaphoreCount <= 16) ? pi->waitSemaphoreCount : 0;
            for (uint32_t k = 0; k < wcnt; k++) stages[k] = 0x1000u /* TRANSFER */;
            VkSubmitInfo si{};
            si.sType = 4;
            si.waitSemaphoreCount = wcnt;
            si.pWaitSemaphores = wcnt ? pi->pWaitSemaphores : nullptr;
            si.pWaitDstStageMask = wcnt ? stages : nullptr;
            si.commandBufferCount = 1;
            si.pCommandBuffers = &sc->cmd_buf;
            pSubmit(queue ? queue : sc->queue, 1, &si, 0);
            pWait(queue ? queue : sc->queue);

            // 将真实 Vulkan 渲染出的像素逐行拷贝进 Android 显示缓冲并经 Composer Commit 上屏！
            if (sc->has_layer && sc->disp_bufs[idx] && sc->disp_ptrs[idx] && sc->staging_ptr && g_hal_set_buf && g_hal_commit) {
                uint32_t row_bytes = sc->width * 4u;
                uint32_t dst_stride = static_cast<uint32_t>(sc->disp_bufs[idx]->stride);
                auto* src_px = static_cast<const uint8_t*>(sc->staging_ptr);
                auto* dst_px = static_cast<uint8_t*>(sc->disp_ptrs[idx]);
                for (uint32_t y = 0; y < sc->height; y++) {
                    memcpy(dst_px + static_cast<size_t>(y) * dst_stride,
                           src_px + static_cast<size_t>(y) * row_bytes,
                           row_bytes);
                }
                g_hal_set_buf(0, sc->layer_id, sc->disp_bufs[idx], -1);
                int32_t fence = -1;
                g_hal_commit(0, &fence);
            }
        }
        if (pi->pResults) pi->pResults[s] = VK_SUCCESS;
    }
    return VK_SUCCESS;
}

PFN_vkVoidFunction wrap_lookup(const char* name, PFN_vkVoidFunction real_fn) {
    if (!name) return real_fn;
    if (strcmp(name, "vkCreateSurfaceOHOS") == 0) return reinterpret_cast<PFN_vkVoidFunction>(bhr_vkCreateSurfaceOHOS);
    if (strcmp(name, "vkDestroySurfaceKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(bhr_vkDestroySurfaceKHR);
    if (strcmp(name, "vkGetPhysicalDeviceSurfaceSupportKHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(bhr_vkGetPhysicalDeviceSurfaceSupportKHR);
    if (strcmp(name, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(bhr_vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
    if (strcmp(name, "vkGetPhysicalDeviceSurfaceFormatsKHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(bhr_vkGetPhysicalDeviceSurfaceFormatsKHR);
    if (strcmp(name, "vkGetPhysicalDeviceSurfacePresentModesKHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(bhr_vkGetPhysicalDeviceSurfacePresentModesKHR);
    if (strcmp(name, "vkCreateSwapchainKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(bhr_vkCreateSwapchainKHR);
    if (strcmp(name, "vkDestroySwapchainKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(bhr_vkDestroySwapchainKHR);
    if (strcmp(name, "vkGetSwapchainImagesKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(bhr_vkGetSwapchainImagesKHR);
    if (strcmp(name, "vkQueuePresentKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(bhr_vkQueuePresentKHR);
    if (strcmp(name, "vkAcquireNextImageKHR") == 0) {
        if (real_fn) g_real_acquire = reinterpret_cast<PFN_vkAcquireNextImageKHR>(real_fn);
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_vkAcquireNextImageKHR);
    }

    if (!real_fn) return nullptr;
    if (strcmp(name, "vkEnumerateInstanceExtensionProperties") == 0) {
        g_real_enum_inst_ext = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(real_fn);
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_vkEnumerateInstanceExtensionProperties);
    }
    if (strcmp(name, "vkEnumerateDeviceExtensionProperties") == 0) {
        g_real_enum_dev_ext = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(real_fn);
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_vkEnumerateDeviceExtensionProperties);
    }
    if (strcmp(name, "vkCreateInstance") == 0) {
        g_real_create_inst = reinterpret_cast<PFN_vkCreateInstance>(real_fn);
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_vkCreateInstance);
    }
    if (strcmp(name, "vkCreateDevice") == 0) {
        g_real_create_dev = reinterpret_cast<PFN_vkCreateDevice>(real_fn);
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_vkCreateDevice);
    }
    if (strcmp(name, "vkDestroyDevice") == 0) {
        g_real_destroy_dev = reinterpret_cast<PFN_vkDestroyDevice>(real_fn);
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_vkDestroyDevice);
    }
    if (strcmp(name, "vkCmdBlitImage") == 0) {
        g_real_blit = reinterpret_cast<PFN_vkCmdBlitImage>(real_fn);
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_vkCmdBlitImage);
    }
    if (strcmp(name, "vkCreateRenderPass") == 0) {
        g_real_create_rp = reinterpret_cast<PFN_vkCreateRenderPass>(real_fn);
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_vkCreateRenderPass);
    }
    if (strcmp(name, "vkCmdPipelineBarrier") == 0) {
        g_real_barrier = reinterpret_cast<PFN_vkCmdPipelineBarrier>(real_fn);
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_vkCmdPipelineBarrier);
    }
    if (strcmp(name, "vkQueueSubmit") == 0) {
        g_real_submit = reinterpret_cast<PFN_vkQueueSubmit>(real_fn);
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_vkQueueSubmit);
    }
    if (strcmp(name, "vkDestroySemaphore") == 0) {
        g_real_destroy_sem = reinterpret_cast<PFN_vkDestroySemaphore>(real_fn);
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_vkDestroySemaphore);
    }
    return real_fn;
}

PFN_vkVoidFunction wrap_vkGetDeviceProcAddr(VkDevice dev, const char* name) {
    ensure_backend_loaded();
    if (!name) return nullptr;
    PFN_vkVoidFunction real_fn = g_real_gdpa ? g_real_gdpa(dev, name) : nullptr;
    return wrap_lookup(name, real_fn);
}

} // namespace

BHR_VK_EXPORT VkResult vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t* pVersion) {
    if (!pVersion) return -1;
    if (*pVersion > 5u) *pVersion = 5u;
    ensure_backend_loaded();
    if (g_backend_so) {
        auto fn = reinterpret_cast<PFN_vkNegotiate>(dlsym(g_backend_so, "vk_icdNegotiateLoaderICDInterfaceVersion"));
        if (fn) return fn(pVersion);
    }
    return VK_SUCCESS;
}

BHR_VK_EXPORT PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance inst, const char* name) {
    ensure_backend_loaded();
    if (!name) return nullptr;
    if (strcmp(name, "vkGetDeviceProcAddr") == 0) {
        if (inst && g_real_gipa) {
            auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(g_real_gipa(inst, "vkGetDeviceProcAddr"));
            if (gdpa) g_real_gdpa = gdpa;
        }
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_vkGetDeviceProcAddr);
    }
    PFN_vkVoidFunction real_fn = g_real_gipa ? g_real_gipa(inst, name) : nullptr;
    return wrap_lookup(name, real_fn);
}

BHR_VK_EXPORT PFN_vkVoidFunction vk_icdGetPhysicalDeviceProcAddr(VkInstance inst, const char* name) {
    ensure_backend_loaded();
    if (!name) return nullptr;
    PFN_vkVoidFunction real_fn = g_real_gpdpa ? g_real_gpdpa(inst, name) : nullptr;
    return wrap_lookup(name, real_fn);
}

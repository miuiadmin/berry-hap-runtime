// Guest 侧 HarmonyOS Vulkan ICD 前端（vulkan.bhr.so）：
// 1) 完整遵循 Khronos Vulkan ICD Loader v5 规范（vk_icdNegotiateLoaderICDInterfaceVersion /
//    vk_icdGetInstanceProcAddr / vk_icdGetPhysicalDeviceProcAddr），可被标准 libvulkan.so 直接加载；
// 2) 自动路由后端驱动：Adreno Turnip (/dev/kgsl-3d0) -> Mali PanVK (/dev/mali0) -> Mesa Lavapipe (软渲染)；
// 3) 提供 VK_KHR_surface + VK_OHOS_surface (vkCreateSurfaceOHOS) WSI 能力，无需 X11/Wayland；
// 4) 内置两项核心 GPU 防崩保护：vkCmdBlitImage 零宽/零高夹紧到 >=1；剥离 Flutter Impeller 重复 semaphore wait。
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define BHR_VK_EXPORT extern "C" __attribute__((visibility("default")))

using VkInstance = void*;
using VkPhysicalDevice = void*;
using VkDevice = void*;
using VkQueue = void*;
using VkCommandBuffer = void*;
using VkImage = uint64_t;
using VkSemaphore = uint64_t;
using VkFence = uint64_t;
using VkSurfaceKHR = uint64_t;
using VkResult = int32_t;
using VkBool32 = uint32_t;
using PFN_vkVoidFunction = void (*)();

using PFN_vkGetInstanceProcAddr = PFN_vkVoidFunction (*)(VkInstance, const char*);
using PFN_vkGetPhysicalDeviceProcAddr = PFN_vkVoidFunction (*)(VkInstance, const char*);
using PFN_vkGetDeviceProcAddr = PFN_vkVoidFunction (*)(VkDevice, const char*);
using PFN_vkNegotiate = VkResult (*)(uint32_t*);

struct VkExtensionProperties {
    char extensionName[256];
    uint32_t specVersion;
};

struct VkExtent2D { uint32_t width, height; };

struct VkSurfaceCapabilitiesKHR {
    uint32_t minImageCount, maxImageCount;
    VkExtent2D currentExtent, minImageExtent, maxImageExtent;
    uint32_t maxImageArrayLayers;
    uint32_t supportedTransforms, currentTransform;
    uint32_t supportedCompositeAlpha, supportedUsageFlags;
};

struct VkSurfaceFormatKHR {
    uint32_t format;
    uint32_t colorSpace;
};

struct VkSurfaceCreateInfoOHOS {
    uint32_t sType;
    const void* pNext;
    uint32_t flags;
    void* window;
};

struct VkOffset3D { int32_t x, y, z; };
struct VkImageSubresourceLayers { uint32_t aspectMask, mipLevel, baseArrayLayer, layerCount; };
struct VkImageBlit {
    VkImageSubresourceLayers srcSubresource;
    VkOffset3D srcOffsets[2];
    VkImageSubresourceLayers dstSubresource;
    VkOffset3D dstOffsets[2];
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

using PFN_vkEnumerateInstanceExtensionProperties = VkResult (*)(const char*, uint32_t*, VkExtensionProperties*);
using PFN_vkCreateInstance = VkResult (*)(const void*, const void*, VkInstance*);
using PFN_vkCmdBlitImage = void (*)(VkCommandBuffer, VkImage, uint32_t, VkImage, uint32_t, uint32_t, const VkImageBlit*, uint32_t);
using PFN_vkQueueSubmit = VkResult (*)(VkQueue, uint32_t, const VkSubmitInfo*, VkFence);
using PFN_vkAcquireNextImageKHR = VkResult (*)(VkDevice, uint64_t, uint64_t, VkSemaphore, VkFence, uint32_t*);
using PFN_vkDestroySemaphore = void (*)(VkDevice, VkSemaphore, const void*);

namespace {

constexpr VkResult VK_SUCCESS = 0;
constexpr VkResult VK_INCOMPLETE = 5;
constexpr uint32_t VK_FORMAT_R8G8B8A8_UNORM = 37;
constexpr uint32_t VK_FORMAT_B8G8R8A8_UNORM = 44;

// Khronos ICD v5 表面对象（需以 VkIcdSurfaceBase 头部兼容标准 Vulkan Loader）
struct BhrIcdSurface {
    uint32_t platform; // 0 = generic/OHOS
    uint32_t width;
    uint32_t height;
    void* native_window;
};

pthread_mutex_t g_vk_mu = PTHREAD_MUTEX_INITIALIZER;
void* g_backend_so = nullptr;
PFN_vkGetInstanceProcAddr g_real_gipa = nullptr;
PFN_vkGetPhysicalDeviceProcAddr g_real_gpdpa = nullptr;
PFN_vkGetDeviceProcAddr g_real_gdpa = nullptr;
PFN_vkEnumerateInstanceExtensionProperties g_real_enum_inst_ext = nullptr;
PFN_vkCreateInstance g_real_create_inst = nullptr;
PFN_vkCmdBlitImage g_real_blit = nullptr;
PFN_vkQueueSubmit g_real_submit = nullptr;
PFN_vkAcquireNextImageKHR g_real_acquire = nullptr;
PFN_vkDestroySemaphore g_real_destroy_sem = nullptr;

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

// 夹紧零宽/零高 blit 区域（min dimension >= 1），防 DDGR 退化 mip 挂死 Adreno GPU
void clamp_extent(VkOffset3D o[2]) {
    if (o[0].x == o[1].x) o[1].x = o[0].x + 1;
    if (o[0].y == o[1].y) o[1].y = o[0].y + 1;
    if (o[0].z == o[1].z) o[1].z = o[0].z + 1;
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

VkResult wrap_vkAcquireNextImageKHR(
    VkDevice dev, uint64_t swapchain, uint64_t timeout, VkSemaphore sem, VkFence fence, uint32_t* pIndex) {
    if (!g_real_acquire) return -1;
    VkResult r = g_real_acquire(dev, swapchain, timeout, sem, fence, pIndex);
    if (r >= 0 && sem) sem_mark_signaled(sem);
    return r;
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

// ---- VK_OHOS_surface / VK_KHR_surface 最小 WSI 桥接 ----
VkResult wrap_vkEnumerateInstanceExtensionProperties(
    const char* pLayerName, uint32_t* pPropertyCount, VkExtensionProperties* pProperties) {
    if (!g_real_enum_inst_ext || !pPropertyCount) return -1;
    if (pLayerName) return g_real_enum_inst_ext(pLayerName, pPropertyCount, pProperties);

    uint32_t real_cnt = 0;
    g_real_enum_inst_ext(nullptr, &real_cnt, nullptr);
    VkExtensionProperties* tmp = real_cnt
        ? static_cast<VkExtensionProperties*>(calloc(real_cnt + 2, sizeof(VkExtensionProperties)))
        : static_cast<VkExtensionProperties*>(calloc(2, sizeof(VkExtensionProperties)));
    if (!tmp) return -1;
    if (real_cnt) g_real_enum_inst_ext(nullptr, &real_cnt, tmp);

    bool has_surf = false, has_ohos = false;
    for (uint32_t i = 0; i < real_cnt; i++) {
        if (strcmp(tmp[i].extensionName, "VK_KHR_surface") == 0) has_surf = true;
        if (strcmp(tmp[i].extensionName, "VK_OHOS_surface") == 0) has_ohos = true;
    }
    uint32_t total = real_cnt;
    if (!has_surf) {
        strcpy(tmp[total].extensionName, "VK_KHR_surface");
        tmp[total].specVersion = 25;
        total++;
    }
    if (!has_ohos) {
        strcpy(tmp[total].extensionName, "VK_OHOS_surface");
        tmp[total].specVersion = 1;
        total++;
    }

    if (!pProperties) {
        *pPropertyCount = total;
        free(tmp);
        return VK_SUCCESS;
    }
    uint32_t copy_n = (*pPropertyCount < total) ? *pPropertyCount : total;
    memcpy(pProperties, tmp, copy_n * sizeof(VkExtensionProperties));
    *pPropertyCount = copy_n;
    free(tmp);
    return (copy_n < total) ? VK_INCOMPLETE : VK_SUCCESS;
}

// 过滤掉底层 Lavapipe/Turnip 不认识的 VK_OHOS_surface 扩展名后再调用真实 vkCreateInstance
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
    return g_real_create_inst(&copy, pAlloc, pInst);
}

VkResult bhr_vkCreateSurfaceOHOS(
    VkInstance, const VkSurfaceCreateInfoOHOS* pCreateInfo, const void*, VkSurfaceKHR* pSurface) {
    if (!pSurface) return -1;
    auto* s = static_cast<BhrIcdSurface*>(calloc(1, sizeof(BhrIcdSurface)));
    if (!s) return -1;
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
    static const VkSurfaceFormatKHR kFmts[2] = {
        {VK_FORMAT_R8G8B8A8_UNORM, 0},
        {VK_FORMAT_B8G8R8A8_UNORM, 0},
    };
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

    if (!real_fn) return nullptr;
    if (strcmp(name, "vkEnumerateInstanceExtensionProperties") == 0) {
        g_real_enum_inst_ext = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(real_fn);
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_vkEnumerateInstanceExtensionProperties);
    }
    if (strcmp(name, "vkCreateInstance") == 0) {
        g_real_create_inst = reinterpret_cast<PFN_vkCreateInstance>(real_fn);
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_vkCreateInstance);
    }
    if (strcmp(name, "vkCmdBlitImage") == 0) {
        g_real_blit = reinterpret_cast<PFN_vkCmdBlitImage>(real_fn);
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_vkCmdBlitImage);
    }
    if (strcmp(name, "vkQueueSubmit") == 0) {
        g_real_submit = reinterpret_cast<PFN_vkQueueSubmit>(real_fn);
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_vkQueueSubmit);
    }
    if (strcmp(name, "vkAcquireNextImageKHR") == 0) {
        g_real_acquire = reinterpret_cast<PFN_vkAcquireNextImageKHR>(real_fn);
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_vkAcquireNextImageKHR);
    }
    if (strcmp(name, "vkDestroySemaphore") == 0) {
        g_real_destroy_sem = reinterpret_cast<PFN_vkDestroySemaphore>(real_fn);
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_vkDestroySemaphore);
    }
    return real_fn;
}

PFN_vkVoidFunction wrap_vkGetDeviceProcAddr(VkDevice dev, const char* name) {
    ensure_backend_loaded();
    if (!g_real_gdpa || !name) return nullptr;
    return wrap_lookup(name, g_real_gdpa(dev, name));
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

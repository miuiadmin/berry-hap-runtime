// Guest 侧 HarmonyOS Vulkan ICD 前端（vulkan.bhr.so）：
// 1) 按 GPU 硬件自动路由后端驱动：Adreno Turnip -> Mali PanVK -> Lavapipe 软渲染（支持 BHR_VK_BACKEND 覆盖）；
// 2) vkCmdBlitImage 零宽/零高夹紧到 >=1，防止 DDGR 缩略图 mip 越界写挂死 Adreno GPU；
// 3) 拦截 Flutter Impeller 对同一 swapchain semaphore 的重复 wait，防止 VK_ERROR_DEVICE_LOST 黑屏。
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define BHR_VK_EXPORT extern "C" __attribute__((visibility("default")))

// 最小 Vulkan 1.1 ABI 子集（零外部 vulkan-headers 依赖即可跨平台编译）
using VkInstance = void*;
using VkDevice = void*;
using VkQueue = void*;
using VkCommandBuffer = void*;
using VkImage = uint64_t;
using VkSemaphore = uint64_t;
using VkFence = uint64_t;
using VkResult = int32_t;
using PFN_vkVoidFunction = void (*)();
using PFN_vkGetInstanceProcAddr = PFN_vkVoidFunction (*)(VkInstance, const char*);
using PFN_vkGetDeviceProcAddr = PFN_vkVoidFunction (*)(VkDevice, const char*);
using PFN_vkNegotiate = VkResult (*)(uint32_t*);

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

using PFN_vkCmdBlitImage = void (*)(VkCommandBuffer, VkImage, uint32_t, VkImage, uint32_t, uint32_t, const VkImageBlit*, uint32_t);
using PFN_vkQueueSubmit = VkResult (*)(VkQueue, uint32_t, const VkSubmitInfo*, VkFence);
using PFN_vkAcquireNextImageKHR = VkResult (*)(VkDevice, uint64_t, uint64_t, VkSemaphore, VkFence, uint32_t*);
using PFN_vkDestroySemaphore = void (*)(VkDevice, VkSemaphore, const void*);

namespace {

pthread_mutex_t g_vk_mu = PTHREAD_MUTEX_INITIALIZER;
void* g_backend_so = nullptr;
PFN_vkGetInstanceProcAddr g_real_gipa = nullptr;
PFN_vkGetDeviceProcAddr g_real_gdpa = nullptr;
PFN_vkCmdBlitImage g_real_blit = nullptr;
PFN_vkQueueSubmit g_real_submit = nullptr;
PFN_vkAcquireNextImageKHR g_real_acquire = nullptr;
PFN_vkDestroySemaphore g_real_destroy_sem = nullptr;

// 已消费二元 swapchain semaphore 环（拦截 Impeller 重复 wait）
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

// 返回 true 表示该 semaphore 已被前一次 submit 消费，必须剥离重复 wait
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
    const char* candidates[4] = {};
    int n = 0;
    if (override_path && override_path[0]) candidates[n++] = override_path;
    if (access("/dev/kgsl-3d0", F_OK) == 0) candidates[n++] = "/vendor/lib64/passthrough/vulkan.tu.so";
    else if (access("/dev/mali0", F_OK) == 0) candidates[n++] = "/vendor/lib64/passthrough/vulkan.mali.so";
    candidates[n++] = "/vendor/lib64/passthrough/vulkan.lvp.so";

    for (int i = 0; i < n && !g_backend_so; i++) {
        g_backend_so = dlopen(candidates[i], RTLD_NOW | RTLD_LOCAL);
    }
    if (g_backend_so) {
        g_real_gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(g_backend_so, "vk_icdGetInstanceProcAddr"));
        if (!g_real_gipa) g_real_gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(g_backend_so, "vkGetInstanceProcAddr"));
        g_real_gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(dlsym(g_backend_so, "vkGetDeviceProcAddr"));
    }
    pthread_mutex_unlock(&g_vk_mu);
}

// 夹紧零宽/零高 blit 区域（min dimension >= 1），防止 DDGR 退化 mip 导致 Adreno Turnip 越界写 16384 像素挂死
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

// 剥离已被消费的重复 swapchain semaphore wait，保留同队列先序屏障语义，避免 VK_ERROR_DEVICE_LOST
VkResult wrap_vkQueueSubmit(VkQueue queue, uint32_t submitCount, const VkSubmitInfo* pSubmits, VkFence fence) {
    if (!g_real_submit) return -1;
    if (!submitCount || !pSubmits) return g_real_submit(queue, submitCount, pSubmits, fence);

    VkSubmitInfo fixed[8];
    VkSemaphore kept_sems[8][16];
    uint32_t kept_stages[8][16];
    if (submitCount > 8) return g_real_submit(queue, submitCount, pSubmits, fence);

    for (uint32_t i = 0; i < submitCount; i++) {
        fixed[i] = pSubmits[i];
        uint32_t wcnt = pSubmits[i].waitSemaphoreCount;
        if (wcnt > 0 && wcnt <= 16 && pSubmits[i].pWaitSemaphores) {
            uint32_t out = 0;
            for (uint32_t k = 0; k < wcnt; k++) {
                VkSemaphore s = pSubmits[i].pWaitSemaphores[k];
                if (sem_consume_and_check_dup(s)) continue; // 剥离 Impeller 二次 wait！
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

PFN_vkVoidFunction wrap_lookup(const char* name, PFN_vkVoidFunction real_fn) {
    if (!name || !real_fn) return real_fn;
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
    return 0;
}

BHR_VK_EXPORT PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance inst, const char* name) {
    ensure_backend_loaded();
    if (!name) return nullptr;
    if (strcmp(name, "vkGetDeviceProcAddr") == 0) {
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_vkGetDeviceProcAddr);
    }
    if (!g_real_gipa) return nullptr;
    return wrap_lookup(name, g_real_gipa(inst, name));
}

// 真实 Vulkan 1.3 + Mesa Lavapipe 演示应用 (/system/bin/aa)：
// 在 Android 15 无 Root 沙箱内通过官方 libvulkan.so -> vulkan.bhr.so (VK_OHOS_surface + VK_KHR_swapchain)
// -> Mesa Lavapipe 实时跑标准 VkRenderPass 双缓冲渲染，并响应触摸移动色块、按返回键自动退回虚拟空间桌面。
#include <dlfcn.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "common.h"

struct BhrInputEvent { int64_t tv_sec, tv_usec; uint16_t type, code; int32_t value; };
struct VkSurfaceCreateInfoOHOS { VkStructureType sType; const void* pNext; uint32_t flags; void* window; };
using PFN_vkCreateSurfaceOHOS = VkResult (*)(VkInstance, const VkSurfaceCreateInfoOHOS*, const VkAllocationCallbacks*, VkSurfaceKHR*);

static void notify_focus_exit() {
    int s = bhr_connect_host();
    if (s < 0) return;
    BhrDispMsg m{};
    m.abi_version = BHR_DISP_ABI_VERSION;
    m.op = BHR_OP_FOCUS;
    m.layer_count = 0;
    bhr_send_msg(s, m, BHR_DISP_HEAD_SIZE);
    close(s);
}

int main() {
    setenv("VK_ICD_FILENAMES", "/vendor/etc/vulkan/icd.d/vulkan_driver_bhr.json", 1);
    setenv("BHR_VK_BACKEND", "/system/lib/libvulkan_lvp.so", 1);

    void* icd = dlopen("/vendor/lib64/passthrough/vulkan.bhr.so", RTLD_NOW);
    if (!icd) return 1;
    auto icdGipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(icd, "vk_icdGetInstanceProcAddr"));

    VkApplicationInfo ai{}; ai.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO; ai.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{}; ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO; ici.pApplicationInfo = &ai;
    VkInstance inst = VK_NULL_HANDLE;
    if (vkCreateInstance(&ici, nullptr, &inst) != VK_SUCCESS) return 2;

    uint32_t one = 1;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    if (vkEnumeratePhysicalDevices(inst, &one, &pd) != VK_SUCCESS || !pd) return 3;

    auto pCreateSurf = reinterpret_cast<PFN_vkCreateSurfaceOHOS>(icdGipa(inst, "vkCreateSurfaceOHOS"));
    auto pDestroySurf = reinterpret_cast<PFN_vkDestroySurfaceKHR>(icdGipa(inst, "vkDestroySurfaceKHR"));
    VkSurfaceCreateInfoOHOS sci{};
    VkSurfaceKHR surf = VK_NULL_HANDLE;
    if (pCreateSurf(inst, &sci, nullptr, &surf) != VK_SUCCESS) return 4;

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{}; qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO; qci.queueCount = 1; qci.pQueuePriorities = &prio;
    const char* devExts[] = {"VK_KHR_swapchain"};
    VkDeviceCreateInfo dci{}; dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1; dci.ppEnabledExtensionNames = devExts;
    VkDevice dev = VK_NULL_HANDLE;
    if (vkCreateDevice(pd, &dci, nullptr, &dev) != VK_SUCCESS) return 5;
    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(dev, 0, 0, &queue);

    auto pCreateSC  = reinterpret_cast<PFN_vkCreateSwapchainKHR>(vkGetDeviceProcAddr(dev, "vkCreateSwapchainKHR"));
    auto pDestroySC = reinterpret_cast<PFN_vkDestroySwapchainKHR>(vkGetDeviceProcAddr(dev, "vkDestroySwapchainKHR"));
    auto pGetSCImgs = reinterpret_cast<PFN_vkGetSwapchainImagesKHR>(vkGetDeviceProcAddr(dev, "vkGetSwapchainImagesKHR"));
    auto pAcquire   = reinterpret_cast<PFN_vkAcquireNextImageKHR>(vkGetDeviceProcAddr(dev, "vkAcquireNextImageKHR"));
    auto pPresent   = reinterpret_cast<PFN_vkQueuePresentKHR>(vkGetDeviceProcAddr(dev, "vkQueuePresentKHR"));

    // 540x1200 Vulkan Swapchain（ASurfaceControl 自动硬件拉伸至全屏 1080x2400，软渲染帧率极高）
    const uint32_t W = 540, H = 1200;
    VkSwapchainCreateInfoKHR swci{};
    swci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    swci.surface = surf;
    swci.minImageCount = 2;
    swci.imageFormat = VK_FORMAT_R8G8B8A8_UNORM;
    swci.imageExtent = {W, H};
    swci.imageArrayLayers = 1;
    swci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    if (pCreateSC(dev, &swci, nullptr, &sc) != VK_SUCCESS) return 6;

    uint32_t imgCnt = 2;
    VkImage scImgs[2]{};
    pGetSCImgs(dev, sc, &imgCnt, scImgs);

    VkAttachmentDescription att{};
    att.format = VK_FORMAT_R8G8B8A8_UNORM;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{}; sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; sub.colorAttachmentCount = 1; sub.pColorAttachments = &ref;
    VkRenderPassCreateInfo rpci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, nullptr, 0, 1, &att, 1, &sub, 0, nullptr};
    VkRenderPass rp = VK_NULL_HANDLE;
    vkCreateRenderPass(dev, &rpci, nullptr, &rp);

    VkImageView views[2]{};
    VkFramebuffer fbs[2]{};
    for (int i = 0; i < 2; i++) {
        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, scImgs[i], VK_IMAGE_VIEW_TYPE_2D,
                                  VK_FORMAT_R8G8B8A8_UNORM, {}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCreateImageView(dev, &vci, nullptr, &views[i]);
        VkFramebufferCreateInfo fci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0, rp, 1, &views[i], W, H, 1};
        vkCreateFramebuffer(dev, &fci, nullptr, &fbs[i]);
    }

    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
    vkCreateCommandPool(dev, &pci, nullptr, &pool);
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    vkAllocateCommandBuffers(dev, &cbai, &cmd);
    VkSemaphore semAcq = VK_NULL_HANDLE, semDone = VK_NULL_HANDLE;
    VkSemaphoreCreateInfo smci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0};
    vkCreateSemaphore(dev, &smci, nullptr, &semAcq);
    vkCreateSemaphore(dev, &smci, nullptr, &semDone);

    int tfd = open("/dev/input/event0", O_RDONLY | O_NONBLOCK);
    int kfd = open("/dev/input/event1", O_RDONLY | O_NONBLOCK);
    int tx = W / 2, ty = H * 2 / 3;
    bool exit_req = false;

    for (uint32_t frame = 0; !exit_req; frame++) {
        BhrInputEvent ev{};
        while (tfd >= 0 && read(tfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type == 3 && ev.code == 0x35) tx = ev.value / 2;
            else if (ev.type == 3 && ev.code == 0x36) ty = ev.value / 2;
        }
        while (kfd >= 0 && read(kfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type == 1 && ev.code == 158 && ev.value == 1) exit_req = true;
        }

        uint32_t idx = 0;
        pAcquire(dev, sc, UINT64_MAX, semAcq, VK_NULL_HANDLE, &idx);

        vkResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, 0, nullptr};
        vkBeginCommandBuffer(cmd, &bi);

        VkClearValue clearBg{};
        clearBg.color = {{18.f / 255.f, 12.f / 255.f, 40.f / 255.f, 1.f}};
        VkRenderPassBeginInfo rpbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr, rp, fbs[idx], {{0, 0}, {W, H}}, 1, &clearBg};
        vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);

        // 顶部紫罗兰色块 + 居中渐变条 + 跟随触摸坐标的 Vulkan 实时渲染粉红方块
        auto drawRect = [&](int rx, int ry, int rw, int rh, float r, float g, float b) {
            if (rx < 0) rx = 0;
            if (ry < 0) ry = 0;
            if (rx + rw > (int)W) rw = (int)W - rx;
            if (ry + rh > (int)H) rh = (int)H - ry;
            if (rw <= 0 || rh <= 0) return;
            VkClearAttachment ca{VK_IMAGE_ASPECT_COLOR_BIT, 0, {{{r, g, b, 1.f}}}};
            VkClearRect cr{{{(int32_t)rx, (int32_t)ry}, {(uint32_t)rw, (uint32_t)rh}}, 0, 1};
            vkCmdClearAttachments(cmd, 1, &ca, 1, &cr);
        };

        drawRect(36, 120, W - 72, 180, 109.f / 255.f, 40.f / 255.f, 217.f / 255.f);
        drawRect(36, 330, W - 72, 16, 167.f / 255.f, 139.f / 255.f, 250.f / 255.f);
        int barW = 60 + (int)((frame * 14) % (W - 140));
        drawRect(36, 370, barW, 28, 56.f / 255.f, 189.f / 255.f, 248.f / 255.f);
        drawRect(tx - 60, ty - 60, 120, 120, 244.f / 255.f, 114.f / 255.f, 182.f / 255.f);
        drawRect(tx - 24, ty - 24, 48, 48, 253.f / 255.f, 224.f / 255.f, 71.f / 255.f);

        vkCmdEndRenderPass(cmd);
        vkEndCommandBuffer(cmd);

        VkPipelineStageFlags stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 1, &semAcq, &stage, 1, &cmd, 1, &semDone};
        vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
        VkPresentInfoKHR pri{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, nullptr, 1, &semDone, 1, &sc, &idx, nullptr};
        pPresent(queue, &pri);
        usleep(40000);
    }

    if (tfd >= 0) close(tfd);
    if (kfd >= 0) close(kfd);
    pDestroySC(dev, sc, nullptr);
    pDestroySurf(inst, surf, nullptr);
    vkDestroyDevice(dev, nullptr);
    vkDestroyInstance(inst, nullptr);
    notify_focus_exit();
    return 0;
}

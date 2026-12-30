// M11/M12 端到端真实 Vulkan 1.3 RenderPass + 双缓冲 Swapchain WSI -> Guest Display HAL -> 宿主呈像核验测试：
// 验证标准 Vulkan VkRenderPass (finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) + VkFramebuffer +
// 连续两帧双缓冲翻转 (imgIdx=0, 1) 经真实 Mesa Lavapipe -> vulkan.bhr.so -> Display HAL -> Host 精准到达显存！
#include <atomic>
#include <dlfcn.h>
#include <errno.h>
#include <mutex>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>
#include <unordered_map>
#include <vulkan/vulkan.h>

#include "disp.h"

#define CHECK(c, m) do { if (!(c)) { fprintf(stderr, "M11 SWAPCHAIN FAIL: %s\n", m); return 1; } } while (0)

struct VkSurfaceCreateInfoOHOS { VkStructureType sType; const void* pNext; uint32_t flags; void* window; };
using PFN_vkCreateSurfaceOHOS = VkResult (*)(VkInstance, const VkSurfaceCreateInfoOHOS*, const VkAllocationCallbacks*, VkSurfaceKHR*);

namespace {

struct MockHostBuf { int fd; void* ptr; size_t sz; uint32_t stride; uint32_t w, h; };
std::mutex g_mu;
std::unordered_map<uint64_t, MockHostBuf> g_bufs;
std::atomic<uint64_t> g_next_id{1};
std::atomic<int> g_allocs{0}, g_shows{0}, g_frees{0};
std::atomic<bool> g_stop{false};
std::atomic<int> g_pixels_ok{0};
int g_listen_fd = -1;

void send_fd(int fd, const BhrDispMsg& m, int sfd) {
    struct iovec iov{const_cast<BhrDispMsg*>(&m), BHR_DISP_HEAD_SIZE};
    struct msghdr mh{}; mh.msg_iov = &iov; mh.msg_iovlen = 1;
    char cbuf[CMSG_SPACE(sizeof(int))]{};
    if (sfd >= 0) {
        mh.msg_control = cbuf; mh.msg_controllen = sizeof(cbuf);
        cmsghdr* cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS; cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &sfd, sizeof(int));
    }
    sendmsg(fd, &mh, MSG_NOSIGNAL);
}

void* client_worker(void* arg) {
    int cfd = *static_cast<int*>(arg);
    delete static_cast<int*>(arg);
    BhrDispMsg m{};
    while (recv(cfd, &m, sizeof(m), 0) >= (ssize_t)BHR_DISP_HEAD_SIZE) {
        if (m.op == BHR_OP_DISPLAY) {
            BhrDispMsg h{}; h.abi_version = BHR_DISP_ABI_VERSION; h.op = BHR_OP_HELLO;
            h.width = 1080; h.height = 2400; h.refresh_hz = 60; h.dpi = 420;
            send_fd(cfd, h, -1);
        } else if (m.op == BHR_OP_ALLOC) {
            uint32_t bpp = bhr_bpp(m.fmt);
            uint32_t stride = bhr_row_display((uint32_t)m.width * bpp, bpp);
            size_t sz = (size_t)stride * (size_t)m.height;
            int mfd = (int)syscall(SYS_memfd_create, "m11_disp", 1);
            ftruncate(mfd, (off_t)sz);
            void* ptr = mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
            uint64_t bid = g_next_id.fetch_add(1);
            {
                std::lock_guard<std::mutex> lk(g_mu);
                g_bufs[bid] = {mfd, ptr, sz, stride, (uint32_t)m.width, (uint32_t)m.height};
            }
            g_allocs.fetch_add(1);
            BhrDispMsg rep{}; rep.abi_version = BHR_DISP_ABI_VERSION; rep.op = BHR_OP_ALLOC;
            rep.buffer_id = bid; rep.stride = stride;
            send_fd(cfd, rep, mfd);
        } else if (m.op == BHR_OP_SHOW) {
            if (m.layer_count > 0) {
                std::lock_guard<std::mutex> lk(g_mu);
                auto it = g_bufs.find(m.layers[0].buffer_id);
                if (it != g_bufs.end() && it->second.ptr) {
                    auto* p = static_cast<const uint8_t*>(it->second.ptr);
                    uint32_t st = it->second.stride;
                    const uint8_t* bg = p + 10 * st + 10 * 4;
                    const uint8_t* mid = p + 128 * st + 128 * 4;
                    printf("[m11_host] BHR_OP_SHOW#%d (buf=%llu) bg(10,10)=(%u,%u,%u,%u) mid(128,128)=(%u,%u,%u,%u)\n",
                           g_shows.load() + 1, (unsigned long long)m.layers[0].buffer_id,
                           bg[0], bg[1], bg[2], bg[3], mid[0], mid[1], mid[2], mid[3]);
                    if (abs((int)bg[0] - 109) <= 2 && abs((int)bg[1] - 40) <= 2 && abs((int)bg[2] - 217) <= 2 && bg[3] == 255 &&
                        abs((int)mid[0] - 244) <= 2 && abs((int)mid[1] - 114) <= 2 && abs((int)mid[2] - 182) <= 2 && mid[3] == 255) {
                        g_pixels_ok.fetch_add(1);
                    }
                }
            }
            g_shows.fetch_add(1);
            BhrDispMsg done{}; done.abi_version = BHR_DISP_ABI_VERSION; done.op = BHR_OP_DONE; done.seq = m.seq;
            send_fd(cfd, done, -1);
        } else if (m.op == BHR_OP_FREE) {
            std::lock_guard<std::mutex> lk(g_mu);
            auto it = g_bufs.find(m.buffer_id);
            if (it != g_bufs.end()) {
                munmap(it->second.ptr, it->second.sz);
                close(it->second.fd);
                g_bufs.erase(it);
                g_frees.fetch_add(1);
            }
        }
    }
    close(cfd);
    return nullptr;
}

void* host_accept_loop(void*) {
    while (!g_stop.load()) {
        int cfd = accept(g_listen_fd, nullptr, nullptr);
        if (cfd < 0) break;
        pthread_t ct{};
        pthread_create(&ct, nullptr, client_worker, new int(cfd));
        pthread_detach(ct);
    }
    return nullptr;
}

} // namespace

int main() {
    setenv("BHR_SPACE_ID", "m11", 1);
    g_listen_fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    CHECK(g_listen_fd >= 0, "socket");
    sockaddr_un addr{}; addr.sun_family = AF_UNIX;
    const char* name = "bhr_disp_m11";
    addr.sun_path[0] = '\0';
    memcpy(addr.sun_path + 1, name, strlen(name));
    socklen_t alen = (socklen_t)(offsetof(sockaddr_un, sun_path) + 1 + strlen(name));
    CHECK(bind(g_listen_fd, reinterpret_cast<sockaddr*>(&addr), alen) == 0 && listen(g_listen_fd, 8) == 0, "bind/listen host");
    pthread_t htid{};
    pthread_create(&htid, nullptr, host_accept_loop, nullptr);

    void* icd = dlopen("/vendor/lib64/passthrough/vulkan.bhr.so", RTLD_NOW);
    CHECK(icd != nullptr, "dlopen vulkan.bhr.so");
    auto icdGipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(icd, "vk_icdGetInstanceProcAddr"));

    VkApplicationInfo ai{}; ai.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO; ai.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{}; ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO; ici.pApplicationInfo = &ai;
    VkInstance inst = VK_NULL_HANDLE;
    CHECK(vkCreateInstance(&ici, nullptr, &inst) == VK_SUCCESS, "vkCreateInstance");

    uint32_t one = 1;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    CHECK(vkEnumeratePhysicalDevices(inst, &one, &pd) == VK_SUCCESS && pd, "vkEnumeratePhysicalDevices");

    auto pCreateSurf = reinterpret_cast<PFN_vkCreateSurfaceOHOS>(icdGipa(inst, "vkCreateSurfaceOHOS"));
    auto pDestroySurf = reinterpret_cast<PFN_vkDestroySurfaceKHR>(icdGipa(inst, "vkDestroySurfaceKHR"));
    VkSurfaceCreateInfoOHOS sci{};
    VkSurfaceKHR surf = VK_NULL_HANDLE;
    CHECK(pCreateSurf(inst, &sci, nullptr, &surf) == VK_SUCCESS, "vkCreateSurfaceOHOS");

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{}; qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO; qci.queueCount = 1; qci.pQueuePriorities = &prio;
    const char* devExts[] = {"VK_KHR_swapchain"};
    VkDeviceCreateInfo dci{}; dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1; dci.ppEnabledExtensionNames = devExts;
    VkDevice dev = VK_NULL_HANDLE;
    CHECK(vkCreateDevice(pd, &dci, nullptr, &dev) == VK_SUCCESS, "vkCreateDevice(VK_KHR_swapchain)");
    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(dev, 0, 0, &queue);

    auto pCreateSC  = reinterpret_cast<PFN_vkCreateSwapchainKHR>(vkGetDeviceProcAddr(dev, "vkCreateSwapchainKHR"));
    auto pDestroySC = reinterpret_cast<PFN_vkDestroySwapchainKHR>(vkGetDeviceProcAddr(dev, "vkDestroySwapchainKHR"));
    auto pGetSCImgs = reinterpret_cast<PFN_vkGetSwapchainImagesKHR>(vkGetDeviceProcAddr(dev, "vkGetSwapchainImagesKHR"));
    auto pAcquire   = reinterpret_cast<PFN_vkAcquireNextImageKHR>(vkGetDeviceProcAddr(dev, "vkAcquireNextImageKHR"));
    auto pPresent   = reinterpret_cast<PFN_vkQueuePresentKHR>(vkGetDeviceProcAddr(dev, "vkQueuePresentKHR"));
    CHECK(pCreateSC && pDestroySC && pGetSCImgs && pAcquire && pPresent, "resolve VK_KHR_swapchain");

    VkSwapchainCreateInfoKHR swci{};
    swci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    swci.surface = surf;
    swci.minImageCount = 2;
    swci.imageFormat = VK_FORMAT_R8G8B8A8_UNORM;
    swci.imageExtent = {256, 256};
    swci.imageArrayLayers = 1;
    swci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    CHECK(pCreateSC(dev, &swci, nullptr, &sc) == VK_SUCCESS && sc != VK_NULL_HANDLE, "vkCreateSwapchainKHR");

    uint32_t imgCnt = 2;
    VkImage scImgs[2]{};
    CHECK(pGetSCImgs(dev, sc, &imgCnt, scImgs) == VK_SUCCESS && imgCnt == 2, "vkGetSwapchainImagesKHR");

    // 标准 Skia/ArkUI 风格 VkRenderPass：finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR（经 vulkan.bhr.so 透明兼容）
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
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;

    VkRenderPassCreateInfo rpci{};
    rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpci.attachmentCount = 1;
    rpci.pAttachments = &att;
    rpci.subpassCount = 1;
    rpci.pSubpasses = &sub;
    VkRenderPass rp = VK_NULL_HANDLE;
    CHECK(vkCreateRenderPass(dev, &rpci, nullptr, &rp) == VK_SUCCESS, "vkCreateRenderPass(PRESENT_SRC_KHR)");

    VkImageView views[2]{};
    VkFramebuffer fbs[2]{};
    for (int i = 0; i < 2; i++) {
        VkImageViewCreateInfo vci{};
        vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vci.image = scImgs[i];
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = VK_FORMAT_R8G8B8A8_UNORM;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        CHECK(vkCreateImageView(dev, &vci, nullptr, &views[i]) == VK_SUCCESS, "vkCreateImageView");

        VkFramebufferCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fci.renderPass = rp;
        fci.attachmentCount = 1;
        fci.pAttachments = &views[i];
        fci.width = 256;
        fci.height = 256;
        fci.layers = 1;
        CHECK(vkCreateFramebuffer(dev, &fci, nullptr, &fbs[i]) == VK_SUCCESS, "vkCreateFramebuffer");
    }

    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
    CHECK(vkCreateCommandPool(dev, &pci, nullptr, &pool) == VK_SUCCESS, "cmd pool");
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    CHECK(vkAllocateCommandBuffers(dev, &cbai, &cmd) == VK_SUCCESS, "alloc cmd");

    VkSemaphore semAcquire = VK_NULL_HANDLE, semRender = VK_NULL_HANDLE;
    VkSemaphoreCreateInfo smci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0};
    CHECK(vkCreateSemaphore(dev, &smci, nullptr, &semAcquire) == VK_SUCCESS &&
          vkCreateSemaphore(dev, &smci, nullptr, &semRender) == VK_SUCCESS, "semaphores");

    // 连续渲染并提交 2 帧，验证双缓冲 Swapchain (buf 1 -> buf 2) 与 VkRenderPass 全链路无撕裂！
    for (uint32_t frame = 0; frame < 2; frame++) {
        uint32_t imgIdx = 99;
        CHECK(pAcquire(dev, sc, UINT64_MAX, semAcquire, VK_NULL_HANDLE, &imgIdx) == VK_SUCCESS && imgIdx == frame,
              "double-buffered vkAcquireNextImageKHR");

        vkResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, 0, nullptr};
        vkBeginCommandBuffer(cmd, &bi);

        VkClearValue clearBg{};
        clearBg.color = {{109.f / 255.f, 40.f / 255.f, 217.f / 255.f, 1.f}};
        VkRenderPassBeginInfo rpbi{};
        rpbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rpbi.renderPass = rp;
        rpbi.framebuffer = fbs[imgIdx];
        rpbi.renderArea = {{0, 0}, {256, 256}};
        rpbi.clearValueCount = 1;
        rpbi.pClearValues = &clearBg;
        vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);

        VkClearAttachment ca{};
        ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ca.colorAttachment = 0;
        ca.clearValue.color = {{244.f / 255.f, 114.f / 255.f, 182.f / 255.f, 1.f}};
        VkClearRect cr{{{96, 96}, {64, 64}}, 0, 1};
        vkCmdClearAttachments(cmd, 1, &ca, 1, &cr);

        vkCmdEndRenderPass(cmd);
        vkEndCommandBuffer(cmd);

        VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 1, &semAcquire, &waitStage, 1, &cmd, 1, &semRender};
        CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS, "vkQueueSubmit");

        VkPresentInfoKHR pri{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, nullptr, 1, &semRender, 1, &sc, &imgIdx, nullptr};
        CHECK(pPresent(queue, &pri) == VK_SUCCESS, "vkQueuePresentKHR");
    }

    vkDestroyCommandPool(dev, pool, nullptr);
    vkDestroySemaphore(dev, semAcquire, nullptr);
    vkDestroySemaphore(dev, semRender, nullptr);
    for (int i = 0; i < 2; i++) {
        vkDestroyFramebuffer(dev, fbs[i], nullptr);
        vkDestroyImageView(dev, views[i], nullptr);
    }
    vkDestroyRenderPass(dev, rp, nullptr);
    pDestroySC(dev, sc, nullptr);
    pDestroySurf(inst, surf, nullptr);
    vkDestroyDevice(dev, nullptr);
    vkDestroyInstance(inst, nullptr);

    usleep(50000);
    g_stop.store(true);
    shutdown(g_listen_fd, SHUT_RDWR);
    close(g_listen_fd);
    pthread_join(htid, nullptr);

    CHECK(g_allocs.load() == 2, "host received 2 BHR_OP_ALLOC");
    CHECK(g_shows.load() == 2, "host received 2 double-buffered BHR_OP_SHOW");
    CHECK(g_pixels_ok.load() == 2, "host verified exact Vulkan RenderPass pixels on BOTH frames!");
    CHECK(g_frees.load() == 2, "host received 2 BHR_OP_FREE");
    printf("[m11_swapchain] DOUBLE-BUFFERED VK_RENDERPASS(PRESENT_SRC_KHR) -> DISPLAY HAL PASSED (alloc=%d show=%d free=%d)\n",
           g_allocs.load(), g_shows.load(), g_frees.load());
    return 0;
}

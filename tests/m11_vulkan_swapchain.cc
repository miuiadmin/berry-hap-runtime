// M11 端到端真实 Vulkan 1.3 Swapchain WSI -> Guest Display HAL -> 宿主显示协议呈像核验测试：
// 验证真实 Mesa Lavapipe 渲染的 Swapchain VkImage 经 vkQueuePresentKHR -> libdisplay_buffer_vdi_impl.z.so
// + libdisplay_composer_vdi_impl.z.so -> SOCK_SEQPACKET (BHR_OP_ALLOC / BHR_OP_SHOW / BHR_OP_FREE)
// 精准到达宿主显存，并逐像素校验背景 Berry 紫 (#6D28D9) 与居中粉红方块 (#F472B6)！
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
std::atomic<bool> g_pixels_ok{false};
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
                    printf("[m11_host] BHR_OP_SHOW received! bg(10,10)=(%u,%u,%u,%u) mid(128,128)=(%u,%u,%u,%u)\n",
                           bg[0], bg[1], bg[2], bg[3], mid[0], mid[1], mid[2], mid[3]);
                    if (abs((int)bg[0] - 109) <= 2 && abs((int)bg[1] - 40) <= 2 && abs((int)bg[2] - 217) <= 2 && bg[3] == 255 &&
                        abs((int)mid[0] - 244) <= 2 && abs((int)mid[1] - 114) <= 2 && abs((int)mid[2] - 182) <= 2 && mid[3] == 255) {
                        g_pixels_ok.store(true);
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

uint32_t find_mem(VkPhysicalDevice pd, uint32_t bits, VkMemoryPropertyFlags flags) {
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & flags) == flags) return i;
    }
    return 0;
}

} // namespace

int main() {
    // 1. 启动宿主抽象 Unix SEQPACKET 显示服务（模拟 Android libbhr_native.so）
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

    // 2. 创建 Vulkan 1.3 实例 + VK_OHOS_surface + 带 VK_KHR_swapchain 的逻辑设备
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

    // 3. 创建 256x256 双缓冲 Swapchain（自动经 Display HAL 向宿主 BHR_OP_ALLOC 分配两张显示缓冲）
    auto pCreateSC  = reinterpret_cast<PFN_vkCreateSwapchainKHR>(vkGetDeviceProcAddr(dev, "vkCreateSwapchainKHR"));
    auto pDestroySC = reinterpret_cast<PFN_vkDestroySwapchainKHR>(vkGetDeviceProcAddr(dev, "vkDestroySwapchainKHR"));
    auto pGetSCImgs = reinterpret_cast<PFN_vkGetSwapchainImagesKHR>(vkGetDeviceProcAddr(dev, "vkGetSwapchainImagesKHR"));
    auto pAcquire   = reinterpret_cast<PFN_vkAcquireNextImageKHR>(vkGetDeviceProcAddr(dev, "vkAcquireNextImageKHR"));
    auto pPresent   = reinterpret_cast<PFN_vkQueuePresentKHR>(vkGetDeviceProcAddr(dev, "vkQueuePresentKHR"));
    CHECK(pCreateSC && pDestroySC && pGetSCImgs && pAcquire && pPresent, "resolve VK_KHR_swapchain entry points");

    VkSwapchainCreateInfoKHR swci{};
    swci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    swci.surface = surf;
    swci.minImageCount = 2;
    swci.imageFormat = VK_FORMAT_R8G8B8A8_UNORM;
    swci.imageExtent = {256, 256};
    swci.imageArrayLayers = 1;
    swci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    CHECK(pCreateSC(dev, &swci, nullptr, &sc) == VK_SUCCESS && sc != VK_NULL_HANDLE, "vkCreateSwapchainKHR");

    uint32_t imgCnt = 0;
    CHECK(pGetSCImgs(dev, sc, &imgCnt, nullptr) == VK_SUCCESS && imgCnt == 2, "swapchain image count == 2");
    VkImage scImgs[2]{};
    CHECK(pGetSCImgs(dev, sc, &imgCnt, scImgs) == VK_SUCCESS, "vkGetSwapchainImagesKHR");

    // 创建一张 64x64 粉红源图用于居中 Blit 到 Swapchain 图像
    VkImage pinkImg = VK_NULL_HANDLE;
    VkDeviceMemory pinkMem = VK_NULL_HANDLE;
    VkImageCreateInfo pii{}; pii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO; pii.imageType = VK_IMAGE_TYPE_2D;
    pii.format = VK_FORMAT_R8G8B8A8_UNORM; pii.extent = {64, 64, 1}; pii.mipLevels = 1; pii.arrayLayers = 1;
    pii.samples = VK_SAMPLE_COUNT_1_BIT; pii.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    CHECK(vkCreateImage(dev, &pii, nullptr, &pinkImg) == VK_SUCCESS, "create pink image");
    VkMemoryRequirements pmr{}; vkGetImageMemoryRequirements(dev, pinkImg, &pmr);
    VkMemoryAllocateInfo pmai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, pmr.size, find_mem(pd, pmr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    CHECK(vkAllocateMemory(dev, &pmai, nullptr, &pinkMem) == VK_SUCCESS && vkBindImageMemory(dev, pinkImg, pinkMem, 0) == VK_SUCCESS, "bind pink");

    // 4. 标准 Vulkan 渲染帧循环：Acquire -> Clear(#6D28D9) + Blit(#F472B6 居中) -> QueueSubmit -> QueuePresentKHR!
    VkSemaphore semAcquire = VK_NULL_HANDLE, semRender = VK_NULL_HANDLE;
    VkSemaphoreCreateInfo smci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0};
    CHECK(vkCreateSemaphore(dev, &smci, nullptr, &semAcquire) == VK_SUCCESS &&
          vkCreateSemaphore(dev, &smci, nullptr, &semRender) == VK_SUCCESS, "create semaphores");

    uint32_t imgIdx = 99;
    CHECK(pAcquire(dev, sc, UINT64_MAX, semAcquire, VK_NULL_HANDLE, &imgIdx) == VK_SUCCESS && imgIdx == 0, "vkAcquireNextImageKHR");

    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, 0, 0};
    CHECK(vkCreateCommandPool(dev, &pci, nullptr, &pool) == VK_SUCCESS, "cmd pool");
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    CHECK(vkAllocateCommandBuffers(dev, &cbai, &cmd) == VK_SUCCESS, "alloc cmd");

    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, 0, nullptr};
    vkBeginCommandBuffer(cmd, &bi);
    auto barr = [&](VkImage img, VkImageLayout oldL, VkImageLayout newL) {
        VkImageMemoryBarrier b{}; b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.oldLayout = oldL; b.newLayout = newL; b.image = img;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    };
    barr(scImgs[imgIdx], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    barr(pinkImg, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

    VkClearColorValue purple = {{109.f / 255.f, 40.f / 255.f, 217.f / 255.f, 1.f}};
    VkClearColorValue pink   = {{244.f / 255.f, 114.f / 255.f, 182.f / 255.f, 1.f}};
    VkImageSubresourceRange rng = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cmd, scImgs[imgIdx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &purple, 1, &rng);
    vkCmdClearColorImage(cmd, pinkImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &pink, 1, &rng);

    barr(pinkImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = {64, 64, 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.dstOffsets[0] = {96, 96, 0};
    blit.dstOffsets[1] = {160, 160, 1};
    vkCmdBlitImage(cmd, pinkImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   scImgs[imgIdx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
    barr(scImgs[imgIdx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
    vkEndCommandBuffer(cmd);

    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 1, &semAcquire, &waitStage, 1, &cmd, 1, &semRender};
    CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS, "vkQueueSubmit");

    VkPresentInfoKHR pri{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, nullptr, 1, &semRender, 1, &sc, &imgIdx, nullptr};
    CHECK(pPresent(queue, &pri) == VK_SUCCESS, "vkQueuePresentKHR");

    // 5. 销毁 Swapchain 并校验宿主收齐 ALLOC(2) + SHOW(1) + 精确双色像素 + FREE(2)
    vkDestroyCommandPool(dev, pool, nullptr);
    vkDestroySemaphore(dev, semAcquire, nullptr);
    vkDestroySemaphore(dev, semRender, nullptr);
    vkDestroyImage(dev, pinkImg, nullptr);
    vkFreeMemory(dev, pinkMem, nullptr);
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
    CHECK(g_shows.load() == 1, "host received 1 BHR_OP_SHOW");
    CHECK(g_pixels_ok.load(), "host verified exact Vulkan-rendered Berry Purple + Pink pixels!");
    CHECK(g_frees.load() == 2, "host received 2 BHR_OP_FREE on swapchain destroy");
    printf("[m11_swapchain] END-TO-END VK_KHR_SWAPCHAIN -> DISPLAY HAL -> HOST PIXELS PASSED (alloc=%d show=%d free=%d)\n",
           g_allocs.load(), g_shows.load(), g_frees.load());
    return 0;
}

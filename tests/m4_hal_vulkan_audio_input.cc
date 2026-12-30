// M4 端到端测试：
//   1) 验证 vulkan.bhr.so ICD 加载后端驱动、夹紧零宽/零高 vkCmdBlitImage 到 >=1、剥离 Impeller 重复 semaphore wait；
//   2) 验证 libaudio_primary_impl.z.so 通过 BHR_OP_AUDIO 映射共享 BhrAudioRing 并无锁写入 PCM 帧。
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>
#include <atomic>

#include "common.h"

#define CHECK(c, m) do { if (!(c)) { fprintf(stderr, "M4 FAIL: %s\n", m); return 1; } } while (0)

struct VkOffset3D { int32_t x, y, z; };
struct VkImageSubresourceLayers { uint32_t aspectMask, mipLevel, baseArrayLayer, layerCount; };
struct VkImageBlit { VkImageSubresourceLayers srcSubresource; VkOffset3D srcOffsets[2]; VkImageSubresourceLayers dstSubresource; VkOffset3D dstOffsets[2]; };
struct VkSubmitInfo {
    uint32_t sType; const void* pNext;
    uint32_t waitSemaphoreCount; const uint64_t* pWaitSemaphores; const uint32_t* pWaitDstStageMask;
    uint32_t commandBufferCount; const void* const* pCommandBuffers;
    uint32_t signalSemaphoreCount; const uint64_t* pSignalSemaphores;
};

using PFN_vkVoid = void (*)();
using PFN_gipa = PFN_vkVoid (*)(void*, const char*);
using PFN_gdpa = PFN_vkVoid (*)(void*, const char*);
using PFN_neg  = int32_t (*)(uint32_t*);
using PFN_blit = void (*)(void*, uint64_t, uint32_t, uint64_t, uint32_t, uint32_t, const VkImageBlit*, uint32_t);
using PFN_sub  = int32_t (*)(void*, uint32_t, const VkSubmitInfo*, uint64_t);
using PFN_acq  = int32_t (*)(void*, uint64_t, uint64_t, uint64_t, uint64_t, uint32_t*);

static int g_lfd = -1;
static BhrAudioRing* g_host_ring = nullptr;
static uint8_t* g_host_pcm = nullptr;

static void* mock_audio_host(void*) {
    int cfd = accept(g_lfd, nullptr, nullptr);
    if (cfd < 0) return nullptr;
    BhrDispMsg m{};
    if (bhr_recv_msg(cfd, m) && m.op == BHR_OP_AUDIO) {
        size_t total = 4096 + 48000 / 2 * 4;
        int mfd = (int)syscall(SYS_memfd_create, "m4_audio", 1);
        ftruncate(mfd, (off_t)total);
        void* base = mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
        memset(base, 0, 4096);
        g_host_ring = static_cast<BhrAudioRing*>(base);
        g_host_ring->capacity_frames = 24000;
        g_host_ring->target_fill = 3;
        g_host_pcm = static_cast<uint8_t*>(base) + 4096;

        BhrDispMsg rep{};
        rep.abi_version = BHR_DISP_ABI_VERSION;
        rep.op = BHR_OP_AUDIO;
        rep.byte_size = total;
        bhr_send_msg(cfd, rep, BHR_DISP_HEAD_SIZE, &mfd, 1);
        close(mfd);
    }
    close(cfd);
    return nullptr;
}

int main() {
    // ---- Test 1: Vulkan ICD 零宽 Blit 夹紧 + Impeller 重复 semaphore wait 剥离 ----
    setenv("BHR_VK_BACKEND", "/tmp/libmock_vk_backend.so", 1);
    void* icd = dlopen("/work/build/guest/vendor/lib64/passthrough/vulkan.bhr.so", RTLD_NOW);
    CHECK(icd != nullptr, "dlopen vulkan.bhr.so");

    auto pNeg  = (PFN_neg)dlsym(icd, "vk_icdNegotiateLoaderICDInterfaceVersion");
    auto pGipa = (PFN_gipa)dlsym(icd, "vk_icdGetInstanceProcAddr");
    CHECK(pNeg && pGipa, "dlsym vulkan ICD entrypoints");
    uint32_t ver = 7;
    CHECK(pNeg(&ver) == 0 && ver == 5, "ICD loader negotiation == v5");

    auto pGdpa = (PFN_gdpa)pGipa(nullptr, "vkGetDeviceProcAddr");
    auto pBlit = (PFN_blit)pGdpa((void*)1, "vkCmdBlitImage");
    auto pAcq  = (PFN_acq)pGdpa((void*)1, "vkAcquireNextImageKHR");
    auto pSub  = (PFN_sub)pGdpa((void*)1, "vkQueueSubmit");
    CHECK(pBlit && pAcq && pSub, "resolved wrapped Vulkan functions");

    // 传入 0x4 退化目标区域（DDGR 缩略图典型 bug）-> 后端必须收到 1x4
    VkImageBlit r{};
    r.srcOffsets[0] = {0, 0, 0}; r.srcOffsets[1] = {10, 10, 1};
    r.dstOffsets[0] = {0, 0, 0}; r.dstOffsets[1] = {0, 4, 0}; // 宽=0, 深=0
    pBlit((void*)1, 1, 0, 2, 0, 1, &r, 0);

    // 模拟 Flutter Impeller 对同一 swapchain semaphore 0x777 连续两次 wait
    uint32_t imgIdx = 0;
    uint64_t sem = 0x777;
    uint32_t stage = 1;
    CHECK(pAcq((void*)1, 1, 0, sem, 0, &imgIdx) == 0, "vkAcquireNextImageKHR");
    VkSubmitInfo si{};
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &sem;
    si.pWaitDstStageMask = &stage;
    // 第一次 submit：后端应收到 1 个 waitSemaphore；第二次（重复 wait）：后端必须收到 0 个 waitSemaphore！
    CHECK(pSub((void*)1, 1, &si, 0) == 1, "first submit passes waitSemaphore (ret=count=1)");
    CHECK(pSub((void*)1, 1, &si, 0) == 0, "second duplicate wait stripped by ICD (ret=count=0)");
    printf("[m4_test] Vulkan ICD zero-width blit clamp & Impeller semaphore guard OK\n");

    // ---- Test 2: Guest Audio HAL <-> BHR_OP_AUDIO 共享环形缓冲写入 ----
    setenv("BHR_SPACE_ID", "m4audio", 1);
    g_lfd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    addr.sun_path[0] = '\0';
    memcpy(addr.sun_path + 1, "bhr_disp_m4audio", 16);
    CHECK(bind(g_lfd, (struct sockaddr*)&addr, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 17)) == 0 && listen(g_lfd, 2) == 0,
          "bind mock audio host");
    pthread_t at{};
    pthread_create(&at, nullptr, mock_audio_host, nullptr);
    pthread_detach(at);

    void* aso = dlopen("/work/build/guest/vendor/lib64/libaudio_primary_impl.z.so", RTLD_NOW);
    CHECK(aso != nullptr, "dlopen libaudio_primary_impl.z.so");
    auto pACreate = (int32_t(*)(uint32_t, uint32_t, void**))dlsym(aso, "AudioCreateRender");
    auto pARender = (int32_t(*)(void*, const void*, uint32_t, uint32_t*))dlsym(aso, "AudioRenderFrame");
    auto pADestroy= (void(*)(void*))dlsym(aso, "AudioDestroyRender");
    CHECK(pACreate && pARender && pADestroy, "dlsym audio HAL");

    void* render = nullptr;
    CHECK(pACreate(48000, 2, &render) == 0 && render != nullptr, "AudioCreateRender 48kHz stereo");
    uint8_t pcm[960 * 4]; // 20 ms stereo 16-bit PCM
    memset(pcm, 0x5A, sizeof(pcm));
    uint32_t written = 0;
    CHECK(pARender(render, pcm, sizeof(pcm), &written) == 0 && written == sizeof(pcm), "AudioRenderFrame 20ms");
    CHECK(g_host_ring && g_host_ring->write_frames == 960 && g_host_pcm[0] == 0x5A && g_host_pcm[sizeof(pcm) - 1] == 0x5A,
          "host sees exact 960 PCM frames in shared memfd ring");
    pADestroy(render);
    CHECK(g_host_ring->stopped == 1, "AudioDestroyRender marks ring stopped");
    printf("[m4_test] Audio HAL shared memfd ring (960 frames / 20ms) OK\n");
    printf("[m4_test] ALL M4 VULKAN + AUDIO CHECKS PASSED\n");
    return 0;
}

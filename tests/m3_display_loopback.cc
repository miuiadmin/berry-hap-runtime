// M3 端到端测试：dlopen 真实 guest HAL (.z.so)，对接模拟 Android 宿主显示服务端，验证 AllocMem/Commit/FreeMem 与步长规则。
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>
#include <atomic>

#include "common.h"

#define CHECK(c, m) do { if (!(c)) { fprintf(stderr, "M3 HAL FAIL: %s\n", m); return 1; } } while (0)

struct BhrAllocInfo { uint32_t width, height; uint64_t usage; uint32_t format, expectedSize; };
struct Mode { int32_t w, h; uint32_t rate; int32_t id; };

static std::atomic<int> g_allocs{0}, g_shows{0}, g_frees{0};
static int g_lfd = -1;

static void* mock_android_host(void*) {
    uint64_t next_id = 100;
    for (int conn = 0; conn < 2; conn++) {
        int cfd = accept(g_lfd, nullptr, nullptr);
        if (cfd < 0) break;
        pthread_t t{};
        auto* arg = new int(cfd);
        pthread_create(&t, nullptr, [](void* p) -> void* {
            int fd = *(int*)p;
            delete (int*)p;
            BhrDispMsg m{};
            uint64_t id_seq = 100;
            while (bhr_recv_msg(fd, m)) {
                if (m.op == BHR_OP_DISPLAY) {
                    BhrDispMsg h{};
                    h.abi_version = BHR_DISP_ABI_VERSION;
                    h.op = BHR_OP_HELLO;
                    h.width = 1080; h.height = 2400; h.refresh_hz = 120; h.dpi = 440;
                    bhr_send_msg(fd, h, BHR_DISP_HEAD_SIZE);
                } else if (m.op == BHR_OP_ALLOC) {
                    g_allocs.fetch_add(1);
                    int mfd = (int)syscall(SYS_memfd_create, "mock_ahb", 1);
                    uint32_t stride = bhr_row_display((uint32_t)m.width * bhr_bpp(m.fmt), bhr_bpp(m.fmt));
                    ftruncate(mfd, (off_t)stride * m.height);
                    BhrDispMsg rep{};
                    rep.abi_version = BHR_DISP_ABI_VERSION;
                    rep.op = BHR_OP_ALLOC;
                    rep.buffer_id = id_seq++;
                    rep.stride = stride;
                    bhr_send_msg(fd, rep, BHR_DISP_HEAD_SIZE, &mfd, 1);
                    close(mfd);
                } else if (m.op == BHR_OP_SHOW) {
                    g_shows.fetch_add(1);
                    BhrDispMsg d{};
                    d.abi_version = BHR_DISP_ABI_VERSION;
                    d.op = BHR_OP_DONE;
                    d.seq = m.seq;
                    bhr_send_msg(fd, d, BHR_DISP_HEAD_SIZE);
                } else if (m.op == BHR_OP_FREE) {
                    g_frees.fetch_add(1);
                }
            }
            close(fd);
            return nullptr;
        }, arg);
        pthread_detach(t);
    }
    (void)next_id;
    return nullptr;
}

int main() {
    setenv("BHR_SPACE_ID", "m3test", 1);
    g_lfd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    CHECK(g_lfd >= 0, "create mock display socket");
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    addr.sun_path[0] = '\0';
    memcpy(addr.sun_path + 1, "bhr_disp_m3test", 15);
    socklen_t alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 16);
    CHECK(bind(g_lfd, (struct sockaddr*)&addr, alen) == 0 && listen(g_lfd, 4) == 0, "bind mock host");

    pthread_t ht{};
    pthread_create(&ht, nullptr, mock_android_host, nullptr);
    pthread_detach(ht);

    void* gso = dlopen("/work/build/guest/vendor/lib64/passthrough/indirect/libdisplay_buffer_vdi_impl.z.so", RTLD_NOW);
    void* cso = dlopen("/work/build/guest/vendor/lib64/libdisplay_composer_vdi_impl.z.so", RTLD_NOW);
    CHECK(gso && cso, "dlopen guest gralloc & composer .z.so");

    auto pAlloc = (int32_t(*)(const BhrAllocInfo*, BhrBufferHandle**))dlsym(gso, "AllocMem");
    auto pFree  = (void(*)(BhrBufferHandle*))dlsym(gso, "FreeMem");
    auto pInit  = (int32_t(*)(uint32_t))dlsym(cso, "InitDisplay");
    auto pDeinit= (int32_t(*)(uint32_t))dlsym(cso, "DeinitDisplay");
    auto pMode  = (int32_t(*)(uint32_t, Mode*))dlsym(cso, "GetDisplayActiveMode");
    auto pCLay  = (int32_t(*)(uint32_t, uint32_t*))dlsym(cso, "CreateLayer");
    auto pSLBuf = (int32_t(*)(uint32_t, uint32_t, const BhrBufferHandle*, int32_t))dlsym(cso, "SetLayerBuffer");
    auto pCommit= (int32_t(*)(uint32_t, int32_t*))dlsym(cso, "Commit");
    CHECK(pAlloc && pFree && pInit && pMode && pCLay && pSLBuf && pCommit, "dlsym HAL symbols");

    // 1. 验证 InitDisplay 与 BHR_OP_HELLO 模式协商
    CHECK(pInit(0) == 0, "InitDisplay");
    Mode mode{};
    CHECK(pMode(0, &mode) == 0 && mode.w == 1080 && mode.h == 2400 && mode.rate == 120, "mode == 1080x2400@120Hz");

    // 2. 验证展示缓冲走宿主分配且 stride 回避 2048 字节倍数（512*4=2048 -> 2304）
    BhrAllocInfo dispInfo{512, 512, (1ull << 6) | (1ull << 8), 12 /* RGBA8888 */, 0};
    BhrBufferHandle* dispBuf = nullptr;
    CHECK(pAlloc(&dispInfo, &dispBuf) == 0 && dispBuf != nullptr, "AllocMem displayable");
    CHECK((dispBuf->stride & 2047) != 0, "display stride avoids 2048 multiple");

    // 3. 验证 CPU 快照缓冲走本地 64B 紧密对齐（720*4=2880, 64B 对齐）
    BhrAllocInfo cpuInfo{720, 1600, 3ull /* CPU_R|CPU_W */, 12, 0};
    BhrBufferHandle* cpuBuf = nullptr;
    CHECK(pAlloc(&cpuInfo, &cpuBuf) == 0 && cpuBuf != nullptr, "AllocMem cpu-tight");
    CHECK(cpuBuf->stride == 2880, "cpu snapshot tight 64B stride == 2880");

    // 4. 提交两帧验证 BHR_OP_SHOW
    uint32_t lid = 0;
    CHECK(pCLay(0, &lid) == 0 && lid == 1, "CreateLayer");
    CHECK(pSLBuf(0, lid, dispBuf, -1) == 0, "SetLayerBuffer");
    int32_t outFence = -1;
    CHECK(pCommit(0, &outFence) == 0, "Commit frame 1");
    CHECK(pCommit(0, &outFence) == 0, "Commit frame 2");
    usleep(50000);

    pFree(dispBuf);
    pFree(cpuBuf);
    usleep(50000);
    pDeinit(0);

    CHECK(g_allocs.load() == 1, "host saw 1 displayable alloc");
    CHECK(g_shows.load() == 2, "host saw 2 committed frames");
    CHECK(g_frees.load() == 1, "host saw 1 buffer free");
    printf("[m3_display_loopback] ALL HAL <-> PROTOCOL CHECKS PASSED (alloc=%d show=%d free=%d)\n",
           g_allocs.load(), g_shows.load(), g_frees.load());
    return 0;
}

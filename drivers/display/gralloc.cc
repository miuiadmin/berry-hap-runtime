// Guest 侧图形内存分配驱动（libdisplay_buffer_vdi_impl.z.so）：
// 严格区分“展示用缓冲 (AHardwareBuffer / bhr_row_display)”与“CPU 读快照缓冲 (memfd / bhr_row_tight 64B 对齐)”。
#include "common.h"
#include <sys/mman.h>
#include <sys/syscall.h>

namespace {

pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
int g_sock = -1;

int ensure_sock_locked() {
    if (g_sock < 0) g_sock = bhr_connect_host();
    return g_sock;
}

// 判定该缓冲是否用于 GPU/屏幕展示（否则走本地 64B 紧密步长 memfd，规避 PixelMap::clone 越界崩溃）
bool is_displayable(uint32_t fmt, uint64_t usage) {
    bool cpu_plain = !(usage & (1ull << 10)) &&
                     (((usage & 3ull) == 3ull) || ((usage & 1ull) && (usage & (1ull << 8)) && !(usage & (1ull << 6))));
    return bhr_to_android_fmt(fmt) != 0 && !cpu_plain && (usage & ((1ull << 6) | (1ull << 8) | (1ull << 10)));
}

} // namespace

struct BhrAllocInfo {
    uint32_t width;
    uint32_t height;
    uint64_t usage;
    uint32_t format;
    uint32_t expectedSize;
};

BHR_EXPORT int32_t AllocMem(const BhrAllocInfo* info, BhrBufferHandle** outHandle) {
    if (!info || !outHandle || info->width == 0 || info->height == 0) return -3;
    auto* h = static_cast<BhrBufferHandle*>(calloc(1, sizeof(BhrBufferHandle)));
    if (!h) return -1;
    h->fd = -1;
    h->width = (int32_t)info->width;
    h->height = (int32_t)info->height;
    h->format = (int32_t)info->format;
    h->usage = info->usage;
    h->reserveInts = 2;

    uint32_t bpp = bhr_bpp(info->format);
    if (is_displayable(info->format, info->usage)) {
        pthread_mutex_lock(&g_mu);
        int s = ensure_sock_locked();
        if (s >= 0) {
            BhrDispMsg req{};
            req.abi_version = BHR_DISP_ABI_VERSION;
            req.op = BHR_OP_ALLOC;
            req.width = (int32_t)info->width;
            req.height = (int32_t)info->height;
            req.fmt = info->format;
            req.usage = info->usage;
            BhrDispMsg rep{};
            int recv_fd = -1;
            if (bhr_send_msg(s, req, BHR_DISP_HEAD_SIZE) && bhr_recv_msg(s, rep, &recv_fd) && rep.buffer_id != 0) {
                h->fd = recv_fd;
                h->stride = (int32_t)(rep.stride ? rep.stride : bhr_row_display(info->width * bpp, bpp));
                h->size = h->stride * h->height;
                memcpy(&h->reserve[0], &rep.buffer_id, sizeof(uint64_t));
                pthread_mutex_unlock(&g_mu);
                *outHandle = h;
                return 0;
            }
            if (recv_fd >= 0) close(recv_fd);
        }
        pthread_mutex_unlock(&g_mu);
    }

    // CPU 快照 / 压缩纹理 blob / 离线路径：紧密 64 字节对齐 memfd（支持 format 38 超宽 ASTC blob）
    uint32_t stride = (info->format == 38) ? info->width : bhr_row_tight(info->width * bpp, bpp);
    uint64_t bytes = (uint64_t)stride * (uint64_t)info->height;
    if (info->expectedSize > bytes) bytes = info->expectedSize;
    if (bytes == 0) bytes = 4096;

    int mfd = (int)syscall(SYS_memfd_create, "bhr_buf", 1 /* MFD_CLOEXEC */);
    if (mfd < 0 || ftruncate(mfd, (off_t)bytes) != 0) {
        if (mfd >= 0) close(mfd);
        free(h);
        return -1;
    }
    h->fd = mfd;
    h->stride = (int32_t)stride;
    h->size = (int32_t)bytes;
    *outHandle = h;
    return 0;
}

BHR_EXPORT void FreeMem(BhrBufferHandle* h) {
    if (!h) return;
    uint64_t bid = 0;
    memcpy(&bid, &h->reserve[0], sizeof(uint64_t));
    if (bid != 0) {
        pthread_mutex_lock(&g_mu);
        int s = ensure_sock_locked();
        if (s >= 0) {
            BhrDispMsg req{};
            req.abi_version = BHR_DISP_ABI_VERSION;
            req.op = BHR_OP_FREE;
            req.buffer_id = bid;
            bhr_send_msg(s, req, BHR_DISP_HEAD_SIZE);
        }
        pthread_mutex_unlock(&g_mu);
    }
    if (h->virAddr) munmap(h->virAddr, (size_t)h->size);
    if (h->fd >= 0) close(h->fd);
    free(h);
}

BHR_EXPORT void* Mmap(BhrBufferHandle* h) {
    if (!h || h->fd < 0 || h->size <= 0) return nullptr;
    if (!h->virAddr) {
        void* p = mmap(nullptr, (size_t)h->size, PROT_READ | PROT_WRITE, MAP_SHARED, h->fd, 0);
        if (p == MAP_FAILED) return nullptr;
        h->virAddr = p;
    }
    return h->virAddr;
}

BHR_EXPORT int32_t Unmap(BhrBufferHandle* h) {
    if (!h || !h->virAddr) return 0;
    munmap(h->virAddr, (size_t)h->size);
    h->virAddr = nullptr;
    return 0;
}

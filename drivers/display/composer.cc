// Guest 侧显示合成驱动（libdisplay_composer_vdi_impl.z.so）：
// - 将 HarmonyOS 图层与缓冲区经 protocol/disp.h 零拷贝提交给 Android 宿主；
// - 启动期无 VSync 时提供 30 Hz 心跳防首帧卡死；
// - 追踪所有交出的 sync fence 并在若干帧后自动回收，杜绝 120 Hz 下 FD 耗尽崩溃。
#include "common.h"

namespace {

enum { OK = 0, FAIL = -1, BAD = -3, UNSUPPORTED = -5 };

struct Rect { int32_t x, y, w, h; };
struct Mode { int32_t w, h; uint32_t rate; int32_t id; };

struct Layer {
    bool used;
    uint32_t z;
    int32_t type;
    Rect dst, crop;
    uint8_t alpha;
    uint32_t fmt;
    uint64_t buffer_id;
    int32_t fence_fd;
    float hdr_ratio;
};

using VBlankCb = void (*)(uint32_t seq, uint64_t ns, void* data);
using HotPlugCb = void (*)(uint32_t devId, bool connected, void* data);

pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
int g_sock = -1;
bool g_started = false;
int32_t g_w = 1080, g_h = 2400, g_hz = 60, g_dpi = 420;
uint64_t g_seq = 0;
uint64_t g_frames = 0;
uint64_t g_last_vsync_ns = 0;
uint32_t g_vseq = 0;
bool g_vsync_on = false;
VBlankCb g_vblank_cb = nullptr;
void* g_vblank_data = nullptr;
Layer g_layers[65]{};

// Fence FD 防泄漏回收环（最多缓存 256 个已交出 fd，超 16 帧安全清理）
struct HandedFence { int fd; uint64_t frame; };
HandedFence g_fences[256]{};
uint32_t g_fhead = 0, g_ftail = 0;

void reap_handed_fences_locked() {
    while (g_ftail != g_fhead) {
        HandedFence& hf = g_fences[g_ftail & 255];
        if ((g_fhead - g_ftail) < 240 && hf.frame + 16 > g_frames) return;
        if (hf.fd >= 0) close(hf.fd);
        hf.fd = -1;
        g_ftail++;
    }
}

void fire_vsync(uint64_t ns) {
    pthread_mutex_lock(&g_mu);
    g_last_vsync_ns = bhr_now_ns();
    VBlankCb cb = g_vsync_on ? g_vblank_cb : nullptr;
    void* ud = g_vblank_data;
    uint32_t seq = ++g_vseq;
    pthread_mutex_unlock(&g_mu);
    if (cb) cb(seq, ns, ud);
}

void* rx_thread(void*) {
    BhrDispMsg m{};
    while (g_sock >= 0 && bhr_recv_msg(g_sock, m)) {
        if (m.abi_version != BHR_DISP_ABI_VERSION) continue;
        if (m.op == BHR_OP_VSYNC) fire_vsync(m.seq);
    }
    return nullptr;
}

// 启动期 30 Hz 保底节拍：即使宿主 Surface 尚未可见，也能推进首帧渲染
void* boot_beat_thread(void*) {
    while (g_started) {
        usleep(33333);
        if (bhr_now_ns() - g_last_vsync_ns > 150000000ull) {
            fire_vsync(bhr_now_ns());
        }
    }
    return nullptr;
}

int ensure_started_locked() {
    if (g_started) return OK;
    g_sock = bhr_connect_host();
    if (g_sock < 0) return FAIL;
    BhrDispMsg req{};
    req.abi_version = BHR_DISP_ABI_VERSION;
    req.op = BHR_OP_DISPLAY;
    BhrDispMsg rep{};
    if (!bhr_send_msg(g_sock, req, BHR_DISP_HEAD_SIZE) ||
        !bhr_recv_msg(g_sock, rep) ||
        rep.op != BHR_OP_HELLO) {
        close(g_sock);
        g_sock = -1;
        return FAIL;
    }
    g_w = rep.width;
    g_h = rep.height;
    g_hz = rep.refresh_hz > 0 ? rep.refresh_hz : 60;
    g_dpi = rep.dpi > 0 ? rep.dpi : 420;
    g_started = true;
    g_last_vsync_ns = bhr_now_ns();
    pthread_t t1{}, t2{};
    pthread_create(&t1, nullptr, rx_thread, nullptr);
    pthread_detach(t1);
    pthread_create(&t2, nullptr, boot_beat_thread, nullptr);
    pthread_detach(t2);
    return OK;
}

} // namespace

BHR_EXPORT int32_t InitDisplay(uint32_t dev) {
    if (dev != 0) return BAD;
    pthread_mutex_lock(&g_mu);
    int r = ensure_started_locked();
    pthread_mutex_unlock(&g_mu);
    return r;
}

BHR_EXPORT int32_t DeinitDisplay(uint32_t dev) {
    if (dev != 0) return BAD;
    pthread_mutex_lock(&g_mu);
    g_started = false;
    if (g_sock >= 0) { close(g_sock); g_sock = -1; }
    while (g_ftail != g_fhead) {
        if (g_fences[g_ftail & 255].fd >= 0) close(g_fences[g_ftail & 255].fd);
        g_ftail++;
    }
    pthread_mutex_unlock(&g_mu);
    return OK;
}

BHR_EXPORT int32_t RegHotPlugCallback(HotPlugCb cb, void* data) {
    if (InitDisplay(0) != OK) return FAIL;
    if (cb) cb(0, true, data);
    return OK;
}

BHR_EXPORT int32_t RegDisplayVBlankCallback(uint32_t dev, VBlankCb cb, void* data) {
    if (dev != 0) return BAD;
    pthread_mutex_lock(&g_mu);
    g_vblank_cb = cb;
    g_vblank_data = data;
    pthread_mutex_unlock(&g_mu);
    return OK;
}

BHR_EXPORT int32_t SetDisplayVsyncEnabled(uint32_t dev, bool enabled) {
    if (dev != 0) return BAD;
    pthread_mutex_lock(&g_mu);
    g_vsync_on = enabled;
    pthread_mutex_unlock(&g_mu);
    return OK;
}

BHR_EXPORT int32_t GetDisplayActiveMode(uint32_t dev, Mode* outMode) {
    if (dev != 0 || !outMode) return BAD;
    pthread_mutex_lock(&g_mu);
    outMode->w = g_w;
    outMode->h = g_h;
    outMode->rate = (uint32_t)g_hz;
    outMode->id = 0;
    pthread_mutex_unlock(&g_mu);
    return OK;
}

BHR_EXPORT int32_t CreateLayer(uint32_t dev, uint32_t* outId) {
    if (dev != 0 || !outId) return BAD;
    pthread_mutex_lock(&g_mu);
    for (uint32_t i = 1; i <= 64; i++) {
        if (!g_layers[i].used) {
            memset(&g_layers[i], 0, sizeof(Layer));
            g_layers[i].used = true;
            g_layers[i].alpha = 255;
            g_layers[i].fence_fd = -1;
            *outId = i;
            pthread_mutex_unlock(&g_mu);
            return OK;
        }
    }
    pthread_mutex_unlock(&g_mu);
    return FAIL;
}

BHR_EXPORT int32_t DestroyLayer(uint32_t dev, uint32_t id) {
    if (dev != 0 || id == 0 || id > 64) return BAD;
    pthread_mutex_lock(&g_mu);
    if (!g_layers[id].used) { pthread_mutex_unlock(&g_mu); return BAD; }
    if (g_layers[id].fence_fd >= 0) close(g_layers[id].fence_fd);
    g_layers[id].used = false;
    g_layers[id].fence_fd = -1;
    pthread_mutex_unlock(&g_mu);
    return OK;
}

BHR_EXPORT int32_t SetLayerBuffer(uint32_t dev, uint32_t id, const BhrBufferHandle* h, int32_t fence) {
    if (dev != 0 || id == 0 || id > 64 || !h) return BAD;
    pthread_mutex_lock(&g_mu);
    if (!g_layers[id].used) { pthread_mutex_unlock(&g_mu); return BAD; }
    if (g_layers[id].fence_fd >= 0) close(g_layers[id].fence_fd);
    g_layers[id].fence_fd = fence;
    g_layers[id].fmt = (uint32_t)h->format;
    memcpy(&g_layers[id].buffer_id, &h->reserve[0], sizeof(uint64_t));
    if (g_layers[id].crop.w == 0) {
        g_layers[id].crop = {0, 0, h->width, h->height};
    }
    if (g_layers[id].dst.w == 0) {
        g_layers[id].dst = {0, 0, g_w, g_h};
    }
    pthread_mutex_unlock(&g_mu);
    return OK;
}

BHR_EXPORT int32_t SetLayerZorder(uint32_t dev, uint32_t id, uint32_t z) {
    if (dev != 0 || id == 0 || id > 64) return BAD;
    pthread_mutex_lock(&g_mu);
    if (g_layers[id].used) g_layers[id].z = z;
    pthread_mutex_unlock(&g_mu);
    return OK;
}

BHR_EXPORT int32_t SetLayerRegion(uint32_t dev, uint32_t id, const Rect* r) {
    if (dev != 0 || id == 0 || id > 64 || !r) return BAD;
    pthread_mutex_lock(&g_mu);
    if (g_layers[id].used) g_layers[id].dst = *r;
    pthread_mutex_unlock(&g_mu);
    return OK;
}

BHR_EXPORT int32_t Commit(uint32_t dev, int32_t* outFence) {
    if (dev != 0 || !outFence) return BAD;
    *outFence = -1;
    pthread_mutex_lock(&g_mu);
    if (!g_started || g_sock < 0) { pthread_mutex_unlock(&g_mu); return FAIL; }
    reap_handed_fences_locked();

    // 按 Z 轴排序挑选待合成图层
    uint32_t order[BHR_DISP_MAX_LAYERS];
    uint32_t cnt = 0;
    for (uint32_t i = 1; i <= 64 && cnt < BHR_DISP_MAX_LAYERS; i++) {
        if (!g_layers[i].used || g_layers[i].buffer_id == 0) continue;
        uint32_t k = cnt++;
        while (k > 0 && g_layers[order[k - 1]].z > g_layers[i].z) {
            order[k] = order[k - 1];
            k--;
        }
        order[k] = i;
    }
    if (cnt == 0) { pthread_mutex_unlock(&g_mu); return OK; }

    BhrDispMsg msg{};
    msg.abi_version = BHR_DISP_ABI_VERSION;
    msg.op = BHR_OP_SHOW;
    msg.seq = ++g_seq;
    msg.layer_count = cnt;
    int fds[BHR_DISP_MAX_LAYERS];
    int nfds = 0;
    for (uint32_t i = 0; i < cnt; i++) {
        Layer& l = g_layers[order[i]];
        BhrDispLayer& dl = msg.layers[i];
        dl.buffer_id = l.buffer_id;
        dl.dst[0] = l.dst.x; dl.dst[1] = l.dst.y; dl.dst[2] = l.dst.w; dl.dst[3] = l.dst.h;
        dl.crop[0] = l.crop.x; dl.crop[1] = l.crop.y; dl.crop[2] = l.crop.w; dl.crop[3] = l.crop.h;
        dl.alpha = (float)l.alpha / 255.0f;
        dl.fmt = l.fmt;
        dl.hdr_ratio = l.hdr_ratio;
        dl.fence_idx = -1;
        if (l.fence_fd >= 0) {
            dl.fence_idx = nfds;
            fds[nfds++] = l.fence_fd;
            l.fence_fd = -1;
        }
    }

    size_t len = BHR_DISP_HEAD_SIZE + (size_t)cnt * sizeof(BhrDispLayer);
    bool ok = bhr_send_msg(g_sock, msg, len, fds, nfds);
    for (int i = 0; i < nfds; i++) close(fds[i]);
    g_frames++;
    pthread_mutex_unlock(&g_mu);
    return ok ? OK : FAIL;
}

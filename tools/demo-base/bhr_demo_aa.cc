// 开源极简演示底座 /system/bin/aa：
// 在真实 Android 15 的 libbhr_exec.so + 改写版 ld-musl 沙箱内动态加载 Guest Display HAL (.z.so)，
// 通过 AHardwareBuffer -> ASurfaceControl 实时渲染图形帧、响应触摸波纹并在收到 KEY_BACK 时通知宿主退回虚拟空间桌面。
#include <dlfcn.h>
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "common.h"

struct BhrInputEvent { int64_t tv_sec, tv_usec; uint16_t type, code; int32_t value; };
enum { BHR_EV_KEY = 1, BHR_EV_ABS = 3, BHR_ABS_MT_X = 0x35, BHR_ABS_MT_Y = 0x36 };

struct BhrAllocInfo { uint32_t width, height; uint64_t usage; uint32_t format, expectedSize; };
struct Mode { int32_t w, h; uint32_t rate; int32_t id; };

// 紧凑 5x7 ASCII 像素点阵字库（A-Z, 0-9, 常用标点），零外部字体依赖
static const uint8_t* glyph5x7(char ch) {
    if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
    static const uint8_t kBlank[7] = {0,0,0,0,0,0,0};
    struct G { char c; uint8_t r[7]; };
    static const G kFont[] = {
        {'A',{0x0e,0x11,0x11,0x1f,0x11,0x11,0x11}}, {'B',{0x1e,0x11,0x11,0x1e,0x11,0x11,0x1e}},
        {'C',{0x0e,0x11,0x10,0x10,0x10,0x11,0x0e}}, {'D',{0x1e,0x11,0x11,0x11,0x11,0x11,0x1e}},
        {'E',{0x1f,0x10,0x10,0x1e,0x10,0x10,0x1f}}, {'F',{0x1f,0x10,0x10,0x1e,0x10,0x10,0x10}},
        {'G',{0x0e,0x11,0x10,0x17,0x11,0x11,0x0f}}, {'H',{0x11,0x11,0x11,0x1f,0x11,0x11,0x11}},
        {'I',{0x0e,0x04,0x04,0x04,0x04,0x04,0x0e}}, {'J',{0x07,0x02,0x02,0x02,0x12,0x12,0x0c}},
        {'K',{0x11,0x12,0x14,0x18,0x14,0x12,0x11}}, {'L',{0x10,0x10,0x10,0x10,0x10,0x10,0x1f}},
        {'M',{0x11,0x1b,0x15,0x15,0x11,0x11,0x11}}, {'N',{0x11,0x19,0x15,0x13,0x11,0x11,0x11}},
        {'O',{0x0e,0x11,0x11,0x11,0x11,0x11,0x0e}}, {'P',{0x1e,0x11,0x11,0x1e,0x10,0x10,0x10}},
        {'Q',{0x0e,0x11,0x11,0x11,0x15,0x12,0x0d}}, {'R',{0x1e,0x11,0x11,0x1e,0x14,0x12,0x11}},
        {'S',{0x0f,0x10,0x10,0x0e,0x01,0x01,0x1e}}, {'T',{0x1f,0x04,0x04,0x04,0x04,0x04,0x04}},
        {'U',{0x11,0x11,0x11,0x11,0x11,0x11,0x0e}}, {'V',{0x11,0x11,0x11,0x11,0x11,0x0a,0x04}},
        {'W',{0x11,0x11,0x11,0x15,0x15,0x1b,0x11}}, {'X',{0x11,0x11,0x0a,0x04,0x0a,0x11,0x11}},
        {'Y',{0x11,0x11,0x0a,0x04,0x04,0x04,0x04}}, {'Z',{0x1f,0x01,0x02,0x04,0x08,0x10,0x1f}},
        {'0',{0x0e,0x11,0x13,0x15,0x19,0x11,0x0e}}, {'1',{0x04,0x0c,0x04,0x04,0x04,0x04,0x0e}},
        {'2',{0x0e,0x11,0x01,0x06,0x08,0x10,0x1f}}, {'3',{0x1e,0x01,0x01,0x0e,0x01,0x01,0x1e}},
        {'4',{0x02,0x06,0x0a,0x12,0x1f,0x02,0x02}}, {'5',{0x1f,0x10,0x1e,0x01,0x01,0x11,0x0e}},
        {'6',{0x0e,0x10,0x10,0x1e,0x11,0x11,0x0e}}, {'7',{0x1f,0x01,0x02,0x04,0x08,0x08,0x08}},
        {'8',{0x0e,0x11,0x11,0x0e,0x11,0x11,0x0e}}, {'9',{0x0e,0x11,0x11,0x0f,0x01,0x01,0x0e}},
        {':',{0x00,0x04,0x04,0x00,0x04,0x04,0x00}}, {'.',{0x00,0x00,0x00,0x00,0x00,0x0c,0x0c}},
        {'-',{0x00,0x00,0x00,0x1f,0x00,0x00,0x00}}, {'+',{0x00,0x04,0x04,0x1f,0x04,0x04,0x00}},
        {'#',{0x0a,0x0a,0x1f,0x0a,0x1f,0x0a,0x0a}}, {'(',{0x02,0x04,0x08,0x08,0x08,0x04,0x02}},
        {')',{0x08,0x04,0x02,0x02,0x02,0x04,0x08}}, {',',{0x00,0x00,0x00,0x00,0x04,0x04,0x08}},
        {'/',{0x01,0x02,0x02,0x04,0x08,0x08,0x10}}, {'=',{0x00,0x00,0x1f,0x00,0x1f,0x00,0x00}},
    };
    for (const auto& g : kFont) if (g.c == ch) return g.r;
    return kBlank;
}

static inline uint32_t rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) {
    return (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
}

static void fill_rect(uint8_t* base, uint32_t stride, int w, int h, int rx, int ry, int rw, int rh, uint32_t col) {
    int x0 = rx < 0 ? 0 : rx, y0 = ry < 0 ? 0 : ry;
    int x1 = rx + rw > w ? w : rx + rw, y1 = ry + rh > h ? h : ry + rh;
    for (int y = y0; y < y1; y++) {
        auto* row = reinterpret_cast<uint32_t*>(base + (size_t)y * stride);
        for (int x = x0; x < x1; x++) row[x] = col;
    }
}

static void draw_circle(uint8_t* base, uint32_t stride, int w, int h, int cx, int cy, int r, int thick, uint32_t col) {
    int x0 = cx - r < 0 ? 0 : cx - r, x1 = cx + r >= w ? w - 1 : cx + r;
    int y0 = cy - r < 0 ? 0 : cy - r, y1 = cy + r >= h ? h - 1 : cy + r;
    int r2_out = r * r;
    int r_in = r - thick; if (r_in < 0) r_in = 0;
    int r2_in = r_in * r_in;
    for (int y = y0; y <= y1; y++) {
        auto* row = reinterpret_cast<uint32_t*>(base + (size_t)y * stride);
        int dy = y - cy;
        for (int x = x0; x <= x1; x++) {
            int dx = x - cx;
            int d2 = dx * dx + dy * dy;
            if (d2 <= r2_out && d2 >= r2_in) row[x] = col;
        }
    }
}

static void draw_text(uint8_t* base, uint32_t stride, int w, int h, int x, int y, int scale, const char* s, uint32_t col) {
    for (int i = 0; s[i]; i++) {
        const uint8_t* g = glyph5x7(s[i]);
        for (int r = 0; r < 7; r++) {
            for (int c = 0; c < 5; c++) {
                if (g[r] & (1u << (4 - c))) {
                    fill_rect(base, stride, w, h, x + (i * 6 + c) * scale, y + r * scale, scale, scale, col);
                }
            }
        }
    }
}

static void notify_focus_exit() {
    int s = bhr_connect_host();
    if (s < 0) return;
    BhrDispMsg m{};
    m.abi_version = BHR_DISP_ABI_VERSION;
    m.op = BHR_OP_FOCUS;
    m.layer_count = 0; // 0 = 应用退出，焦点回落隐藏桌面 -> 宿主关闭窗口回虚拟空间
    bhr_send_msg(s, m, BHR_DISP_HEAD_SIZE);
    close(s);
}

int main(int argc, char** argv) {
    const char* bundle = "com.berry.demo";
    const char* ability = "EntryAbility";
    for (int i = 1; i + 1 < argc; i++) {
        if (strcmp(argv[i], "-b") == 0) bundle = argv[i + 1];
        else if (strcmp(argv[i], "-a") == 0) ability = argv[i + 1];
    }

    void* gso = dlopen("/vendor/lib64/passthrough/indirect/libdisplay_buffer_vdi_impl.z.so", RTLD_NOW);
    void* cso = dlopen("/vendor/lib64/libdisplay_composer_vdi_impl.z.so", RTLD_NOW);
    if (!gso || !cso) {
        fprintf(stderr, "[bhr-demo-aa] dlopen HAL failed: %s\n", dlerror());
        return 1;
    }

    auto pAlloc  = (int32_t(*)(const BhrAllocInfo*, BhrBufferHandle**))dlsym(gso, "AllocMem");
    auto pMmap   = (void*(*)(BhrBufferHandle*))dlsym(gso, "Mmap");
    auto pFree   = (void(*)(BhrBufferHandle*))dlsym(gso, "FreeMem");
    auto pInit   = (int32_t(*)(uint32_t))dlsym(cso, "InitDisplay");
    auto pMode   = (int32_t(*)(uint32_t, Mode*))dlsym(cso, "GetDisplayActiveMode");
    auto pCLay   = (int32_t(*)(uint32_t, uint32_t*))dlsym(cso, "CreateLayer");
    auto pSLBuf  = (int32_t(*)(uint32_t, uint32_t, const BhrBufferHandle*, int32_t))dlsym(cso, "SetLayerBuffer");
    auto pCommit = (int32_t(*)(uint32_t, int32_t*))dlsym(cso, "Commit");

    // 最多等待 3 秒让 Android 宿主显示套接字就绪
    int init_rc = -1;
    for (int tries = 0; tries < 30 && init_rc != 0; tries++) {
        init_rc = pInit(0);
        if (init_rc != 0) usleep(100000);
    }
    if (init_rc != 0) return 2;

    Mode mode{1080, 2400, 60, 0};
    pMode(0, &mode);
    int w = mode.w > 0 ? mode.w : 1080;
    int h = mode.h > 0 ? mode.h : 2400;

    BhrAllocInfo info{(uint32_t)w, (uint32_t)h, (1ull << 6) | (1ull << 8), 12 /* RGBA8888 */, 0};
    BhrBufferHandle* buf = nullptr;
    if (pAlloc(&info, &buf) != 0 || !buf) return 3;
    auto* pixels = static_cast<uint8_t*>(pMmap(buf));
    if (!pixels) return 4;

    uint32_t lid = 0;
    pCLay(0, &lid);

    int tfd = open("/dev/input/event0", O_RDONLY | O_NONBLOCK);
    int kfd = open("/dev/input/event1", O_RDONLY | O_NONBLOCK);
    int tx = w / 2, ty = h * 2 / 3;
    int touch_count = 0;
    bool exit_requested = false;

    for (uint32_t frame = 1; !exit_requested; frame++) {
        // 1. 消费非阻塞触摸与按键事件
        BhrInputEvent ev{};
        while (tfd >= 0 && read(tfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type == BHR_EV_ABS && ev.code == BHR_ABS_MT_X) tx = ev.value;
            else if (ev.type == BHR_EV_ABS && ev.code == BHR_ABS_MT_Y) { ty = ev.value; touch_count++; }
        }
        while (kfd >= 0 && read(kfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type == BHR_EV_KEY && ev.code == 158 /* KEY_BACK */ && ev.value == 1) {
                exit_requested = true;
            }
        }

        // 2. 绘制深紫树莓主题首帧界面（证明 Guest ARM64 musl -> AHardwareBuffer -> ASurfaceControl 像素贯通）
        for (int y = 0; y < h; y++) {
            auto* row = reinterpret_cast<uint32_t*>(pixels + (size_t)y * (uint32_t)buf->stride);
            uint8_t r = (uint8_t)(16 + (y * 18) / h);
            uint8_t g = (uint8_t)(10 + (y * 10) / h);
            uint8_t b = (uint8_t)(34 + (y * 46) / h);
            uint32_t bg = rgba(r, g, b);
            for (int x = 0; x < w; x++) row[x] = bg;
        }

        // 顶部品牌卡片
        fill_rect(pixels, (uint32_t)buf->stride, w, h, 64, 180, w - 128, 340, rgba(35, 24, 68));
        fill_rect(pixels, (uint32_t)buf->stride, w, h, 64, 180, w - 128, 10, rgba(167, 139, 250));
        draw_text(pixels, (uint32_t)buf->stride, w, h, 110, 240, 7, "BERRY HAP RUNTIME", rgba(245, 240, 255));
        draw_text(pixels, (uint32_t)buf->stride, w, h, 110, 330, 5, "FIRST FRAME LIVE ON ANDROID", rgba(167, 139, 250));
        draw_text(pixels, (uint32_t)buf->stride, w, h, 110, 410, 4, "ROOTLESS ARM64 MUSL + ASURFACECONTROL", rgba(148, 163, 184));

        // 应用信息卡片
        fill_rect(pixels, (uint32_t)buf->stride, w, h, 64, 580, w - 128, 520, rgba(26, 19, 52));
        char line1[96], line2[96], line3[96], line4[96];
        snprintf(line1, sizeof(line1), "BUNDLE: %s", bundle);
        snprintf(line2, sizeof(line2), "ABILITY: %s", ability);
        snprintf(line3, sizeof(line3), "SANDBOX UID=%u  PID=%d  %dx%d", getuid(), getpid(), w, h);
        snprintf(line4, sizeof(line4), "FRAME #%u  TOUCH=(%d,%d) N=%d", frame, tx, ty, touch_count);
        draw_text(pixels, (uint32_t)buf->stride, w, h, 104, 640, 5, line1, rgba(255, 255, 255));
        draw_text(pixels, (uint32_t)buf->stride, w, h, 104, 740, 5, line2, rgba(216, 180, 254));
        draw_text(pixels, (uint32_t)buf->stride, w, h, 104, 860, 4, line3, rgba(134, 239, 172));
        draw_text(pixels, (uint32_t)buf->stride, w, h, 104, 960, 4, line4, rgba(125, 211, 252));

        // 实时动态波纹（跟随触摸坐标）
        int pulse = 70 + (int)((frame * 6) % 140);
        draw_circle(pixels, (uint32_t)buf->stride, w, h, tx, ty, pulse, 10, rgba(192, 132, 252));
        draw_circle(pixels, (uint32_t)buf->stride, w, h, tx, ty, 38, 38, rgba(244, 114, 182));

        draw_text(pixels, (uint32_t)buf->stride, w, h, 140, h - 220, 4, "PRESS BACK TO RETURN TO SPACE", rgba(203, 213, 225));

        pSLBuf(0, lid, buf, -1);
        int32_t fence = -1;
        pCommit(0, &fence);
        usleep(33000); // ~30 fps 稳定流畅
    }

    if (tfd >= 0) close(tfd);
    if (kfd >= 0) close(kfd);
    pFree(buf);
    notify_focus_exit();
    return 0;
}

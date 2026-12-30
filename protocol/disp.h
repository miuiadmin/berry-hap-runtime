// Berry HAP Runtime — Guest HAL (drivers/) 与 Android 宿主 (native/) 唯一共享二进制协议真相源。
// 修改本文件必须递增 BHR_DISP_ABI_VERSION 并双端同步重编。
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define BHR_DISP_ABI_VERSION 1u
#define BHR_DISP_MAX_LAYERS  12u
#define BHR_USAGE_GPU_DIRECT (1ull << 62) // 请求纯零拷贝 AHardwareBuffer 句柄（Turnip/PanVK GPU 渲染直通）

enum BhrDispOp : uint32_t {
    BHR_OP_ALLOC   = 1,
    BHR_OP_FREE    = 2,
    BHR_OP_DISPLAY = 3,
    BHR_OP_SHOW    = 4,
    BHR_OP_HELLO   = 5,
    BHR_OP_VSYNC   = 6,
    BHR_OP_DONE    = 7,
    BHR_OP_AUDIO   = 8,
    BHR_OP_VIDEO   = 9,
    BHR_OP_POWER   = 10,
    BHR_OP_LIGHT   = 11,
    BHR_OP_FOCUS   = 12, // 通知宿主前台窗口焦点变化（1=应用窗口前台, 0=回落至系统桌面层）
};

struct BhrDispLayer {
    uint64_t buffer_id;
    int32_t  dst[4];    // x, y, w, h
    int32_t  crop[4];   // x, y, w, h
    float    alpha;
    uint32_t fmt;
    uint32_t flags;     // bit0: solid color, bit1: opaque, bits2..3: 90-deg CW rotation
    uint32_t color;
    int32_t  fence_idx; // SCM_RIGHTS fd 数组下标，-1 表示无 fence
    float    hdr_ratio; // HDR SDRBrightnessRatio 倒数，0 或 1 表示普通 SDR
};

struct BhrDispMsg {
    uint32_t abi_version;
    uint32_t op;
    uint32_t layer_count;
    uint32_t fmt;
    uint64_t seq;
    uint64_t buffer_id;
    int32_t  width;
    int32_t  height;
    int32_t  refresh_hz;
    int32_t  dpi;
    uint32_t stride;
    uint32_t pad0;
    uint64_t usage;
    uint64_t byte_size;
    struct BhrDispLayer layers[BHR_DISP_MAX_LAYERS];
};

#define BHR_DISP_HEAD_SIZE offsetof(struct BhrDispMsg, layers)

#ifdef __cplusplus
static_assert(sizeof(BhrDispLayer) == 64, "BhrDispLayer must stay 64 bytes aligned");
static_assert(BHR_DISP_HEAD_SIZE == 72, "BhrDispMsg header size mismatch");
#endif

// ---- 行步长计算铁律（规避花屏与 PixelMap::clone 越界崩溃） ----
static inline uint32_t bhr_bpp(uint32_t ohos_fmt) {
    switch (ohos_fmt) {
        case 0: case 40: return 1;
        case 3: case 4: case 5: case 6: case 14: case 15: case 41: return 2;
        case 13: return 3;
        case 39: return 8; // RGBA16F
        default: return 4;
    }
}

// 展示用缓冲步长：回避 2048 字节倍数以匹配 Android AHardwareBuffer 硬件分配器约束
static inline uint32_t bhr_row_display(uint32_t row_bytes, uint32_t bpp) {
    uint32_t align = (bpp == 8) ? 512u : 256u;
    uint32_t s = (row_bytes + align - 1u) & ~(align - 1u);
    return (s & 2047u) ? s : (s + align);
}

// CPU 读快照缓冲步长：紧密 64 字节对齐（避免 PixelMap::clone 越界写崩 render_service）
static inline uint32_t bhr_row_tight(uint32_t row_bytes, uint32_t bpp) {
    uint32_t align = (bpp == 8) ? 128u : 64u;
    return (row_bytes + align - 1u) & ~(align - 1u);
}

// HarmonyOS PixelFormat -> Android AHardwareBuffer_Format（0 表示不由宿主分配）
static inline uint32_t bhr_to_android_fmt(uint32_t ohos_fmt) {
    switch (ohos_fmt) {
        case 3:  return 4;    // RGB_565
        case 11: return 2;    // RGBX_8888
        case 12: return 1;    // RGBA_8888
        case 34: return 0x2b; // R10G10B10A2_UNORM (HDR)
        case 39: return 0x16; // R16G16B16A16_FLOAT
        default: return 0;
    }
}

// 音频环形缓冲区共享头（AAudio 低延迟模式 + 自适应填充片数）
struct BhrAudioRing {
    uint32_t write_frames;
    uint32_t read_frames;
    uint32_t tick;
    uint32_t capacity_frames;
    uint32_t hw_queued;
    uint32_t underruns;
    uint32_t target_fill;
    uint32_t stopped;
};

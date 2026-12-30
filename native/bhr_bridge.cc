// Android 宿主侧 JNI + ASurfaceControl / AHardwareBuffer 零拷贝显示服务桥接（libbhr_native.so）。
#include <jni.h>
#include <aaudio/AAudio.h>
#include <android/hardware_buffer.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <android/surface_control.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <pthread.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <atomic>
#include <mutex>
#include <string>
#include <unordered_map>

#include "disp.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO,  "bhr_native", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN,  "bhr_native", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "bhr_native", __VA_ARGS__)

namespace {

struct AudioSession {
    AAudioStream* stream = nullptr;
    int mem_fd = -1;
    void* map_base = nullptr;
    size_t map_size = 0;
    BhrAudioRing* ring = nullptr;
    uint8_t* pcm = nullptr;
    uint32_t frame_bytes = 4;
};

struct HostBuffer {
    AHardwareBuffer* ahb = nullptr;
    int mem_fd = -1;
    void* mem_ptr = nullptr;
    size_t mem_size = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    uint32_t bpp = 4;
};

struct DisplayHost {
    std::mutex mu;
    ANativeWindow* window = nullptr;
    ASurfaceControl* root_sc = nullptr;
    ASurfaceControl* layer_scs[BHR_DISP_MAX_LAYERS]{};
    int listen_fd = -1;
    int client_fd = -1;
    int touch_fifo_fd = -1;
    int key_fifo_fd = -1;
    AudioSession audio{};
    pthread_t thread{};
    std::atomic<bool> running{false};
    std::atomic<uint64_t> frames_presented{0};
    // 1=目标鸿蒙应用在前台, 0=焦点已退回隐藏的 sceneboard 桌面层（通知 AppSessionActivity 自动回虚拟空间）
    std::atomic<int32_t> app_in_foreground{1};
    int32_t width = 1080;
    int32_t height = 2400;
    int32_t refresh_hz = 60;
    int32_t dpi = 420;
    uint64_t next_buf_id = 1;
    std::unordered_map<uint64_t, HostBuffer> buffers;
};

DisplayHost g_host;

bool send_msg_fd(int fd, const BhrDispMsg& m, size_t len, int attach_fd) {
    struct iovec iov = {const_cast<BhrDispMsg*>(&m), len};
    alignas(8) char cbuf[64]{};
    struct msghdr mh{};
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    if (attach_fd >= 0) {
        mh.msg_control = cbuf;
        mh.msg_controllen = CMSG_SPACE(sizeof(int));
        struct cmsghdr* c = CMSG_FIRSTHDR(&mh);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(c), &attach_fd, sizeof(int));
    }
    return sendmsg(fd, &mh, MSG_NOSIGNAL) == (ssize_t)len;
}

aaudio_data_callback_result_t aaudio_cb(AAudioStream*, void* userData, void* audioData, int32_t numFrames) {
    auto* a = static_cast<AudioSession*>(userData);
    if (!a || !a->ring || __atomic_load_n(&a->ring->stopped, __ATOMIC_ACQUIRE)) {
        memset(audioData, 0, (size_t)numFrames * a->frame_bytes);
        return AAUDIO_CALLBACK_RESULT_STOP;
    }
    uint32_t cap = __atomic_load_n(&a->ring->capacity_frames, __ATOMIC_ACQUIRE);
    uint32_t wr = __atomic_load_n(&a->ring->write_frames, __ATOMIC_ACQUIRE);
    uint32_t rd = __atomic_load_n(&a->ring->read_frames, __ATOMIC_RELAXED);
    uint32_t avail = wr - rd;
    uint32_t want = (uint32_t)numFrames;
    auto* dst = static_cast<uint8_t*>(audioData);

    if (avail < want) {
        // 欠载时补零并自适应提升 target_fill 片数，避免省电模式断音
        uint32_t got = avail;
        for (uint32_t i = 0; i < got; i++) {
            memcpy(dst + (size_t)i * a->frame_bytes, a->pcm + (size_t)((rd + i) % cap) * a->frame_bytes, a->frame_bytes);
        }
        memset(dst + (size_t)got * a->frame_bytes, 0, (size_t)(want - got) * a->frame_bytes);
        __atomic_store_n(&a->ring->read_frames, rd + got, __ATOMIC_RELEASE);
        __atomic_fetch_add(&a->ring->underruns, 1u, __ATOMIC_RELAXED);
        uint32_t tf = __atomic_load_n(&a->ring->target_fill, __ATOMIC_RELAXED);
        if (tf < 8u) __atomic_store_n(&a->ring->target_fill, tf + 1u, __ATOMIC_RELAXED);
    } else {
        for (uint32_t i = 0; i < want; i++) {
            memcpy(dst + (size_t)i * a->frame_bytes, a->pcm + (size_t)((rd + i) % cap) * a->frame_bytes, a->frame_bytes);
        }
        __atomic_store_n(&a->ring->read_frames, rd + want, __ATOMIC_RELEASE);
    }
    __atomic_fetch_add(&a->ring->tick, 1u, __ATOMIC_RELEASE);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void close_audio_locked() {
    if (g_host.audio.stream) {
        AAudioStream_requestStop(g_host.audio.stream);
        AAudioStream_close(g_host.audio.stream);
        g_host.audio.stream = nullptr;
    }
    if (g_host.audio.map_base) {
        munmap(g_host.audio.map_base, g_host.audio.map_size);
        g_host.audio.map_base = nullptr;
    }
    if (g_host.audio.mem_fd >= 0) {
        close(g_host.audio.mem_fd);
        g_host.audio.mem_fd = -1;
    }
    g_host.audio.ring = nullptr;
    g_host.audio.pcm = nullptr;
}

int open_audio_session_locked(int32_t sampleRate, int32_t channels, uint64_t& outSize) {
    close_audio_locked();
    uint32_t ch = (channels > 0 && channels <= 8) ? (uint32_t)channels : 2u;
    uint32_t sr = (sampleRate >= 8000 && sampleRate <= 192000) ? (uint32_t)sampleRate : 48000u;
    uint32_t frame_bytes = ch * 2u;
    uint32_t cap_frames = sr / 2u; // 500 ms 环形缓冲
    size_t total = 4096u + (size_t)cap_frames * frame_bytes;

    int mfd = (int)syscall(SYS_memfd_create, "bhr_audio_ring", 1 /* MFD_CLOEXEC */);
    if (mfd < 0 || ftruncate(mfd, (off_t)total) != 0) {
        if (mfd >= 0) close(mfd);
        return -1;
    }
    void* base = mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
    if (base == MAP_FAILED) {
        close(mfd);
        return -1;
    }
    memset(base, 0, 4096);
    auto* ring = static_cast<BhrAudioRing*>(base);
    ring->capacity_frames = cap_frames;
    ring->target_fill = 3u;

    g_host.audio.mem_fd = mfd;
    g_host.audio.map_base = base;
    g_host.audio.map_size = total;
    g_host.audio.ring = ring;
    g_host.audio.pcm = static_cast<uint8_t*>(base) + 4096;
    g_host.audio.frame_bytes = frame_bytes;

    AAudioStreamBuilder* b = nullptr;
    if (AAudio_createStreamBuilder(&b) == AAUDIO_OK && b) {
        AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
        AAudioStreamBuilder_setSampleRate(b, (int32_t)sr);
        AAudioStreamBuilder_setChannelCount(b, (int32_t)ch);
        AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
        AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
        AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
        AAudioStreamBuilder_setDataCallback(b, aaudio_cb, &g_host.audio);
        if (AAudioStreamBuilder_openStream(b, &g_host.audio.stream) == AAUDIO_OK && g_host.audio.stream) {
            AAudioStream_requestStart(g_host.audio.stream);
        }
        AAudioStreamBuilder_delete(b);
    }
    outSize = total;
    return mfd;
}

void write_input_ev(int fd, uint16_t type, uint16_t code, int32_t value) {
    if (fd < 0) return;
    struct input_event ev{};
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ev.time.tv_sec = ts.tv_sec;
    ev.time.tv_usec = ts.tv_nsec / 1000;
    ev.type = type;
    ev.code = code;
    ev.value = value;
    (void)write(fd, &ev, sizeof(ev));
}

bool send_msg(int fd, const BhrDispMsg& m, size_t len) {
    struct iovec iov = {const_cast<BhrDispMsg*>(&m), len};
    struct msghdr mh{};
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    return sendmsg(fd, &mh, MSG_NOSIGNAL) == (ssize_t)len;
}

bool recv_msg(int fd, BhrDispMsg& m, int* out_fds, int& out_nfds) {
    out_nfds = 0;
    struct iovec iov = {&m, sizeof(m)};
    alignas(8) char cbuf[256];
    struct msghdr mh{};
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = cbuf;
    mh.msg_controllen = sizeof(cbuf);
    ssize_t n = recvmsg(fd, &mh, 0);
    if (n < (ssize_t)BHR_DISP_HEAD_SIZE) return false;
    for (struct cmsghdr* c = CMSG_FIRSTHDR(&mh); c != nullptr; c = CMSG_NXTHDR(&mh, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
            int cnt = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
            int* fds = reinterpret_cast<int*>(CMSG_DATA(c));
            for (int i = 0; i < cnt && out_nfds < 16; i++) out_fds[out_nfds++] = fds[i];
        }
    }
    return true;
}

void detach_surface_controls_locked() {
    ASurfaceTransaction* tx = nullptr;
    for (uint32_t i = 0; i < BHR_DISP_MAX_LAYERS; i++) {
        if (!g_host.layer_scs[i]) continue;
        if (!tx) tx = ASurfaceTransaction_create();
        ASurfaceTransaction_reparent(tx, g_host.layer_scs[i], nullptr);
        ASurfaceControl_release(g_host.layer_scs[i]);
        g_host.layer_scs[i] = nullptr;
    }
    if (tx) {
        ASurfaceTransaction_apply(tx);
        ASurfaceTransaction_delete(tx);
    }
    if (g_host.root_sc) {
        ASurfaceControl_release(g_host.root_sc);
        g_host.root_sc = nullptr;
    }
    if (g_host.window) {
        ANativeWindow_release(g_host.window);
        g_host.window = nullptr;
    }
}

void free_host_buffer(HostBuffer& hb) {
    if (hb.mem_ptr) { munmap(hb.mem_ptr, hb.mem_size); hb.mem_ptr = nullptr; }
    if (hb.mem_fd >= 0) { close(hb.mem_fd); hb.mem_fd = -1; }
    if (hb.ahb) { AHardwareBuffer_release(hb.ahb); hb.ahb = nullptr; }
}

void release_all_buffers_locked() {
    for (auto& kv : g_host.buffers) free_host_buffer(kv.second);
    g_host.buffers.clear();
}

// 单次原子 ASurfaceTransaction 同步合成最多 12 层（应用主层 + 视频层 + 输入法/状态浮层，零撕裂！）
void present_frame_locked(const BhrDispMsg& msg, int* fds, int nfds, bool* fd_consumed) {
    if (!g_host.root_sc) return;
    uint32_t cnt = msg.layer_count;
    if (cnt > BHR_DISP_MAX_LAYERS) cnt = BHR_DISP_MAX_LAYERS;

    ASurfaceTransaction* tx = ASurfaceTransaction_create();
    for (uint32_t i = 0; i < BHR_DISP_MAX_LAYERS; i++) {
        ASurfaceControl* sc = g_host.layer_scs[i];
        if (!sc) continue;
        if (i >= cnt) {
            ASurfaceTransaction_setVisibility(tx, sc, ASURFACE_TRANSACTION_VISIBILITY_HIDE);
            continue;
        }
        const BhrDispLayer& layer = msg.layers[i];
        int acquire_fence = -1;
        if (layer.fence_idx >= 0 && layer.fence_idx < nfds) {
            acquire_fence = fds[layer.fence_idx];
            fd_consumed[layer.fence_idx] = true;
        }
        auto it = g_host.buffers.find(layer.buffer_id);
        if (it == g_host.buffers.end() || !it->second.ahb) {
            if (acquire_fence >= 0) close(acquire_fence);
            ASurfaceTransaction_setVisibility(tx, sc, ASURFACE_TRANSACTION_VISIBILITY_HIDE);
            continue;
        }
        HostBuffer& hb = it->second;
        if (hb.mem_ptr) {
            void* dst_bits = nullptr;
            if (AHardwareBuffer_lock(hb.ahb, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, nullptr, &dst_bits) == 0 && dst_bits) {
                AHardwareBuffer_Desc d{};
                AHardwareBuffer_describe(hb.ahb, &d);
                uint32_t dst_stride = d.stride * hb.bpp;
                uint32_t row_bytes = hb.width * hb.bpp;
                if (row_bytes > dst_stride) row_bytes = dst_stride;
                if (row_bytes > hb.stride) row_bytes = hb.stride;
                auto* s = static_cast<const uint8_t*>(hb.mem_ptr);
                auto* dst = static_cast<uint8_t*>(dst_bits);
                for (uint32_t y = 0; y < hb.height; y++) {
                    memcpy(dst + (size_t)y * dst_stride, s + (size_t)y * hb.stride, row_bytes);
                }
                AHardwareBuffer_unlock(hb.ahb, nullptr);
            }
        }
        ASurfaceTransaction_setBuffer(tx, sc, hb.ahb, acquire_fence);
        ASurfaceTransaction_setZOrder(tx, sc, (int32_t)i);
        ASurfaceTransaction_setVisibility(tx, sc, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
        ASurfaceTransaction_setBufferAlpha(tx, sc, layer.alpha > 0.f ? layer.alpha : 1.f);
        ARect src{layer.crop[0], layer.crop[1], layer.crop[0] + layer.crop[2], layer.crop[1] + layer.crop[3]};
        ARect dst{layer.dst[0], layer.dst[1], layer.dst[0] + layer.dst[2], layer.dst[1] + layer.dst[3]};
        if (layer.crop[2] > 0 && layer.crop[3] > 0 && layer.dst[2] > 0 && layer.dst[3] > 0) {
            ASurfaceTransaction_setGeometry(tx, sc, src, dst, 0);
        }
    }
    ASurfaceTransaction_apply(tx);
    ASurfaceTransaction_delete(tx);
}

void* host_loop(void*) {
    LOGI("display host loop started (%dx%d @ %dHz)", g_host.width, g_host.height, g_host.refresh_hz);
    while (g_host.running.load(std::memory_order_acquire)) {
        int cfd = accept(g_host.listen_fd, nullptr, nullptr);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        // 为每个客户端连接（gralloc / composer / audio）独立启动服务线程，避免阻塞串行
        int* arg = new int(cfd);
        pthread_t ct{};
        pthread_create(&ct, nullptr, [](void* p) -> void* {
            int fd = *static_cast<int*>(p);
            delete static_cast<int*>(p);
            LOGI("guest HAL client connected (fd=%d)", fd);
            BhrDispMsg msg{};
            int fds[16];
            int nfds = 0;
            while (g_host.running.load(std::memory_order_acquire) && recv_msg(fd, msg, fds, nfds)) {
                if (msg.abi_version != BHR_DISP_ABI_VERSION) {
                    LOGW("ABI version mismatch: got %u want %u", msg.abi_version, BHR_DISP_ABI_VERSION);
                    for (int i = 0; i < nfds; i++) close(fds[i]);
                    break;
                }
                bool fd_consumed[16] = {};
                switch (msg.op) {
                    case BHR_OP_DISPLAY: {
                        {
                            std::lock_guard<std::mutex> lk(g_host.mu);
                            g_host.client_fd = fd;
                        }
                        BhrDispMsg hello{};
                        hello.abi_version = BHR_DISP_ABI_VERSION;
                        hello.op = BHR_OP_HELLO;
                        hello.width = g_host.width;
                        hello.height = g_host.height;
                        hello.refresh_hz = g_host.refresh_hz;
                        hello.dpi = g_host.dpi;
                        send_msg(fd, hello, BHR_DISP_HEAD_SIZE);
                        break;
                    }
                    case BHR_OP_ALLOC: {
                        uint32_t afmt = bhr_to_android_fmt(msg.fmt);
                        BhrDispMsg reply{};
                        reply.abi_version = BHR_DISP_ABI_VERSION;
                        reply.op = BHR_OP_ALLOC;
                        if (afmt && msg.width > 0 && msg.height > 0) {
                            uint32_t bpp = bhr_bpp(msg.fmt);
                            uint32_t stride = bhr_row_display((uint32_t)msg.width * bpp, bpp);
                            bool gpu_direct = (msg.usage & BHR_USAGE_GPU_DIRECT) != 0;
                            AHardwareBuffer_Desc desc{};
                            desc.width = (uint32_t)msg.width;
                            desc.height = (uint32_t)msg.height;
                            desc.layers = 1;
                            desc.format = afmt;
                            desc.usage = (gpu_direct ? 0ull : AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN) |
                                         AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                                         AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER |
                                         AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;
                            AHardwareBuffer* ahb = nullptr;
                            if (gpu_direct) {
                                if (AHardwareBuffer_allocate(&desc, &ahb) == 0 && ahb) {
                                    AHardwareBuffer_Desc actual{};
                                    AHardwareBuffer_describe(ahb, &actual);
                                    uint64_t bid = 0;
                                    {
                                        std::lock_guard<std::mutex> lk(g_host.mu);
                                        bid = g_host.next_buf_id++;
                                        g_host.buffers[bid] = HostBuffer{
                                            ahb, -1, nullptr, 0, (uint32_t)msg.width, (uint32_t)msg.height,
                                            actual.stride * bpp, bpp,
                                        };
                                    }
                                    reply.buffer_id = bid;
                                    reply.stride = actual.stride * bpp;
                                    send_msg(fd, reply, BHR_DISP_HEAD_SIZE);
                                    AHardwareBuffer_sendHandleToUnixSocket(ahb, fd);
                                } else {
                                    send_msg(fd, reply, BHR_DISP_HEAD_SIZE);
                                }
                            } else {
                                size_t mem_sz = (size_t)stride * (size_t)msg.height;
                                int mfd = (int)syscall(SYS_memfd_create, "bhr_disp_buf", 1);
                                void* mptr = MAP_FAILED;
                                if (mfd >= 0 && ftruncate(mfd, (off_t)mem_sz) == 0) {
                                    mptr = mmap(nullptr, mem_sz, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
                                }
                                if (AHardwareBuffer_allocate(&desc, &ahb) == 0 && ahb && mptr != MAP_FAILED) {
                                    uint64_t bid = 0;
                                    {
                                        std::lock_guard<std::mutex> lk(g_host.mu);
                                        bid = g_host.next_buf_id++;
                                        g_host.buffers[bid] = HostBuffer{
                                            ahb, mfd, mptr, mem_sz, (uint32_t)msg.width, (uint32_t)msg.height, stride, bpp,
                                        };
                                    }
                                    reply.buffer_id = bid;
                                    reply.stride = stride;
                                    send_msg_fd(fd, reply, BHR_DISP_HEAD_SIZE, mfd);
                                } else {
                                    if (mptr != MAP_FAILED) munmap(mptr, mem_sz);
                                    if (mfd >= 0) close(mfd);
                                    if (ahb) AHardwareBuffer_release(ahb);
                                    send_msg(fd, reply, BHR_DISP_HEAD_SIZE);
                                }
                            }
                        } else {
                            send_msg(fd, reply, BHR_DISP_HEAD_SIZE);
                        }
                        break;
                    }
                    case BHR_OP_FREE: {
                        std::lock_guard<std::mutex> lk(g_host.mu);
                        auto it = g_host.buffers.find(msg.buffer_id);
                        if (it != g_host.buffers.end()) {
                            free_host_buffer(it->second);
                            g_host.buffers.erase(it);
                        }
                        break;
                    }
                    case BHR_OP_SHOW: {
                        if (msg.layer_count > 0) {
                            std::lock_guard<std::mutex> lk(g_host.mu);
                            present_frame_locked(msg, fds, nfds, fd_consumed);
                        }
                        g_host.frames_presented.fetch_add(1, std::memory_order_release);
                        BhrDispMsg done{};
                        done.abi_version = BHR_DISP_ABI_VERSION;
                        done.op = BHR_OP_DONE;
                        done.seq = msg.seq;
                        send_msg(fd, done, BHR_DISP_HEAD_SIZE);
                        break;
                    }
                    case BHR_OP_AUDIO: {
                        uint64_t sz = 0;
                        int mfd = -1;
                        {
                            std::lock_guard<std::mutex> lk(g_host.mu);
                            mfd = open_audio_session_locked(msg.width, msg.height, sz);
                        }
                        BhrDispMsg rep{};
                        rep.abi_version = BHR_DISP_ABI_VERSION;
                        rep.op = BHR_OP_AUDIO;
                        rep.byte_size = sz;
                        send_msg_fd(fd, rep, BHR_DISP_HEAD_SIZE, mfd);
                        break;
                    }
                    case BHR_OP_FOCUS: {
                        g_host.app_in_foreground.store(msg.layer_count ? 1 : 0, std::memory_order_release);
                        break;
                    }
                    default:
                        break;
                }
                for (int i = 0; i < nfds; i++) {
                    if (!fd_consumed[i]) close(fds[i]);
                }
            }
            {
                std::lock_guard<std::mutex> lk(g_host.mu);
                if (g_host.client_fd == fd) g_host.client_fd = -1;
            }
            close(fd);
            return nullptr;
        }, arg);
        pthread_detach(ct);
    }
    LOGI("display host loop stopped");
    return nullptr;
}

} // namespace

extern "C" {

JNIEXPORT jint JNICALL
Java_com_berry_hapruntime_NativeBridge_nativeProtocolVersion(JNIEnv*, jobject) {
    return (jint)BHR_DISP_ABI_VERSION;
}

JNIEXPORT jstring JNICALL
Java_com_berry_hapruntime_NativeBridge_nativeProbeGpuBackend(JNIEnv* env, jobject) {
    const char* backend = "lavapipe";
    if (access("/dev/kgsl-3d0", F_OK) == 0) backend = "adreno-turnip";
    else if (access("/dev/mali0", F_OK) == 0) backend = "mali-panvk";
    return env->NewStringUTF(backend);
}

JNIEXPORT jboolean JNICALL
Java_com_berry_hapruntime_NativeBridge_nativeStartDisplayHost(
    JNIEnv* env, jobject, jstring jSpaceId, jint width, jint height, jint refreshHz, jint dpi) {
    const char* sid = env->GetStringUTFChars(jSpaceId, nullptr);
    std::string space_id = sid ? sid : "default";
    if (sid) env->ReleaseStringUTFChars(jSpaceId, sid);

    if (g_host.running.load(std::memory_order_acquire)) return JNI_TRUE;

    int lfd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (lfd < 0) return JNI_FALSE;

    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::string name = "bhr_disp_" + space_id;
    addr.sun_path[0] = '\0';
    size_t nlen = name.size() > 100 ? 100 : name.size();
    memcpy(addr.sun_path + 1, name.data(), nlen);
    socklen_t alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + nlen);
    if (bind(lfd, reinterpret_cast<struct sockaddr*>(&addr), alen) != 0 || listen(lfd, 4) != 0) {
        LOGE("bind/listen display socket failed: %d", errno);
        close(lfd);
        return JNI_FALSE;
    }

    g_host.listen_fd = lfd;
    g_host.width = width;
    g_host.height = height;
    g_host.refresh_hz = refreshHz > 0 ? refreshHz : 60;
    g_host.dpi = dpi > 0 ? dpi : 420;
    g_host.frames_presented.store(0, std::memory_order_release);
    g_host.app_in_foreground.store(1, std::memory_order_release);
    g_host.running.store(true, std::memory_order_release);
    if (pthread_create(&g_host.thread, nullptr, host_loop, nullptr) != 0) {
        g_host.running.store(false, std::memory_order_release);
        close(lfd);
        g_host.listen_fd = -1;
        return JNI_FALSE;
    }
    return JNI_TRUE;
}

JNIEXPORT void JNICALL
Java_com_berry_hapruntime_NativeBridge_nativeAttachSurface(JNIEnv* env, jobject, jobject surface) {
    ANativeWindow* nw = surface ? ANativeWindow_fromSurface(env, surface) : nullptr;
    std::lock_guard<std::mutex> lk(g_host.mu);
    detach_surface_controls_locked();
    g_host.window = nw;
    if (nw) {
        g_host.root_sc = ASurfaceControl_createFromWindow(nw, "bhr_root");
        if (g_host.root_sc) {
            for (uint32_t i = 0; i < BHR_DISP_MAX_LAYERS; i++) {
                char lname[24];
                snprintf(lname, sizeof(lname), "bhr_layer_%u", i);
                g_host.layer_scs[i] = ASurfaceControl_create(g_host.root_sc, lname);
            }
        }
    }
}

JNIEXPORT void JNICALL
Java_com_berry_hapruntime_NativeBridge_nativeDetachSurface(JNIEnv*, jobject) {
    std::lock_guard<std::mutex> lk(g_host.mu);
    detach_surface_controls_locked();
}

JNIEXPORT void JNICALL
Java_com_berry_hapruntime_NativeBridge_nativeSendVsync(JNIEnv*, jobject, jlong timestampNs) {
    std::lock_guard<std::mutex> lk(g_host.mu);
    if (g_host.client_fd < 0) return;
    BhrDispMsg vs{};
    vs.abi_version = BHR_DISP_ABI_VERSION;
    vs.op = BHR_OP_VSYNC;
    vs.seq = (uint64_t)timestampNs;
    send_msg(g_host.client_fd, vs, BHR_DISP_HEAD_SIZE);
}

JNIEXPORT jlong JNICALL
Java_com_berry_hapruntime_NativeBridge_nativePresentedFrames(JNIEnv*, jobject) {
    return (jlong)g_host.frames_presented.load(std::memory_order_acquire);
}

JNIEXPORT jboolean JNICALL
Java_com_berry_hapruntime_NativeBridge_nativeIsAppForeground(JNIEnv*, jobject) {
    return g_host.app_in_foreground.load(std::memory_order_acquire) != 0 ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_berry_hapruntime_NativeBridge_nativeStopDisplayHost(JNIEnv*, jobject) {
    if (!g_host.running.exchange(false, std::memory_order_acq_rel)) return;
    if (g_host.listen_fd >= 0) {
        shutdown(g_host.listen_fd, SHUT_RDWR);
        close(g_host.listen_fd);
        g_host.listen_fd = -1;
    }
    {
        std::lock_guard<std::mutex> lk(g_host.mu);
        if (g_host.client_fd >= 0) shutdown(g_host.client_fd, SHUT_RDWR);
    }
    pthread_join(g_host.thread, nullptr);
    std::lock_guard<std::mutex> lk(g_host.mu);
    close_audio_locked();
    if (g_host.touch_fifo_fd >= 0) { close(g_host.touch_fifo_fd); g_host.touch_fifo_fd = -1; }
    if (g_host.key_fifo_fd >= 0) { close(g_host.key_fifo_fd); g_host.key_fifo_fd = -1; }
    release_all_buffers_locked();
    detach_surface_controls_locked();
}

JNIEXPORT jboolean JNICALL
Java_com_berry_hapruntime_NativeBridge_nativeSetupInputPipes(
    JNIEnv* env, jobject, jstring jSpaceRoot, jint width, jint height) {
    const char* sr = env->GetStringUTFChars(jSpaceRoot, nullptr);
    std::string root = sr ? sr : "";
    if (sr) env->ReleaseStringUTFChars(jSpaceRoot, sr);
    if (root.empty()) return JNI_FALSE;

    std::string dev_in = root + "/dev/input";
    std::string sys_in = root + "/sys/devices/virtual/input/input0";
    mkdir((root + "/dev").c_str(), 0755);
    mkdir(dev_in.c_str(), 0755);
    mkdir((root + "/sys").c_str(), 0755);
    mkdir((root + "/sys/devices").c_str(), 0755);
    mkdir((root + "/sys/devices/virtual").c_str(), 0755);
    mkdir((root + "/sys/devices/virtual/input").c_str(), 0755);
    mkdir(sys_in.c_str(), 0755);

    std::string size_file = sys_in + "/size";
    int sfd = open(size_file.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0644);
    if (sfd >= 0) {
        char buf[32];
        int n = snprintf(buf, sizeof(buf), "%d %d\n", width > 0 ? width : 1080, height > 0 ? height : 2400);
        if (n > 0) (void)write(sfd, buf, (size_t)n);
        close(sfd);
    }

    auto make_pipe = [](const std::string& path, mode_t mode) -> int {
        unlink(path.c_str());
        if (mkfifo(path.c_str(), 0666) != 0) return -1;
        chmod(path.c_str(), mode);
        // 以 O_RDWR|O_NONBLOCK 打开避免无 reader 时阻塞
        return open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    };

    std::lock_guard<std::mutex> lk(g_host.mu);
    if (g_host.touch_fifo_fd >= 0) close(g_host.touch_fifo_fd);
    if (g_host.key_fifo_fd >= 0) close(g_host.key_fifo_fd);
    // sticky bit (01000) + low 3 bits kind: 0=touchscreen, 1=keys
    g_host.touch_fifo_fd = make_pipe(dev_in + "/event0", 01660);
    g_host.key_fifo_fd   = make_pipe(dev_in + "/event1", 01661);
    return (g_host.touch_fifo_fd >= 0 && g_host.key_fifo_fd >= 0) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_berry_hapruntime_NativeBridge_nativeSendTouch(
    JNIEnv*, jobject, jint action, jint slot, jint x, jint y) {
    // action: 0=DOWN, 1=MOVE, 2=UP
    std::lock_guard<std::mutex> lk(g_host.mu);
    int fd = g_host.touch_fifo_fd;
    if (fd < 0) return;
    int s = (slot >= 0 && slot < 10) ? slot : 0;
    write_input_ev(fd, EV_ABS, ABS_MT_SLOT, s);
    if (action == 0) {
        write_input_ev(fd, EV_ABS, ABS_MT_TRACKING_ID, s + 1);
        write_input_ev(fd, EV_ABS, ABS_MT_POSITION_X, x);
        write_input_ev(fd, EV_ABS, ABS_MT_POSITION_Y, y);
        write_input_ev(fd, EV_KEY, BTN_TOUCH, 1);
    } else if (action == 1) {
        write_input_ev(fd, EV_ABS, ABS_MT_POSITION_X, x);
        write_input_ev(fd, EV_ABS, ABS_MT_POSITION_Y, y);
    } else {
        write_input_ev(fd, EV_ABS, ABS_MT_TRACKING_ID, -1);
        write_input_ev(fd, EV_KEY, BTN_TOUCH, 0);
    }
    write_input_ev(fd, EV_SYN, SYN_REPORT, 0);
}

JNIEXPORT void JNICALL
Java_com_berry_hapruntime_NativeBridge_nativeSendKey(
    JNIEnv*, jobject, jint linuxKeyCode, jboolean pressed) {
    std::lock_guard<std::mutex> lk(g_host.mu);
    int fd = g_host.key_fifo_fd;
    if (fd < 0) return;
    write_input_ev(fd, EV_KEY, (uint16_t)linuxKeyCode, pressed ? 1 : 0);
    write_input_ev(fd, EV_SYN, SYN_REPORT, 0);
}

} // extern "C"

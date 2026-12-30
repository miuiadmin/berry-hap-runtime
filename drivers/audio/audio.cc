// Guest 侧低延迟音频驱动（libaudio_primary_impl.z.so）：
// 经 BHR_OP_AUDIO 向 Android 宿主请求共享 memfd 音频环（BhrAudioRing + PCM 数据区），
// 无锁写入 20 ms 音频片，由宿主 AAudio LOW_LATENCY 回调播放。
#include "common.h"
#include <sys/mman.h>

struct BhrAudioRender {
    int mem_fd;
    void* map_base;
    size_t map_size;
    BhrAudioRing* ring;
    uint8_t* pcm;
    uint32_t frame_bytes;
    uint32_t sample_rate;
    uint32_t channels;
};

BHR_EXPORT int32_t AudioCreateRender(uint32_t sampleRate, uint32_t channels, BhrAudioRender** outRender) {
    if (!outRender || sampleRate == 0 || channels == 0 || channels > 8) return -3;
    int s = bhr_connect_host();
    if (s < 0) return -1;

    BhrDispMsg req{};
    req.abi_version = BHR_DISP_ABI_VERSION;
    req.op = BHR_OP_AUDIO;
    req.width = (int32_t)sampleRate;
    req.height = (int32_t)channels;
    req.stride = channels * 2u; // PCM_16BIT

    BhrDispMsg rep{};
    int mfd = -1;
    bool ok = bhr_send_msg(s, req, BHR_DISP_HEAD_SIZE) && bhr_recv_msg(s, rep, &mfd);
    close(s);
    if (!ok || mfd < 0 || rep.byte_size < 8192) {
        if (mfd >= 0) close(mfd);
        return -1;
    }

    void* base = mmap(nullptr, (size_t)rep.byte_size, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
    if (base == MAP_FAILED) {
        close(mfd);
        return -1;
    }

    auto* r = static_cast<BhrAudioRender*>(calloc(1, sizeof(BhrAudioRender)));
    if (!r) {
        munmap(base, (size_t)rep.byte_size);
        close(mfd);
        return -1;
    }
    r->mem_fd = mfd;
    r->map_base = base;
    r->map_size = (size_t)rep.byte_size;
    r->ring = static_cast<BhrAudioRing*>(base);
    r->pcm = static_cast<uint8_t*>(base) + 4096;
    r->frame_bytes = channels * 2u;
    r->sample_rate = sampleRate;
    r->channels = channels;
    *outRender = r;
    return 0;
}

BHR_EXPORT int32_t AudioRenderFrame(BhrAudioRender* r, const void* data, uint32_t byteCount, uint32_t* outWritten) {
    if (!r || !data || !r->ring || r->frame_bytes == 0) return -3;
    uint32_t frames = byteCount / r->frame_bytes;
    uint32_t cap = __atomic_load_n(&r->ring->capacity_frames, __ATOMIC_ACQUIRE);
    if (cap == 0) return -1;

    uint32_t wr = __atomic_load_n(&r->ring->write_frames, __ATOMIC_RELAXED);
    uint32_t rd = __atomic_load_n(&r->ring->read_frames, __ATOMIC_ACQUIRE);
    uint32_t used = wr - rd;
    uint32_t avail = (used < cap) ? (cap - used) : 0;
    uint32_t todo = (frames < avail) ? frames : avail;

    const auto* src = static_cast<const uint8_t*>(data);
    for (uint32_t i = 0; i < todo; i++) {
        uint32_t slot = (wr + i) % cap;
        memcpy(r->pcm + (size_t)slot * r->frame_bytes, src + (size_t)i * r->frame_bytes, r->frame_bytes);
    }
    __atomic_store_n(&r->ring->write_frames, wr + todo, __ATOMIC_RELEASE);
    if (outWritten) *outWritten = todo * r->frame_bytes;
    return 0;
}

BHR_EXPORT void AudioDestroyRender(BhrAudioRender* r) {
    if (!r) return;
    if (r->ring) __atomic_store_n(&r->ring->stopped, 1u, __ATOMIC_RELEASE);
    if (r->map_base) munmap(r->map_base, r->map_size);
    if (r->mem_fd >= 0) close(r->mem_fd);
    free(r);
}

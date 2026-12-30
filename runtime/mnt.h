// 用户态虚拟挂载表（支持全局共享挂载与每进程应用沙箱挂载，无需内核 CAP_SYS_ADMIN）。
#pragma once
#include "rt.h"

struct MntEntry {
    u16 dst_len;
    u16 src_len;
    char dst[126];
    char src[126];
};

struct MntTable {
    u32 count;
    MntEntry entries[128];
};

static inline bool mnt_under(const char* path, const char* prefix, int plen) {
    if (plen == 1 && prefix[0] == '/') return path[0] == '/';
    return memcmp(path, prefix, (u64)plen) == 0 && (path[plen] == '\0' || path[plen] == '/');
}

// 逆序匹配最新挂载点，将 guest 路径重写为目标源路径
static inline bool mnt_resolve(const MntTable* tbl, const char* guest, char* out, int cap) {
    if (!tbl || guest[0] != '/') return false;
    int glen = (int)strlen(guest);
    u32 n = __atomic_load_n(&tbl->count, __ATOMIC_ACQUIRE);
    if (n > 128) n = 128;
    for (int i = (int)n - 1; i >= 0; i--) {
        const MntEntry& m = tbl->entries[i];
        u16 dlen = __atomic_load_n(&m.dst_len, __ATOMIC_ACQUIRE);
        if (!dlen || glen < (int)dlen || !mnt_under(guest, m.dst, (int)dlen)) continue;
        int slen = (int)m.src_len;
        int tail = glen - (int)dlen;
        if (slen + tail + 1 > cap) return false;
        memcpy(out, m.src, (u64)slen);
        memcpy(out + slen, guest + dlen, (u64)(tail + 1));
        return true;
    }
    return false;
}

static inline bool mnt_add(MntTable* tbl, const char* dst, const char* src) {
    if (!tbl || !dst || !src || dst[0] != '/' || src[0] != '/') return false;
    int dlen = (int)strlen(dst);
    int slen = (int)strlen(src);
    while (dlen > 1 && dst[dlen - 1] == '/') dlen--;
    while (slen > 1 && src[slen - 1] == '/') slen--;
    if (dlen <= 0 || slen <= 0 || dlen >= 125 || slen >= 125) return false;
    if (tbl->count >= 128) return false;
    MntEntry& m = tbl->entries[tbl->count];
    memcpy(m.dst, dst, (u64)dlen);
    m.dst[dlen] = '\0';
    memcpy(m.src, src, (u64)slen);
    m.src[slen] = '\0';
    m.src_len = (u16)slen;
    __atomic_store_n(&m.dst_len, (u16)dlen, __ATOMIC_RELEASE);
    __atomic_store_n(&tbl->count, tbl->count + 1, __ATOMIC_RELEASE);
    return true;
}

static inline void mnt_del(MntTable* tbl, const char* dst) {
    if (!tbl || !dst) return;
    int dlen = (int)strlen(dst);
    while (dlen > 1 && dst[dlen - 1] == '/') dlen--;
    u32 n = tbl->count;
    if (n > 128) n = 128;
    for (u32 i = 0; i < n; i++) {
        if (tbl->entries[i].dst_len >= (u16)dlen && mnt_under(tbl->entries[i].dst, dst, dlen)) {
            __atomic_store_n(&tbl->entries[i].dst_len, (u16)0, __ATOMIC_RELEASE);
        }
    }
    while (n > 0 && tbl->entries[n - 1].dst_len == 0) n--;
    __atomic_store_n(&tbl->count, n, __ATOMIC_RELEASE);
}

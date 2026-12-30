// Guest 侧 HAL 公共头：连接 Android 宿主显示套接字、BufferHandle 定义、SCM_RIGHTS 与防泄漏 Fence 管理。
#pragma once

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "disp.h"

#define BHR_EXPORT extern "C" __attribute__((visibility("default")))

// 与 OpenHarmony drivers_interface display BufferHandle 对齐的最小兼容头部
struct BhrBufferHandle {
    int32_t  fd;
    int32_t  width;
    int32_t  stride;
    int32_t  height;
    int32_t  size;
    int32_t  format;
    uint64_t usage;
    void*    virAddr;
    uint64_t phyAddr;
    int32_t  key;
    uint32_t reserveFds;
    uint32_t reserveInts;
    int32_t  reserve[4]; // reserve[0..1] 存放宿主 buffer_id (uint64_t)
};

static inline uint64_t bhr_now_ns() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static inline int bhr_connect_host() {
    const char* space = getenv("BHR_SPACE_ID");
    if (!space || !space[0]) space = "default";
    int s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (s < 0) return -1;
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    addr.sun_path[0] = '\0';
    memcpy(addr.sun_path + 1, "bhr_disp_", 9);
    size_t slen = strlen(space);
    if (slen > 90) slen = 90;
    memcpy(addr.sun_path + 10, space, slen);
    socklen_t alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + 9 + slen);
    if (connect(s, reinterpret_cast<struct sockaddr*>(&addr), alen) != 0) {
        close(s);
        return -1;
    }
    return s;
}

static inline bool bhr_send_msg(int fd, const BhrDispMsg& m, size_t len, const int* fds = nullptr, int nfds = 0) {
    struct iovec iov = {const_cast<BhrDispMsg*>(&m), len};
    alignas(8) char cbuf[256];
    struct msghdr mh{};
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    if (fds && nfds > 0) {
        memset(cbuf, 0, sizeof(cbuf));
        mh.msg_control = cbuf;
        mh.msg_controllen = CMSG_SPACE((size_t)nfds * sizeof(int));
        struct cmsghdr* c = CMSG_FIRSTHDR(&mh);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN((size_t)nfds * sizeof(int));
        memcpy(CMSG_DATA(c), fds, (size_t)nfds * sizeof(int));
    }
    return sendmsg(fd, &mh, MSG_NOSIGNAL) == (ssize_t)len;
}

static inline bool bhr_recv_msg(int fd, BhrDispMsg& m, int* out_fd = nullptr) {
    struct iovec iov = {&m, sizeof(m)};
    alignas(8) char cbuf[128];
    struct msghdr mh{};
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = cbuf;
    mh.msg_controllen = sizeof(cbuf);
    ssize_t n = recvmsg(fd, &mh, 0);
    if (n < (ssize_t)BHR_DISP_HEAD_SIZE) return false;
    if (out_fd) {
        *out_fd = -1;
        for (struct cmsghdr* c = CMSG_FIRSTHDR(&mh); c != nullptr; c = CMSG_NXTHDR(&mh, c)) {
            if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
                memcpy(out_fd, CMSG_DATA(c), sizeof(int));
                break;
            }
        }
    }
    return true;
}

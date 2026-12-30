// Berry HAP Runtime (bhr) — freestanding ARM64 user-space runtime core definitions.
#pragma once

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long u64;
typedef signed char i8;
typedef short i16;
typedef int i32;
typedef long i64;

// 固定高虚拟地址段：与普通 PIE / musl / mmap 区域完全隔离
#define RT_BASE 0x2000000000ul
#define RT_END  0x2001000000ul

// 常用 errno（Linux ARM64 通用值）
enum {
    EPERM = 1, ENOENT = 2, ESRCH = 3, EINTR = 4, EIO = 5, ENXIO = 6,
    E2BIG = 7, ENOEXEC = 8, EBADF = 9, ECHILD = 10, EAGAIN = 11, ENOMEM = 12,
    EACCES = 13, EFAULT = 14, EBUSY = 16, EEXIST = 17, EXDEV = 18, ENODEV = 19,
    ENOTDIR = 20, EISDIR = 21, EINVAL = 22, EMFILE = 24, ENOTTY = 25,
    ENOSPC = 28, ESPIPE = 29, EROFS = 30, EPIPE = 32, ERANGE = 34,
    ENAMETOOLONG = 36, ENOSYS = 38, ELOOP = 40, ENODATA = 61, EOPNOTSUPP = 95,
    EAFNOSUPPORT = 97, ECONNREFUSED = 111,
};

// Linux aarch64 系统调用号（仅列出运行时自身发出的基础调用）
enum {
    N_setxattr = 5, N_fsetxattr = 7, N_getxattr = 8, N_fgetxattr = 10,
    N_getcwd = 17, N_dup3 = 24, N_fcntl = 25, N_ioctl = 29, N_mkdirat = 34,
    N_unlinkat = 35, N_symlinkat = 36, N_linkat = 37, N_renameat = 38,
    N_umount2 = 39, N_mount = 40, N_ftruncate = 46, N_faccessat = 48,
    N_chdir = 49, N_fchmod = 52, N_fchmodat = 53, N_fchownat = 54,
    N_openat = 56, N_close = 57, N_lseek = 62, N_read = 63, N_write = 64,
    N_pread = 67, N_pwrite = 68, N_readlinkat = 78, N_newfstatat = 79,
    N_fstat = 80, N_utimensat = 88, N_capget = 90, N_capset = 91,
    N_exit = 93, N_exit_group = 94, N_futex = 98, N_nanosleep = 101,
    N_sched_setaffinity = 122, N_kill = 129, N_tkill = 130, N_tgkill = 131,
    N_sigaction = 134, N_sigprocmask = 135, N_setpriority = 140, N_getpriority = 141,
    N_prctl = 167, N_getpid = 172, N_getppid = 173, N_getuid = 174, N_geteuid = 175,
    N_getgid = 176, N_getegid = 177, N_gettid = 178, N_socket = 198,
    N_socketpair = 199, N_bind = 200, N_listen = 201, N_accept = 202,
    N_connect = 203, N_getsockname = 204, N_getpeername = 205, N_sendto = 206,
    N_recvfrom = 207, N_setsockopt = 208, N_getsockopt = 209, N_sendmsg = 211,
    N_recvmsg = 212, N_munmap = 215, N_execve = 221, N_mmap = 222,
    N_mprotect = 226, N_renameat2 = 276, N_memfd_create = 279,
    N_execveat = 281, N_statx = 291, N_faccessat2 = 439,
};

// 直接执行原生内核 svc #0（PC 位于 [RT_BASE, RT_END) 内，seccomp 自动放行）
static inline i64 raw_sc(u64 nr, u64 a0 = 0, u64 a1 = 0, u64 a2 = 0, u64 a3 = 0, u64 a4 = 0, u64 a5 = 0) {
    register u64 x8 asm("x8") = nr;
    register u64 x0 asm("x0") = a0;
    register u64 x1 asm("x1") = a1;
    register u64 x2 asm("x2") = a2;
    register u64 x3 asm("x3") = a3;
    register u64 x4 asm("x4") = a4;
    register u64 x5 asm("x5") = a5;
    asm volatile("svc #0"
                 : "+r"(x0)
                 : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                 : "memory", "cc");
    return (i64)x0;
}

extern "C" {
void* memcpy(void* d, const void* s, u64 n);
void* memset(void* d, int c, u64 n);
int memcmp(const void* a, const void* b, u64 n);
u64 strlen(const char* s);
i64 rt_sys(u64* regs);
}

static inline bool streq(const char* a, const char* b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static inline bool starts_with(const char* s, const char* prefix) {
    while (*prefix) {
        if (*s++ != *prefix++) return false;
    }
    return true;
}

extern char g_root[256];
extern int g_root_len;
extern int g_trace;
extern u64 g_page_size;
extern const char* g_prog;

void say(const char* fmt, ...);
[[noreturn]] void die(const char* fmt, ...);

int install_seccomp_filter();
void install_sigsys_handler();

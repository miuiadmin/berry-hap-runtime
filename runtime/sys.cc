// 核心系统调用分发器：路径沙箱翻译、虚拟挂载、execve 重入、凭据模拟、信号隔离与设备 ioctl/mmap。
#include "arena.h"

static bool is_passthrough_host_dev(const char* g) {
    return streq(g, "/dev/null") || streq(g, "/dev/zero") ||
           streq(g, "/dev/urandom") || streq(g, "/dev/random") ||
           streq(g, "/dev/full") || streq(g, "/dev/ptmx") ||
           streq(g, "/dev/kgsl-3d0") || streq(g, "/dev/mali0") ||
           starts_with(g, "/dev/dma_heap") || starts_with(g, "/dev/pts/");
}

// 规范化绝对路径（消去 "." / ".."，防止越出 guest 根）
static int normalize_abs(const char* in, char* out, int cap) {
    int seg_starts[128];
    int nseg = 0;
    int o = 0;
    out[o++] = '/';
    const char* p = in;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char* s = p;
        while (*p && *p != '/') p++;
        int len = (int)(p - s);
        if (len == 1 && s[0] == '.') continue;
        if (len == 2 && s[0] == '.' && s[1] == '.') {
            if (nseg > 0) o = seg_starts[--nseg];
            continue;
        }
        if (nseg >= 128 || o + len + 2 >= cap) return -ENAMETOOLONG;
        seg_starts[nseg++] = o;
        if (o > 1) out[o++] = '/';
        memcpy(out + o, s, (u64)len);
        o += len;
    }
    out[o] = '\0';
    return o;
}

// 将 guest 路径（绝对或相对 AT_FDCWD）翻译为规范化 guest 路径，再套用虚拟挂载与 g_root 前缀
static int translate_path(i64 dirfd, const char* raw, char* host_out, int host_cap, char* guest_out = nullptr, int guest_cap = 0) {
    if (!raw) return -EFAULT;
    if (raw[0] == '\0') {
        host_out[0] = '\0';
        if (guest_out && guest_cap > 0) guest_out[0] = '\0';
        return 0;
    }

    char abs_guest[600];
    if (raw[0] == '/') {
        int r = normalize_abs(raw, abs_guest, sizeof(abs_guest));
        if (r < 0) return r;
    } else if (dirfd == -100 /* AT_FDCWD */) {
        char cwd[512];
        i64 r = raw_sc(N_getcwd, (u64)cwd, sizeof(cwd));
        if (r < 0) return (int)r;
        // 若宿主 cwd 位于 g_root 内，还原为 guest cwd；否则视为 "/"
        const char* gcwd = "/";
        if (starts_with(cwd, g_root) && (cwd[g_root_len] == '\0' || cwd[g_root_len] == '/')) {
            gcwd = cwd[g_root_len] ? (cwd + g_root_len) : "/";
        }
        char joined[600];
        int gl = (int)strlen(gcwd), rl = (int)strlen(raw);
        if (gl + rl + 2 >= (int)sizeof(joined)) return -ENAMETOOLONG;
        memcpy(joined, gcwd, (u64)gl);
        joined[gl] = '/';
        memcpy(joined + gl + 1, raw, (u64)(rl + 1));
        int nr = normalize_abs(joined, abs_guest, sizeof(abs_guest));
        if (nr < 0) return nr;
    } else {
        // 相对特定 dirfd：直接放行原相对路径（由内核相对该 fd 解析）
        int rl = (int)strlen(raw);
        if (rl >= host_cap) return -ENAMETOOLONG;
        memcpy(host_out, raw, (u64)(rl + 1));
        if (guest_out && guest_cap > rl) memcpy(guest_out, raw, (u64)(rl + 1));
        return rl;
    }

    if (guest_out && guest_cap > 0) {
        int gl = (int)strlen(abs_guest);
        if (gl >= guest_cap) return -ENAMETOOLONG;
        memcpy(guest_out, abs_guest, (u64)(gl + 1));
    }

    // 1. 允许透传的安全宿主设备与 /proc（受控只读）
    if (is_passthrough_host_dev(abs_guest) || starts_with(abs_guest, "/proc/")) {
        int gl = (int)strlen(abs_guest);
        if (gl >= host_cap) return -ENAMETOOLONG;
        memcpy(host_out, abs_guest, (u64)(gl + 1));
        return gl;
    }

    // 2. 依次查询每进程挂载表与 Arena 全局挂载表
    char mapped[600];
    const char* cur = abs_guest;
    if (mnt_resolve(&g_proc_mounts, cur, mapped, sizeof(mapped))) {
        cur = mapped;
    } else if (arena_attached() && mnt_resolve(&A->global_mounts, cur, mapped, sizeof(mapped))) {
        cur = mapped;
    }

    // 3. 拼装宿主物理路径：<g_root><cur>
    int cl = (int)strlen(cur);
    if (g_root_len + cl >= host_cap) return -ENAMETOOLONG;
    memcpy(host_out, g_root, (u64)g_root_len);
    memcpy(host_out + g_root_len, cur, (u64)(cl + 1));
    return g_root_len + cl;
}

static i64 do_execve(const char* guest_path, char* const* argv, char* const* envp) {
    char host_prog[600], norm_guest[600];
    int r = translate_path(-100, guest_path, host_prog, sizeof(host_prog), norm_guest, sizeof(norm_guest));
    if (r < 0) return r;

    // 检查目标文件是否存在且可读；支持 #! 脚本解释器
    i64 fd = raw_sc(N_openat, (u64)-100, (u64)host_prog, 02000000);
    if (fd < 0) return fd;
    char head[128];
    i64 hn = raw_sc(N_pread, (u64)fd, (u64)head, sizeof(head) - 1, 0);
    raw_sc(N_close, (u64)fd);
    if (hn < 4) return -ENOEXEC;
    head[hn] = '\0';

    char shebang_interp[128];
    char shebang_arg[128];
    bool has_shebang = false;
    bool has_sb_arg = false;
    if (head[0] == '#' && head[1] == '!') {
        has_shebang = true;
        int i = 2;
        while (i < hn && (head[i] == ' ' || head[i] == '\t')) i++;
        int j = 0;
        while (i < hn && head[i] != ' ' && head[i] != '\t' && head[i] != '\n' && head[i] != '\r' && j < 126) {
            shebang_interp[j++] = head[i++];
        }
        shebang_interp[j] = '\0';
        while (i < hn && (head[i] == ' ' || head[i] == '\t')) i++;
        int k = 0;
        while (i < hn && head[i] != '\n' && head[i] != '\r' && k < 126) {
            shebang_arg[k++] = head[i++];
        }
        while (k > 0 && (shebang_arg[k - 1] == ' ' || shebang_arg[k - 1] == '\t')) k--;
        shebang_arg[k] = '\0';
        has_sb_arg = k > 0;
    }

    // 读取自身 bhr 二进制路径，经 bhr +<g_root> <prog> <argv...> 重入
    char self_exe[300];
    i64 sl = raw_sc(N_readlinkat, (u64)-100, (u64)"/proc/self/exe", (u64)self_exe, sizeof(self_exe) - 1);
    if (sl <= 0) return -ENOEXEC;
    self_exe[sl] = '\0';

    char root_arg[280];
    int rp = 0;
    root_arg[rp++] = '+'; // 标记已继承 seccomp 过滤器
    if (g_trace) root_arg[rp++] = '!';
    memcpy(root_arg + rp, g_root, (u64)(g_root_len + 1));

    const char* new_av[256];
    int na = 0;
    new_av[na++] = "bhr";
    new_av[na++] = root_arg;
    if (has_shebang) {
        new_av[na++] = shebang_interp;
        new_av[na++] = shebang_interp;
        if (has_sb_arg) new_av[na++] = shebang_arg;
        new_av[na++] = norm_guest;
        if (argv && argv[0]) {
            for (int i = 1; argv[i] && na < 254; i++) new_av[na++] = argv[i];
        }
    } else {
        new_av[na++] = norm_guest;
        if (argv && argv[0]) {
            for (int i = 0; argv[i] && na < 254; i++) new_av[na++] = argv[i];
        } else {
            new_av[na++] = norm_guest;
        }
    }
    new_av[na] = nullptr;

    return raw_sc(N_execve, (u64)self_exe, (u64)new_av, (u64)envp);
}

static u64 fnv1a64(const char* s, int len) {
    u64 h = 14695981039346656037ull;
    for (int i = 0; i < len; i++) {
        h ^= (u8)s[i];
        h *= 1099511628211ull;
    }
    return h;
}

static void hex_u32(char* out, u32 v) {
    static const char kHex[] = "0123456789abcdef";
    for (int i = 7; i >= 0; i--) { out[i] = kHex[v & 0xf]; v >>= 4; }
}

struct UnixAddrBuf { u16 family; char path[108]; };

// 按当前虚拟空间根目录哈希隔离路径 Unix 套接字（"\0bhr_<space8>:" + 规范路径或路径哈希），
// 既支持多开空间零串扰、超长路径永不 ENAMETOOLONG，也同时支持 SOCK_STREAM 与 SOCK_DGRAM (hilogInput)。
static u64 rewrite_unix_addr(const u16* sa, u64 alen, UnixAddrBuf& out, const char*& orig_guest_path) {
    orig_guest_path = nullptr;
    if (!sa || alen <= 3 || *sa != 1 /* AF_UNIX */) return 0;
    const char* src = ((const char*)sa) + 2;
    if (src[0] != '/') return 0;
    orig_guest_path = src;

    char hp[600], gp[600];
    const char* norm = src;
    if (translate_path(-100, src, hp, sizeof(hp), gp, sizeof(gp)) >= 0 && gp[0] == '/') norm = gp;
    int nl = (int)strlen(norm);

    u64 rh = fnv1a64(g_root, g_root_len);
    out.family = 1;
    out.path[0] = '\0';
    memcpy(out.path + 1, "bhr_", 4);
    hex_u32(out.path + 5, (u32)(rh ^ (rh >> 32)));
    out.path[13] = ':';
    int p = 14;
    if (nl <= 90) {
        memcpy(out.path + p, norm, (u64)nl);
        p += nl;
    } else {
        u64 ph = fnv1a64(norm, nl);
        out.path[p++] = '#';
        hex_u32(out.path + p, (u32)(ph >> 32)); p += 8;
        hex_u32(out.path + p, (u32)ph);         p += 8;
    }
    return (u64)(2 + p);
}

static void touch_unix_socket_marker(const char* guest_path) {
    char hp[600], gp[600];
    if (translate_path(-100, guest_path, hp, sizeof(hp), gp, sizeof(gp)) < 0) return;
    for (int i = g_root_len + 1; hp[i]; i++) {
        if (hp[i] == '/') {
            hp[i] = '\0';
            raw_sc(N_mkdirat, (u64)-100, (u64)hp, 0755);
            hp[i] = '/';
        }
    }
    i64 fd = raw_sc(N_openat, (u64)-100, (u64)hp, 01 | 0100 | 02000000 /* O_WRONLY|O_CREAT|O_CLOEXEC */, 0666);
    if (fd >= 0) raw_sc(N_close, (u64)fd);
}

extern "C" i64 rt_sys(u64* x) {
    u64 nr = x[8];
    switch (nr) {
        // ---- 路径与文件系统虚拟化 ----
        case N_openat: {
            char hp[600], gp[600];
            int r = translate_path((i64)x[0], (const char*)x[1], hp, sizeof(hp), gp, sizeof(gp));
            if (r < 0) return r;
            i64 dv = dev_open(gp, (int)x[2]);
            if (dv != -ENOENT) return dv;
            return raw_sc(N_openat, (gp[0] == '/') ? (u64)-100 : x[0], (u64)hp, x[2], x[3]);
        }
        case N_faccessat:
        case N_faccessat2: {
            char hp[600], gp[600];
            int r = translate_path((i64)x[0], (const char*)x[1], hp, sizeof(hp), gp, sizeof(gp));
            if (r < 0) return r;
            if (streq(gp, "/dev/binder") || streq(gp, "/dev/ashmem") || streq(gp, "/dev/hwbinder") ||
                streq(gp, "/dev/vndbinder") || streq(gp, "/dev/kmsg") ||
                streq(gp, "/dev/code_sign") || streq(gp, "/dev/access_token_id")) {
                return 0;
            }
            return raw_sc(nr, (gp[0] == '/') ? (u64)-100 : x[0], (u64)hp, x[2], x[3]);
        }
        case N_newfstatat: {
            char hp[600], gp[600];
            if (!x[1] || *(const char*)x[1] == '\0') {
                return raw_sc(N_newfstatat, x[0], x[1], x[2], x[3]);
            }
            int r = translate_path((i64)x[0], (const char*)x[1], hp, sizeof(hp), gp, sizeof(gp));
            if (r < 0) return r;
            return raw_sc(N_newfstatat, (gp[0] == '/') ? (u64)-100 : x[0], (u64)hp, x[2], x[3]);
        }
        case N_statx: {
            char hp[600], gp[600];
            if (!x[1] || *(const char*)x[1] == '\0') {
                return raw_sc(N_statx, x[0], x[1], x[2], x[3], x[4]);
            }
            int r = translate_path((i64)x[0], (const char*)x[1], hp, sizeof(hp), gp, sizeof(gp));
            if (r < 0) return r;
            return raw_sc(N_statx, (gp[0] == '/') ? (u64)-100 : x[0], (u64)hp, x[2], x[3], x[4]);
        }
        case N_readlinkat: {
            char hp[600], gp[600];
            int r = translate_path((i64)x[0], (const char*)x[1], hp, sizeof(hp), gp, sizeof(gp));
            if (r < 0) return r;
            if (streq(gp, "/proc/self/exe")) {
                u64 n = strlen(g_prog);
                if (n > x[3]) n = x[3];
                memcpy((void*)x[2], g_prog, n);
                return (i64)n;
            }
            return raw_sc(N_readlinkat, (gp[0] == '/') ? (u64)-100 : x[0], (u64)hp, x[2], x[3]);
        }
        case N_mkdirat:
        case N_unlinkat:
        case N_fchmodat:
        case N_utimensat: {
            char hp[600], gp[600];
            int r = translate_path((i64)x[0], (const char*)x[1], hp, sizeof(hp), gp, sizeof(gp));
            if (r < 0) return r;
            return raw_sc(nr, (gp[0] == '/') ? (u64)-100 : x[0], (u64)hp, x[2], x[3]);
        }
        case N_fchownat:
        case 55 /* fchown */:
            return 0; // 普通 Android App 无权 chown，沙箱内静默成功
        case N_renameat:
        case N_renameat2:
        case N_linkat: {
            char hp1[600], gp1[600], hp2[600], gp2[600];
            int r1 = translate_path((i64)x[0], (const char*)x[1], hp1, sizeof(hp1), gp1, sizeof(gp1));
            if (r1 < 0) return r1;
            int r2 = translate_path((i64)x[2], (const char*)x[3], hp2, sizeof(hp2), gp2, sizeof(gp2));
            if (r2 < 0) return r2;
            return raw_sc(nr, (gp1[0] == '/') ? (u64)-100 : x[0], (u64)hp1,
                          (gp2[0] == '/') ? (u64)-100 : x[2], (u64)hp2, x[4]);
        }
        case N_symlinkat: {
            char hp[600], gp[600];
            int r = translate_path((i64)x[1], (const char*)x[2], hp, sizeof(hp), gp, sizeof(gp));
            if (r < 0) return r;
            return raw_sc(N_symlinkat, x[0], (gp[0] == '/') ? (u64)-100 : x[1], (u64)hp);
        }
        case N_chdir: {
            char hp[600];
            int r = translate_path(-100, (const char*)x[0], hp, sizeof(hp));
            if (r < 0) return r;
            return raw_sc(N_chdir, (u64)hp);
        }
        case N_getcwd: {
            char buf[600];
            i64 r = raw_sc(N_getcwd, (u64)buf, sizeof(buf));
            if (r < 0) return r;
            const char* res = "/";
            if (starts_with(buf, g_root) && (buf[g_root_len] == '\0' || buf[g_root_len] == '/')) {
                res = buf[g_root_len] ? (buf + g_root_len) : "/";
            }
            u64 n = strlen(res) + 1;
            if (n > x[1]) return -ERANGE;
            memcpy((void*)x[0], res, n);
            return (i64)n;
        }
        case N_mount: {
            const char* src = (const char*)x[0];
            const char* dst = (const char*)x[1];
            u64 flags = x[3];
            if (!dst || dst[0] != '/') return 0;
            // MS_BIND(4096) 记录进虚拟挂载表；其它伪文件系统（tmpfs/proc/sysfs/debugfs）沙箱内成功返回
            if ((flags & 4096ul) && src && src[0] == '/') {
                char ns[256], nd[256];
                if (normalize_abs(src, ns, sizeof(ns)) > 0 && normalize_abs(dst, nd, sizeof(nd)) > 0) {
                    if (arena_attached()) {
                        arena_lock(A->gm_lock);
                        mnt_add(&A->global_mounts, nd, ns);
                        arena_unlock(A->gm_lock);
                    } else {
                        mnt_add(&g_proc_mounts, nd, ns);
                    }
                }
            }
            return 0;
        }
        case N_umount2: {
            const char* dst = (const char*)x[0];
            if (dst && dst[0] == '/') {
                char nd[256];
                if (normalize_abs(dst, nd, sizeof(nd)) > 0) {
                    mnt_del(&g_proc_mounts, nd);
                    if (arena_attached()) {
                        arena_lock(A->gm_lock);
                        mnt_del(&A->global_mounts, nd);
                        arena_unlock(A->gm_lock);
                    }
                }
            }
            return 0;
        }
        case 41 /* pivot_root */:
        case 51 /* chroot */:
            // appspawn 孵化应用时会调用 chroot/pivot_root；沙箱内通过 g_proc_mounts 隔离，直接返回成功
            return 0;
        case 97 /* unshare */: {
            // CLONE_NEWNS(0x20000)：复制全局挂载表为进程私有挂载表，使每个鸿蒙应用隔离 bind mount
            if ((x[0] & 0x20000ul) && arena_attached() && g_proc_mounts.count == 0) {
                arena_lock(A->gm_lock);
                g_proc_mounts = A->global_mounts;
                arena_unlock(A->gm_lock);
            }
            return 0;
        }
        case 268 /* setns */:
            return 0;

        // ---- 扩展属性（xattr）：把 security.* 映射到 user.bhr.* 规避普通 App 无权写 security.* ----
        case 5 /* setxattr */: case 6 /* lsetxattr */:
        case 8 /* getxattr */: case 9 /* lgetxattr */:
        case 11 /* listxattr */: case 12 /* llistxattr */:
        case 14 /* removexattr */: case 15 /* lremovexattr */: {
            char hp[600];
            int r = translate_path(-100, (const char*)x[0], hp, sizeof(hp));
            if (r < 0) return r;
            const char* attr = (const char*)x[1];
            char mapped_attr[128];
            u64 a1 = x[1];
            if (attr && starts_with(attr, "security.")) {
                int al = (int)strlen(attr + 9);
                if (al + 10 < (int)sizeof(mapped_attr)) {
                    memcpy(mapped_attr, "user.bhr.", 9);
                    memcpy(mapped_attr + 9, attr + 9, (u64)(al + 1));
                    a1 = (u64)mapped_attr;
                }
            }
            return raw_sc(nr, (u64)hp, a1, x[2], x[3], x[4]);
        }
        case 7 /* fsetxattr */: case 10 /* fgetxattr */: {
            const char* attr = (const char*)x[1];
            char mapped_attr[128];
            u64 a1 = x[1];
            if (attr && starts_with(attr, "security.")) {
                int al = (int)strlen(attr + 9);
                if (al + 10 < (int)sizeof(mapped_attr)) {
                    memcpy(mapped_attr, "user.bhr.", 9);
                    memcpy(mapped_attr + 9, attr + 9, (u64)(al + 1));
                    a1 = (u64)mapped_attr;
                }
            }
            return raw_sc(nr, x[0], a1, x[2], x[3], x[4]);
        }

        // ---- 进程执行重入 ----
        case N_execve:
            return do_execve((const char*)x[0], (char* const*)x[1], (char* const*)x[2]);
        case N_execveat:
            return do_execve((const char*)x[1], (char* const*)x[2], (char* const*)x[3]);

        // ---- 设备 ioctl 与 Binder mmap ----
        case N_ioctl: {
            i64 r = 0;
            if (dev_ioctl(x[0], (u32)x[1], x[2], r)) return r;
            r = raw_sc(N_ioctl, x[0], x[1], x[2], x[3]);
            if ((r == -ENOTTY || r == -EACCES) && dev_ioctl_fallback(x[0])) return 0;
            return r;
        }
        case N_mmap: {
            bool handled = false;
            i64 r = binder_mmap(x, handled);
            if (handled) return r;
            return raw_sc(N_mmap, x[0], x[1], x[2], x[3], x[4], x[5]);
        }

        // ---- 虚拟用户/组/能力（沙箱内可自由切换，不越权影响 Android 宿主） ----
        case N_getuid:  return g_ids.ruid;
        case N_geteuid: return g_ids.euid;
        case N_getgid:  return g_ids.rgid;
        case N_getegid: return g_ids.egid;
        case 144 /* setgid */: g_ids.rgid = g_ids.egid = g_ids.sgid = (u32)x[0]; task_register(); return 0;
        case 145 /* setregid */:
            if ((i32)x[0] != -1) g_ids.rgid = (u32)x[0];
            if ((i32)x[1] != -1) g_ids.egid = (u32)x[1];
            task_register(); return 0;
        case 146 /* setuid */: g_ids.ruid = g_ids.euid = g_ids.suid = (u32)x[0]; task_register(); return 0;
        case 147 /* setresuid */:
            if ((i32)x[0] != -1) g_ids.ruid = (u32)x[0];
            if ((i32)x[1] != -1) g_ids.euid = (u32)x[1];
            if ((i32)x[2] != -1) g_ids.suid = (u32)x[2];
            task_register(); return 0;
        case 148 /* getresuid */:
            if (x[0]) *(u32*)x[0] = g_ids.ruid;
            if (x[1]) *(u32*)x[1] = g_ids.euid;
            if (x[2]) *(u32*)x[2] = g_ids.suid;
            return 0;
        case 149 /* setresgid */:
            if ((i32)x[0] != -1) g_ids.rgid = (u32)x[0];
            if ((i32)x[1] != -1) g_ids.egid = (u32)x[1];
            if ((i32)x[2] != -1) g_ids.sgid = (u32)x[2];
            task_register(); return 0;
        case 150 /* getresgid */:
            if (x[0]) *(u32*)x[0] = g_ids.rgid;
            if (x[1]) *(u32*)x[1] = g_ids.egid;
            if (x[2]) *(u32*)x[2] = g_ids.sgid;
            return 0;
        case 151 /* setfsuid */: return g_ids.euid;
        case 152 /* setfsgid */: return g_ids.egid;
        case 158 /* getgroups */: {
            int sz = (int)x[0];
            if (sz == 0) return g_ids.ngroups;
            if (sz < (int)g_ids.ngroups) return -EINVAL;
            if (g_ids.ngroups) memcpy((void*)x[1], g_ids.groups, (u64)g_ids.ngroups * 4);
            return g_ids.ngroups;
        }
        case 159 /* setgroups */: {
            u32 n = (u32)x[0];
            if (n > 32) n = 32;
            if (n && x[1]) memcpy(g_ids.groups, (const void*)x[1], (u64)n * 4);
            g_ids.ngroups = n;
            return 0;
        }
        case N_capget: {
            auto* d = (u32*)x[1];
            if (d) {
                d[0] = d[1] = (u32)g_ids.caps;
                d[2] = 0;
                d[3] = d[4] = (u32)(g_ids.caps >> 32);
                d[5] = 0;
            }
            return 0;
        }
        case N_capset: return 0;

        // ---- 信号隔离：严禁 guest 向本运行时外的进程发信号 ----
        case N_kill: {
            i32 pid = (i32)x[0];
            if (pid > 0 && arena_attached() && !is_runtime_pid((u32)pid)) return -EPERM;
            return raw_sc(N_kill, x[0], x[1]);
        }
        case N_tkill:
        case N_tgkill: {
            i32 tgid = (i32)x[0];
            if (tgid > 0 && arena_attached() && !is_runtime_pid((u32)tgid)) return -EPERM;
            return raw_sc(nr, x[0], x[1], x[2]);
        }

        // ---- 调度收敛：禁止后台服务以 -20 抢占前台 .hap 渲染 ----
        case N_setpriority: {
            i64 nice = (i64)x[2];
            if (nice < -15) nice = -5;
            return raw_sc(N_setpriority, x[0], x[1], (u64)nice);
        }

        // ---- 信号掩码：保护 SIGSYS(31) 永不被 guest 屏蔽 ----
        case N_sigprocmask: {
            u64 safe_set = 0;
            u64 a1 = x[1];
            if (a1) {
                safe_set = *(u64*)a1 & ~(1ul << 30);
                a1 = (u64)&safe_set;
            }
            return raw_sc(N_sigprocmask, x[0], a1, x[2], x[3]);
        }

        // ---- prctl & socket 透传（Unix 路径套接字转为抽象套接字名避免 Android 路径权限受限） ----
        case N_prctl:
            if (x[0] == 22 /* PR_SET_SECCOMP */) return 0;
            return raw_sc(N_prctl, x[0], x[1], x[2], x[3], x[4]);
        case N_bind:
        case N_connect: {
            UnixAddrBuf a{};
            const char* gp = nullptr;
            u64 new_len = rewrite_unix_addr((const u16*)x[1], x[2], a, gp);
            if (new_len) {
                i64 r = raw_sc(nr, x[0], (u64)&a, new_len);
                if (r == 0 && nr == N_bind && gp) touch_unix_socket_marker(gp);
                return r;
            }
            return raw_sc(nr, x[0], x[1], x[2]);
        }
        case N_sendto: {
            UnixAddrBuf a{};
            const char* gp = nullptr;
            u64 new_len = rewrite_unix_addr((const u16*)x[4], x[5], a, gp);
            if (new_len) {
                return raw_sc(N_sendto, x[0], x[1], x[2], x[3], (u64)&a, new_len);
            }
            return raw_sc(N_sendto, x[0], x[1], x[2], x[3], x[4], x[5]);
        }
        case N_getsockopt: {
            i64 r = raw_sc(N_getsockopt, x[0], x[1], x[2], x[3], x[4]);
            // SOL_SOCKET(1), SO_PEERCRED(17): 将内核返回的真实 Android UID 重写为沙箱内虚拟 UID/GID，
            // 防止鸿蒙 param_service / hilogd / appspawn 误拒普通 App UID 的对端连接
            if (r == 0 && x[1] == 1 && x[2] == 17 && x[3] && x[4]) {
                u32 optlen = *(u32*)x[4];
                if (optlen >= 12) {
                    struct UCred { i32 pid; u32 uid; u32 gid; };
                    auto* cr = (UCred*)x[3];
                    if (cr->pid > 0) {
                        TaskEntry* te = task_lookup((u32)cr->pid);
                        if (te) {
                            cr->uid = te->uid;
                            cr->gid = te->gid;
                        } else if ((u32)cr->pid == current_pid()) {
                            cr->uid = g_ids.euid;
                            cr->gid = g_ids.egid;
                        }
                    }
                }
            }
            return r;
        }
        case N_recvmsg: {
            i64 r = raw_sc(N_recvmsg, x[0], x[1], x[2]);
            // 改写 Unix 套接字辅助控制消息中的 SCM_CREDENTIALS (SOL_SOCKET=1, type=2)
            if (r >= 0 && x[1]) {
                struct MsgHdr {
                    void* name; u32 namelen; u32 p0;
                    void* iov; u64 iovlen;
                    u8* control; u64 controllen;
                    u32 flags; u32 p1;
                };
                struct CMsgHdr { u64 len; int level; int type; };
                struct UCred { i32 pid; u32 uid; u32 gid; };
                auto* mh = (MsgHdr*)x[1];
                if (mh->control && mh->controllen >= sizeof(CMsgHdr) + sizeof(UCred)) {
                    u64 off = 0;
                    while (off + sizeof(CMsgHdr) <= mh->controllen) {
                        auto* cm = (CMsgHdr*)(mh->control + off);
                        if (cm->len < sizeof(CMsgHdr) || off + cm->len > mh->controllen) break;
                        if (cm->level == 1 && cm->type == 2 && cm->len >= sizeof(CMsgHdr) + sizeof(UCred)) {
                            auto* cr = (UCred*)(mh->control + off + sizeof(CMsgHdr));
                            if (cr->pid > 0) {
                                TaskEntry* te = task_lookup((u32)cr->pid);
                                if (te) { cr->uid = te->uid; cr->gid = te->gid; }
                                else if ((u32)cr->pid == current_pid()) { cr->uid = g_ids.euid; cr->gid = g_ids.egid; }
                            }
                        }
                        off += (cm->len + 7ul) & ~7ul;
                    }
                }
            }
            return r;
        }
        default:
            return raw_sc(nr, x[0], x[1], x[2], x[3], x[4], x[5]);
    }
}

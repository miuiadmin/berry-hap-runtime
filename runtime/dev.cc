// 虚拟设备与内核文件模拟：ashmem(memfd)、Binder、access_token、code_sign(fs-verity xattr)、SELinux、/proc/*/cmdline、sched_qos_ctrl。
#include "arena.h"

static i64 memfd_with_text(const char* s, u64 len) {
    i64 fd = raw_sc(N_memfd_create, (u64)"bhr_txt", 1 /* MFD_CLOEXEC */);
    if (fd < 0) return fd;
    if (len) raw_sc(N_write, (u64)fd, (u64)s, len);
    raw_sc(N_lseek, (u64)fd, 0, 0);
    return fd;
}

static i64 open_selinux(const char* sub) {
    if (streq(sub, "enforce") || streq(sub, "deny_unknown") || streq(sub, "checkreqprot")) {
        return memfd_with_text("0", 1);
    }
    if (streq(sub, "mls")) return memfd_with_text("1", 1);
    if (streq(sub, "policyvers")) return memfd_with_text("33", 2);
    if (streq(sub, "status")) {
        u32 v[5] = {1, 0, 0, 1, 0};
        i64 f = memfd_with_text((const char*)v, sizeof(v));
        if (f >= 0) raw_sc(N_ftruncate, (u64)f, 4096);
        return f;
    }
    if (streq(sub, "access")) {
        char b[2100];
        memset(b, ' ', 2048);
        memcpy(b + 2048, "ffffffff ffffffff 0 ffffffff 1 0", 33);
        return memfd_with_text(b, 2081);
    }
    if (streq(sub, "create") || streq(sub, "context")) return memfd_with_text("", 0);
    if (streq(sub, "load") || streq(sub, "null")) {
        return raw_sc(N_openat, (u64)-100, (u64)"/dev/null", 02 | 02000000);
    }
    return -ENOENT;
}

// 剥离 bhr 包装前缀（bhr <root> <prog> <argv0>...），让 guest 进程通过 /proc/self/cmdline 看到自己的原始命令行
static i64 open_proc_cmdline(const char* g) {
    const char* p = g + 6; // skip "/proc/"
    const char* e = p;
    while (*e && *e != '/') e++;
    if (!streq(e, "/cmdline") || e == p) return -ENOENT;
    if (!starts_with(p, "self/") && (*p < '0' || *p > '9')) return -ENOENT;

    char host_path[64];
    const char* target = g;
    if (p[0] == '1' && p[1] == '/' && arena_attached() && A->init_pid) {
        u32 v = A->init_pid;
        char t[16]; int k = 0;
        do { t[k++] = (char)('0' + (v % 10)); v /= 10; } while (v);
        memcpy(host_path, "/proc/", 6);
        int j = 6;
        while (k) host_path[j++] = t[--k];
        memcpy(host_path + j, "/cmdline", 9);
        target = host_path;
    }

    i64 fd = raw_sc(N_openat, (u64)-100, (u64)target, 02000000);
    if (fd < 0) return -ENOENT;
    char buf[4096];
    i64 n = 0, r;
    while (n < 4095 && (r = raw_sc(N_read, (u64)fd, (u64)(buf + n), (u64)(4095 - n))) > 0) n += r;
    raw_sc(N_close, (u64)fd);
    if (n <= 0) return -ENOENT;

    // 检查 argv[0] 末尾是否为 "bhr"，跳过前 3 个 NUL 分隔字段 (argv[0]=bhr, argv[1]=root, argv[2]=prog)
    int first_end = 0;
    while (first_end < n && buf[first_end] != '\0') first_end++;
    bool is_bhr = (first_end >= 3 && memcmp(buf + first_end - 3, "bhr", 3) == 0 &&
                   (first_end == 3 || buf[first_end - 4] == '/'));
    if (!is_bhr) return -ENOENT;

    int i = 0, nulls = 0;
    while (i < n && nulls < 3) {
        if (buf[i] == '\0') nulls++;
        i++;
    }
    if (i >= n) return -ENOENT;
    return memfd_with_text(buf + i, (u64)(n - i));
}

static bool is_qos_path(const char* g) {
    int n = (int)strlen(g);
    return n > 20 && streq(g + n - 15, "/sched_qos_ctrl");
}

static bool handle_qos_ioctl(u32 cmd, u64 arg, i64& ret) {
    if (((cmd >> 8) & 0xff) != 0xcc || !arena_attached()) return false;
    ret = 0;
    if ((cmd & 0xff) == 2) return true;
    if ((cmd & 0xff) != 1 || ((cmd >> 16) & 0x3fff) < 16) { ret = -EINVAL; return true; }
    auto* d = (i32*)arg;
    u32 tid = d[0] > 0 ? (u32)d[0] : (u32)raw_sc(N_gettid);
    u8& q = A->qos_level[tid & 65535];
    i8& orig = A->qos_orig_nice[tid & 65535];
    if (d[1] == 3) {
        if (!q) ret = -ESRCH;
        else d[3] = q - 1;
        return true;
    }
    int target_nice = 0;
    if (d[1] == 1) {
        static const i8 kNiceMap[7] = {10, 5, 0, -3, -6, -8, 0};
        if ((u32)d[2] > 6) { ret = -EINVAL; return true; }
        if (q == (u8)(d[2] + 1)) return true;
        if (!q) {
            i64 cur = raw_sc(N_getpriority, 0, tid);
            if (cur < 0) { ret = -ESRCH; return true; }
            orig = (i8)(20 - cur);
        }
        q = (u8)(d[2] + 1);
        target_nice = kNiceMap[d[2]];
    } else if (d[1] == 2) {
        if (!q) return true;
        q = 0;
        target_nice = orig;
    } else {
        ret = -EINVAL;
        return true;
    }
    raw_sc(N_setpriority, 0, tid, (u64)(i64)target_nice);
    return true;
}

static bool is_memfd_with_prefix(u64 fd, const char* want) {
    char p[48] = "/proc/self/fd/";
    char t[24];
    int k = 0;
    u64 v = fd;
    do { t[k++] = (char)('0' + (v % 10)); v /= 10; } while (v);
    int j = 14;
    while (k) p[j++] = t[--k];
    p[j] = '\0';
    char target[64];
    i64 n = raw_sc(N_readlinkat, (u64)-100, (u64)p, (u64)target, sizeof(target) - 1);
    if (n <= 0) return false;
    target[n] = '\0';
    return starts_with(target, want);
}

static void mark_fsverity_sealed(u64 fd) {
    u32 st[32];
    if (raw_sc(N_fstat, fd, (u64)st) != 0) return;
    u32 mode = st[4] & 07777;
    if (!(mode & 0200)) raw_sc(N_fchmod, fd, mode | 0200);
    raw_sc(N_fsetxattr, fd, (u64)"user.bhr.sealed", (u64)"1", 1, 0);
    if (!(mode & 0200)) raw_sc(N_fchmod, fd, mode);
}

// 读取虚拟触摸屏尺寸（<root>/sys/devices/virtual/input/input0/size，格式 "1080 2400"）
static u32 read_input_dim(int idx) {
    char p[320];
    if (g_root_len + 44 >= (int)sizeof(p)) return 1080;
    memcpy(p, g_root, (u64)g_root_len);
    memcpy(p + g_root_len, "/sys/devices/virtual/input/input0/size", 39);
    i64 fd = raw_sc(N_openat, (u64)-100, (u64)p, 02000000);
    if (fd < 0) return idx == 0 ? 1080 : 2400;
    char b[48];
    i64 n = raw_sc(N_pread, (u64)fd, (u64)b, sizeof(b) - 1, 0);
    raw_sc(N_close, (u64)fd);
    if (n <= 0) return idx == 0 ? 1080 : 2400;
    u32 vals[2] = {0, 0};
    int cur = 0;
    for (i64 i = 0; i < n && cur < 2; i++) {
        if (b[i] == ' ' || b[i] == '\n') { if (vals[cur]) cur++; }
        else if (b[i] >= '0' && b[i] <= '9') vals[cur] = vals[cur] * 10 + (u32)(b[i] - '0');
    }
    return vals[idx] ? vals[idx] : (idx == 0 ? 1080u : 2400u);
}

// 模拟 /dev/input/event* FIFO 管道的 Linux evdev EVIOCG* ioctl（type == 'E'）
// 约定：FIFO 权限位带 sticky bit (0011000)，低 3 位标记设备类型：0=触摸屏, 1=按键(Back/Power/Vol)
static bool handle_input_ioctl(u64 fd, u32 cmd, u64 arg, i64& ret) {
    if (((cmd >> 8) & 0xff) != 'E') return false;
    u32 st[32];
    if (raw_sc(N_fstat, fd, (u64)st) != 0) return false;
    // aarch64 struct stat: st_mode 位于 st[4]
    if ((st[4] & 0171000u) != 0011000u) return false;

    u32 kind = st[4] & 7u; // 0=touch, 1=keys
    u32 nr = cmd & 0xffu;
    u32 len = (cmd >> 16) & 0x3fffu;
    u64 buf[64];
    memset(buf, 0, sizeof(buf));
    u32 out_len = len < sizeof(buf) ? len : (u32)sizeof(buf);
    auto set_bit = [&](u32 bit) { if ((bit >> 6) < 64) buf[bit >> 6] |= 1ul << (bit & 63); };

    if (nr >= 0x40 && nr < 0x80 && kind == 0) {
        // EVIOCGABS(axis): struct input_absinfo { value, min, max, fuzz, flat, resolution }
        u32 axis = nr - 0x40;
        u32 maxv = ~0u;
        if (axis == 0x00 || axis == 0x35) maxv = read_input_dim(0) - 1;       // ABS_X / ABS_MT_POSITION_X
        else if (axis == 0x01 || axis == 0x36) maxv = read_input_dim(1) - 1;  // ABS_Y / ABS_MT_POSITION_Y
        else if (axis == 0x2f) maxv = 9;                                      // ABS_MT_SLOT (10 指)
        else if (axis == 0x39) maxv = 65535;                                  // ABS_MT_TRACKING_ID
        if (maxv == ~0u) { ret = -EINVAL; return true; }
        auto* ai = (u32*)buf;
        ai[2] = maxv;
        if (axis < 2 || axis == 0x35 || axis == 0x36) ai[5] = 16; // resolution
        ret = (i64)out_len;
    } else {
        switch (nr) {
            case 0x01: *(u32*)buf = 0x10001u; ret = (i64)out_len; break; // EVIOCGVERSION
            case 0x02: { // EVIOCGID (bustype=VIRTUAL, vendor=1, product=kind+1, version=1)
                auto* id = (u16*)buf;
                id[0] = 6; id[1] = 1; id[2] = (u16)(kind + 1); id[3] = 1;
                ret = (i64)out_len;
                break;
            }
            case 0x06: { // EVIOCGNAME
                const char* nm = (kind == 1) ? "bhr keys" : "bhr touch screen";
                u32 nl = (u32)strlen(nm) + 1;
                if (nl > out_len) nl = out_len;
                memcpy(buf, nm, nl);
                ret = (i64)nl;
                break;
            }
            case 0x07: { // EVIOCGPHYS
                const char* ph = (kind == 1) ? "bhr/input1" : "bhr/input0";
                u32 pl = (u32)strlen(ph) + 1;
                if (pl > out_len) pl = out_len;
                memcpy(buf, ph, pl);
                ret = (i64)pl;
                break;
            }
            case 0x09: // EVIOCGPROP (INPUT_PROP_DIRECT = 1)
                if (kind == 0) set_bit(1);
                ret = (i64)out_len;
                break;
            case 0x20: // EVIOCGBIT(0, ...) -> EV_SYN(0), EV_KEY(1), EV_ABS(3)
                set_bit(0); set_bit(1);
                if (kind == 0) set_bit(3);
                ret = (i64)out_len;
                break;
            case 0x21: // EVIOCGBIT(EV_KEY, ...)
                if (kind == 1) {
                    set_bit(114); set_bit(115); set_bit(116); set_bit(158); // VOL-/VOL+/POWER/BACK
                } else {
                    set_bit(0x14a); // BTN_TOUCH
                }
                ret = (i64)out_len;
                break;
            case 0x23: // EVIOCGBIT(EV_ABS, ...)
                if (kind == 0) {
                    set_bit(0x00); set_bit(0x01); set_bit(0x2f); set_bit(0x35); set_bit(0x36); set_bit(0x39);
                }
                ret = (i64)out_len;
                break;
            case 0x90: case 0xa0: // EVIOCGRAB / EVIOCSCLOCKID
                ret = 0;
                return true;
            default:
                if (nr > 0x20 && nr < 0x40) { ret = (i64)out_len; break; }
                ret = -EINVAL;
                return true;
        }
    }
    if (arg && out_len) memcpy((void*)arg, buf, out_len);
    return true;
}

static int append_u32(char* out, int cap, int pos, u32 v) {
    char t[12]; int k = 0;
    do { t[k++] = (char)('0' + (v % 10)); v /= 10; } while (v);
    while (k && pos < cap - 1) out[pos++] = t[--k];
    return pos;
}

static int append_str(char* out, int cap, int pos, const char* s) {
    while (*s && pos < cap - 1) out[pos++] = *s++;
    return pos;
}

// 改写 /proc/self/status 与 /proc/<pid>/status 中的 Uid/Gid/Cap* 行，避免鸿蒙守护进程看到真实 Android UID 拒绝连接
static i64 open_proc_status(const char* g) {
    const char* p = g + 6; // skip "/proc/"
    const char* e = p;
    while (*e && *e != '/') e++;
    if (!streq(e, "/status") || e == p) return -ENOENT;
    if (!starts_with(p, "self/") && (*p < '0' || *p > '9')) return -ENOENT;

    u32 ruid = g_ids.ruid, euid = g_ids.euid, suid = g_ids.suid;
    u32 rgid = g_ids.rgid, egid = g_ids.egid, sgid = g_ids.sgid;
    if (!starts_with(p, "self/")) {
        u32 pid = 0;
        for (const char* q = p; q < e; q++) pid = pid * 10 + (u32)(*q - '0');
        TaskEntry* te = task_lookup(pid);
        if (te) {
            ruid = euid = suid = te->uid;
            rgid = egid = sgid = te->gid;
        }
    }

    i64 fd = raw_sc(N_openat, (u64)-100, (u64)g, 02000000);
    if (fd < 0) return -ENOENT;
    char in[4096], out[4608];
    i64 n = 0, r;
    while (n < 4095 && (r = raw_sc(N_read, (u64)fd, (u64)(in + n), (u64)(4095 - n))) > 0) n += r;
    raw_sc(N_close, (u64)fd);
    if (n <= 0) return -ENOENT;
    in[n] = '\0';

    int op = 0;
    int i = 0;
    while (i < n && op < (int)sizeof(out) - 96) {
        int line_start = i;
        while (i < n && in[i] != '\n') i++;
        int line_end = i;
        if (i < n && in[i] == '\n') i++;

        if (starts_with(in + line_start, "Uid:\t")) {
            op = append_str(out, sizeof(out), op, "Uid:\t");
            op = append_u32(out, sizeof(out), op, ruid); op = append_str(out, sizeof(out), op, "\t");
            op = append_u32(out, sizeof(out), op, euid); op = append_str(out, sizeof(out), op, "\t");
            op = append_u32(out, sizeof(out), op, suid); op = append_str(out, sizeof(out), op, "\t");
            op = append_u32(out, sizeof(out), op, euid); op = append_str(out, sizeof(out), op, "\n");
        } else if (starts_with(in + line_start, "Gid:\t")) {
            op = append_str(out, sizeof(out), op, "Gid:\t");
            op = append_u32(out, sizeof(out), op, rgid); op = append_str(out, sizeof(out), op, "\t");
            op = append_u32(out, sizeof(out), op, egid); op = append_str(out, sizeof(out), op, "\t");
            op = append_u32(out, sizeof(out), op, sgid); op = append_str(out, sizeof(out), op, "\t");
            op = append_u32(out, sizeof(out), op, egid); op = append_str(out, sizeof(out), op, "\n");
        } else if (starts_with(in + line_start, "CapEff:\t") || starts_with(in + line_start, "CapPrm:\t")) {
            for (int k = 0; k < 8; k++) out[op++] = in[line_start + k];
            op = append_str(out, sizeof(out), op, (euid == 0) ? "000001ffffffffff\n" : "0000000000000000\n");
        } else {
            int l = line_end - line_start;
            if (op + l + 1 < (int)sizeof(out)) {
                memcpy(out + op, in + line_start, (u64)l);
                op += l;
                out[op++] = '\n';
            }
        }
    }
    return memfd_with_text(out, (u64)op);
}

i64 dev_open(const char* g, int flags) {
    int ce = (flags & 02000000) ? 1 : 0;
    if (starts_with(g, "/proc/")) {
        if (is_qos_path(g)) {
            return raw_sc(N_openat, (u64)-100, (u64)"/dev/null", 02 | (flags & 02000000));
        }
        i64 r = open_proc_cmdline(g);
        if (r != -ENOENT) return r;
        r = open_proc_status(g);
        if (r != -ENOENT) return r;
        return -ENOENT;
    }
    if (starts_with(g, "/sys/fs/selinux/")) {
        return open_selinux(g + 16);
    }
    if (streq(g, "/dev/ashmem")) {
        return raw_sc(N_memfd_create, (u64)"bhr_ashmem", (u64)(ce | 2 /* MFD_ALLOW_SEALING */));
    }
    if (streq(g, "/dev/binder"))    return binder_open(0, flags);
    if (streq(g, "/dev/hwbinder"))  return binder_open(1, flags);
    if (streq(g, "/dev/vndbinder")) return binder_open(2, flags);
    if (streq(g, "/dev/kmsg")) {
        char kp[300];
        if (g_root_len + 16 < (int)sizeof(kp)) {
            memcpy(kp, g_root, (u64)g_root_len);
            memcpy(kp + g_root_len, "/../run/kmsg", 13);
            return raw_sc(N_openat, (u64)-100, (u64)kp,
                          02 | 0100 | 02000 | (flags & 02000000) /* O_RDWR|O_CREAT|O_APPEND */, 0644);
        }
        return -ENAMETOOLONG;
    }
    if (streq(g, "/dev/access_token_id")) return raw_sc(N_memfd_create, (u64)"bhr_token", (u64)ce);
    if (streq(g, "/dev/code_sign"))       return raw_sc(N_memfd_create, (u64)"bhr_codesign", (u64)ce);
    return -ENOENT;
}

bool dev_ioctl(u64 fd, u32 cmd, u64 arg, i64& ret) {
    if (handle_qos_ioctl(cmd, arg, ret)) return true;
    if (handle_input_ioctl(fd, cmd, arg, ret)) return true;
    if (binder_ioctl(fd, cmd, arg, ret)) return true;

    // fs-verity ioctl (FS_IOC_ENABLE_VERITY / FS_IOC_GETFLAGS / FS_IOC_MEASURE_VERITY)
    if (cmd == 0x40806685u || cmd == 0x408066c8u) {
        mark_fsverity_sealed(fd);
        ret = 0;
        return true;
    }
    if (cmd == 0x80086601u) {
        u64 v = 0;
        raw_sc(N_ioctl, fd, cmd, (u64)&v);
        u8 c = 0;
        if (raw_sc(N_fgetxattr, fd, (u64)"user.bhr.sealed", (u64)&c, 1) == 1) v |= 0x100000;
        *(u32*)arg = (u32)v;
        ret = 0;
        return true;
    }
    if (cmd == 0xc0046686u) { ret = -ENODATA; return true; }

    // ashmem ioctls (type 0x77): SET_NAME(1), SET_SIZE(3), GET_SIZE(4), SET_PROT_MASK(5), GET_PROT_MASK(6), PIN(7), UNPIN(8)
    if (((cmd >> 8) & 0xff) == 0x77) {
        switch (cmd & 0xff) {
            case 1: case 7: case 8: ret = 0; return true;
            case 3: ret = raw_sc(N_ftruncate, fd, arg); return true;
            case 4: {
                u32 st[32];
                ret = raw_sc(N_fstat, fd, (u64)st);
                if (!ret) ret = *(i64*)&st[12]; // st_size on aarch64
                return true;
            }
            case 5: ret = (arg & 2) ? 0 : raw_sc(N_fcntl, fd, 1033 /* F_ADD_SEALS */, 0x10 /* F_SEAL_FUTURE_WRITE */); return true;
            case 6: {
                i64 seals = raw_sc(N_fcntl, fd, 1034 /* F_GET_SEALS */, 0);
                ret = (seals > 0 && (seals & 0x10)) ? 5 : 7;
                return true;
            }
        }
    }
    return false;
}

bool dev_ioctl_fallback(u64 fd) {
    return is_memfd_with_prefix(fd, "/memfd:bhr_codesign") ||
           is_memfd_with_prefix(fd, "/memfd:bhr_token");
}

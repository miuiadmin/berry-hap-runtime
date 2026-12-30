// Berry HAP Runtime (bhr) 主入口：动态页大小（4 KB / 16 KB）ARM64 ELF 加载器、.stubs 映射、栈与 auxv 构造。
#include "arena.h"
#include <stdarg.h>

struct __attribute__((packed, may_alias)) UnalignedU64 { u64 v; };

extern "C" {
void* memcpy(void* d, const void* s, u64 n) {
    u8* a = (u8*)d;
    const u8* b = (const u8*)s;
    for (; n >= 8; n -= 8, a += 8, b += 8) ((UnalignedU64*)a)->v = ((const UnalignedU64*)b)->v;
    while (n--) { *a++ = *b++; asm volatile(""); }
    return d;
}
void* memset(void* d, int c, u64 n) {
    u8* a = (u8*)d;
    while (n--) { *a++ = (u8)c; asm volatile(""); }
    return d;
}
int memcmp(const void* a, const void* b, u64 n) {
    const u8* x = (const u8*)a;
    const u8* y = (const u8*)b;
    for (; n--; x++, y++) if (*x != *y) return *x - *y;
    return 0;
}
u64 strlen(const char* s) {
    const char* p = s;
    while (*p) { p++; asm volatile(""); }
    return (u64)(p - s);
}
void rt_jump(u64 sp, u64 pc);
void rt_entry();
}

char g_root[256];
int g_root_len = 0;
int g_trace = 0;
u64 g_page_size = 4096;
const char* g_prog = "";

static int vfmt(char* out, int cap, const char* fmt, va_list ap) {
    int n = 0;
    auto put = [&](char c) { if (n < cap - 1) out[n++] = c; };
    for (; *fmt; fmt++) {
        if (*fmt != '%') { put(*fmt); continue; }
        fmt++;
        if (*fmt == 's') {
            const char* s = va_arg(ap, const char*);
            if (!s) s = "(null)";
            while (*s) put(*s++);
        } else if (*fmt == 'd' || *fmt == 'x') {
            u64 v = va_arg(ap, u64);
            int base = (*fmt == 'd') ? 10 : 16;
            if (base == 10 && (i64)v < 0) { put('-'); v = (u64)-(i64)v; }
            char tmp[24]; int k = 0;
            do { tmp[k++] = "0123456789abcdef"[v % (u64)base]; v /= (u64)base; } while (v);
            while (k) put(tmp[--k]);
        } else {
            put(*fmt);
        }
    }
    out[n] = '\0';
    return n;
}

void say(const char* fmt, ...) {
    char buf[700];
    va_list ap;
    va_start(ap, fmt);
    int n = vfmt(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    raw_sc(N_write, 2, (u64)buf, (u64)n);
}

[[noreturn]] void die(const char* fmt, ...) {
    char buf[700];
    va_list ap;
    va_start(ap, fmt);
    int n = vfmt(buf, sizeof(buf) - 1, fmt, ap);
    va_end(ap);
    buf[n++] = '\n';
    raw_sc(N_write, 2, (u64)buf, (u64)n);
    for (;;) raw_sc(N_exit_group, 127);
}

struct Elf64Ehdr {
    u8  e_ident[16];
    u16 e_type, e_machine;
    u32 e_version;
    u64 e_entry, e_phoff, e_shoff;
    u32 e_flags;
    u16 e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
};

struct Elf64Phdr {
    u32 p_type, p_flags;
    u64 p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align;
};

struct LoadedElf {
    u64 entry, phdr, base;
    int phnum;
    char interp[200];
};

static i64 open_in_root(const char* guest_path) {
    char full[600];
    u64 pl = strlen(guest_path);
    if ((u64)g_root_len + pl >= sizeof(full)) return -ENAMETOOLONG;
    memcpy(full, g_root, (u64)g_root_len);
    memcpy(full + g_root_len, guest_path, pl + 1);
    return raw_sc(N_openat, (u64)-100, (u64)full, 02000000 /* O_CLOEXEC */);
}

static int load_elf(const char* guest_path, LoadedElf& out, bool is_interp) {
    const u64 pmask = g_page_size - 1;
    i64 fd = open_in_root(guest_path);
    if (fd < 0) return (int)fd;

    Elf64Ehdr eh;
    if (raw_sc(N_pread, (u64)fd, (u64)&eh, sizeof(eh), 0) != (i64)sizeof(eh) ||
        *(u32*)eh.e_ident != 0x464c457fu || eh.e_machine != 183 /* EM_AARCH64 */ || eh.e_phnum > 32) {
        raw_sc(N_close, (u64)fd);
        return -ENOEXEC;
    }

    Elf64Phdr ph[32];
    if (raw_sc(N_pread, (u64)fd, (u64)ph, (u64)eh.e_phnum * sizeof(Elf64Phdr), eh.e_phoff) !=
        (i64)((u64)eh.e_phnum * sizeof(Elf64Phdr))) {
        raw_sc(N_close, (u64)fd);
        return -ENOEXEC;
    }

    u64 lo = ~0ul, hi = 0;
    out.interp[0] = '\0';
    out.phdr = 0;
    for (int i = 0; i < eh.e_phnum; i++) {
        if (ph[i].p_type == 1 /* PT_LOAD */) {
            if (ph[i].p_vaddr < lo) lo = ph[i].p_vaddr;
            if (ph[i].p_vaddr + ph[i].p_memsz > hi) hi = ph[i].p_vaddr + ph[i].p_memsz;
        } else if (ph[i].p_type == 3 /* PT_INTERP */ && ph[i].p_filesz < sizeof(out.interp)) {
            raw_sc(N_pread, (u64)fd, (u64)out.interp, ph[i].p_filesz, ph[i].p_offset);
            out.interp[ph[i].p_filesz] = '\0';
        }
    }
    lo &= ~pmask;
    hi = (hi + pmask) & ~pmask;

    // 若是动态链接器（ld-musl），检查同目录下是否有 .stubs 快路径跳板页
    u64 stubs_len = 0;
    i64 stubs_fd = -1;
    if (is_interp) {
        char sp[260];
        u64 n = strlen(guest_path);
        if (n + 8 < sizeof(sp)) {
            memcpy(sp, guest_path, n);
            memcpy(sp + n, ".stubs", 7);
            stubs_fd = open_in_root(sp);
            if (stubs_fd >= 0) {
                i64 sz = raw_sc(N_lseek, (u64)stubs_fd, 0, 2 /* SEEK_END */);
                if (sz > 0) stubs_len = ((u64)sz + pmask) & ~pmask;
            }
        }
    }

    // 预留整块连续虚拟地址（含尾部 .stubs 页），兼容动态 4 KB / 16 KB 页大小
    u64 reserve_flags = 0x22 /* MAP_PRIVATE|MAP_ANONYMOUS */ | (eh.e_type == 2 ? 0x100000ul /* MAP_FIXED_NOREPLACE */ : 0);
    u64 m = (u64)raw_sc(N_mmap, eh.e_type == 2 ? lo : 0, hi - lo + stubs_len, 0, reserve_flags, (u64)-1, 0);
    if (m > -4096ul) {
        if (stubs_fd >= 0) raw_sc(N_close, (u64)stubs_fd);
        raw_sc(N_close, (u64)fd);
        return (int)(i64)m;
    }
    out.base = m - lo;

    for (int i = 0; i < eh.e_phnum; i++) {
        if (ph[i].p_type != 1) continue;
        int prot = ((ph[i].p_flags & 4) ? 1 : 0) | ((ph[i].p_flags & 2) ? 2 : 0) | ((ph[i].p_flags & 1) ? 4 : 0);
        u64 seg_start = out.base + (ph[i].p_vaddr & ~pmask);
        u64 file_end  = out.base + ph[i].p_vaddr + ph[i].p_filesz;
        u64 mem_end   = out.base + ph[i].p_vaddr + ph[i].p_memsz;
        u64 file_page_end = (file_end + pmask) & ~pmask;
        u64 file_off_aligned = ph[i].p_offset & ~pmask;

        if (ph[i].p_filesz > 0) {
            // 16 KB 页内核加载 4 KB 对齐 ELF 时：若 (vaddr & pmask) != (offset & pmask)，改走匿名页 pread 回退
            if ((ph[i].p_vaddr & pmask) == (ph[i].p_offset & pmask)) {
                i64 k = raw_sc(N_mmap, seg_start, file_end - seg_start, prot,
                               0x12 /* MAP_PRIVATE|MAP_FIXED */, (u64)fd, file_off_aligned);
                if (k < 0 && k > -4096) {
                    if (stubs_fd >= 0) raw_sc(N_close, (u64)stubs_fd);
                    raw_sc(N_close, (u64)fd);
                    return (int)k;
                }
            } else {
                u64 seg_len = ((mem_end + pmask) & ~pmask) - seg_start;
                i64 k = raw_sc(N_mmap, seg_start, seg_len, prot | 2, 0x32 /* MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED */, (u64)-1, 0);
                if (k < 0 && k > -4096) {
                    if (stubs_fd >= 0) raw_sc(N_close, (u64)stubs_fd);
                    raw_sc(N_close, (u64)fd);
                    return (int)k;
                }
                raw_sc(N_pread, (u64)fd, out.base + ph[i].p_vaddr, ph[i].p_filesz, ph[i].p_offset);
                if (!(prot & 2)) raw_sc(N_mprotect, seg_start, seg_len, (u64)prot);
                if (eh.e_phoff >= ph[i].p_offset && eh.e_phoff < ph[i].p_offset + ph[i].p_filesz) {
                    out.phdr = out.base + ph[i].p_vaddr + eh.e_phoff - ph[i].p_offset;
                }
                continue;
            }
        } else {
            file_page_end = seg_start;
        }

        if (mem_end > file_end) {
            if ((prot & 2) && file_end < file_page_end) {
                memset((void*)file_end, 0, file_page_end - file_end);
            }
            u64 zend = (mem_end + pmask) & ~pmask;
            if (zend > file_page_end) {
                raw_sc(N_mmap, file_page_end, zend - file_page_end, (u64)prot,
                       0x32 /* MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED */, (u64)-1, 0);
            }
        }
        if (eh.e_phoff >= ph[i].p_offset && eh.e_phoff < ph[i].p_offset + ph[i].p_filesz) {
            out.phdr = out.base + ph[i].p_vaddr + eh.e_phoff - ph[i].p_offset;
        }
    }

    if (stubs_len > 0 && stubs_fd >= 0) {
        u64 stub_va = m + (hi - lo);
        i64 k = raw_sc(N_mmap, stub_va, stubs_len, 5 /* PROT_READ|PROT_EXEC */,
                       0x12 /* MAP_PRIVATE|MAP_FIXED */, (u64)stubs_fd, 0);
        if (k < 0 && k > -4096) die("bhr: mmap stubs failed (%d)", (u64)-k);
        if (*(u64*)stub_va != (u64)&rt_entry) {
            die("bhr: %s.stubs entry mismatch (got 0x%x want 0x%x)", guest_path, *(u64*)stub_va, (u64)&rt_entry);
        }
    }
    if (stubs_fd >= 0) raw_sc(N_close, (u64)stubs_fd);

    out.entry = out.base + eh.e_entry;
    out.phnum = eh.e_phnum;
    raw_sc(N_close, (u64)fd);
    return 0;
}

// 用法：
//   bhr -d <ROOT>                         启动共享内存 Arena 与进程死亡监控守护
//   bhr [+][!][1]<ROOT> <PROG> <ARGV0> [ARGS...]
extern "C" void rt_main(u64* sp) {
    int argc = (int)sp[0];
    char** av = (char**)(sp + 1);

    if (argc == 3 && streq(av[1], "-d")) {
        g_root_len = (int)strlen(av[2]);
        if (g_root_len <= 0 || g_root_len >= 250 || av[2][0] != '/') die("bhr: invalid root");
        memcpy(g_root, av[2], (u64)(g_root_len + 1));
        daemon_main();
    }
    if (argc < 4) die("usage: bhr [+][!]<ROOT> <PROGRAM> <ARGV0> [ARGS...]");

    const char* r = av[1];
    bool inherited = false;
    bool is_init = false;
    if (*r == '+') { inherited = true; r++; }
    if (*r == '!') { g_trace = 1; r++; }
    if (*r == '1') { is_init = true; r++; }

    g_root_len = (int)strlen(r);
    if (g_root_len <= 0 || g_root_len >= 250 || r[0] != '/') die("bhr: invalid root %s", r);
    memcpy(g_root, r, (u64)(g_root_len + 1));

    // 解析 envp 与 auxv，并动态读取 AT_PAGESZ (key=6)
    char** envp = av + argc + 1;
    int ne = 0;
    while (envp[ne]) ne++;
    u64* aux = (u64*)(envp + ne + 1);
    int na = 0;
    while (aux[na * 2]) {
        if (aux[na * 2] == 6 /* AT_PAGESZ */ && (aux[na * 2 + 1] == 4096 || aux[na * 2 + 1] == 16384)) {
            g_page_size = aux[na * 2 + 1];
        }
        na++;
    }
    na++; // 包含末尾 AT_NULL

    // 首次进入运行时解除部分 Android ROM 对新进程的绑核限制
    if (!inherited) {
        u64 all_cpus = ~0ul;
        raw_sc(N_sched_setaffinity, 0, sizeof(all_cpus), (u64)&all_cpus);
    }

    g_prog = av[2];
    LoadedElf main_elf{}, interp_elf{};
    int err = load_elf(av[2], main_elf, false);
    if (err != 0) die("bhr: load %s failed (%d)", av[2], (u64)(i64)-err);
    if (main_elf.interp[0] != '\0') {
        err = load_elf(main_elf.interp, interp_elf, true);
        if (err != 0) die("bhr: load interp %s failed (%d)", main_elf.interp, (u64)(i64)-err);
    }

    // 构造干净的 guest 初始栈（16 字节对齐）
    int guest_argc = argc - 3;
    u64 nwords = (u64)(1 + guest_argc + 1 + ne + 1 + na * 2);
    u64* stack = (u64*)(((u64)__builtin_alloca(nwords * 8 + 32) + 15ul) & ~15ul);
    u64* w = stack;
    *w++ = (u64)guest_argc;
    for (int i = 0; i < guest_argc; i++) *w++ = (u64)av[3 + i];
    *w++ = 0;
    for (int i = 0; i < ne; i++) *w++ = (u64)envp[i];
    *w++ = 0;
    for (int i = 0; i < na; i++) {
        u64 k = aux[i * 2];
        u64 v = aux[i * 2 + 1];
        if (k == 3 /* AT_PHDR */)        v = main_elf.phdr;
        else if (k == 5 /* AT_PHNUM */)  v = (u64)main_elf.phnum;
        else if (k == 7 /* AT_BASE */)   v = interp_elf.entry ? interp_elf.base : 0;
        else if (k == 9 /* AT_ENTRY */)  v = main_elf.entry;
        else if (k == 31 /* AT_EXECFN */) v = (u64)av[2];
        else if (k >= 11 && k <= 14)     v = 0; // AT_UID/EUID/GID/EGID -> 0
        else if (k == 23 /* AT_SECURE */) v = 0;
        *w++ = k;
        *w++ = v;
    }

    arena_attach();
    if (is_init) {
        if (!arena_attached()) die("bhr: start `bhr -d <root>` before init");
        A->init_pid = current_pid();
    }
    if (!inherited) raw_sc(N_chdir, (u64)g_root);

    // 设置进程名方便调试观察
    const char* base_name = av[2];
    for (const char* q = base_name; *q; q++) if (*q == '/') base_name = q + 1;
    raw_sc(N_prctl, 15 /* PR_SET_NAME */, (u64)base_name);

    install_sigsys_handler();
    if (!inherited) {
        err = install_seccomp_filter();
        if (err != 0) die("bhr: seccomp install failed (%d)", (u64)(i64)-err);
    }

    rt_jump((u64)stack, interp_elf.entry ? interp_elf.entry : main_elf.entry);
}

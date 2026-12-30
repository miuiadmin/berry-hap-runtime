// seccomp-bpf 兜底过滤器与 async-signal-safe SIGSYS 信号处理器。
// 对所有来自 guest 代码段（PC 不在 [RT_BASE, RT_END)）的拦截列表 syscall 触发 SECCOMP_RET_TRAP。
#include "rt.h"
#include "calls.h"

struct SockFilter { u16 code; u8 jt, jf; u32 k; };
struct SockFprog  { u16 len; SockFilter* filter; };

static const u16 kCalls[] = {
#define X(n) n,
    CALLS(X)
#undef X
};
enum { kNumCalls = sizeof(kCalls) / sizeof(kCalls[0]) };

int install_seccomp_filter() {
    static SockFilter f[600];
    int n = 0;
    auto emit = [&](u16 code, u32 k, u8 jt = 0, u8 jf = 0) {
        if (n >= 598) die("bhr: seccomp filter overflow");
        f[n++] = {code, jt, jf, k};
    };

    // 1. 加载 seccomp_data.nr (偏移 0)
    emit(0x20 /* BPF_LD|BPF_W|BPF_ABS */, 0);

    // 2. 将连续编号合并为区间边界，二分查找以压低 BPF 执行步数
    u32 bounds[2 * kNumCalls + 2];
    int nb = 0;
    for (int i = 0; i < kNumCalls; i++) {
        if (i == 0 || kCalls[i] != kCalls[i - 1] + 1) bounds[nb++] = kCalls[i];
        if (i == kNumCalls - 1 || kCalls[i + 1] != kCalls[i] + 1) bounds[nb++] = kCalls[i] + 1;
    }

    struct Builder {
        static void build(SockFilter* out, int& idx, const u32* b, int lo, int hi) {
            if (lo == hi) {
                // 奇数区间表示在拦截集合内（先标 k=1 占位，随后改跳到 PC 检查块）
                out[idx++] = {0x06 /* BPF_RET|BPF_K */, 0, 0, (lo & 1) ? 1u : 0x7fff0000u /* SECCOMP_RET_ALLOW */};
                return;
            }
            int mid = (lo + hi) / 2;
            int cmp_at = idx++;
            int left_start = idx;
            build(out, idx, b, lo, mid);
            int left_len = idx - left_start;
            if (left_len > 255) die("bhr: seccomp jump > 255");
            out[cmp_at] = {0x35 /* BPF_JMP|BPF_JGE|BPF_K */, (u8)left_len, 0, b[mid]};
            build(out, idx, b, mid + 1, hi);
        }
    };

    Builder::build(f, n, bounds, 0, nb);
    int pc_check = n;
    for (int i = 1; i < pc_check; i++) {
        if (f[i].code == 0x06 && f[i].k == 1u) {
            f[i] = {0x05 /* BPF_JMP|BPF_JA */, 0, 0, (u32)(pc_check - i - 1)};
        }
    }

    // 3. 检查 seccomp_data.instruction_pointer (偏移 8=low, 12=high) 是否在 [RT_BASE, RT_END)
    emit(0x20, 12);                                      // A = ip_hi
    emit(0x15, (u32)(RT_BASE >> 32), 0, 2);              // if ip_hi != RT_BASE_HI -> TRAP
    emit(0x20, 8);                                       // A = ip_lo
    emit(0x35, (u32)(RT_END - RT_BASE), 0, 1);           // if ip_lo < (RT_END - RT_BASE) -> ALLOW
    emit(0x06, 0x00030000u);                             // SECCOMP_RET_TRAP
    emit(0x06, 0x7fff0000u);                             // SECCOMP_RET_ALLOW

    SockFprog prog = {(u16)n, f};
    i64 r = raw_sc(N_prctl, 38 /* PR_SET_NO_NEW_PRIVS */, 1, 0, 0, 0);
    if (r < 0) return (int)r;
    return (int)raw_sc(N_prctl, 22 /* PR_SET_SECCOMP */, 2 /* SECCOMP_MODE_FILTER */, (u64)&prog);
}

// Linux aarch64 ucontext_t / siginfo_t 精确偏移（无 libc 头文件依赖）
struct SigInfo {
    int si_signo, si_errno, si_code, pad;
    u64 si_call_addr;
    int si_syscall;
    u32 si_arch;
};

struct UContext {
    u64 uc_flags;
    u64 uc_link;
    u64 ss_sp;
    int ss_flags, pad0;
    u64 ss_size;
    u64 uc_sigmask;
    u8  sigmask_pad[120];
    u64 mcontext_pad;
    u64 fault_address;
    u64 regs[31];
    u64 sp, pc, pstate;
};

extern "C" void rt_sigreturn();

static void on_sigsys(int, SigInfo* info, UContext* uc) {
    if (info->si_code != 1 /* SYS_SECCOMP */) return;
    // 若触发点在 bhr 自身代码段内，说明是 Android 外层 App seccomp 策略拒绝 -> 优雅返回 -ENOSYS
    if (uc->pc >= RT_BASE && uc->pc < RT_END) {
        uc->regs[0] = (u64)(i64)-ENOSYS;
        return;
    }
    if (g_trace) {
        say("[sigsys] nr=%d pc=0x%x\n", uc->regs[8], uc->pc);
    }
    // rt_sigprocmask(135)：严禁 guest 屏蔽 SIGSYS(bit 30)
    if (uc->regs[8] == 135) {
        u64 old = uc->uc_sigmask;
        u64* set = (u64*)uc->regs[1];
        if (set) {
            u64 m = *set;
            u64 how = uc->regs[0];
            uc->uc_sigmask = (how == 0) ? (old | m) : (how == 1) ? (old & ~m) : m;
            uc->uc_sigmask &= ~(1ul << 30);
        }
        if (uc->regs[2]) *(u64*)uc->regs[2] = old;
        uc->regs[0] = 0;
        return;
    }
    uc->regs[0] = (u64)rt_sys(uc->regs);
}

struct KernelSigaction {
    void* handler;
    u64 flags;
    void* restorer;
    u64 mask;
};

void install_sigsys_handler() {
    // SA_SIGINFO(4) | SA_NODEFER(0x40000000) | SA_ONSTACK(0x08000000) | SA_RESTORER(0x04000000) | SA_RESTART(0x10000000)
    KernelSigaction sa = {(void*)on_sigsys, 0x4ul | 0x40000000ul | 0x08000000ul | 0x04000000ul | 0x10000000ul, (void*)rt_sigreturn, 0};
    raw_sc(N_sigaction, 31 /* SIGSYS */, (u64)&sa, 0, 8);
    u64 mask = 1ul << 30;
    raw_sc(N_sigprocmask, 1 /* SIG_UNBLOCK */, (u64)&mask, 0, 8);
}

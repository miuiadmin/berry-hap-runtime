// 跨进程共享内存 Arena 映射、futex 锁与守护进程（bhr -d <root>）实现。
#include "arena.h"

static bool g_arena_ok = false;
static int g_arena_fd = -1;

GuestIds g_ids = {
    0, 0, 0,
    0, 0, 0,
    0, {},
    ~0ul,
    0,
    "u:r:init:s0",
};
MntTable g_proc_mounts = {};

i64 futex_wait(u32* addr, u32 expected, i64 timeout_ns) {
    struct Ts { i64 sec; i64 nsec; } ts;
    u64 ts_ptr = 0;
    if (timeout_ns >= 0) {
        ts.sec = timeout_ns / 1000000000L;
        ts.nsec = timeout_ns % 1000000000L;
        ts_ptr = (u64)&ts;
    }
    return raw_sc(N_futex, (u64)addr, 0 /* FUTEX_WAIT (shared!) */, expected, ts_ptr, 0, 0);
}

void futex_wake(u32* addr, int count) {
    raw_sc(N_futex, (u64)addr, 1 /* FUTEX_WAKE (shared!) */, (u64)count, 0, 0, 0);
}

void arena_lock(FutexLock& l) {
    u32 expected = 0;
    if (__atomic_compare_exchange_n(&l.state, &expected, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        return;
    }
    while (true) {
        if (expected == 2 || __atomic_compare_exchange_n(&l.state, &expected, 2, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            futex_wait(&l.state, 2, -1);
        }
        expected = 0;
        if (__atomic_compare_exchange_n(&l.state, &expected, 2, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            return;
        }
    }
}

void arena_unlock(FutexLock& l) {
    if (__atomic_fetch_sub(&l.state, 1, __ATOMIC_RELEASE) != 1) {
        __atomic_store_n(&l.state, 0, __ATOMIC_RELEASE);
        futex_wake(&l.state, 1);
    }
}

u32 current_pid() {
    return (u32)raw_sc(N_getpid);
}

bool arena_attached() {
    return g_arena_ok;
}

static void arena_shm_path(char* out, int cap) {
    int n = g_root_len;
    if (n + 24 >= cap) die("bhr: root path too long");
    memcpy(out, g_root, (u64)n);
    memcpy(out + n, "/../run/arena.shm", 18);
}

static void ensure_run_dir() {
    char p[300];
    memcpy(p, g_root, (u64)g_root_len);
    memcpy(p + g_root_len, "/../run", 8);
    raw_sc(N_mkdirat, (u64)-100, (u64)p, 0755);
}

void arena_attach() {
    if (g_arena_ok) return;
    char p[300];
    arena_shm_path(p, sizeof(p));
    i64 fd = raw_sc(N_openat, (u64)-100, (u64)p, 02 | 02000000 /* O_RDWR|O_CLOEXEC */, 0600);
    if (fd < 0) return;
    u64 m = (u64)raw_sc(N_mmap, ARENA_ADDR, ARENA_TOTAL_SIZE, 3 /* PROT_READ|PROT_WRITE */,
                        0x11 /* MAP_SHARED|MAP_FIXED */, (u64)fd, 0);
    if (m != ARENA_ADDR) {
        raw_sc(N_close, (u64)fd);
        return;
    }
    g_arena_fd = (int)fd;
    if (__atomic_load_n(&A->magic, __ATOMIC_ACQUIRE) == ARENA_MAGIC) {
        g_arena_ok = true;
        task_register();
    }
}

void task_register() {
    if (!g_arena_ok) return;
    u32 pid = current_pid();
    arena_lock(A->lock);
    TaskEntry* slot = nullptr;
    for (u32 i = 0; i < A->task_count && i < 512; i++) {
        if (A->tasks[i].pid == pid) { slot = &A->tasks[i]; break; }
    }
    if (!slot) {
        for (u32 i = 0; i < A->task_count && i < 512; i++) {
            if (A->tasks[i].pid == 0) { slot = &A->tasks[i]; break; }
        }
    }
    if (!slot && A->task_count < 512) {
        slot = &A->tasks[A->task_count++];
    }
    if (slot) {
        slot->pid = pid;
        slot->uid = g_ids.euid;
        slot->gid = g_ids.egid;
        memcpy(slot->ctx, g_ids.selinux_ctx, sizeof(slot->ctx));
    }
    arena_unlock(A->lock);
}

TaskEntry* task_lookup(u32 pid) {
    if (!g_arena_ok) return nullptr;
    for (u32 i = 0; i < A->task_count && i < 512; i++) {
        if (A->tasks[i].pid == pid) return &A->tasks[i];
    }
    return nullptr;
}

bool is_runtime_pid(u32 pid) {
    if (pid == 0 || pid == current_pid()) return true;
    return task_lookup(pid) != nullptr;
}

[[noreturn]] void daemon_main() {
    ensure_run_dir();
    char p[300];
    arena_shm_path(p, sizeof(p));
    raw_sc(N_unlinkat, (u64)-100, (u64)p, 0);
    i64 fd = raw_sc(N_openat, (u64)-100, (u64)p, 02 | 0100 | 01000 | 02000000 /* O_RDWR|O_CREAT|O_TRUNC|O_CLOEXEC */, 0600);
    if (fd < 0) die("bhr -d: cannot create arena %s (%d)", p, (u64)-fd);
    i64 tr = raw_sc(N_ftruncate, (u64)fd, ARENA_TOTAL_SIZE);
    if (tr < 0) die("bhr -d: ftruncate failed (%d)", (u64)-tr);

    u64 m = (u64)raw_sc(N_mmap, ARENA_ADDR, ARENA_TOTAL_SIZE, 3, 0x11 /* MAP_SHARED|MAP_FIXED */, (u64)fd, 0);
    if (m != ARENA_ADDR) die("bhr -d: mmap arena failed");
    g_arena_fd = (int)fd;

    memset((void*)A, 0, sizeof(Arena));
    A->daemon_pid = current_pid();
    A->mgr_node[0] = 0xffffffffu;
    A->mgr_node[1] = 0xffffffffu;
    A->mgr_node[2] = 0xffffffffu;
    __atomic_store_n(&A->magic, ARENA_MAGIC, __ATOMIC_RELEASE);
    __atomic_store_n(&A->ready, 1, __ATOMIC_RELEASE);
    g_arena_ok = true;

    // 守护循环：定期巡检已退出进程，清理 Task 表并触发 Binder 死亡通知
    struct Ts { i64 sec; i64 nsec; } ts = { 0, 50 * 1000 * 1000 }; // 50 ms
    for (;;) {
        raw_sc(N_nanosleep, (u64)&ts, 0);
        u32 dead_pids[64];
        int ndead = 0;
        arena_lock(A->lock);
        for (u32 i = 0; i < A->task_count && i < 512; i++) {
            u32 pid = A->tasks[i].pid;
            if (!pid) continue;
            if (raw_sc(N_kill, pid, 0) == -ESRCH) {
                A->tasks[i].pid = 0;
                if (ndead < 64) dead_pids[ndead++] = pid;
            }
        }
        arena_unlock(A->lock);
        for (int i = 0; i < ndead; i++) {
            binder_on_proc_dead(dead_pids[i]);
        }
    }
}

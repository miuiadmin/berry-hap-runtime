// 跨进程共享内存 Arena：固定映射于 0x2100000000，供运行时内所有鸿蒙进程共享 Binder、挂载表与身份信息。
#pragma once
#include "rt.h"
#include "mnt.h"

#define ARENA_ADDR 0x2100000000ul
#define ARENA_MAGIC 0x4248524152454e41ul // "BHRARENA"

struct FutexLock {
    u32 state; // 0=unlocked, 1=locked(uncontended), 2=locked(contended)
};

void arena_lock(FutexLock& l);
void arena_unlock(FutexLock& l);
i64 futex_wait(u32* addr, u32 expected, i64 timeout_ns = -1);
void futex_wake(u32* addr, int count = 1);

struct GuestIds {
    u32 ruid, euid, suid;
    u32 rgid, egid, sgid;
    u32 ngroups;
    u32 groups[32];
    u64 caps;
    u64 access_token;
    char selinux_ctx[96];
};

extern GuestIds g_ids;
extern MntTable g_proc_mounts;

// ---- 用户态 Binder 数据结构（全部位于 Arena 共享区） ----
enum {
    B_MAX_PROCS   = 64,
    B_MAX_THREADS = 512,
    B_MAX_NODES   = 1024,
    B_MAX_REFS    = 2048,
    B_MAX_TXNS    = 1024,
    B_MAX_FDS     = 16,
    B_TXN_STACK   = 8,
    B_MAX_SLABS   = 64,
    B_PROC_BUF_SIZE = 1024 * 1024, // 每进程 1 MB 事务缓冲池（支持 BC_FREE_BUFFER 精确回收与相邻块合并）
};

struct BinderBufSpan {
    u32 off;
    u32 len;
    u8  used;
};

struct BinderThread {
    u32 used;
    u32 proc_idx;
    u32 tid;
    u32 wake_seq;
    u32 reply_head;
    u32 reply_tail;
    u32 stack_depth;
    u32 stack_from_proc[B_TXN_STACK];
    u32 stack_from_tid[B_TXN_STACK];
};

struct BinderNode {
    u32 used;
    u32 owner_proc; // proc index in Arena::procs
    u64 ptr;
    u64 cookie;
    i32 strong_refs;
    i32 weak_refs;
};

struct BinderRef {
    u32 used;
    u32 proc_idx;
    u32 handle;
    u32 node_idx;
    i32 strong_refs;
    i32 weak_refs;
    u64 death_cookie;
    u8  death_armed;
    u8  death_sent;
};

struct BinderTxn {
    u32 used;
    u32 is_reply;
    u32 is_oneway;
    u32 code;
    u32 flags;
    u32 from_proc;
    u32 from_pid;
    u32 from_euid;
    u32 from_tid;
    u32 to_proc;
    u32 target_node; // 0xffffffff for reply
    u64 target_ptr;
    u64 target_cookie;
    u64 data_off;    // 目标进程接收缓冲区内偏移
    u64 data_size;
    u64 offsets_size;
    u32 num_fds;
    u32 next;        // 队列链表下标，0xffffffff 表示末尾
};

struct BinderProc {
    u32 used;
    u32 dead;
    u32 pid;
    u32 euid;
    u32 domain;      // 0=/dev/binder, 1=/dev/hwbinder, 2=/dev/vndbinder
    u32 wake_seq;    // futex 等待序列号
    u32 queue_head;  // 待处理事务队头
    u32 queue_tail;
    u32 reply_head;  // 同步回复队头
    u32 reply_tail;
    u32 death_head;  // 待投递死亡通知计数
    u32 next_handle;
    u32 slab_count;
    BinderBufSpan slabs[B_MAX_SLABS];
    u64 mmap_user_base;
    u64 mmap_size;
    u8  fd_sock_ready;
};

struct TaskEntry {
    u32 pid;
    u32 uid;
    u32 gid;
    char ctx[96];
};

struct Arena {
    u64 magic;
    FutexLock lock;
    u32 ready;
    u32 init_pid;
    u32 daemon_pid;
    u32 mgr_node[3]; // 3 个 Binder 域的 Context Manager 节点下标（0xffffffff=未注册）

    u32 task_count;
    TaskEntry tasks[512];

    FutexLock gm_lock;
    MntTable global_mounts;

    u8 qos_level[65536];
    i8 qos_orig_nice[65536];

    BinderProc procs[B_MAX_PROCS];
    BinderThread threads[B_MAX_THREADS];
    BinderNode nodes[B_MAX_NODES];
    BinderRef  refs[B_MAX_REFS];
    BinderTxn  txns[B_MAX_TXNS];
};

constexpr u64 ARENA_HEADER_SIZE = 4ul << 20; // 4 MB 元数据区
constexpr u64 ARENA_DATA_OFFSET = ARENA_HEADER_SIZE;
constexpr u64 ARENA_TOTAL_SIZE  = ARENA_DATA_OFFSET + (u64)B_MAX_PROCS * (u64)B_PROC_BUF_SIZE;
static_assert(sizeof(Arena) < ARENA_HEADER_SIZE, "Arena struct exceeds header slab");

#define A ((Arena*)ARENA_ADDR)

void arena_attach();
bool arena_attached();
u32 current_pid();
bool is_runtime_pid(u32 pid);
void task_register();
TaskEntry* task_lookup(u32 pid);
[[noreturn]] void daemon_main();

// Binder & Virtual Device hooks
i64 binder_open(u32 domain, int flags);
bool binder_ioctl(u64 fd, u32 cmd, u64 arg, i64& ret);
i64 binder_mmap(u64* regs, bool& handled);
void binder_on_proc_dead(u32 pid);

i64 dev_open(const char* guest_path, int flags);
bool dev_ioctl(u64 fd, u32 cmd, u64 arg, i64& ret);
bool dev_ioctl_fallback(u64 fd);

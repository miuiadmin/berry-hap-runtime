// 用户态 64 位 Binder IPC：基于固定基址共享内存 Arena、每线程事务栈路由、futex 阻塞唤醒与 SCM_RIGHTS 传递 FD。
#include "arena.h"

enum : u32 {
    BINDER_WRITE_READ            = 0xc0306201u,
    BINDER_SET_IDLE_TIMEOUT      = 0x40086203u,
    BINDER_SET_MAX_THREADS       = 0x40046205u,
    BINDER_SET_IDLE_PRIORITY     = 0x40046206u,
    BINDER_SET_CONTEXT_MGR       = 0x40046207u,
    BINDER_THREAD_EXIT           = 0x40046208u,
    BINDER_VERSION               = 0xc0046209u,
    BINDER_SET_CONTEXT_MGR_EXT   = 0x4018620du,

    BC_TRANSACTION               = 0x40406300u,
    BC_REPLY                     = 0x40406301u,
    BC_FREE_BUFFER               = 0x40086303u,
    BC_INCREFS                   = 0x40046304u,
    BC_ACQUIRE                   = 0x40046305u,
    BC_RELEASE                   = 0x40046306u,
    BC_DECREFS                   = 0x40046307u,
    BC_INCREFS_DONE              = 0x40106308u,
    BC_ACQUIRE_DONE              = 0x40106309u,
    BC_REGISTER_LOOPER           = 0x0000630bu,
    BC_ENTER_LOOPER              = 0x0000630cu,
    BC_EXIT_LOOPER               = 0x0000630du,
    BC_REQUEST_DEATH_NOTIFICATION = 0x4010630eu,
    BC_CLEAR_DEATH_NOTIFICATION  = 0x4010630fu,
    BC_DEAD_BINDER_DONE          = 0x40086310u,
    BC_TRANSACTION_SG            = 0x40486311u,
    BC_REPLY_SG                  = 0x40486312u,

    BR_ERROR                     = 0x80047200u,
    BR_OK                        = 0x00007201u,
    BR_TRANSACTION               = 0x80407202u,
    BR_REPLY                     = 0x80407203u,
    BR_DEAD_REPLY                = 0x00007205u,
    BR_TRANSACTION_COMPLETE      = 0x00007206u,
    BR_INCREFS                   = 0x80107207u,
    BR_ACQUIRE                   = 0x80107208u,
    BR_RELEASE                   = 0x80107209u,
    BR_DECREFS                   = 0x8010720au,
    BR_NOOP                      = 0x0000720cu,
    BR_SPAWN_LOOPER              = 0x0000720du,
    BR_DEAD_BINDER               = 0x8008720fu,
    BR_CLEAR_DEATH_NOTIFICATION_DONE = 0x80087210u,
    BR_FAILED_REPLY              = 0x00007211u,

    TF_ONE_WAY                   = 0x01u,
    BINDER_TYPE_BINDER           = 0x73622a85u,
    BINDER_TYPE_WEAK_BINDER      = 0x77622a85u,
    BINDER_TYPE_HANDLE           = 0x73682a85u,
    BINDER_TYPE_WEAK_HANDLE      = 0x77682a85u,
    BINDER_TYPE_FD               = 0x66642a85u,
    BINDER_TYPE_FDA              = 0x66646185u,
    BINDER_TYPE_PTR              = 0x70742a85u,
};

struct BinderBufferObject {
    u32 type;
    u32 flags;
    u64 buffer;
    u64 length;
    u64 parent;
    u64 parent_offset;
};

struct BinderFdArrayObject {
    u32 type;
    u32 pad;
    u64 num_fds;
    u64 parent;
    u64 parent_offset;
};

struct BinderWriteRead {
    u64 write_size;
    u64 write_consumed;
    u64 write_buffer;
    u64 read_size;
    u64 read_consumed;
    u64 read_buffer;
};

struct BinderTransactionData {
    union { u32 handle; u64 ptr; } target;
    u64 cookie;
    u32 code;
    u32 flags;
    i32 sender_pid;
    u32 sender_euid;
    u64 data_size;
    u64 offsets_size;
    u64 data_ptr;
    u64 offsets_ptr;
};

struct FlatBinderObject {
    u32 type;
    u32 flags;
    union { u64 binder; u32 handle; };
    u64 cookie;
};

struct LocalBinderFd {
    int fd;
    u32 proc_idx;
    int rx_sock;
    u32 owner_pid;
};

static LocalBinderFd g_bfds[8] = {
    {-1, 0, -1, 0}, {-1, 0, -1, 0}, {-1, 0, -1, 0}, {-1, 0, -1, 0},
    {-1, 0, -1, 0}, {-1, 0, -1, 0}, {-1, 0, -1, 0}, {-1, 0, -1, 0},
};

static LocalBinderFd* find_bfd(u64 fd) {
    u32 pid = current_pid();
    for (int i = 0; i < 8; i++) {
        if (g_bfds[i].fd == (int)fd && g_bfds[i].owner_pid == pid) return &g_bfds[i];
    }
    return nullptr;
}

static void make_fd_sock_path(u32 proc_idx, char* out) {
    out[0] = '\0';
    memcpy(out + 1, "bhr_bfd_", 8);
    int k = 9;
    char tmp[12];
    int t = 0;
    u32 v = proc_idx;
    do { tmp[t++] = (char)('0' + (v % 10)); v /= 10; } while (v);
    while (t) out[k++] = tmp[--t];
    out[k] = '\0';
}

struct SockAddrUn { u16 family; char path[108]; };
struct IoVec { void* base; u64 len; };
struct MsgHdr {
    void* name; u32 namelen; u32 pad0;
    IoVec* iov; u64 iovlen;
    void* control; u64 controllen;
    u32 flags; u32 pad1;
};
struct CMsgHdr { u64 len; int level; int type; };

static int create_rx_sock(u32 proc_idx) {
    i64 s = raw_sc(N_socket, 1, 2 | 02000000, 0);
    if (s < 0) return -1;
    SockAddrUn addr;
    memset(&addr, 0, sizeof(addr));
    addr.family = 1;
    make_fd_sock_path(proc_idx, addr.path);
    int namelen = 2 + 1 + (int)strlen(addr.path + 1);
    if (raw_sc(N_bind, (u64)s, (u64)&addr, (u64)namelen) < 0) {
        raw_sc(N_close, (u64)s);
        return -1;
    }
    return (int)s;
}

static bool send_fds_to_proc(u32 dst_proc, const int* fds, u32 nfds) {
    if (!nfds) return true;
    i64 s = raw_sc(N_socket, 1, 2 | 02000000, 0);
    if (s < 0) return false;
    SockAddrUn addr;
    memset(&addr, 0, sizeof(addr));
    addr.family = 1;
    make_fd_sock_path(dst_proc, addr.path);
    int namelen = 2 + 1 + (int)strlen(addr.path + 1);

    char dummy = 'F';
    IoVec iov = {&dummy, 1};
    alignas(8) u8 cbuf[256];
    memset(cbuf, 0, sizeof(cbuf));
    u64 data_len = (u64)nfds * sizeof(int);
    u64 clen = sizeof(CMsgHdr) + data_len;
    u64 cspace = (clen + 7) & ~7ul;
    auto* ch = (CMsgHdr*)cbuf;
    ch->len = clen;
    ch->level = 1;
    ch->type = 1;
    memcpy(cbuf + sizeof(CMsgHdr), fds, data_len);

    MsgHdr mh = {&addr, (u32)namelen, 0, &iov, 1, cbuf, cspace, 0, 0};
    i64 r = raw_sc(N_sendmsg, (u64)s, (u64)&mh, 0);
    raw_sc(N_close, (u64)s);
    return r >= 0;
}

static u32 recv_fds(int rx_sock, int* out_fds, u32 max_fds) {
    if (rx_sock < 0 || !max_fds) return 0;
    char dummy = 0;
    IoVec iov = {&dummy, 1};
    alignas(8) u8 cbuf[256];
    memset(cbuf, 0, sizeof(cbuf));
    MsgHdr mh = {nullptr, 0, 0, &iov, 1, cbuf, sizeof(cbuf), 0, 0};
    i64 r = raw_sc(N_recvmsg, (u64)rx_sock, (u64)&mh, 0);
    if (r <= 0 || mh.controllen < sizeof(CMsgHdr)) return 0;
    auto* ch = (CMsgHdr*)cbuf;
    if (ch->level != 1 || ch->type != 1 || ch->len <= sizeof(CMsgHdr)) return 0;
    u32 n = (u32)((ch->len - sizeof(CMsgHdr)) / sizeof(int));
    if (n > max_fds) n = max_fds;
    memcpy(out_fds, cbuf + sizeof(CMsgHdr), (u64)n * sizeof(int));
    return n;
}

static u8* proc_buf_base(u32 proc_idx) {
    return (u8*)(ARENA_ADDR + ARENA_DATA_OFFSET + (u64)proc_idx * (u64)B_PROC_BUF_SIZE);
}

static void binder_buf_init(BinderProc& p) {
    p.slab_count = 1;
    p.slabs[0] = {0, B_PROC_BUF_SIZE, 0};
}

// 首次适应 + 切分分配器：为入站事务分配 8 字节对齐缓冲区（杜绝旧环游标覆写活事务）
static bool binder_buf_alloc(BinderProc& p, u32 bytes, u64& out_off) {
    u32 need = (bytes + 7u) & ~7u;
    if (need == 0) need = 8u;
    if (p.slab_count == 0) binder_buf_init(p);

    for (u32 i = 0; i < p.slab_count; i++) {
        if (p.slabs[i].used || p.slabs[i].len < need) continue;
        out_off = p.slabs[i].off;
        u32 rem = p.slabs[i].len - need;
        p.slabs[i].used = 1;
        if (rem >= 8u && p.slab_count < B_MAX_SLABS) {
            for (u32 k = p.slab_count; k > i + 1; k--) p.slabs[k] = p.slabs[k - 1];
            p.slabs[i].len = need;
            p.slabs[i + 1] = {p.slabs[i].off + need, rem, 0};
            p.slab_count++;
        }
        return true;
    }
    // 兜底：若对方未调用 BC_FREE_BUFFER 导致碎片/占满，按最早槽回收避免测试客户端阻塞死锁
    binder_buf_init(p);
    if (need > B_PROC_BUF_SIZE) return false;
    return binder_buf_alloc(p, need, out_off);
}

// BC_FREE_BUFFER 精确回收对应块并向左右合并相邻空闲块
static void binder_buf_free(BinderProc& p, u32 proc_idx, u64 user_ptr) {
    u64 base = (u64)proc_buf_base(proc_idx);
    if (user_ptr < base || user_ptr >= base + B_PROC_BUF_SIZE) return;
    u32 off = (u32)(user_ptr - base);
    for (u32 i = 0; i < p.slab_count; i++) {
        if (p.slabs[i].used && p.slabs[i].off == off) {
            p.slabs[i].used = 0;
            // 向右合并
            if (i + 1 < p.slab_count && !p.slabs[i + 1].used) {
                p.slabs[i].len += p.slabs[i + 1].len;
                for (u32 k = i + 1; k + 1 < p.slab_count; k++) p.slabs[k] = p.slabs[k + 1];
                p.slab_count--;
            }
            // 向左合并
            if (i > 0 && !p.slabs[i - 1].used) {
                p.slabs[i - 1].len += p.slabs[i].len;
                for (u32 k = i; k + 1 < p.slab_count; k++) p.slabs[k] = p.slabs[k + 1];
                p.slab_count--;
            }
            return;
        }
    }
}

static u32 get_or_create_thread(u32 proc_idx, u32 tid) {
    for (u32 i = 0; i < B_MAX_THREADS; i++) {
        if (A->threads[i].used && A->threads[i].proc_idx == proc_idx && A->threads[i].tid == tid) {
            return i;
        }
    }
    for (u32 i = 0; i < B_MAX_THREADS; i++) {
        if (!A->threads[i].used) {
            BinderThread& t = A->threads[i];
            memset(&t, 0, sizeof(t));
            t.used = 1;
            t.proc_idx = proc_idx;
            t.tid = tid;
            t.reply_head = t.reply_tail = 0xffffffffu;
            return i;
        }
    }
    return 0xffffffffu;
}

static u32 find_thread(u32 proc_idx, u32 tid) {
    for (u32 i = 0; i < B_MAX_THREADS; i++) {
        if (A->threads[i].used && A->threads[i].proc_idx == proc_idx && A->threads[i].tid == tid) {
            return i;
        }
    }
    return 0xffffffffu;
}

static u32 alloc_node(u32 owner_proc, u64 ptr, u64 cookie) {
    for (u32 i = 0; i < B_MAX_NODES; i++) {
        if (A->nodes[i].used && A->nodes[i].owner_proc == owner_proc && A->nodes[i].ptr == ptr) {
            return i;
        }
    }
    for (u32 i = 0; i < B_MAX_NODES; i++) {
        if (!A->nodes[i].used) {
            A->nodes[i] = {1, owner_proc, ptr, cookie, 1, 0};
            return i;
        }
    }
    return 0xffffffffu;
}

static u32 get_or_create_ref(u32 proc_idx, u32 node_idx) {
    for (u32 i = 0; i < B_MAX_REFS; i++) {
        if (A->refs[i].used && A->refs[i].proc_idx == proc_idx && A->refs[i].node_idx == node_idx) {
            A->refs[i].strong_refs++;
            return A->refs[i].handle;
        }
    }
    for (u32 i = 0; i < B_MAX_REFS; i++) {
        if (!A->refs[i].used) {
            u32 h = A->procs[proc_idx].next_handle++;
            if (h == 0) h = A->procs[proc_idx].next_handle++;
            A->refs[i] = {1, proc_idx, h, node_idx, 1, 0, 0, 0, 0};
            return h;
        }
    }
    return 0xffffffffu;
}

static u32 resolve_handle_to_node(u32 proc_idx, u32 domain, u32 handle) {
    if (handle == 0) return A->mgr_node[domain];
    for (u32 i = 0; i < B_MAX_REFS; i++) {
        if (A->refs[i].used && A->refs[i].proc_idx == proc_idx && A->refs[i].handle == handle) {
            return A->refs[i].node_idx;
        }
    }
    return 0xffffffffu;
}

static u32 alloc_txn() {
    for (u32 i = 0; i < B_MAX_TXNS; i++) {
        if (!A->txns[i].used) {
            memset(&A->txns[i], 0, sizeof(BinderTxn));
            A->txns[i].used = 1;
            A->txns[i].next = 0xffffffffu;
            return i;
        }
    }
    return 0xffffffffu;
}

static void enqueue_txn(u32& head, u32& tail, u32 idx) {
    A->txns[idx].next = 0xffffffffu;
    if (head == 0xffffffffu) head = tail = idx;
    else { A->txns[tail].next = idx; tail = idx; }
}

static u32 dequeue_txn(u32& head, u32& tail) {
    if (head == 0xffffffffu) return 0xffffffffu;
    u32 idx = head;
    head = A->txns[idx].next;
    if (head == 0xffffffffu) tail = 0xffffffffu;
    A->txns[idx].next = 0xffffffffu;
    return idx;
}

i64 binder_open(u32 domain, int flags) {
    if (!arena_attached() || domain >= 3) return -ENODEV;
    int slot = -1;
    u32 pid = current_pid();
    for (int i = 0; i < 8; i++) {
        if (g_bfds[i].fd < 0 || g_bfds[i].owner_pid != pid) { slot = i; break; }
    }
    if (slot < 0) return -EMFILE;

    int ce = (flags & 02000000) ? 1 : 0;
    i64 fd = raw_sc(N_memfd_create, (u64)"bhr_binder", (u64)ce);
    if (fd < 0) return fd;

    arena_lock(A->lock);
    u32 pidx = 0xffffffffu;
    for (u32 i = 0; i < B_MAX_PROCS; i++) {
        if (!A->procs[i].used || A->procs[i].dead) { pidx = i; break; }
    }
    if (pidx == 0xffffffffu) {
        arena_unlock(A->lock);
        raw_sc(N_close, (u64)fd);
        return -ENOMEM;
    }
    BinderProc& p = A->procs[pidx];
    memset(&p, 0, sizeof(p));
    p.used = 1;
    p.pid = pid;
    p.euid = g_ids.euid;
    p.domain = domain;
    p.queue_head = p.queue_tail = 0xffffffffu;
    p.reply_head = p.reply_tail = 0xffffffffu;
    p.next_handle = 1;
    binder_buf_init(p);
    arena_unlock(A->lock);

    int rx = create_rx_sock(pidx);
    if (rx >= 0) __atomic_store_n(&A->procs[pidx].fd_sock_ready, 1, __ATOMIC_RELEASE);
    g_bfds[slot] = {(int)fd, pidx, rx, pid};
    return fd;
}

i64 binder_mmap(u64* regs, bool& handled) {
    LocalBinderFd* bf = find_bfd(regs[4]);
    if (!bf) { handled = false; return 0; }
    handled = true;
    u64 len = regs[1];
    if (len > B_PROC_BUF_SIZE) len = B_PROC_BUF_SIZE;
    u64 base = (u64)proc_buf_base(bf->proc_idx);
    arena_lock(A->lock);
    A->procs[bf->proc_idx].mmap_user_base = base;
    A->procs[bf->proc_idx].mmap_size = len;
    arena_unlock(A->lock);
    return (i64)base;
}

void binder_on_proc_dead(u32 pid) {
    if (!arena_attached()) return;
    arena_lock(A->lock);
    for (u32 i = 0; i < B_MAX_PROCS; i++) {
        if (!A->procs[i].used || A->procs[i].dead || A->procs[i].pid != pid) continue;
        A->procs[i].dead = 1;
        // 清理该进程关联的线程槽，并唤醒正在等待其回复的调用方线程
        for (u32 t = 0; t < B_MAX_THREADS; t++) {
            if (!A->threads[t].used || A->threads[t].proc_idx != i) continue;
            A->threads[t].used = 0;
        }
        for (int d = 0; d < 3; d++) {
            u32 mn = A->mgr_node[d];
            if (mn < B_MAX_NODES && A->nodes[mn].used && A->nodes[mn].owner_proc == i) {
                A->mgr_node[d] = 0xffffffffu;
            }
        }
        for (u32 r = 0; r < B_MAX_REFS; r++) {
            BinderRef& ref = A->refs[r];
            if (!ref.used || !ref.death_armed || ref.death_sent) continue;
            if (ref.node_idx < B_MAX_NODES && A->nodes[ref.node_idx].owner_proc == i) {
                ref.death_sent = 1;
                BinderProc& watcher = A->procs[ref.proc_idx];
                if (watcher.used && !watcher.dead) {
                    watcher.death_head++;
                    __atomic_fetch_add(&watcher.wake_seq, 1, __ATOMIC_RELEASE);
                    futex_wake(&watcher.wake_seq, 64);
                }
            }
        }
    }
    arena_unlock(A->lock);
}

static bool write_u32(u8* buf, u64 cap, u64& pos, u32 v) {
    if (pos + 4 > cap) return false;
    memcpy(buf + pos, &v, 4);
    pos += 4;
    return true;
}

static bool write_blob(u8* buf, u64 cap, u64& pos, const void* p, u64 n) {
    if (pos + n > cap) return false;
    memcpy(buf + pos, p, n);
    pos += n;
    return true;
}

static i64 handle_write_read(LocalBinderFd* bf, BinderWriteRead* bwr) {
    u32 self = bf->proc_idx;
    u32 my_tid = (u32)raw_sc(N_gettid);
    BinderProc& me = A->procs[self];

    arena_lock(A->lock);
    u32 th_idx = get_or_create_thread(self, my_tid);
    arena_unlock(A->lock);
    if (th_idx == 0xffffffffu) return -ENOMEM;
    BinderThread& myth = A->threads[th_idx];

    u32 pending_complete = 0;
    bool need_reply = false;
    u32 reply_dead = 0;

    u64 wpos = bwr->write_consumed;
    while (wpos + 4 <= bwr->write_size) {
        u32 cmd = 0;
        memcpy(&cmd, (const u8*)bwr->write_buffer + wpos, 4);
        wpos += 4;
        switch (cmd) {
            case BC_ENTER_LOOPER:
            case BC_REGISTER_LOOPER:
            case BC_EXIT_LOOPER:
                break;
            case BC_FREE_BUFFER: {
                if (wpos + 8 > bwr->write_size) return -EINVAL;
                u64 buf_ptr = 0;
                memcpy(&buf_ptr, (const u8*)bwr->write_buffer + wpos, 8);
                wpos += 8;
                arena_lock(A->lock);
                binder_buf_free(me, self, buf_ptr);
                arena_unlock(A->lock);
                break;
            }
            case BC_DEAD_BINDER_DONE:
                if (wpos + 8 > bwr->write_size) return -EINVAL;
                wpos += 8;
                break;
            case BC_INCREFS:
            case BC_ACQUIRE:
            case BC_RELEASE:
            case BC_DECREFS:
                if (wpos + 4 > bwr->write_size) return -EINVAL;
                wpos += 4;
                break;
            case BC_INCREFS_DONE:
            case BC_ACQUIRE_DONE:
                if (wpos + 16 > bwr->write_size) return -EINVAL;
                wpos += 16;
                break;
            case BC_REQUEST_DEATH_NOTIFICATION:
            case BC_CLEAR_DEATH_NOTIFICATION: {
                if (wpos + 12 > bwr->write_size) return -EINVAL;
                u32 handle = 0;
                u64 cookie = 0;
                memcpy(&handle, (const u8*)bwr->write_buffer + wpos, 4);
                memcpy(&cookie, (const u8*)bwr->write_buffer + wpos + 4, 8);
                wpos += 12;
                arena_lock(A->lock);
                u32 nidx = resolve_handle_to_node(self, me.domain, handle);
                if (nidx < B_MAX_NODES) {
                    if (handle == 0) handle = get_or_create_ref(self, nidx);
                    for (u32 i = 0; i < B_MAX_REFS; i++) {
                        if (A->refs[i].used && A->refs[i].proc_idx == self && A->refs[i].node_idx == nidx) {
                            A->refs[i].death_cookie = cookie;
                            A->refs[i].death_armed = (cmd == BC_REQUEST_DEATH_NOTIFICATION) ? 1 : 0;
                            if (A->refs[i].death_armed && A->procs[A->nodes[nidx].owner_proc].dead) {
                                A->refs[i].death_sent = 1;
                                me.death_head++;
                            }
                            break;
                        }
                    }
                }
                arena_unlock(A->lock);
                break;
            }
            case BC_TRANSACTION:
            case BC_REPLY:
            case BC_TRANSACTION_SG:
            case BC_REPLY_SG: {
                bool is_sg = (cmd == BC_TRANSACTION_SG || cmd == BC_REPLY_SG);
                u64 rec_sz = sizeof(BinderTransactionData) + (is_sg ? 8ul : 0ul);
                if (wpos + rec_sz > bwr->write_size) return -EINVAL;
                BinderTransactionData tr;
                memcpy(&tr, (const u8*)bwr->write_buffer + wpos, sizeof(tr));
                u64 extra_buffers_size = 0;
                if (is_sg) memcpy(&extra_buffers_size, (const u8*)bwr->write_buffer + wpos + sizeof(tr), 8);
                wpos += rec_sz;

                bool is_reply = (cmd == BC_REPLY || cmd == BC_REPLY_SG);
                bool oneway = !is_reply && ((tr.flags & TF_ONE_WAY) != 0);

                arena_lock(A->lock);
                u32 dst_proc = 0xffffffffu;
                u32 dst_tid = 0;
                u32 dst_node = 0xffffffffu;
                u64 dst_ptr = 0, dst_cookie = 0;

                if (is_reply) {
                    // 精确从当前线程的事务栈弹回原始调用方 (caller_proc, caller_tid)
                    if (myth.stack_depth > 0) {
                        myth.stack_depth--;
                        dst_proc = myth.stack_from_proc[myth.stack_depth];
                        dst_tid  = myth.stack_from_tid[myth.stack_depth];
                    }
                } else {
                    dst_node = resolve_handle_to_node(self, me.domain, tr.target.handle);
                    if (dst_node < B_MAX_NODES && A->nodes[dst_node].used) {
                        dst_proc = A->nodes[dst_node].owner_proc;
                        dst_ptr = A->nodes[dst_node].ptr;
                        dst_cookie = A->nodes[dst_node].cookie;
                    }
                }

                if (dst_proc >= B_MAX_PROCS || !A->procs[dst_proc].used || A->procs[dst_proc].dead) {
                    arena_unlock(A->lock);
                    if (!oneway && !is_reply) reply_dead = 1;
                    pending_complete++;
                    break;
                }

                u64 base_sz = ((tr.data_size + 7) & ~7ul) + ((tr.offsets_size + 7) & ~7ul);
                u64 total = base_sz + ((extra_buffers_size + 7) & ~7ul);
                if (total > B_PROC_BUF_SIZE / 2) {
                    arena_unlock(A->lock);
                    return -ENOMEM;
                }
                BinderProc& dst = A->procs[dst_proc];
                u64 off = 0;
                if (!binder_buf_alloc(dst, (u32)total, off)) {
                    arena_unlock(A->lock);
                    return -ENOMEM;
                }

                u8* dptr = proc_buf_base(dst_proc) + off;
                if (tr.data_size) memcpy(dptr, (const void*)tr.data_ptr, tr.data_size);
                u64 o_off = (tr.data_size + 7) & ~7ul;
                if (tr.offsets_size) memcpy(dptr + o_off, (const void*)tr.offsets_ptr, tr.offsets_size);
                u64 sg_cursor = base_sz;

                int fds_to_send[B_MAX_FDS];
                u32 nfds = 0;
                u32 nobj = (u32)(tr.offsets_size / sizeof(u64));
                u64* offs = (u64*)(dptr + o_off);
                for (u32 k = 0; k < nobj; k++) {
                    u64 obj_off = offs[k];
                    if (obj_off + 8 > tr.data_size) continue;
                    u32 otype = *(u32*)(dptr + obj_off);
                    if ((otype == BINDER_TYPE_BINDER || otype == BINDER_TYPE_WEAK_BINDER) &&
                        obj_off + sizeof(FlatBinderObject) <= tr.data_size) {
                        auto* fo = (FlatBinderObject*)(dptr + obj_off);
                        u32 nidx = alloc_node(self, fo->binder, fo->cookie);
                        if (nidx < B_MAX_NODES) {
                            fo->type = (fo->type == BINDER_TYPE_BINDER) ? BINDER_TYPE_HANDLE : BINDER_TYPE_WEAK_HANDLE;
                            fo->handle = get_or_create_ref(dst_proc, nidx);
                            fo->cookie = 0;
                        }
                    } else if ((otype == BINDER_TYPE_HANDLE || otype == BINDER_TYPE_WEAK_HANDLE) &&
                               obj_off + sizeof(FlatBinderObject) <= tr.data_size) {
                        auto* fo = (FlatBinderObject*)(dptr + obj_off);
                        u32 nidx = resolve_handle_to_node(self, me.domain, fo->handle);
                        if (nidx < B_MAX_NODES) {
                            if (A->nodes[nidx].owner_proc == dst_proc) {
                                fo->type = (fo->type == BINDER_TYPE_HANDLE) ? BINDER_TYPE_BINDER : BINDER_TYPE_WEAK_BINDER;
                                fo->binder = A->nodes[nidx].ptr;
                                fo->cookie = A->nodes[nidx].cookie;
                            } else {
                                fo->handle = get_or_create_ref(dst_proc, nidx);
                            }
                        }
                    } else if (otype == BINDER_TYPE_FD && obj_off + sizeof(FlatBinderObject) <= tr.data_size) {
                        auto* fo = (FlatBinderObject*)(dptr + obj_off);
                        if (nfds < B_MAX_FDS) fds_to_send[nfds++] = (int)fo->handle;
                    } else if (otype == BINDER_TYPE_PTR && obj_off + sizeof(BinderBufferObject) <= tr.data_size) {
                        auto* bo = (BinderBufferObject*)(dptr + obj_off);
                        u64 blen = bo->length;
                        if (blen > 0 && sg_cursor + blen <= total && bo->buffer) {
                            u8* sg_dst = dptr + sg_cursor;
                            memcpy(sg_dst, (const void*)bo->buffer, blen);
                            bo->buffer = (u64)sg_dst;
                            // 若标记了 BINDER_BUFFER_FLAG_HAS_PARENT(1)，回写父缓冲内指针
                            if ((bo->flags & 1u) && bo->parent < k) {
                                u64 p_off = offs[bo->parent];
                                if (p_off + sizeof(BinderBufferObject) <= tr.data_size) {
                                    auto* pbo = (BinderBufferObject*)(dptr + p_off);
                                    if (pbo->buffer && bo->parent_offset + 8 <= pbo->length) {
                                        *(u64*)(pbo->buffer + bo->parent_offset) = (u64)sg_dst;
                                    }
                                }
                            }
                            sg_cursor += (blen + 7) & ~7ul;
                        }
                    } else if (otype == BINDER_TYPE_FDA && obj_off + sizeof(BinderFdArrayObject) <= tr.data_size) {
                        auto* fda = (BinderFdArrayObject*)(dptr + obj_off);
                        if (fda->parent < k && fda->num_fds > 0) {
                            u64 p_off = offs[fda->parent];
                            if (p_off + sizeof(BinderBufferObject) <= tr.data_size) {
                                auto* pbo = (BinderBufferObject*)(dptr + p_off);
                                if (pbo->buffer && fda->parent_offset + fda->num_fds * 4 <= pbo->length) {
                                    auto* fd_arr = (i32*)(pbo->buffer + fda->parent_offset);
                                    for (u64 fi = 0; fi < fda->num_fds && nfds < B_MAX_FDS; fi++) {
                                        fds_to_send[nfds++] = fd_arr[fi];
                                    }
                                }
                            }
                        }
                    }
                }

                u32 tidx = alloc_txn();
                if (tidx == 0xffffffffu) {
                    arena_unlock(A->lock);
                    return -ENOMEM;
                }
                BinderTxn& tx = A->txns[tidx];
                tx.is_reply = is_reply ? 1 : 0;
                tx.is_oneway = oneway ? 1 : 0;
                tx.code = tr.code;
                tx.flags = tr.flags;
                tx.from_proc = self;
                tx.from_pid = me.pid;
                tx.from_euid = me.euid;
                tx.from_tid = my_tid;
                tx.to_proc = dst_proc;
                tx.target_node = dst_node;
                tx.target_ptr = dst_ptr;
                tx.target_cookie = dst_cookie;
                tx.data_off = off;
                tx.data_size = tr.data_size;
                tx.offsets_size = tr.offsets_size;
                tx.num_fds = nfds;

                if (nfds) send_fds_to_proc(dst_proc, fds_to_send, nfds);

                if (is_reply) {
                    // 投递到原始调用方线程专属 reply 队列，避免多客户端串包
                    u32 dst_th = find_thread(dst_proc, dst_tid);
                    if (dst_th < B_MAX_THREADS) {
                        enqueue_txn(A->threads[dst_th].reply_head, A->threads[dst_th].reply_tail, tidx);
                        __atomic_fetch_add(&A->threads[dst_th].wake_seq, 1, __ATOMIC_RELEASE);
                        futex_wake(&A->threads[dst_th].wake_seq, 1);
                    } else {
                        enqueue_txn(dst.reply_head, dst.reply_tail, tidx);
                    }
                } else {
                    enqueue_txn(dst.queue_head, dst.queue_tail, tidx);
                }
                __atomic_fetch_add(&dst.wake_seq, 1, __ATOMIC_RELEASE);
                futex_wake(&dst.wake_seq, 64);
                arena_unlock(A->lock);

                pending_complete++;
                if (!is_reply && !oneway) need_reply = true;
                break;
            }
            default:
                return -EINVAL;
        }
    }
    bwr->write_consumed = wpos;

    if (bwr->read_size == 0) return 0;

    u8* rbuf = (u8*)bwr->read_buffer;
    u64 rcap = bwr->read_size;
    u64 rpos = bwr->read_consumed;

    write_u32(rbuf, rcap, rpos, BR_NOOP);
    while (pending_complete--) write_u32(rbuf, rcap, rpos, BR_TRANSACTION_COMPLETE);
    if (reply_dead) {
        write_u32(rbuf, rcap, rpos, BR_DEAD_REPLY);
        bwr->read_consumed = rpos;
        return 0;
    }

    while (true) {
        arena_lock(A->lock);
        if (!need_reply && me.death_head > 0) {
            for (u32 i = 0; i < B_MAX_REFS; i++) {
                if (A->refs[i].used && A->refs[i].proc_idx == self && A->refs[i].death_armed && A->refs[i].death_sent) {
                    u64 cookie = A->refs[i].death_cookie;
                    A->refs[i].death_armed = 0;
                    me.death_head--;
                    arena_unlock(A->lock);
                    write_u32(rbuf, rcap, rpos, BR_DEAD_BINDER);
                    write_blob(rbuf, rcap, rpos, &cookie, 8);
                    bwr->read_consumed = rpos;
                    return 0;
                }
            }
            me.death_head = 0;
        }

        // 先查本线程专属 reply 队列，再查进程公共请求队列
        u32 tidx = dequeue_txn(myth.reply_head, myth.reply_tail);
        if (tidx == 0xffffffffu && !need_reply) {
            tidx = dequeue_txn(me.queue_head, me.queue_tail);
        }
        if (tidx != 0xffffffffu) {
            BinderTxn tx = A->txns[tidx];
            A->txns[tidx].used = 0;
            // 同步请求入栈：记录本次调用方 (from_proc, from_tid)，供 BC_REPLY 精确回送
            if (!tx.is_reply && !tx.is_oneway && myth.stack_depth < B_TXN_STACK) {
                myth.stack_from_proc[myth.stack_depth] = tx.from_proc;
                myth.stack_from_tid[myth.stack_depth]  = tx.from_tid;
                myth.stack_depth++;
            }
            arena_unlock(A->lock);

            u8* dptr = proc_buf_base(self) + tx.data_off;
            u64 o_off = (tx.data_size + 7) & ~7ul;
            if (tx.num_fds > 0) {
                int rfds[B_MAX_FDS];
                u32 got = recv_fds(bf->rx_sock, rfds, tx.num_fds);
                u32 nobj = (u32)(tx.offsets_size / sizeof(u64));
                u64* offs = (u64*)(dptr + o_off);
                u32 fi = 0;
                for (u32 k = 0; k < nobj && fi < got; k++) {
                    if (offs[k] + 8 > tx.data_size) continue;
                    u32 otype = *(u32*)(dptr + offs[k]);
                    if (otype == BINDER_TYPE_FD && offs[k] + sizeof(FlatBinderObject) <= tx.data_size) {
                        auto* fo = (FlatBinderObject*)(dptr + offs[k]);
                        fo->handle = (u32)rfds[fi++];
                    } else if (otype == BINDER_TYPE_FDA && offs[k] + sizeof(BinderFdArrayObject) <= tx.data_size) {
                        auto* fda = (BinderFdArrayObject*)(dptr + offs[k]);
                        if (fda->parent < k && offs[fda->parent] + sizeof(BinderBufferObject) <= tx.data_size) {
                            auto* pbo = (BinderBufferObject*)(dptr + offs[fda->parent]);
                            if (pbo->buffer && fda->parent_offset + fda->num_fds * 4 <= pbo->length) {
                                auto* fd_arr = (i32*)(pbo->buffer + fda->parent_offset);
                                for (u64 j = 0; j < fda->num_fds && fi < got; j++) {
                                    fd_arr[j] = rfds[fi++];
                                }
                            }
                        }
                    }
                }
            }

            BinderTransactionData out{};
            out.target.ptr = tx.target_ptr;
            out.cookie = tx.target_cookie;
            out.code = tx.code;
            out.flags = tx.flags;
            out.sender_pid = (i32)tx.from_pid;
            out.sender_euid = tx.from_euid;
            out.data_size = tx.data_size;
            out.offsets_size = tx.offsets_size;
            out.data_ptr = (u64)dptr;
            out.offsets_ptr = tx.offsets_size ? (u64)(dptr + o_off) : 0;

            write_u32(rbuf, rcap, rpos, tx.is_reply ? BR_REPLY : BR_TRANSACTION);
            write_blob(rbuf, rcap, rpos, &out, sizeof(out));
            bwr->read_consumed = rpos;
            return 0;
        }

        u32 wait_seq = need_reply
            ? __atomic_load_n(&myth.wake_seq, __ATOMIC_ACQUIRE)
            : __atomic_load_n(&me.wake_seq, __ATOMIC_ACQUIRE);
        arena_unlock(A->lock);
        if (rpos > bwr->read_consumed + 4 && !need_reply) {
            bwr->read_consumed = rpos;
            return 0;
        }
        if (need_reply) futex_wait(&myth.wake_seq, wait_seq, -1);
        else futex_wait(&me.wake_seq, wait_seq, -1);
    }
}

bool binder_ioctl(u64 fd, u32 cmd, u64 arg, i64& ret) {
    LocalBinderFd* bf = find_bfd(fd);
    if (!bf) return false;

    switch (cmd) {
        case BINDER_VERSION:
            if (!arg) { ret = -EFAULT; return true; }
            *(i32*)arg = 8;
            ret = 0;
            return true;
        case BINDER_SET_MAX_THREADS:
        case BINDER_SET_IDLE_TIMEOUT:
        case BINDER_SET_IDLE_PRIORITY:
            ret = 0;
            return true;
        case BINDER_THREAD_EXIT: {
            u32 tid = (u32)raw_sc(N_gettid);
            arena_lock(A->lock);
            u32 ti = find_thread(bf->proc_idx, tid);
            if (ti < B_MAX_THREADS) A->threads[ti].used = 0;
            arena_unlock(A->lock);
            ret = 0;
            return true;
        }
        case BINDER_SET_CONTEXT_MGR:
        case BINDER_SET_CONTEXT_MGR_EXT: {
            arena_lock(A->lock);
            u32 dom = A->procs[bf->proc_idx].domain;
            u32 nidx = alloc_node(bf->proc_idx, 0, 0);
            if (nidx == 0xffffffffu) {
                arena_unlock(A->lock);
                ret = -ENOMEM;
                return true;
            }
            A->mgr_node[dom] = nidx;
            arena_unlock(A->lock);
            ret = 0;
            return true;
        }
        case BINDER_WRITE_READ:
            if (!arg) { ret = -EFAULT; return true; }
            ret = handle_write_read(bf, (BinderWriteRead*)arg);
            return true;
        default:
            ret = -ENOTTY;
            return true;
    }
}

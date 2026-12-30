// M1 双进程用户态 Binder IPC 集成测试：验证 ContextManager 注册、同步事务/回复、BINDER_TYPE_FD 跨进程传 fd 与死亡通知。
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

enum {
    BINDER_WRITE_READ             = 0xc0306201u,
    BINDER_SET_CONTEXT_MGR        = 0x40046207u,
    BINDER_VERSION                = 0xc0046209u,
    BC_TRANSACTION                = 0x40406300u,
    BC_REPLY                      = 0x40406301u,
    BC_ENTER_LOOPER               = 0x0000630cu,
    BC_REQUEST_DEATH_NOTIFICATION = 0x4010630eu,
    BR_TRANSACTION                = 0x80407202u,
    BR_REPLY                      = 0x80407203u,
    BR_TRANSACTION_COMPLETE       = 0x00007206u,
    BR_NOOP                       = 0x0000720cu,
    BR_DEAD_BINDER                = 0x8008720fu,
    BINDER_TYPE_FD                = 0x66642a85u,
};

struct binder_write_read {
    uint64_t write_size, write_consumed, write_buffer;
    uint64_t read_size, read_consumed, read_buffer;
};

struct binder_transaction_data {
    union { uint32_t handle; uint64_t ptr; } target;
    uint64_t cookie;
    uint32_t code, flags;
    int32_t sender_pid;
    uint32_t sender_euid;
    uint64_t data_size, offsets_size, data_ptr, offsets_ptr;
};

struct flat_binder_object {
    uint32_t type, flags;
    union { uint64_t binder; uint32_t handle; };
    uint64_t cookie;
};

#define CHECK(c, m) do { if (!(c)) { fprintf(stderr, "BINDER FAIL: %s (errno=%d)\n", m, errno); return 1; } } while (0)

static int run_server(void) {
    int fd = open("/dev/binder", O_RDWR);
    CHECK(fd >= 0, "server open /dev/binder");
    int ver = 0;
    CHECK(ioctl(fd, BINDER_VERSION, &ver) == 0 && ver == 8, "server BINDER_VERSION == 8");
    void* mapped = mmap(NULL, 131072, PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK(mapped != MAP_FAILED, "server mmap binder");
    CHECK(ioctl(fd, BINDER_SET_CONTEXT_MGR, 0) == 0, "server BINDER_SET_CONTEXT_MGR");

    uint32_t wcmd = BC_ENTER_LOOPER;
    uint8_t rbuf[512];
    struct binder_write_read bwr = { sizeof(wcmd), 0, (uint64_t)&wcmd, sizeof(rbuf), 0, (uint64_t)rbuf };
    // 写入 ready 标记通知客户端发起调用
    int rf = open("/tmp_binder_ready", O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (rf >= 0) close(rf);

    CHECK(ioctl(fd, BINDER_WRITE_READ, &bwr) == 0, "server wait txn");
    uint64_t p = 0;
    int got_txn = 0;
    while (p + 4 <= bwr.read_consumed) {
        uint32_t cmd = *(uint32_t*)(rbuf + p);
        p += 4;
        if (cmd == BR_NOOP || cmd == BR_TRANSACTION_COMPLETE) continue;
        if (cmd == BR_TRANSACTION) {
            struct binder_transaction_data tr;
            memcpy(&tr, rbuf + p, sizeof(tr));
            p += sizeof(tr);
            CHECK(tr.code == 0x1001, "server tr.code == 0x1001");
            const uint8_t* payload = (const uint8_t*)tr.data_ptr;
            CHECK(strncmp((const char*)payload, "ping-from-client", 16) == 0, "server payload match");
            // 验证经 SCM_RIGHTS 跨进程传递过来的 BINDER_TYPE_FD
            CHECK(tr.offsets_size == sizeof(uint64_t), "server has 1 binder object");
            uint64_t obj_off = *(uint64_t*)tr.offsets_ptr;
            struct flat_binder_object* fo = (struct flat_binder_object*)(payload + obj_off);
            CHECK(fo->type == BINDER_TYPE_FD, "server object is BINDER_TYPE_FD");
            int passed_fd = (int)fo->handle;
            char fbuf[32] = {0};
            lseek(passed_fd, 0, SEEK_SET);
            CHECK(read(passed_fd, fbuf, sizeof(fbuf) - 1) == 14 && strcmp(fbuf, "fd-payload-ok!") == 0,
                  "server read passed fd content");
            close(passed_fd);
            printf("[binder:server] received txn '%.*s' + passed fd '%s' from pid %d\n",
                   16, (const char*)payload, fbuf, tr.sender_pid);

            // 回复客户端
            const char* reply_str = "pong-from-server";
            uint8_t wreply[4 + sizeof(struct binder_transaction_data)];
            *(uint32_t*)wreply = BC_REPLY;
            struct binder_transaction_data rep = {0};
            rep.code = 0;
            rep.data_size = strlen(reply_str) + 1;
            rep.data_ptr = (uint64_t)reply_str;
            memcpy(wreply + 4, &rep, sizeof(rep));
            struct binder_write_read rbwr = { sizeof(wreply), 0, (uint64_t)wreply, 0, 0, 0 };
            CHECK(ioctl(fd, BINDER_WRITE_READ, &rbwr) == 0, "server send BC_REPLY");
            got_txn = 1;
            break;
        }
    }
    CHECK(got_txn, "server handled transaction");
    // 等待片刻确保客户端收到回复并注册好死亡通知，随后主动退出触发 BR_DEAD_BINDER
    usleep(150000);
    printf("[binder:server] exiting cleanly to trigger death notification\n");
    return 0;
}

static int run_client(void) {
    // 等待 server 注册就绪
    for (int i = 0; i < 100 && access("/tmp_binder_ready", F_OK) != 0; i++) usleep(20000);
    CHECK(access("/tmp_binder_ready", F_OK) == 0, "server ready file");

    int fd = open("/dev/binder", O_RDWR);
    CHECK(fd >= 0, "client open /dev/binder");
    void* mapped = mmap(NULL, 131072, PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK(mapped != MAP_FAILED, "client mmap binder");

    // 准备一个 memfd 通过 BINDER_TYPE_FD 跨进程发给服务端
    int mfd = (int)syscall(SYS_memfd_create, "binder_test_fd", 0);
    CHECK(mfd >= 0, "client memfd_create");
    CHECK(write(mfd, "fd-payload-ok!", 14) == 14, "client write memfd");

    struct {
        char text[24];
        struct flat_binder_object fbo;
    } msg = {0};
    strcpy(msg.text, "ping-from-client");
    msg.fbo.type = BINDER_TYPE_FD;
    msg.fbo.handle = (uint32_t)mfd;
    uint64_t offsets[1] = { __builtin_offsetof(typeof(msg), fbo) };

    uint8_t wbuf[4 + sizeof(struct binder_transaction_data)];
    *(uint32_t*)wbuf = BC_TRANSACTION;
    struct binder_transaction_data tr = {0};
    tr.target.handle = 0; // Context Manager
    tr.code = 0x1001;
    tr.data_size = sizeof(msg);
    tr.offsets_size = sizeof(offsets);
    tr.data_ptr = (uint64_t)&msg;
    tr.offsets_ptr = (uint64_t)offsets;
    memcpy(wbuf + 4, &tr, sizeof(tr));

    uint8_t rbuf[512];
    struct binder_write_read bwr = { sizeof(wbuf), 0, (uint64_t)wbuf, sizeof(rbuf), 0, (uint64_t)rbuf };
    CHECK(ioctl(fd, BINDER_WRITE_READ, &bwr) == 0, "client sync BC_TRANSACTION");
    close(mfd);

    int got_reply = 0;
    uint64_t p = 0;
    while (p + 4 <= bwr.read_consumed) {
        uint32_t cmd = *(uint32_t*)(rbuf + p);
        p += 4;
        if (cmd == BR_NOOP || cmd == BR_TRANSACTION_COMPLETE) continue;
        if (cmd == BR_REPLY) {
            struct binder_transaction_data rep;
            memcpy(&rep, rbuf + p, sizeof(rep));
            p += sizeof(rep);
            CHECK(strcmp((const char*)rep.data_ptr, "pong-from-server") == 0, "client reply match");
            printf("[binder:client] received reply '%s'\n", (const char*)rep.data_ptr);
            got_reply = 1;
        }
    }
    CHECK(got_reply, "client got BR_REPLY");

    // 注册 handle 0 的死亡通知并等待 server 退出触发 BR_DEAD_BINDER
    uint8_t dbuf[16];
    uint32_t dcmd = BC_REQUEST_DEATH_NOTIFICATION;
    uint32_t dhandle = 0;
    uint64_t dcookie = 0xdeadbeef12345678ULL;
    memcpy(dbuf, &dcmd, 4);
    memcpy(dbuf + 4, &dhandle, 4);
    memcpy(dbuf + 8, &dcookie, 8);
    struct binder_write_read dbwr = { sizeof(dbuf), 0, (uint64_t)dbuf, sizeof(rbuf), 0, (uint64_t)rbuf };
    CHECK(ioctl(fd, BINDER_WRITE_READ, &dbwr) == 0, "client wait BR_DEAD_BINDER");

    int got_death = 0;
    p = 0;
    while (p + 4 <= dbwr.read_consumed) {
        uint32_t cmd = *(uint32_t*)(rbuf + p);
        p += 4;
        if (cmd == BR_NOOP) continue;
        if (cmd == BR_DEAD_BINDER) {
            uint64_t c = 0;
            memcpy(&c, rbuf + p, 8);
            p += 8;
            CHECK(c == dcookie, "death notification cookie match");
            printf("[binder:client] received BR_DEAD_BINDER cookie=0x%llx OK\n", (unsigned long long)c);
            got_death = 1;
        }
    }
    CHECK(got_death, "client got BR_DEAD_BINDER");
    printf("[binder:client] ALL BINDER CHECKS PASSED\n");
    return 0;
}

static int run_multi_server(int expected_calls) {
    int fd = open("/dev/binder", O_RDWR);
    CHECK(fd >= 0, "multi-server open /dev/binder");
    CHECK(mmap(NULL, 131072, PROT_READ, MAP_PRIVATE, fd, 0) != MAP_FAILED, "multi-server mmap");
    CHECK(ioctl(fd, BINDER_SET_CONTEXT_MGR, 0) == 0, "multi-server set mgr");

    uint32_t enter = BC_ENTER_LOOPER;
    struct binder_write_read ebwr = { sizeof(enter), 0, (uint64_t)&enter, 0, 0, 0 };
    CHECK(ioctl(fd, BINDER_WRITE_READ, &ebwr) == 0, "multi-server enter looper");

    int rf = open("/tmp_multi_ready", O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (rf >= 0) close(rf);

    int served = 0;
    uint8_t rbuf[512];
    while (served < expected_calls) {
        struct binder_write_read bwr = { 0, 0, 0, sizeof(rbuf), 0, (uint64_t)rbuf };
        CHECK(ioctl(fd, BINDER_WRITE_READ, &bwr) == 0, "multi-server read");
        uint64_t p = 0;
        while (p + 4 <= bwr.read_consumed) {
            uint32_t cmd = *(uint32_t*)(rbuf + p);
            p += 4;
            if (cmd == BR_NOOP || cmd == BR_TRANSACTION_COMPLETE) continue;
            if (cmd == BR_TRANSACTION) {
                struct binder_transaction_data tr;
                memcpy(&tr, rbuf + p, sizeof(tr));
                p += sizeof(tr);
                char reply[64];
                snprintf(reply, sizeof(reply), "echo:%.*s", (int)tr.data_size, (const char*)tr.data_ptr);
                uint8_t wreply[4 + sizeof(struct binder_transaction_data)];
                *(uint32_t*)wreply = BC_REPLY;
                struct binder_transaction_data rep = {0};
                rep.data_size = strlen(reply) + 1;
                rep.data_ptr = (uint64_t)reply;
                memcpy(wreply + 4, &rep, sizeof(rep));
                struct binder_write_read rbwr = { sizeof(wreply), 0, (uint64_t)wreply, 0, 0, 0 };
                CHECK(ioctl(fd, BINDER_WRITE_READ, &rbwr) == 0, "multi-server reply");
                served++;
            }
        }
    }
    printf("[binder:multi-server] served %d concurrent RPCs cleanly\n", served);
    return 0;
}

static int run_multi_client(const char* cid, int rounds) {
    for (int i = 0; i < 100 && access("/tmp_multi_ready", F_OK) != 0; i++) usleep(20000);
    CHECK(access("/tmp_multi_ready", F_OK) == 0, "multi-client ready");
    int fd = open("/dev/binder", O_RDWR);
    CHECK(fd >= 0, "multi-client open");
    CHECK(mmap(NULL, 131072, PROT_READ, MAP_PRIVATE, fd, 0) != MAP_FAILED, "multi-client mmap");

    for (int r = 0; r < rounds; r++) {
        char req[32], want[64];
        snprintf(req, sizeof(req), "%s#%d", cid, r);
        snprintf(want, sizeof(want), "echo:%s", req);

        uint8_t wbuf[4 + sizeof(struct binder_transaction_data)];
        *(uint32_t*)wbuf = BC_TRANSACTION;
        struct binder_transaction_data tr = {0};
        tr.target.handle = 0;
        tr.code = 0x2000 + (uint32_t)r;
        tr.data_size = strlen(req) + 1;
        tr.data_ptr = (uint64_t)req;
        memcpy(wbuf + 4, &tr, sizeof(tr));

        uint8_t rbuf[512];
        struct binder_write_read bwr = { sizeof(wbuf), 0, (uint64_t)wbuf, sizeof(rbuf), 0, (uint64_t)rbuf };
        CHECK(ioctl(fd, BINDER_WRITE_READ, &bwr) == 0, "multi-client rpc");

        int ok = 0;
        uint64_t p = 0;
        while (p + 4 <= bwr.read_consumed) {
            uint32_t cmd = *(uint32_t*)(rbuf + p);
            p += 4;
            if (cmd == BR_NOOP || cmd == BR_TRANSACTION_COMPLETE) continue;
            if (cmd == BR_REPLY) {
                struct binder_transaction_data rep;
                memcpy(&rep, rbuf + p, sizeof(rep));
                p += sizeof(rep);
                CHECK(strcmp((const char*)rep.data_ptr, want) == 0, "multi-client exact echo match (no crosstalk)");
                ok = 1;
            }
        }
        CHECK(ok, "multi-client got reply");
    }
    printf("[binder:multi-client:%s] %d/5 exact replies OK\n", cid, rounds);
    return 0;
}

int main(int argc, char** argv) {
    if (argc >= 2 && strcmp(argv[1], "server") == 0) return run_server();
    if (argc >= 2 && strcmp(argv[1], "client") == 0) return run_client();
    if (argc >= 3 && strcmp(argv[1], "mserver") == 0) return run_multi_server(atoi(argv[2]));
    if (argc >= 4 && strcmp(argv[1], "mclient") == 0) return run_multi_client(argv[2], atoi(argv[3]));
    fprintf(stderr, "usage: %s server|client|mserver <n>|mclient <id> <rounds>\n", argv[0]);
    return 2;
}

// M1 集成测试程序：在 bhr 沙箱内作为普通非 root UID 进程运行，验证 ELF/musl 改写、seccomp 兜底、虚拟挂载、设备与 execve 重入。
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(cond, msg) do { \
    if (!(cond)) { fprintf(stderr, "FAIL: %s (errno=%d)\n", msg, errno); return 1; } \
} while (0)

static long inline_getuid(void) {
    register long x8 asm("x8") = 174; // SYS_getuid on aarch64
    register long x0 asm("x0");
    asm volatile("svc #0" : "=r"(x0) : "r"(x8) : "memory");
    return x0;
}

int main(int argc, char** argv) {
    if (argc >= 2 && strcmp(argv[1], "--child") == 0) {
        char exe[256] = {0};
        ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
        CHECK(n > 0 && strcmp(exe, "/bin/m1_guest") == 0, "child /proc/self/exe");
        CHECK(getuid() == 0, "child virtual uid == 0");
        printf("[m1_guest:child] execve re-entry OK (exe=%s, uid=%u)\n", exe, getuid());
        return 42;
    }

    // 1. 虚拟凭据（快路径 patched musl + 慢路径内联 svc #0 seccomp SIGSYS）
    CHECK(getuid() == 0, "initial virtual uid == 0");
    CHECK(setuid(2000) == 0, "virtual setuid(2000)");
    CHECK(getuid() == 2000, "patched musl getuid() == 2000");
    CHECK(inline_getuid() == 2000, "seccomp SIGSYS fallback inline getuid() == 2000");
    CHECK(setuid(0) == 0, "restore virtual uid == 0");
    printf("[m1_guest] fast-path + seccomp fallback credentials OK\n");

    // 2. /proc/self/cmdline 与 /proc/self/exe 去前缀验证
    char cmd[256] = {0};
    int cfd = open("/proc/self/cmdline", O_RDONLY);
    CHECK(cfd >= 0, "open /proc/self/cmdline");
    ssize_t cn = read(cfd, cmd, sizeof(cmd) - 1);
    close(cfd);
    CHECK(cn > 0 && strcmp(cmd, "/bin/m1_guest") == 0, "cmdline hides bhr wrapper");

    char exe[256] = {0};
    ssize_t en = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    CHECK(en > 0 && strcmp(exe, "/bin/m1_guest") == 0, "/proc/self/exe == /bin/m1_guest");
    printf("[m1_guest] /proc/self/cmdline & /proc/self/exe OK\n");

    // 3. 沙箱路径与用户态 MS_BIND 虚拟挂载（无 CAP_SYS_ADMIN！）
    char cwd[128] = {0};
    CHECK(getcwd(cwd, sizeof(cwd)) != NULL && strcmp(cwd, "/") == 0, "getcwd == /");
    mkdir("/real_data", 0755);
    mkdir("/mnt", 0755);
    mkdir("/mnt/alias", 0755);
    int wfd = open("/real_data/hello.txt", O_CREAT | O_WRONLY | O_TRUNC, 0644);
    CHECK(wfd >= 0, "create /real_data/hello.txt");
    CHECK(write(wfd, "sandbox-mount-ok", 16) == 16, "write hello.txt");
    close(wfd);

    CHECK(mount("/real_data", "/mnt/alias", NULL, MS_BIND, NULL) == 0, "virtual MS_BIND mount");
    int rfd = open("/mnt/alias/hello.txt", O_RDONLY);
    CHECK(rfd >= 0, "open via virtual mount /mnt/alias/hello.txt");
    char rbuf[32] = {0};
    CHECK(read(rfd, rbuf, sizeof(rbuf) - 1) == 16 && strcmp(rbuf, "sandbox-mount-ok") == 0, "read via virtual mount");
    close(rfd);
    printf("[m1_guest] virtual sandbox & MS_BIND mount OK\n");

    // 4. 虚拟设备：/dev/ashmem 与 /sys/fs/selinux/enforce
    int afd = open("/dev/ashmem", O_RDWR);
    CHECK(afd >= 0, "open /dev/ashmem");
    CHECK(ioctl(afd, 0x40087703 /* ASHMEM_SET_SIZE */, (unsigned long)4096) == 0, "ASHMEM_SET_SIZE");
    CHECK(ioctl(afd, 0x00007704 /* ASHMEM_GET_SIZE */, 0) == 4096, "ASHMEM_GET_SIZE");
    char* am = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, afd, 0);
    CHECK(am != MAP_FAILED, "mmap ashmem");
    strcpy(am, "ashmem-works");
    CHECK(strcmp(am, "ashmem-works") == 0, "ashmem rw");
    munmap(am, 4096);
    close(afd);

    int sfd = open("/sys/fs/selinux/enforce", O_RDONLY);
    CHECK(sfd >= 0, "open /sys/fs/selinux/enforce");
    char sb[8] = {0};
    CHECK(read(sfd, sb, sizeof(sb) - 1) == 1 && sb[0] == '0', "selinux enforce == 0");
    close(sfd);

    // 4b. 虚拟触摸屏 /dev/input/event0 EVIOCGNAME + EVIOCGABS 分辨率 ioctl 验证
    int ifd = open("/dev/input/event0", O_RDWR | O_NONBLOCK);
    CHECK(ifd >= 0, "open /dev/input/event0");
    char iname[64] = {0};
    CHECK(ioctl(ifd, 0x80404506 /* EVIOCGNAME(64) */, iname) > 0 && strcmp(iname, "bhr touch screen") == 0,
          "EVIOCGNAME == bhr touch screen");
    uint32_t abs_x[6] = {0}, abs_y[6] = {0};
    CHECK(ioctl(ifd, 0x80184575 /* EVIOCGABS(ABS_MT_POSITION_X=0x35) */, abs_x) > 0 && abs_x[2] == 1079,
          "EVIOCGABS X max == 1079");
    CHECK(ioctl(ifd, 0x80184576 /* EVIOCGABS(ABS_MT_POSITION_Y=0x36) */, abs_y) > 0 && abs_y[2] == 2399,
          "EVIOCGABS Y max == 2399");
    close(ifd);

    // 4c. 虚拟 /dev/kmsg 与 appspawn 的 unshare(CLONE_NEWNS)/chroot("/") 沙箱化验证
    int kfd = open("/dev/kmsg", O_RDWR);
    CHECK(kfd >= 0, "open /dev/kmsg");
    const char* kline = "[init] bootevent.boot.completed=true\n";
    CHECK(write(kfd, kline, strlen(kline)) == (ssize_t)strlen(kline), "write /dev/kmsg");
    close(kfd);
    CHECK(syscall(97 /* SYS_unshare */, 0x20000 /* CLONE_NEWNS */) == 0, "virtual unshare(CLONE_NEWNS)");
    CHECK(chroot("/") == 0, "virtual chroot('/')");

    // 4d. AF_UNIX SO_PEERCRED 虚拟凭据重写验证（即使内核真实 UID=65534，服务端也必须看到虚拟 uid=1000）
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair AF_UNIX");
    CHECK(setuid(1000) == 0 && setgid(1000) == 0, "virtual setuid/setgid 1000");
    struct ucred cred = {0, 99999, 99999};
    socklen_t clen = sizeof(cred);
    CHECK(getsockopt(sv[0], SOL_SOCKET, SO_PEERCRED, &cred, &clen) == 0, "getsockopt SO_PEERCRED");
    CHECK(cred.uid == 1000 && cred.gid == 1000, "SO_PEERCRED virtual uid/gid == 1000");

    // 4e. /proc/self/status 虚拟 Uid/Gid 改写与 recvmsg SCM_CREDENTIALS 改写验证
    int stfd = open("/proc/self/status", O_RDONLY);
    CHECK(stfd >= 0, "open /proc/self/status");
    char stbuf[2048] = {0};
    ssize_t stn = read(stfd, stbuf, sizeof(stbuf) - 1);
    close(stfd);
    CHECK(stn > 0 && strstr(stbuf, "Uid:\t1000\t1000\t1000\t1000\n") != NULL, "/proc/self/status virtual Uid==1000");

    int one = 1;
    CHECK(setsockopt(sv[0], SOL_SOCKET, SO_PASSCRED, &one, sizeof(one)) == 0, "SO_PASSCRED");
    char ping = 'P', pong = 0;
    CHECK(send(sv[1], &ping, 1, 0) == 1, "send for SCM_CREDENTIALS");
    struct iovec iov = {&pong, 1};
    char cbuf[64] = {0};
    struct msghdr mh = {0};
    mh.msg_iov = &iov; mh.msg_iovlen = 1;
    mh.msg_control = cbuf; mh.msg_controllen = sizeof(cbuf);
    CHECK(recvmsg(sv[0], &mh, 0) == 1, "recvmsg SCM_CREDENTIALS");
    struct cmsghdr* cm = CMSG_FIRSTHDR(&mh);
    CHECK(cm && cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_CREDENTIALS, "got SCM_CREDENTIALS");
    struct ucred* rcr = (struct ucred*)CMSG_DATA(cm);
    CHECK(rcr->uid == 1000 && rcr->gid == 1000, "SCM_CREDENTIALS virtual uid/gid == 1000");

    CHECK(setuid(0) == 0 && setgid(0) == 0, "restore uid/gid 0");
    close(sv[0]);
    close(sv[1]);

    // 4f. 超长路径 AF_UNIX SOCK_DGRAM (模拟鸿蒙 /dev/unix/socket/hilogInput) bind + stat marker + sendto/recv 验证
    int ds = socket(AF_UNIX, SOCK_DGRAM, 0);
    int dc = socket(AF_UNIX, SOCK_DGRAM, 0);
    CHECK(ds >= 0 && dc >= 0, "socket AF_UNIX DGRAM");
    struct sockaddr_un uaddr = {0};
    uaddr.sun_family = AF_UNIX;
    const char* long_sock = "/dev/unix/socket/very_long_harmonyos_service_socket_name_exceeding_ninety_five_characters_hilogInput";
    strncpy(uaddr.sun_path, long_sock, sizeof(uaddr.sun_path) - 1);
    socklen_t ulen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(uaddr.sun_path) + 1);
    CHECK(bind(ds, (struct sockaddr*)&uaddr, ulen) == 0, "bind long AF_UNIX socket");
    struct stat ust;
    CHECK(stat(long_sock, &ust) == 0, "stat marker created for init wait");
    const char* dmsg = "hilog-dgram-ok";
    CHECK(sendto(dc, dmsg, strlen(dmsg), 0, (struct sockaddr*)&uaddr, ulen) == (ssize_t)strlen(dmsg), "sendto long AF_UNIX");
    char drx[32] = {0};
    CHECK(recv(ds, drx, sizeof(drx) - 1, 0) == (ssize_t)strlen(dmsg) && strcmp(drx, dmsg) == 0, "recv long AF_UNIX dgram");
    close(ds);
    close(dc);

    printf("[m1_guest] ashmem, selinux, input, kmsg, appspawn, SO_PEERCRED, /proc/status, SCM_CREDENTIALS & long AF_UNIX OK\n");

    // 5. execve 重入验证
    pid_t pid = fork();
    CHECK(pid >= 0, "fork");
    if (pid == 0) {
        char* child_av[] = {"/bin/m1_guest", "--child", NULL};
        char* child_ev[] = {NULL};
        execve("/bin/m1_guest", child_av, child_ev);
        _exit(99);
    }
    int st = 0;
    CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 42, "child exited 42");
    printf("[m1_guest] ALL CHECKS PASSED\n");
    return 0;
}

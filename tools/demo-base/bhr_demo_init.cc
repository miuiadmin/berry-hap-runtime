// 开源极简演示底座 /system/bin/init：验证 bhr 1<root> 启动、虚拟 uid=0 与常驻守护。
#include <signal.h>
#include <stdio.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;
static void on_term(int) { g_stop = 1; }

int main() {
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    fprintf(stderr, "[bhr-demo-init] running inside bhr sandbox pid=%d uid=%u\n", getpid(), getuid());
    while (!g_stop) usleep(200000);
    return 0;
}

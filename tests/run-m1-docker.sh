#!/usr/bin/env bash
# 在原生 arm64 Linux Docker 容器中以非特权 UID (nobody=65534) 运行 M1 全量集成测试：
#   1) 改写真实 Alpine aarch64 ld-musl-aarch64.so.1 -> .stubs 快路径
#   2) 测试 ELF 加载、fast-path + seccomp SIGSYS 凭据、虚拟挂载、/dev/ashmem、SELinux、execve 重入
#   3) 测试跨进程 SHM Binder IPC + SCM_RIGHTS FD 传递 + 进程死亡通知 (BR_DEAD_BINDER)
set -euo pipefail
cd "$(dirname "$0")/.."

bash runtime/build.sh
ENTRY_ADDR="$(tr -d '\r\n' < build/bhr.entry)"

docker run --rm --platform linux/arm64 \
  -v "$(pwd):/work:ro" \
  -e "ENTRY_ADDR=$ENTRY_ADDR" \
  alpine:3.21 sh -eu -c '
    apk add --no-cache clang python3 su-exec > /dev/null
    mkdir -p /sandbox/root/lib /sandbox/root/bin /sandbox/root/dev/input /sandbox/root/sys/devices/virtual/input/input0 /sandbox/run
    printf "1080 2400\n" > /sandbox/root/sys/devices/virtual/input/input0/size
    mkfifo /sandbox/root/dev/input/event0
    chmod 1660 /sandbox/root/dev/input/event0
    cp /work/build/bhr /sandbox/bhr
    chmod 755 /sandbox/bhr

    # 编译两个真实 aarch64-linux-musl 动态链接测试程序
    clang -O2 -Wall -Wextra /work/tests/m1_guest.c -o /sandbox/root/bin/m1_guest
    clang -O2 -Wall -Wextra /work/tests/m1_binder_test.c -o /sandbox/root/bin/m1_binder_test

    # 用 patch-musl.py 改写 Alpine 原生 ld-musl-aarch64.so.1 并生成 .stubs
    PAGE_SZ="$(getconf PAGESIZE)"
    echo "=== Container kernel page size: $PAGE_SZ ==="
    python3 /work/tools/patch-musl.py \
      --libc /lib/ld-musl-aarch64.so.1 \
      --out-libc /sandbox/root/lib/ld-musl-aarch64.so.1 \
      --out-stubs /sandbox/root/lib/ld-musl-aarch64.so.1.stubs \
      --entry "$ENTRY_ADDR" \
      --calls-h /work/runtime/calls.h \
      --page-size "$PAGE_SZ"
    chmod 755 /sandbox/root/lib/ld-musl-aarch64.so.1
    ln -sf ld-musl-aarch64.so.1 /sandbox/root/lib/libc.musl-aarch64.so.1
    chown -R nobody:nobody /sandbox

    # 以非 root 用户 nobody (UID 65534) 启动 bhr 守护进程（模拟普通 Android App UID！）
    su-exec nobody /sandbox/bhr -d /sandbox/root &
    DAEMON_PID=$!
    trap "kill $DAEMON_PID 2>/dev/null || true" EXIT
    sleep 0.2

    echo "=== Test 1: m1_guest (ELF + musl stubs + seccomp + mounts + ashmem + selinux + execve) ==="
    su-exec nobody /sandbox/bhr /sandbox/root /bin/m1_guest /bin/m1_guest hello world

    echo "=== Test 2: m1_binder_test (2-process SHM Binder + BINDER_TYPE_FD + BR_DEAD_BINDER) ==="
    su-exec nobody /sandbox/bhr /sandbox/root /bin/m1_binder_test /bin/m1_binder_test server &
    SRV_PID=$!
    su-exec nobody /sandbox/bhr /sandbox/root /bin/m1_binder_test /bin/m1_binder_test client
    wait "$SRV_PID"

    echo "=== Test 3: m1_binder_test (4 concurrent clients x 5 RPCs = 20 per-thread routed replies) ==="
    su-exec nobody /sandbox/bhr /sandbox/root /bin/m1_binder_test /bin/m1_binder_test mserver 20 &
    MSRV_PID=$!
    CPIDS=""
    for cid in C0 C1 C2 C3; do
      su-exec nobody /sandbox/bhr /sandbox/root /bin/m1_binder_test /bin/m1_binder_test mclient "$cid" 5 &
      CPIDS="$CPIDS $!"
    done
    for p in $CPIDS; do wait "$p"; done
    wait "$MSRV_PID"

    echo "=== Test 4: m1_binder_test (64-bit Scatter-Gather BC_TRANSACTION_SG + BINDER_TYPE_PTR + BINDER_TYPE_FDA) ==="
    su-exec nobody /sandbox/bhr /sandbox/root /bin/m1_binder_test /bin/m1_binder_test sgserver &
    SG_PID=$!
    su-exec nobody /sandbox/bhr /sandbox/root /bin/m1_binder_test /bin/m1_binder_test sgclient
    wait "$SG_PID"

    grep -q "bootevent.boot.completed=true" /sandbox/run/kmsg && echo "[kmsg] host verified /sandbox/run/kmsg captured guest bootevent OK"

    echo "=== ALL M1 DOCKER INTEGRATION TESTS PASSED ==="
  '

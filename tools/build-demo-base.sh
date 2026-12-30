#!/usr/bin/env bash
# 构建 100% 开源零专有固件的极简演示运行时底座 build/bhr-demo-base.zip（~1 MB）：
#   - 真实 Alpine aarch64 ld-musl-aarch64.so.1（导入时由手机端 MuslPatcher 改写）
#   - 真实动态链接 /system/bin/init 与 /system/bin/aa（直接经 Guest Display HAL 向 Android 呈像）
#   - 最小 /system/etc/security/trusted_*.json（供机端 CA 注入器验证）
set -euo pipefail
cd "$(dirname "$0")/.."

mkdir -p build/demo-base-stage

docker run --rm --platform linux/arm64 \
  -v "$(pwd):/work" \
  alpine:3.21 sh -eu -c '
    apk add --no-cache clang lld zip > /dev/null
    STAGE=/tmp/stage
    rm -rf "$STAGE"
    mkdir -p "$STAGE/system/bin" "$STAGE/system/lib" "$STAGE/system/etc/security" "$STAGE/system/etc/param"

    # 1. 拷贝真实 aarch64-linux-musl 动态链接器（同时放 libc.musl-aarch64.so.1）
    cp /lib/ld-musl-aarch64.so.1 "$STAGE/system/lib/ld-musl-aarch64.so.1"
    cp /lib/ld-musl-aarch64.so.1 "$STAGE/system/lib/libc.musl-aarch64.so.1"

    # 2. 编译真实动态链接 aarch64-linux-musl /system/bin/init 与 /system/bin/aa
    clang++ -O2 -std=c++20 -Wall -Wextra -fno-exceptions -fno-rtti \
      -fuse-ld=lld -Wl,-z,max-page-size=16384 \
      /work/tools/demo-base/bhr_demo_init.cc -o "$STAGE/system/bin/init"

    clang++ -O2 -std=c++20 -Wall -Wextra -Wno-sign-compare -fno-exceptions -fno-rtti \
      -I/work/protocol -I/work/drivers \
      -fuse-ld=lld -Wl,-z,max-page-size=16384 \
      /work/tools/demo-base/bhr_demo_aa.cc -ldl -o "$STAGE/system/bin/aa"

    # 3. 最小信任表与设备类型参数
    printf "{}\n" > "$STAGE/system/etc/security/trusted_root_ca.json"
    printf "{\"trust-app-source\":[]}\n" > "$STAGE/system/etc/security/trusted_apps_sources.json"
    printf "const.product.devicetype=phone\n" > "$STAGE/system/etc/param/bhr.para"

    cd "$STAGE"
    rm -f /work/build/bhr-demo-base.zip
    zip -rq /work/build/bhr-demo-base.zip system
  '

ls -lh build/bhr-demo-base.zip

#!/usr/bin/env bash
# 构建可选的真实 Vulkan 1.3 + Mesa Lavapipe 演示底座（build/bhr-vulkan-demo-base.zip）：
# 打包 Alpine aarch64 ld-musl + libvulkan.so.1 + Mesa libvulkan_lvp.so 及其运行时依赖 + Vulkan Swapchain /system/bin/aa，
# 导入手机虚拟空间后，可在无 Root Android 12–16 上实跑真实 Vulkan 1.3 VkRenderPass -> VK_KHR_swapchain -> ASurfaceControl！
set -euo pipefail
cd "$(dirname "$0")/.."

mkdir -p build

docker run --rm --platform linux/arm64 \
  -v "$(pwd):/work" \
  alpine:3.21 sh -eu -c '
    apk update >/dev/null
    apk add --no-cache clang lld zip mesa-vulkan-swrast vulkan-loader vulkan-loader-dev vulkan-headers >/dev/null
    STAGE=/tmp/vk-stage
    rm -rf "$STAGE"
    mkdir -p "$STAGE/system/bin" "$STAGE/system/lib" "$STAGE/system/etc/security" "$STAGE/system/etc/param" "$STAGE/etc"

    cp /lib/ld-musl-aarch64.so.1 "$STAGE/system/lib/ld-musl-aarch64.so.1"
    cp /lib/ld-musl-aarch64.so.1 "$STAGE/system/lib/libc.musl-aarch64.so.1"
    # musl 动态链接器全局搜索路径，确保 dlopen 载入 libvulkan_lvp.so 及其所有 LLVM 传递依赖
    printf "/system/lib:/system/lib64:/vendor/lib64:/vendor/lib64/passthrough:/lib:/usr/lib\n" \
      > "$STAGE/etc/ld-musl-aarch64.path"
    cp "$STAGE/etc/ld-musl-aarch64.path" "$STAGE/system/etc/ld-musl-aarch64.path"

    # 收集 libvulkan.so.1 与 Mesa Lavapipe 所需的全部共享库（递归拷贝 ldd 依赖并保留 SONAME）
    for rootlib in /usr/lib/libvulkan.so.1 /usr/lib/libvulkan_lvp.so; do
      cp -L "$rootlib" "$STAGE/system/lib/$(basename "$rootlib")"
      ldd "$rootlib" | awk "/=> \// {print \$1, \$3}" | while read -r soname dep; do
        [ -e "$dep" ] && cp -L "$dep" "$STAGE/system/lib/$soname"
      done
    done

    clang++ -O2 -std=c++20 -Wall -Wextra -fno-exceptions -fno-rtti \
      -fuse-ld=lld -Wl,-z,max-page-size=16384 \
      /work/tools/demo-base/bhr_demo_init.cc -o "$STAGE/system/bin/init"

    clang++ -O2 -std=c++20 -Wall -Wextra -Wno-sign-compare -fno-exceptions -fno-rtti \
      -I/work/protocol -I/work/drivers \
      -fuse-ld=lld -Wl,-z,max-page-size=16384 -Wl,-rpath,/system/lib \
      /work/tools/demo-base/bhr_vulkan_aa.cc -lvulkan -ldl -o "$STAGE/system/bin/aa"

    printf "{}\n" > "$STAGE/system/etc/security/trusted_root_ca.json"
    printf "{\"trust-app-source\":[]}\n" > "$STAGE/system/etc/security/trusted_apps_sources.json"
    printf "const.product.devicetype=phone\n" > "$STAGE/system/etc/param/bhr.para"

    cd "$STAGE"
    rm -f /work/build/bhr-vulkan-demo-base.zip
    zip -rq /work/build/bhr-vulkan-demo-base.zip system
  '

ls -lh build/bhr-vulkan-demo-base.zip

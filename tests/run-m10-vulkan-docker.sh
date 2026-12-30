#!/usr/bin/env bash
# M10 真实 Vulkan 1.3 渲染端到端集成测试（在原生 arm64 Linux Docker 中以非特权 nobody UID 65534 运行）：
#   bhr 运行时 + 改写版 ld-musl -> 官方 Khronos libvulkan.so -> vulkan.bhr.so ICD -> 真实 Mesa Lavapipe (libvulkan_lvp.so)
set -euo pipefail
cd "$(dirname "$0")/.."

bash runtime/build.sh
bash drivers/build.sh
ENTRY_ADDR="$(tr -d '\r\n' < build/bhr.entry)"

docker run --rm --platform linux/arm64 \
  -v "$(pwd):/work:ro" \
  -e "ENTRY_ADDR=$ENTRY_ADDR" \
  alpine:3.21 sh -eu -c '
    apk update >/dev/null
    apk add --no-cache clang python3 su-exec mesa-vulkan-swrast vulkan-loader vulkan-loader-dev vulkan-headers >/dev/null

    # 准备只读依赖映射的最小沙箱根目录（共享 /usr/lib 以便直接加载真实 Mesa Lavapipe + LLVM）
    mkdir -p /sandbox/root/lib /sandbox/root/bin /sandbox/root/usr /sandbox/root/vendor/lib64/passthrough/indirect /sandbox/root/vendor/etc/vulkan/icd.d /sandbox/run
    cp /work/build/bhr /sandbox/bhr
    chmod 755 /sandbox/bhr
    cp -a /usr/lib /sandbox/root/usr/lib
    cp /work/build/guest/vendor/lib64/passthrough/vulkan.bhr.so /sandbox/root/vendor/lib64/passthrough/vulkan.bhr.so
    cp /work/build/guest/vendor/lib64/passthrough/indirect/libdisplay_buffer_vdi_impl.z.so /sandbox/root/vendor/lib64/passthrough/indirect/
    cp /work/build/guest/vendor/lib64/libdisplay_composer_vdi_impl.z.so /sandbox/root/vendor/lib64/
    printf "{\"file_format_version\":\"1.0.0\",\"ICD\":{\"library_path\":\"/vendor/lib64/passthrough/vulkan.bhr.so\",\"api_version\":\"1.3.289\"}}\n" \
      > /sandbox/root/vendor/etc/vulkan/icd.d/vulkan_driver_bhr.json

    clang++ -O2 -std=c++20 -Wall -Wextra /work/tests/m10_vulkan_lavapipe.cc -lvulkan -ldl -o /sandbox/root/bin/m10_vulkan
    clang++ -O2 -std=c++20 -Wall -Wextra -I/work/protocol /work/tests/m11_vulkan_swapchain.cc -lvulkan -ldl -lpthread -o /sandbox/root/bin/m11_swapchain

    python3 /work/tools/patch-musl.py \
      --libc /lib/ld-musl-aarch64.so.1 \
      --out-libc /sandbox/root/lib/ld-musl-aarch64.so.1 \
      --out-stubs /sandbox/root/lib/ld-musl-aarch64.so.1.stubs \
      --entry "$ENTRY_ADDR" \
      --calls-h /work/runtime/calls.h \
      --page-size "$(getconf PAGESIZE)"
    chmod 755 /sandbox/root/lib/ld-musl-aarch64.so.1
    ln -sf ld-musl-aarch64.so.1 /sandbox/root/lib/libc.musl-aarch64.so.1
    chown -R nobody:nobody /sandbox

    su-exec nobody /sandbox/bhr -d /sandbox/root &
    DPID=$!
    trap "kill $DPID 2>/dev/null || true" EXIT
    sleep 0.2

    echo "=== Running REAL Mesa Lavapipe Vulkan 1.3 through vulkan.bhr.so inside rootless bhr ==="
    VK_ICD_FILENAMES=/vendor/etc/vulkan/icd.d/vulkan_driver_bhr.json \
      BHR_VK_BACKEND=/usr/lib/libvulkan_lvp.so \
      su-exec nobody /sandbox/bhr /sandbox/root /bin/m10_vulkan /bin/m10_vulkan

    echo "=== Running M11 VK_KHR_swapchain -> Display HAL -> Host Display Server pixel-verified test ==="
    VK_ICD_FILENAMES=/vendor/etc/vulkan/icd.d/vulkan_driver_bhr.json \
      BHR_VK_BACKEND=/usr/lib/libvulkan_lvp.so \
      su-exec nobody /sandbox/bhr /sandbox/root /bin/m11_swapchain /bin/m11_swapchain
  '

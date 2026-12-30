#!/usr/bin/env bash
# 在原生 arm64 Alpine Docker 容器中编译全部 guest 侧 aarch64-linux-musl HAL 驱动（16 KB 对齐）
# 并运行 M3 显示环回 + M4 Vulkan ICD / Audio 端到端测试。
set -euo pipefail
cd "$(dirname "$0")/.."

mkdir -p build/guest/vendor/lib64/passthrough/indirect app/src/main/assets/bhr-drivers

docker run --rm --platform linux/arm64 \
  -v "$(pwd):/work" \
  alpine:3.21 sh -eu -c '
    apk add --no-cache clang lld > /dev/null
    FLAGS="-O2 -fPIC -std=c++20 -Wall -Wextra -Wno-sign-compare -I/work/protocol -I/work/drivers -fno-exceptions -fno-rtti"
    LDFLAGS="-shared -fuse-ld=lld -Wl,-z,max-page-size=16384 -Wl,--no-undefined"

    clang++ $FLAGS $LDFLAGS -Wl,-soname,libdisplay_buffer_vdi_impl.z.so \
      /work/drivers/display/gralloc.cc \
      -o /work/build/guest/vendor/lib64/passthrough/indirect/libdisplay_buffer_vdi_impl.z.so

    clang++ $FLAGS $LDFLAGS -Wl,-soname,libdisplay_composer_vdi_impl.z.so \
      /work/drivers/display/composer.cc \
      -o /work/build/guest/vendor/lib64/libdisplay_composer_vdi_impl.z.so

    clang++ $FLAGS $LDFLAGS -Wl,-soname,libaudio_primary_impl.z.so \
      /work/drivers/audio/audio.cc \
      -o /work/build/guest/vendor/lib64/libaudio_primary_impl.z.so

    clang++ $FLAGS $LDFLAGS -Wl,-soname,vulkan.bhr.so \
      /work/drivers/vulkan/icd.cc -ldl \
      -o /work/build/guest/vendor/lib64/passthrough/vulkan.bhr.so

    # 生成 mock Vulkan 后端验证 vulkan.bhr.so 的夹紧与 semaphore 防护
    cat > /tmp/mock_vk.cc <<'"'"'EOF'"'"'
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
struct VkOffset3D { int32_t x, y, z; };
struct VkImageSubresourceLayers { uint32_t a, b, c, d; };
struct VkImageBlit { VkImageSubresourceLayers s; VkOffset3D so[2]; VkImageSubresourceLayers d; VkOffset3D do_[2]; };
struct VkSubmitInfo { uint32_t sType; const void* pNext; uint32_t wc; const uint64_t* ws; const uint32_t* wm; uint32_t cc; const void* const* cb; uint32_t sc; const uint64_t* ss; };
static void mock_blit(void*, uint64_t, uint32_t, uint64_t, uint32_t, uint32_t n, const VkImageBlit* r, uint32_t) {
    if (n != 1 || r[0].do_[1].x != 1 || r[0].do_[1].y != 4 || r[0].do_[1].z != 1) abort();
}
static int32_t mock_acq(void*, uint64_t, uint64_t, uint64_t, uint64_t, uint32_t* idx) { *idx = 0; return 0; }
static int32_t mock_sub(void*, uint32_t, const VkSubmitInfo* si, uint64_t) { return (int32_t)si[0].wc; }
extern "C" int32_t vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t* v) { if (*v > 5) *v = 5; return 0; }
extern "C" void* vkGetDeviceProcAddr(void*, const char* name) {
    if (!strcmp(name, "vkCmdBlitImage")) return (void*)mock_blit;
    if (!strcmp(name, "vkAcquireNextImageKHR")) return (void*)mock_acq;
    if (!strcmp(name, "vkQueueSubmit")) return (void*)mock_sub;
    return nullptr;
}
extern "C" void* vk_icdGetInstanceProcAddr(void*, const char* name) {
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (void*)vkGetDeviceProcAddr;
    return nullptr;
}
EOF
    clang++ -shared -fPIC -O2 -std=c++20 /tmp/mock_vk.cc -o /tmp/libmock_vk_backend.so

    # 运行 M3 显示环回 + M4 Vulkan/Audio 端到端测试
    clang++ -O2 -std=c++20 -Wall -Wextra -Wno-sign-compare -I/work/protocol -I/work/drivers \
      /work/tests/m3_display_loopback.cc -ldl -lpthread -o /tmp/m3_display_loopback
    /tmp/m3_display_loopback

    clang++ -O2 -std=c++20 -Wall -Wextra -Wno-sign-compare -I/work/protocol -I/work/drivers \
      /work/tests/m4_hal_vulkan_audio_input.cc -ldl -lpthread -o /tmp/m4_hal_test
    /tmp/m4_hal_test
  '

cp -f build/guest/vendor/lib64/passthrough/indirect/libdisplay_buffer_vdi_impl.z.so app/src/main/assets/bhr-drivers/
cp -f build/guest/vendor/lib64/libdisplay_composer_vdi_impl.z.so app/src/main/assets/bhr-drivers/
cp -f build/guest/vendor/lib64/libaudio_primary_impl.z.so app/src/main/assets/bhr-drivers/
cp -f build/guest/vendor/lib64/passthrough/vulkan.bhr.so app/src/main/assets/bhr-drivers/
printf '{"file_format_version":"1.0","ICD":{"library_path":"/vendor/lib64/passthrough/vulkan.bhr.so","api_version":"1.3.231"}}\n' \
  > app/src/main/assets/bhr-drivers/vulkan_driver_bhr.json
ls -la app/src/main/assets/bhr-drivers/

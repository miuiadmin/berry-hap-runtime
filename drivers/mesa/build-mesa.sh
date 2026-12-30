#!/usr/bin/env bash
# 可复现 Mesa Vulkan 后端交叉构建脚本（aarch64-linux-musl, 16 KB 页对齐）：
#   BACKEND=turnip   -> build/mesa/vulkan.tu.so   (Adreno /dev/kgsl-3d0)
#   BACKEND=panvk    -> build/mesa/vulkan.mali.so (Mali / Immortalis /dev/mali0)
#   BACKEND=lavapipe -> build/mesa/vulkan.lvp.so  (CPU 软渲染 bring-up 与 CI 兜底)
#
# 用法：MESA_SRC=/path/to/mesa BACKEND=turnip bash drivers/mesa/build-mesa.sh
set -euo pipefail
cd "$(dirname "$0")/../.."

BACKEND="${BACKEND:-turnip}"
MESA_SRC="${MESA_SRC:-}"
OUT_DIR="$(pwd)/build/mesa"
mkdir -p "$OUT_DIR"

if [ -z "$MESA_SRC" ] || [ ! -f "$MESA_SRC/meson.build" ]; then
  cat <<EOF
Usage: MESA_SRC=/path/to/mesa-checkout BACKEND=turnip|panvk|lavapipe bash drivers/mesa/build-mesa.sh
Note: Pass a clean Mesa git checkout (recommended: Mesa 25.x). Output lands in build/mesa/.
EOF
  exit 1
fi

case "$BACKEND" in
  turnip)
    VK_DRIVER="freedreno"
    EXTRA_OPTS="-Dfreedreno-kmds=kgsl"
    SO_SRC="src/freedreno/vulkan/libvulkan_freedreno.so"
    SO_DST="vulkan.tu.so"
    ;;
  panvk)
    VK_DRIVER="panfrost"
    EXTRA_OPTS=""
    SO_SRC="src/panfrost/vulkan/libvulkan_panfrost.so"
    SO_DST="vulkan.mali.so"
    ;;
  lavapipe)
    VK_DRIVER="swrast"
    EXTRA_OPTS="-Dgallium-drivers=llvmpipe -Dllvm=enabled"
    SO_SRC="src/gallium/targets/lavapipe/libvulkan_lvp.so"
    SO_DST="vulkan.lvp.so"
    ;;
  *)
    echo "Unknown BACKEND: $BACKEND (want turnip|panvk|lavapipe)"
    exit 1
    ;;
esac

docker run --rm --platform linux/arm64 \
  -v "$MESA_SRC:/mesa:ro" \
  -v "$OUT_DIR:/out" \
  alpine:3.21 sh -eu -c "
    apk add --no-cache clang lld meson ninja bison flex python3 py3-mako py3-yaml zlib-dev zstd-dev elfutils-dev linux-headers > /dev/null
    CC=clang CXX=clang++ LDFLAGS='-fuse-ld=lld -Wl,-z,max-page-size=16384' \
      meson setup /tmp/build /mesa \
        --buildtype=release \
        -Dplatforms= \
        -Dglx=disabled -Degl=disabled -Dgles1=disabled -Dgles2=disabled -Dopengl=false \
        -Dgallium-drivers= \
        -Dvulkan-drivers=$VK_DRIVER \
        $EXTRA_OPTS
    ninja -C /tmp/build $SO_SRC
    cp -f /tmp/build/$SO_SRC /out/$SO_DST
    ls -lh /out/$SO_DST
  "

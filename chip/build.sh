#!/usr/bin/env bash
# 编译软件 TEE 客户端桩 libteec.so（aarch64-linux-musl, 16 KB 页对齐）；
# 传参 --fetch-ohos 时按 chip/sources.txt 浅克隆开源 OpenHarmony HUKS/UserAuth 源码树供完整安全芯片编译。
set -euo pipefail
cd "$(dirname "$0")/.."

mkdir -p build/chip app/src/main/assets/bhr-drivers

docker run --rm --platform linux/arm64 \
  -v "$(pwd):/work" \
  alpine:3.21 sh -eu -c '
    apk add --no-cache clang lld > /dev/null
    clang -O2 -fPIC -fvisibility=hidden -Wall -Wextra \
      -shared -fuse-ld=lld -Wl,-z,max-page-size=16384 -Wl,-soname,libteec.so \
      /work/chip/teec.c -o /work/build/chip/libteec.so
  '

cp -f build/chip/libteec.so app/src/main/assets/bhr-drivers/libteec.so
ls -la build/chip/libteec.so

if [ "${1:-}" = "--fetch-ohos" ]; then
  mkdir -p build/chip-src
  while read -r name url rev; do
    [ -z "${name:-}" ] || [ "${name#\#}" != "$name" ] && continue
    dst="build/chip-src/$name"
    if [ ! -d "$dst/.git" ]; then
      git init -q "$dst"
      git -C "$dst" remote add origin "$url"
    fi
    git -C "$dst" fetch --depth 1 origin "$rev"
    git -C "$dst" checkout -q FETCH_HEAD
  done < chip/sources.txt
  echo "Fetched OpenHarmony chip sources into build/chip-src/"
fi

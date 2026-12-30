#!/usr/bin/env bash
# 使用 Android NDK 编译 libbhr_native.so（16 KB 页对齐），并打包 build/bhr 为 libbhr_exec.so
# 以满足 Android 10+ W^X / SELinux untrusted_app 仅允许 execve nativeLibraryDir 内 lib*.so 的硬限制。
set -euo pipefail
cd "$(dirname "$0")/.."

ANDROID_SDK="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/android-sdk}}"
NDK_DIR="${ANDROID_NDK_HOME:-${ANDROID_NDK_LATEST_HOME:-$(ls -d "$ANDROID_SDK"/ndk/* 2>/dev/null | sort -V | tail -n 1)}}"
[ -d "$NDK_DIR" ] || { echo "Android NDK not found under $ANDROID_SDK/ndk"; exit 1; }

HOST_TAG="darwin-x86_64"
[ -d "$NDK_DIR/toolchains/llvm/prebuilt/linux-x86_64" ] && HOST_TAG="linux-x86_64"
[ -d "$NDK_DIR/toolchains/llvm/prebuilt/linux-aarch64" ] && HOST_TAG="linux-aarch64"
CXX="$NDK_DIR/toolchains/llvm/prebuilt/$HOST_TAG/bin/aarch64-linux-android31-clang++"
[ -x "$CXX" ] || { echo "NDK clang++ not found: $CXX"; exit 1; }

# 1. 确保 freestanding runtime/bhr 最新
bash runtime/build.sh

# 2. 编译 libbhr_native.so（Android 12+ / API 31+, 16 KB ELF 页对齐）
OUT_DIR="app/src/main/jniLibs/arm64-v8a"
mkdir -p "$OUT_DIR"

"$CXX" -shared -fPIC -O2 -std=c++20 -Wall -Wextra \
  -static-libstdc++ \
  -Iprotocol \
  -Wl,-z,max-page-size=16384 \
  native/bhr_bridge.cc \
  -landroid -laaudio -llog \
  -o "$OUT_DIR/libbhr_native.so"

# 3. 打包 build/bhr 为 libbhr_exec.so，供 App 直接从 nativeLibraryDir execve
cp -f build/bhr "$OUT_DIR/libbhr_exec.so"
chmod 755 "$OUT_DIR/libbhr_exec.so" "$OUT_DIR/libbhr_native.so"

ls -la "$OUT_DIR"

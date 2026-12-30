#!/usr/bin/env bash
# 一键构建 Berry HAP Runtime：
#   1) 编译 runtime/bhr + Android NDK JNI (libbhr_native.so)
#   2) 编译 guest 侧 Display HAL 驱动 (.z.so) 并跑端到端环回测试
#   3) 打包无头 overlay 资产 + 跑 :shared:test + 输出 arm64 签名 debug APK
set -euo pipefail
cd "$(dirname "$0")"

export JAVA_HOME="${JAVA_HOME:-/opt/homebrew/opt/openjdk@21}"

echo "==> [1/4] Building runtime/bhr and Android NDK JNI bridge..."
bash native/build.sh

echo "==> [2/4] Building guest HAL drivers (.z.so) + software TEEC and running tests..."
bash drivers/build.sh
bash chip/build.sh

echo "==> [3/4] Staging headless overlay assets..."
mkdir -p app/src/main/assets/bhr-overlay
cp -f overlay/vendor_etc/init.bhr.cfg app/src/main/assets/bhr-overlay/init.bhr.cfg
cp -f overlay/oobe_skip.para          app/src/main/assets/bhr-overlay/oobe_skip.para
cp -f overlay/masked-app-mode         app/src/main/assets/bhr-overlay/masked-app-mode
cp -f build/bhr.entry                 app/src/main/assets/bhr-overlay/bhr.entry
cp -f runtime/calls.h                 app/src/main/assets/bhr-overlay/calls.h

echo "==> [4/4] Running :shared:test and assembling arm64 debug APK..."
./gradlew :shared:test :app:assembleDebug --console=plain --no-daemon

mkdir -p build
cp -f app/build/outputs/apk/debug/app-debug.apk build/berry-hap-runtime-debug.apk
echo "==> Done: build/berry-hap-runtime-debug.apk ($(stat -f%z build/berry-hap-runtime-debug.apk 2>/dev/null || stat -c%s build/berry-hap-runtime-debug.apk) bytes)"

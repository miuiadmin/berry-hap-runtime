#!/usr/bin/env bash
# 编译 freestanding 静态 ARM64 运行时二进制 build/bhr 并提取 rt_entry 符号地址至 build/bhr.entry。
set -euo pipefail
cd "$(dirname "$0")/.."

CLANG="${CLANG:-/opt/homebrew/opt/llvm@21/bin/clang}"
CLANGXX="${CLANGXX:-/opt/homebrew/opt/llvm@21/bin/clang++}"
LLD="${LLD:-/opt/homebrew/opt/lld@21/bin/ld.lld}"

# 回退到 PATH
[ -x "$CLANGXX" ] || CLANGXX="$(command -v clang++)"
[ -x "$CLANG" ]   || CLANG="$(command -v clang)"
[ -x "$LLD" ]     || LLD="$(command -v ld.lld)"

OBJ="build/o/runtime"
mkdir -p "$OBJ"

CXXFLAGS=(
  -target aarch64-linux-gnu
  -ffreestanding
  -fno-stack-protector
  -fno-exceptions
  -fno-rtti
  -fno-threadsafe-statics
  -fno-pic
  -fno-asynchronous-unwind-tables
  -mgeneral-regs-only
  -mno-outline-atomics
  -O2
  -std=c++20
  -Wall -Wextra -Wno-unused-parameter -Wno-parentheses
)

PIDS=()
for f in main sys filter dev arena binder; do
  "$CLANGXX" "${CXXFLAGS[@]}" -c "runtime/$f.cc" -o "$OBJ/$f.o" &
  PIDS+=($!)
done
"$CLANG" -target aarch64-linux-gnu -c runtime/entry.S -o "$OBJ/entry.o"
for p in "${PIDS[@]}"; do wait "$p"; done

rm -f build/bhr build/bhr.entry
"$LLD" -static --image-base=0x2000000000 -z separate-code -z max-page-size=16384 \
  -o build/bhr \
  "$OBJ/entry.o" "$OBJ/main.o" "$OBJ/sys.o" "$OBJ/filter.o" "$OBJ/dev.o" "$OBJ/arena.o" "$OBJ/binder.o"

python3 - build/bhr <<'PY'
import struct, sys

data = open(sys.argv[1], 'rb').read()
shoff, = struct.unpack_from('<Q', data, 40)
shnum, = struct.unpack_from('<H', data, 60)
secs = [struct.unpack_from('<IIQQQQIIQQ', data, shoff + 64 * i) for i in range(shnum)]
found = None
for s in secs:
    if s[1] != 2:  # SHT_SYMTAB
        continue
    str_off = secs[s[6]][4]
    for k in range(s[5] // 24):
        name, _, _, _, value, _ = struct.unpack_from('<IBBHQQ', data, s[4] + 24 * k)
        if data[str_off + name:].split(b'\0', 1)[0] == b'rt_entry':
            found = value
            break
assert found is not None, "rt_entry symbol not found"
open(sys.argv[1] + '.entry', 'w').write(hex(found) + '\n')
print(f"Built {sys.argv[1]} ({len(data)} bytes), rt_entry={hex(found)}")
PY

#!/usr/bin/env bash
# 使用真实 Linux erofs-utils (mkfs.erofs) 与 e2fsprogs (mkfs.ext4) 生成 M7 真文件系统测试固件：
#   - system.erofs.raw.img (非压缩 EROFS)
#   - system.erofs.lz4.img (LZ4HC 压缩 EROFS，含 >16 KB 多簇文件与符号链接)
#   - vendor.ext4.sparse.img (真实 ext4 包装为 Android Sparse 0xED26FF3A 映像)
#   - update_full_base.zip (含 STORED update.bin TLV-5 分区表：system + vendor + sys_prod)
set -euo pipefail
cd "$(dirname "$0")/.."

OUT="build/test-fixtures"
mkdir -p "$OUT"

docker run --rm --platform linux/arm64 \
  -v "$(pwd)/$OUT:/out" \
  alpine:3.21 sh -eu -c '
    apk add --no-cache erofs-utils e2fsprogs python3 > /dev/null
    WORK=/tmp/fswork
    rm -rf "$WORK"
    mkdir -p "$WORK/system/bin" "$WORK/system/etc/security" "$WORK/vendor/lib64" "$WORK/sys_prod/variant/region_comm/china/ai_model/llm" "$WORK/sys_prod/etc/param"

    printf "#!/bin/sh\necho bhr-init-ok\n" > "$WORK/system/bin/init"
    chmod 755 "$WORK/system/bin/init"
    ln -s init "$WORK/system/bin/init-link"
    # 20 KB 高重复文本，确保 mkfs.erofs -zlz4hc 真正走多簇 LZ4 压缩路径
    python3 -c "open(\"/tmp/fswork/system/etc/big.txt\",\"wb\").write((b\"BERRY-EROFS-LZ4-LINE-0123456789\\n\" * 650))"
    printf "{}\n" > "$WORK/system/etc/security/trusted_root_ca.json"
    printf "{\"trust-app-source\":[]}\n" > "$WORK/system/etc/security/trusted_apps_sources.json"

    printf "vendor-hal-payload-ok" > "$WORK/vendor/lib64/test.so"
    chmod 755 "$WORK/vendor/lib64/test.so"
    ln -s test.so "$WORK/vendor/lib64/test-link.so"
    python3 -c "open(\"/tmp/fswork/vendor/lib64/blob.bin\",\"wb\").write(bytes([i & 255 for i in range(18000)]))"

    printf "const.product.devicetype=phone\n" > "$WORK/sys_prod/etc/param/product.para"
    printf "HUGE-LLM-MUST-SKIP" > "$WORK/sys_prod/variant/region_comm/china/ai_model/llm/model.bin"

    mkfs.erofs /out/system.erofs.raw.img "$WORK/system" > /dev/null
    mkfs.erofs -zlz4hc /out/system.erofs.lz4.img "$WORK/system" > /dev/null
    mkfs.erofs /out/sys_prod.erofs.img "$WORK/sys_prod" > /dev/null

    # 真实 mkfs.ext4 -d 生成 2 MB ext4 分区并转为标准 Android Sparse (RAW + DONT_CARE)
    truncate -s 2M /tmp/vendor.ext4.raw.img
    mkfs.ext4 -q -F -b 4096 -d "$WORK/vendor" /tmp/vendor.ext4.raw.img

    python3 - <<'"'"'PY'"'"'
import hashlib, struct, zipfile

raw = open("/tmp/vendor.ext4.raw.img", "rb").read()
blk = 4096
nblks = len(raw) // blk
chunks = []
i = 0
while i < nblks:
    if raw[i*blk:(i+1)*blk] == b"\x00" * blk:
        j = i + 1
        while j < nblks and raw[j*blk:(j+1)*blk] == b"\x00" * blk:
            j += 1
        chunks.append((0xCAC3, j - i, b""))
        i = j
    else:
        j = i + 1
        while j < nblks and raw[j*blk:(j+1)*blk] != b"\x00" * blk:
            j += 1
        chunks.append((0xCAC1, j - i, raw[i*blk:j*blk]))
        i = j

sparse = bytearray(struct.pack("<IHHHHIIII", 0xED26FF3A, 1, 0, 28, 12, blk, nblks, len(chunks), 0))
for ctype, cnt, data in chunks:
    sparse += struct.pack("<HHII", ctype, 0, cnt, 12 + len(data)) + data
open("/out/vendor.ext4.sparse.img", "wb").write(sparse)

# 组装华为 update_full_base.zip（STORED update.bin + TLV type=5 分区表）
parts = [
    ("system", open("/out/system.erofs.lz4.img", "rb").read()),
    ("vendor", bytes(sparse)),
    ("sys_prod", open("/out/sys_prod.erofs.img", "rb").read()),
]
tlv_body = bytearray()
for name, blob in parts:
    rec = bytearray(87)
    nb = name.encode()
    rec[0:len(nb)] = nb
    struct.pack_into("<Q", rec, 47, len(blob))
    rec[55:87] = hashlib.sha256(blob).digest()
    tlv_body += rec

update_bin = bytearray(struct.pack("<HH", 5, len(tlv_body))) + tlv_body
for _, blob in parts:
    update_bin += blob

with zipfile.ZipFile("/out/update_full_base.zip", "w", compression=zipfile.ZIP_STORED) as zf:
    zf.writestr("update.bin", bytes(update_bin))
print("Generated real EROFS (raw+lz4hc), Sparse ext4, and update_full_base.zip fixtures!")
PY
  '
ls -lh "$OUT"

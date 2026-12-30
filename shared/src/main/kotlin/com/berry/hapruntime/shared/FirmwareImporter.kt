package com.berry.hapruntime.shared

import java.io.EOFException
import java.io.File
import java.io.IOException
import java.io.InputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.util.zip.GZIPInputStream

/**
 * 运行时系统底座导入器：
 * - 支持导入 OpenHarmony 开源瘦身 rootfs（.zip / .tar.gz / .tar）；
 * - 支持解析华为 HarmonyOS `update_full_base.zip` (`update.bin`) TLV-5 分区表；
 * - 解包阶段即跳过 4.7 GB AI LLM、冗余壁纸与非必要预装目录；
 * - 自动执行可逆 overlay 铺设、动态 4 KB/16 KB `MuslPatcher` 改写、`trusted_root_ca` 注入与 profiles 权限修复。
 */
object FirmwareImporter {
    data class PartitionEntry(val name: String, val offset: Long, val size: Long, val sha256: String)

    data class ImportSummary(
        val extractedFiles: Int,
        val skippedFiles: Int,
        val muslPatchedSites: Int,
        val hostPageSize: Int,
        val detectedKind: String,
    )

    /** 解包时默认跳过的超大非应用核心路径（压低虚拟空间存储占用）。 */
    val SLIM_SKIP_PREFIXES = listOf(
        "sys_prod/variant/region_comm/china/ai_model/llm",
        "system/media/bootanimation",
        "sys_prod/media/bootanimation",
    )

    /** HarmonyOS update.bin 中只需要提取的分区名（虚拟空间模式默认跳过 recovery）。 */
    val WANTED_PARTITIONS = setOf("system", "vendor", "sys_prod", "chip_prod", "cust")

    /** 解析华为 HarmonyOS update.bin 头部 TLV type=5 分区清单。 */
    fun parseUpdateBinPartitions(headerBytes: ByteArray, totalUpdateBinSize: Long): List<PartitionEntry> {
        val b = ByteBuffer.wrap(headerBytes).order(ByteOrder.LITTLE_ENDIAN)
        var p = 0
        while (p + 4 <= headerBytes.size) {
            val type = b.getShort(p).toInt() and 0xffff
            val len = b.getShort(p + 2).toInt() and 0xffff
            if (type == 5) {
                if (len <= 0 || len % 87 != 0 || p + 4 + len > headerBytes.size) break
                val count = len / 87
                val raw = (0 until count).map { i ->
                    val o = p + 4 + i * 87
                    val name = String(headerBytes, o, 32, Charsets.UTF_8).substringBefore('\u0000').trimStart('/')
                    val size = b.getLong(o + 47)
                    val sha = headerBytes.copyOfRange(o + 55, o + 87).joinToString("") { "%02x".format(it) }
                    Triple(name, size, sha)
                }
                if (raw.any { it.second < 0 }) break
                var cursor = totalUpdateBinSize - raw.sumOf { it.second }
                if (cursor < p + 4 + len) break
                return raw.map { (name, sz, sha) ->
                    PartitionEntry(name, cursor, sz, sha).also { cursor += sz }
                }
            }
            p += 4 + len
        }
        throw IOException("无法识别的 update.bin 分区表格式")
    }

    /** 检查路径是否属于瘦身模式跳过项。 */
    fun shouldSkipInSlimMode(relPath: String): Boolean {
        val norm = relPath.trimStart('/')
        return SLIM_SKIP_PREFIXES.any { norm == it || norm.startsWith("$it/") }
    }

    /**
     * 智能导入任意 ZIP 底座包：
     * - 若包内含 `update.bin`（华为 HarmonyOS `update_full_base.zip`），自动按 TLV-5 分区表逐个以 EROFS/Sparse-ext4 展开；
     * - 否则按 OpenHarmony / 精简 rootfs ZIP 直接解包；
     * 完成后统一执行 overlay 铺设、动态 4 KB/16 KB `MuslPatcher` 改写与本地 CA 注入。
     */
    fun importRootfsZip(
        store: SpaceStore,
        spaceId: String,
        zipFile: File,
        overlayFiles: Map<String, ByteArray>,
        rtEntryAddr: Long,
        interceptedCalls: Set<Int>,
        hostPageSize: Int = 4096,
        keysDir: File? = null,
        onProgress: (Float) -> Unit = {},
    ): ImportSummary {
        val hasUpdateBin = ZipReader(zipFile).use { it.find("update.bin") != null }
        if (hasUpdateBin) {
            return importUpdateZip(
                store, spaceId, zipFile, overlayFiles, rtEntryAddr, interceptedCalls, hostPageSize, keysDir, onProgress,
            )
        }
        val spaceDir = store.spaceDir(spaceId)
        val rootDir = File(spaceDir, "root").apply { mkdirs() }
        var extracted = 0
        var skipped = 0

        ZipReader(zipFile).use { zip ->
            val total = zip.entries.size.coerceAtLeast(1)
            for ((idx, entry) in zip.entries.withIndex()) {
                val rel = entry.name.removePrefix("root/").trimStart('/')
                if (rel.isEmpty() || rel.endsWith("/")) {
                    if (rel.isNotEmpty()) File(rootDir, rel).mkdirs()
                    continue
                }
                if (shouldSkipInSlimMode(rel)) {
                    skipped++
                    continue
                }
                val dst = safeTarget(rootDir, rel)
                dst.parentFile?.mkdirs()
                val tmp = File(dst.path + ".bhr-import")
                tmp.outputStream().use { out ->
                    zip.streamEntry(entry) { chunk, n -> out.write(chunk, 0, n) }
                }
                if (rel.startsWith("system/bin/") || rel.startsWith("vendor/bin/") || rel.endsWith(".so") || ".so." in rel) {
                    tmp.setExecutable(true, false)
                }
                Files.move(tmp.toPath(), dst.toPath(), StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE)
                extracted++
                onProgress(((idx + 1).toFloat() / total) * 0.8f)
            }
        }

        val patchedSites = finalizeImportedRoot(
            store = store,
            spaceId = spaceId,
            overlayFiles = overlayFiles,
            rtEntryAddr = rtEntryAddr,
            interceptedCalls = interceptedCalls,
            hostPageSize = hostPageSize,
            keysDir = keysDir,
        )
        onProgress(1f)
        return ImportSummary(extracted, skipped, patchedSites, hostPageSize, detectKind(rootDir))
    }

    /**
     * 解包华为 HarmonyOS `update_full_base.zip`（含 `update.bin`）到虚拟空间：
     * 若 `update.bin` 为 STORED 存储，直接零拷贝 seek 解包 EROFS/Sparse-ext4 分区，不产生二次落盘。
     */
    fun importUpdateZip(
        store: SpaceStore,
        spaceId: String,
        updateZip: File,
        overlayFiles: Map<String, ByteArray>,
        rtEntryAddr: Long,
        interceptedCalls: Set<Int>,
        hostPageSize: Int = 4096,
        keysDir: File? = null,
        onProgress: (Float) -> Unit = {},
    ): ImportSummary {
        val rootDir = File(store.spaceDir(spaceId), "root").apply { mkdirs() }
        var extracted = 0
        var skipped = 0
        var tempBin: File? = null
        try {
            val (binFile, binBase, binLen) = ZipReader(updateZip).use { zip ->
                val entry = zip.find("update.bin") ?: throw IOException("ZIP 中缺少 update.bin")
                if (entry.method == ZipReader.METHOD_STORED) {
                    Triple(updateZip, entry.dataOffset, entry.uncompressedSize)
                } else {
                    val tmp = File(store.spaceDir(spaceId), "update.bin.tmp")
                    tempBin = tmp
                    tmp.outputStream().use { out -> zip.streamEntry(entry) { c, n -> out.write(c, 0, n) } }
                    Triple(tmp, 0L, tmp.length())
                }
            }

            java.io.RandomAccessFile(binFile, "r").use { raf ->
                val hdrLen = minOf(65536L, binLen).toInt()
                val hdr = ByteArray(hdrLen)
                raf.seek(binBase)
                raf.readFully(hdr)
                val partitions = parseUpdateBinPartitions(hdr, binLen)
                    .filter { it.name in WANTED_PARTITIONS }
                if (partitions.isEmpty()) throw IOException("update.bin 中未找到目标系统分区")

                partitions.forEachIndexed { idx, part ->
                    val partOff = binBase + part.offset
                    val dest = File(rootDir, part.name).apply { mkdirs() }
                    when {
                        ErofsExtractor.isErofs(raf, partOff) -> {
                            val st = ErofsExtractor.extract(raf, partOff, part.size, dest, relPrefix = part.name)
                            extracted += st.extractedFiles
                            skipped += st.skippedFiles
                        }
                        Ext4Extractor.isExt4OrSparse(raf, partOff) -> {
                            val st = Ext4Extractor.extract(raf, partOff, dest, relPrefix = part.name)
                            extracted += st.extractedFiles
                            skipped += st.skippedFiles
                        }
                    }
                    onProgress(((idx + 1).toFloat() / partitions.size) * 0.85f)
                }
            }
        } finally {
            tempBin?.delete()
        }

        val patchedSites = finalizeImportedRoot(
            store, spaceId, overlayFiles, rtEntryAddr, interceptedCalls, hostPageSize, keysDir,
        )
        onProgress(1f)
        return ImportSummary(extracted, skipped, patchedSites, hostPageSize, detectKind(rootDir))
    }

    /** 从 .tar.gz / .tar rootfs 流导入底座到目标虚拟空间。 */
    fun importRootfsTarGz(
        store: SpaceStore,
        spaceId: String,
        input: InputStream,
        gzipped: Boolean,
        overlayFiles: Map<String, ByteArray>,
        rtEntryAddr: Long,
        interceptedCalls: Set<Int>,
        hostPageSize: Int = 4096,
        keysDir: File? = null,
    ): ImportSummary {
        val rootDir = File(store.spaceDir(spaceId), "root").apply { mkdirs() }
        val stream = if (gzipped) GZIPInputStream(input.buffered()) else input.buffered()
        var extracted = 0
        var skipped = 0
        val hdr = ByteArray(512)
        val buf = ByteArray(65536)

        while (true) {
            if (!readFullyOrEof(stream, hdr)) break
            if (hdr[0].toInt() == 0) break
            fun field(off: Int, len: Int) = String(hdr, off, len, Charsets.UTF_8).substringBefore('\u0000')
            val prefix = field(345, 155)
            val rawName = (if (prefix.isEmpty()) field(0, 100) else "$prefix/${field(0, 100)}").removePrefix("./")
            val kind = hdr[156].toInt().toChar()
            val mode = field(100, 8).trim().toIntOrNull(8) ?: 420 // 0644
            val size = field(124, 12).trim().ifEmpty { "0" }.toLong(8)
            val linkTarget = field(157, 100)
            val rel = rawName.removePrefix("root/").trimStart('/').trimEnd('/')

            if (rel.isEmpty() || shouldSkipInSlimMode(rel)) {
                skipExact(stream, size, buf)
                if (rel.isNotEmpty()) skipped++
            } else {
                ZipReader.validateSafeEntryPath(rel)
                val dst = safeTarget(rootDir, rel)
                when (kind) {
                    '5' -> { dst.mkdirs(); skipExact(stream, size, buf) }
                    '2' -> {
                        dst.parentFile?.mkdirs()
                        if (Files.isSymbolicLink(dst.toPath()) || dst.isFile) Files.delete(dst.toPath())
                        Files.createSymbolicLink(dst.toPath(), java.nio.file.Paths.get(linkTarget))
                        skipExact(stream, size, buf)
                        extracted++
                    }
                    '0', '\u0000' -> {
                        dst.parentFile?.mkdirs()
                        val tmp = File(dst.path + ".bhr-import")
                        var left = size
                        tmp.outputStream().use { out ->
                            while (left > 0) {
                                val k = stream.read(buf, 0, minOf(buf.size.toLong(), left).toInt())
                                if (k < 0) throw EOFException("tar 归档截断")
                                out.write(buf, 0, k)
                                left -= k
                            }
                        }
                        if ((mode and 73) != 0) tmp.setExecutable(true, false) // 0111
                        Files.move(tmp.toPath(), dst.toPath(), StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE)
                        extracted++
                    }
                    else -> skipExact(stream, size, buf)
                }
            }
            val pad = (512L - (size % 512L)) % 512L
            if (pad > 0) skipExact(stream, pad, buf)
        }

        val patchedSites = finalizeImportedRoot(
            store, spaceId, overlayFiles, rtEntryAddr, interceptedCalls, hostPageSize, keysDir,
        )
        return ImportSummary(extracted, skipped, patchedSites, hostPageSize, detectKind(rootDir))
    }

    /** 完成根文件系统收尾：标准符号链接、覆盖层铺设、ld-musl 改写、CA 信任注入与目录权限修复。 */
    private fun finalizeImportedRoot(
        store: SpaceStore,
        spaceId: String,
        overlayFiles: Map<String, ByteArray>,
        rtEntryAddr: Long,
        interceptedCalls: Set<Int>,
        hostPageSize: Int,
        keysDir: File?,
    ): Int {
        val dir = store.spaceDir(spaceId)
        val root = File(dir, "root")
        for ((linkName, target) in listOf(
            "bin" to "system/bin",
            "lib" to "system/lib",
            "etc" to "system/etc",
            "usr" to "system/usr",
            "init" to "system/bin/init",
            "chipset" to "vendor",
        )) {
            val f = File(root, linkName)
            if (!f.exists() && !Files.isSymbolicLink(f.toPath())) {
                Files.createSymbolicLink(f.toPath(), java.nio.file.Paths.get(target))
            }
        }
        for (d in listOf(
            "data", "data/local/tmp", "data/service/el1/public/profiles/debug",
            "data/service/el1/public/profiles/release", "dev", "log", "mnt", "storage", "tmp",
        )) {
            File(root, d).apply {
                mkdirs()
                setReadable(true, false)
                setWritable(true, true)
                setExecutable(true, false)
            }
        }

        if (overlayFiles.isNotEmpty()) {
            store.applyOverlay(spaceId, overlayFiles, newPartsHash = "overlay-${overlayFiles.size}")
        }

        // 若存在 ld-musl-aarch64.so.1，先备份原件再按实际宿主页大小（4K/16K）静态改写并输出 .stubs
        var patchedSites = 0
        for (rel in listOf("system/lib/ld-musl-aarch64.so.1", "lib/ld-musl-aarch64.so.1")) {
            val musl = File(root, rel)
            if (!musl.isFile || Files.isSymbolicLink(musl.toPath())) continue
            val backup = File(dir, "original/$rel")
            val fresh = MuslPatcher.restorePristine(musl.readBytes(), hostPageSize)
            if (fresh.size >= 64 && fresh[0] == 0x7f.toByte() && fresh[1] == 'E'.code.toByte()) {
                backup.parentFile?.mkdirs()
                backup.writeBytes(fresh)
            }
            val res = MuslPatcher.patch(backup.readBytes(), rtEntryAddr, interceptedCalls, hostPageSize)
            File(root, "$rel.stubs").writeBytes(res.stubs)
            musl.writeBytes(res.patchedLibc)
            musl.setExecutable(true, false)
            patchedSites = res.patchedSites
            break
        }

        if (keysDir != null) {
            val secDir = File(root, "system/etc/security")
            if (secDir.isDirectory) {
                HapSigner.ensureTrusted(secDir, HapSigner.loadOrCreateKeys(keysDir))
            }
        }
        return patchedSites
    }

    private fun detectKind(root: File): String {
        for (d in listOf("sys_prod/etc/param", "system/etc/param", "vendor/etc/param")) {
            File(root, d).listFiles()?.filter { it.name.endsWith(".para") }?.forEach { f ->
                val txt = f.readText()
                if ("const.product.devicetype=2in1" in txt) return "pc"
                if ("const.product.devicetype=phone" in txt) return "phone"
            }
        }
        return "openharmony-slim"
    }

    private fun safeTarget(root: File, rel: String): File {
        ZipReader.validateSafeEntryPath(rel)
        var cur = root
        val parts = rel.split('/')
        for (seg in parts.dropLast(1)) {
            cur = File(cur, seg)
            if (Files.isSymbolicLink(cur.toPath())) {
                throw IOException("路径中存在非法符号链接，拒绝写入: $rel")
            }
        }
        return File(cur, parts.last())
    }

    private fun readFullyOrEof(s: InputStream, b: ByteArray): Boolean {
        var got = 0
        while (got < b.size) {
            val k = s.read(b, got, b.size - got)
            if (k < 0) return if (got == 0) false else throw EOFException("tar 头部截断")
            got += k
        }
        return true
    }

    private fun skipExact(s: InputStream, bytes: Long, scratch: ByteArray) {
        var left = bytes
        while (left > 0) {
            val k = s.read(scratch, 0, minOf(scratch.size.toLong(), left).toInt())
            if (k < 0) throw EOFException("tar 内容截断")
            left -= k
        }
    }
}

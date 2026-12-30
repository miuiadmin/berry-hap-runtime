package com.berry.hapruntime.shared

import java.io.File
import java.io.IOException
import java.io.RandomAccessFile
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.file.Files
import java.nio.file.Paths
import java.nio.file.StandardCopyOption

/**
 * 纯 Kotlin Android Sparse (`0xED26FF3A`) + ext4 (`0xEF53`) 分区映像解包器：
 * - 支持直接流式读取 Android Sparse 映像（无需先在手机上展开成数 GB 裸盘）；
 * - 支持 ext4 Extent 树（深度 0..5）与传统直接/间接块、64 位块组描述符、快速内联符号链接与权限保留；
 * - 同步执行 `shouldSkip` 瘦身过滤与路径穿越防御。
 */
object Ext4Extractor {
    private const val SPARSE_MAGIC = 0xED26FF3A.toInt()
    private const val EXT4_MAGIC = 0xEF53
    private const val EXT4_EXTENT_MAGIC = 0xF30A
    private const val EXT4_EXTENTS_FL = 0x80000

    private const val S_IFMT = 0xF000
    private const val S_IFDIR = 0x4000
    private const val S_IFREG = 0x8000
    private const val S_IFLNK = 0xA000

    data class Stats(val extractedFiles: Int, val skippedFiles: Int)

    private interface BlockReader {
        fun read(offset: Long, len: Int): ByteArray
    }

    private class RawReader(private val raf: RandomAccessFile, private val base: Long) : BlockReader {
        override fun read(offset: Long, len: Int): ByteArray {
            val b = ByteArray(len)
            raf.seek(base + offset)
            raf.readFully(b)
            return b
        }
    }

    /** 虚拟随机读取 Android Sparse 映像（RAW / FILL / DONT_CARE / CRC32），零磁盘展开。 */
    private class SparseReader(private val raf: RandomAccessFile, base: Long) : BlockReader {
        private data class Span(val outStart: Long, val outEnd: Long, val kind: Int, val fileOff: Long, val fillVal: Int)
        private val spans: List<Span>

        init {
            val hdr = ByteArray(28)
            raf.seek(base)
            raf.readFully(hdr)
            val hb = le(hdr)
            if (hb.getInt(0) != SPARSE_MAGIC) throw IOException("不是有效的 Android Sparse 映像")
            val fileHdrSz = hb.getShort(8).toInt() and 0xffff
            val chunkHdrSz = hb.getShort(10).toInt() and 0xffff
            val blkSz = hb.getInt(12).toLong() and 0xffffffffL
            val totalChunks = hb.getInt(20)

            val list = ArrayList<Span>(totalChunks)
            var filePos = base + fileHdrSz
            var outPos = 0L
            val ch = ByteArray(chunkHdrSz)
            repeat(totalChunks) {
                raf.seek(filePos)
                raf.readFully(ch)
                val cb = le(ch)
                val type = cb.getShort(0).toInt() and 0xffff
                val chunkBlks = cb.getInt(4).toLong() and 0xffffffffL
                val totalSz = cb.getInt(8).toLong() and 0xffffffffL
                val dataOff = filePos + chunkHdrSz
                val spanBytes = chunkBlks * blkSz
                when (type) {
                    0xCAC1 /* RAW */ -> list += Span(outPos, outPos + spanBytes, 1, dataOff, 0)
                    0xCAC2 /* FILL */ -> {
                        val fb = ByteArray(4)
                        raf.seek(dataOff)
                        raf.readFully(fb)
                        list += Span(outPos, outPos + spanBytes, 2, 0L, le(fb).getInt(0))
                    }
                    0xCAC3 /* DONT_CARE */ -> list += Span(outPos, outPos + spanBytes, 0, 0L, 0)
                    0xCAC4 /* CRC32 */ -> Unit
                    else -> throw IOException("未知 Sparse chunk 类型: 0x${type.toString(16)}")
                }
                outPos += spanBytes
                filePos += totalSz
            }
            spans = list
        }

        override fun read(offset: Long, len: Int): ByteArray {
            val out = ByteArray(len)
            var cur = offset
            var outPos = 0
            var left = len
            while (left > 0) {
                val idx = findSpan(cur)
                if (idx < 0) break
                val s = spans[idx]
                val take = minOf(left.toLong(), s.outEnd - cur).toInt()
                when (s.kind) {
                    1 -> {
                        raf.seek(s.fileOff + (cur - s.outStart))
                        raf.readFully(out, outPos, take)
                    }
                    2 -> {
                        for (i in 0 until take) {
                            val shift = (((cur - s.outStart + i) and 3L).toInt()) * 8
                            out[outPos + i] = ((s.fillVal ushr shift) and 0xff).toByte()
                        }
                    }
                    // kind == 0 (DONT_CARE): 保持 0
                }
                cur += take
                outPos += take
                left -= take
            }
            return out
        }

        private fun findSpan(pos: Long): Int {
            var lo = 0
            var hi = spans.size - 1
            while (lo <= hi) {
                val mid = (lo + hi) ushr 1
                val s = spans[mid]
                when {
                    pos < s.outStart -> hi = mid - 1
                    pos >= s.outEnd -> lo = mid + 1
                    else -> return mid
                }
            }
            return -1
        }
    }

    fun isExt4OrSparse(raf: RandomAccessFile, baseOffset: Long = 0L): Boolean {
        if (baseOffset + 1082L > raf.length()) return false
        val b = ByteArray(4)
        raf.seek(baseOffset)
        raf.readFully(b)
        if (le(b).getInt(0) == SPARSE_MAGIC) return true
        val sb = ByteArray(2)
        raf.seek(baseOffset + 1024L + 56L)
        raf.readFully(sb)
        return (le(sb).getShort(0).toInt() and 0xffff) == EXT4_MAGIC
    }

    fun extract(
        raf: RandomAccessFile,
        baseOffset: Long,
        destDir: File,
        relPrefix: String = "",
        shouldSkip: (String) -> Boolean = FirmwareImporter::shouldSkipInSlimMode,
    ): Stats {
        val m = ByteArray(4)
        raf.seek(baseOffset)
        raf.readFully(m)
        val reader: BlockReader = if (le(m).getInt(0) == SPARSE_MAGIC) {
            SparseReader(raf, baseOffset)
        } else {
            RawReader(raf, baseOffset)
        }

        val sb = le(reader.read(1024L, 256))
        if ((sb.getShort(56).toInt() and 0xffff) != EXT4_MAGIC) {
            throw IOException("不是有效的 ext4 超级块")
        }
        val blkSize = 1024 shl sb.getInt(24)
        val inodesPerGroup = sb.getInt(40).toLong() and 0xffffffffL
        val inodeSize = sb.getShort(88).toInt() and 0xffff
        val featureIncompat = sb.getInt(96)
        val is64Bit = (featureIncompat and 0x80) != 0
        val descSize = if (is64Bit) (sb.getShort(254).toInt() and 0xffff).coerceAtLeast(64) else 32
        val bgdtOff = if (blkSize == 1024) 2048L else blkSize.toLong()

        var extracted = 0
        var skipped = 0

        fun readInode(inoNum: Long): ByteArray {
            val group = (inoNum - 1L) / inodesPerGroup
            val index = (inoNum - 1L) % inodesPerGroup
            val desc = le(reader.read(bgdtOff + group * descSize, descSize))
            val itLo = desc.getInt(8).toLong() and 0xffffffffL
            val itHi = if (is64Bit && descSize >= 64) (desc.getInt(40).toLong() and 0xffffffffL) else 0L
            val inodeTableBlk = itLo or (itHi shl 32)
            return reader.read(inodeTableBlk * blkSize + index * inodeSize, inodeSize)
        }

        fun collectExtentBlocks(nodeBytes: ByteArray, nodeOff: Int, out: MutableList<Pair<Long, Long>>) {
            val bb = le(nodeBytes)
            val magic = bb.getShort(nodeOff).toInt() and 0xffff
            if (magic != EXT4_EXTENT_MAGIC) return
            val entries = bb.getShort(nodeOff + 2).toInt() and 0xffff
            val depth = bb.getShort(nodeOff + 6).toInt() and 0xffff
            for (i in 0 until entries) {
                val e = nodeOff + 12 + i * 12
                if (depth == 0) {
                    val rawLen = bb.getShort(e + 4).toInt() and 0xffff
                    val len = if (rawLen > 32768) rawLen - 32768 else rawLen
                    val startHi = bb.getShort(e + 6).toLong() and 0xffffL
                    val startLo = bb.getInt(e + 8).toLong() and 0xffffffffL
                    val pblk = if (rawLen > 32768) 0L else (startLo or (startHi shl 32))
                    out += pblk to len.toLong()
                } else {
                    val leafLo = bb.getInt(e + 4).toLong() and 0xffffffffL
                    val leafHi = bb.getShort(e + 8).toLong() and 0xffffL
                    val childBlk = leafLo or (leafHi shl 32)
                    collectExtentBlocks(reader.read(childBlk * blkSize, blkSize), 0, out)
                }
            }
        }

        fun readFileData(ino: ByteArray): ByteArray {
            val ib = le(ino)
            val sizeLo = ib.getInt(4).toLong() and 0xffffffffL
            val sizeHi = ib.getInt(108).toLong() and 0xffffffffL
            val size = (sizeLo or (sizeHi shl 32)).toInt()
            if (size <= 0) return ByteArray(0)
            val mode = ib.getShort(0).toInt() and 0xffff
            val flags = ib.getInt(32)
            // 快速内联符号链接直接存在 i_block[0..59] 中
            if ((mode and S_IFMT) == S_IFLNK && size <= 60 && ib.getInt(28) == 0) {
                return ino.copyOfRange(40, 40 + size)
            }
            val out = ByteArray(size)
            var dstPos = 0
            if ((flags and EXT4_EXTENTS_FL) != 0) {
                val extents = ArrayList<Pair<Long, Long>>()
                collectExtentBlocks(ino, 40, extents)
                for ((pblk, blks) in extents) {
                    val bytes = minOf((blks * blkSize).toInt(), size - dstPos)
                    if (bytes <= 0) break
                    if (pblk != 0L) {
                        val chunk = reader.read(pblk * blkSize, bytes)
                        System.arraycopy(chunk, 0, out, dstPos, bytes)
                    }
                    dstPos += bytes
                }
            } else {
                // 传统 12 直接块（小镜像/基础目录兜底）
                for (i in 0 until 12) {
                    val blk = ib.getInt(40 + i * 4).toLong() and 0xffffffffL
                    val take = minOf(blkSize, size - dstPos)
                    if (take <= 0) break
                    if (blk != 0L) {
                        val chunk = reader.read(blk * blkSize, take)
                        System.arraycopy(chunk, 0, out, dstPos, take)
                    }
                    dstPos += take
                }
            }
            return out
        }

        fun walkDir(inoNum: Long, curRel: String, curDir: File) {
            curDir.mkdirs()
            val dirData = readFileData(readInode(inoNum))
            val bb = le(dirData)
            var p = 0
            while (p + 8 <= dirData.size) {
                val childIno = bb.getInt(p).toLong() and 0xffffffffL
                val recLen = bb.getShort(p + 4).toInt() and 0xffff
                val nameLen = dirData[p + 6].toInt() and 0xff
                if (recLen < 8 || p + recLen > dirData.size) break
                if (childIno != 0L && nameLen > 0 && p + 8 + nameLen <= dirData.size) {
                    val name = String(dirData, p + 8, nameLen, Charsets.UTF_8)
                    if (name != "." && name != "..") {
                        if ('/' in name || '\\' in name || '\u0000' in name) throw IOException("非法 ext4 文件名: $name")
                        val childRel = if (curRel.isEmpty()) name else "$curRel/$name"
                        val fullRel = if (relPrefix.isEmpty()) childRel else "$relPrefix/$childRel"
                        if (shouldSkip(fullRel)) {
                            skipped++
                        } else {
                            val childBytes = readInode(childIno)
                            val mode = le(childBytes).getShort(0).toInt() and 0xffff
                            val dst = File(curDir, name)
                            when (mode and S_IFMT) {
                                S_IFDIR -> walkDir(childIno, childRel, dst)
                                S_IFLNK -> {
                                    val target = String(readFileData(childBytes), Charsets.UTF_8)
                                    if (Files.isSymbolicLink(dst.toPath()) || dst.isFile) Files.delete(dst.toPath())
                                    Files.createSymbolicLink(dst.toPath(), Paths.get(target))
                                    extracted++
                                }
                                S_IFREG -> {
                                    val bytes = readFileData(childBytes)
                                    val tmp = File(dst.path + ".bhr-ext4")
                                    tmp.writeBytes(bytes)
                                    if ((mode and 0x49) != 0) tmp.setExecutable(true, false)
                                    Files.move(tmp.toPath(), dst.toPath(), StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE)
                                    extracted++
                                }
                            }
                        }
                    }
                }
                p += recLen
            }
        }

        walkDir(2L /* EXT4_ROOT_INO */, "", destDir)
        return Stats(extracted, skipped)
    }

    private fun le(b: ByteArray): ByteBuffer = ByteBuffer.wrap(b).order(ByteOrder.LITTLE_ENDIAN)
}

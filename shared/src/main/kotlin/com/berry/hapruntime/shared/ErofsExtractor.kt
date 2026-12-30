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
 * 纯 Kotlin EROFS 分区映像解包器（支持 HarmonyOS 5/6/7 的 system/vendor/sys_prod/chip_prod/cust）：
 * - 支持 Compact(32B) 与 Extended(64B) inode；
 * - 支持 FLAT_PLAIN、FLAT_INLINE 与 LZ4/LZ4HC 压缩簇（Legacy 8B + Compact 4B/2B VLE 索引，含 0-padding）；
 * - 解包阶段即跳过 `ai_model/llm` 等瘦身黑名单并拦截路径穿越，零原生工具依赖。
 */
object ErofsExtractor {
    private const val EROFS_MAGIC = 0xE0F5E1E2.toInt()
    private const val LAYOUT_PLAIN = 0
    private const val LAYOUT_COMP_LEGACY = 1
    private const val LAYOUT_INLINE = 2
    private const val LAYOUT_COMP_COMPACT = 3

    private const val S_IFMT = 0xF000
    private const val S_IFDIR = 0x4000
    private const val S_IFREG = 0x8000
    private const val S_IFLNK = 0xA000

    data class Stats(val extractedFiles: Int, val skippedFiles: Int)

    fun isErofs(raf: RandomAccessFile, baseOffset: Long = 0L): Boolean {
        if (baseOffset + 1028L > raf.length()) return false
        val b = ByteArray(4)
        raf.seek(baseOffset + 1024L)
        raf.readFully(b)
        return ByteBuffer.wrap(b).order(ByteOrder.LITTLE_ENDIAN).getInt(0) == EROFS_MAGIC
    }

    fun extract(
        raf: RandomAccessFile,
        baseOffset: Long,
        partSize: Long,
        destDir: File,
        relPrefix: String = "",
        shouldSkip: (String) -> Boolean = FirmwareImporter::shouldSkipInSlimMode,
    ): Stats {
        val sb = readAt(raf, baseOffset + 1024L, 128)
        val sbb = le(sb)
        if (sbb.getInt(0) != EROFS_MAGIC) throw IOException("不是有效的 EROFS 超级块")

        val blkSizeBits = sb[12].toInt() and 0xff
        val blkSize = 1 shl blkSizeBits
        val rootNid = sbb.getShort(14).toInt() and 0xffff
        val metaBlkAddr = sbb.getInt(40).toLong() and 0xffffffffL
        val featureIncompat = sbb.getInt(80)
        val lz4ZeroPadding = (featureIncompat and 0x01) != 0
        val metaBase = baseOffset + metaBlkAddr * blkSize
        @Suppress("UNUSED_VARIABLE")
        val unused = partSize

        var extracted = 0
        var skipped = 0

        fun readInode(nid: Long): Inode {
            val pos = metaBase + nid * 32L
            val hdr = le(readAt(raf, pos, 64))
            val format = hdr.getShort(0).toInt() and 0xffff
            val version = format and 1
            val layout = (format ushr 1) and 7
            val xattrCount = hdr.getShort(2).toInt() and 0xffff
            val xattrBytes = if (xattrCount == 0) 0 else 12 + (xattrCount - 1) * 4
            // Linux fs/erofs/erofs_fs.h：Compact 与 Extended inode 的 i_u.raw_blkaddr 均位于偏移 +16
            val rawBlk = hdr.getInt(16).toLong() and 0xffffffffL
            return if (version == 0) {
                Inode(
                    nid = nid,
                    layout = layout,
                    mode = hdr.getShort(4).toInt() and 0xffff,
                    size = hdr.getInt(8).toLong() and 0xffffffffL,
                    rawBlkAddr = rawBlk,
                    inlinePos = pos + 32L + xattrBytes,
                )
            } else {
                Inode(
                    nid = nid,
                    layout = layout,
                    mode = hdr.getShort(4).toInt() and 0xffff,
                    size = hdr.getLong(8),
                    rawBlkAddr = rawBlk,
                    inlinePos = pos + 64L + xattrBytes,
                )
            }
        }

        fun readInodeData(ino: Inode): ByteArray {
            val size = ino.size.toInt()
            if (size <= 0) return ByteArray(0)
            return when (ino.layout) {
                LAYOUT_PLAIN -> readAt(raf, baseOffset + ino.rawBlkAddr * blkSize, size)
                LAYOUT_INLINE -> {
                    val tail = size % blkSize
                    val full = size - tail
                    val out = ByteArray(size)
                    if (full > 0) {
                        val head = readAt(raf, baseOffset + ino.rawBlkAddr * blkSize, full)
                        System.arraycopy(head, 0, out, 0, full)
                    }
                    if (tail > 0) {
                        val tailBytes = readAt(raf, ino.inlinePos, tail)
                        System.arraycopy(tailBytes, 0, out, full, tail)
                    }
                    out
                }
                LAYOUT_COMP_LEGACY, LAYOUT_COMP_COMPACT ->
                    readCompressedInode(raf, baseOffset, blkSize, blkSizeBits, lz4ZeroPadding, ino)
                else -> throw IOException("不支持的 EROFS 数据布局: ${ino.layout}")
            }
        }

        fun walkDir(nid: Long, curRel: String, curDir: File) {
            curDir.mkdirs()
            val dirIno = readInode(nid)
            val data = readInodeData(dirIno)
            var blkOff = 0
            while (blkOff < data.size) {
                val blkEnd = minOf(blkOff + blkSize, data.size)
                if (blkOff + 12 > blkEnd) break
                val bb = le(data)
                val firstNameOff = bb.getShort(blkOff + 8).toInt() and 0xffff
                if (firstNameOff < 12 || blkOff + firstNameOff > blkEnd) break
                val count = firstNameOff / 12
                for (i in 0 until count) {
                    val ent = blkOff + i * 12
                    val childNid = bb.getLong(ent)
                    val nameOff = bb.getShort(ent + 8).toInt() and 0xffff
                    val nextNameOff = if (i + 1 < count) {
                        bb.getShort(ent + 12 + 8).toInt() and 0xffff
                    } else {
                        blkEnd - blkOff
                    }
                    if (nameOff < firstNameOff || nextNameOff < nameOff || blkOff + nextNameOff > blkEnd) continue
                    var nameLen = nextNameOff - nameOff
                    while (nameLen > 0 && data[blkOff + nameOff + nameLen - 1].toInt() == 0) nameLen--
                    val name = String(data, blkOff + nameOff, nameLen, Charsets.UTF_8)
                    if (name.isEmpty() || name == "." || name == "..") continue
                    if ('/' in name || '\\' in name || '\u0000' in name) throw IOException("非法 EROFS 文件名: $name")

                    val childRel = if (curRel.isEmpty()) name else "$curRel/$name"
                    val fullRel = if (relPrefix.isEmpty()) childRel else "$relPrefix/$childRel"
                    if (shouldSkip(fullRel)) {
                        skipped++
                        continue
                    }

                    val child = readInode(childNid)
                    val dst = File(curDir, name)
                    when (child.mode and S_IFMT) {
                        S_IFDIR -> walkDir(childNid, childRel, dst)
                        S_IFLNK -> {
                            val target = String(readInodeData(child), Charsets.UTF_8)
                            if (Files.isSymbolicLink(dst.toPath()) || dst.isFile) Files.delete(dst.toPath())
                            Files.createSymbolicLink(dst.toPath(), Paths.get(target))
                            extracted++
                        }
                        S_IFREG -> {
                            val bytes = readInodeData(child)
                            val tmp = File(dst.path + ".bhr-erofs")
                            tmp.writeBytes(bytes)
                            if ((child.mode and 0x49) != 0) tmp.setExecutable(true, false)
                            Files.move(tmp.toPath(), dst.toPath(), StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE)
                            extracted++
                        }
                    }
                }
                blkOff += blkSize
            }
        }

        walkDir(rootNid.toLong(), "", destDir)
        return Stats(extracted, skipped)
    }

    private data class Inode(
        val nid: Long,
        val layout: Int,
        val mode: Int,
        val size: Long,
        val rawBlkAddr: Long,
        val inlinePos: Long,
    )

    private data class ClusterMeta(val type: Int, val clusterOfs: Int, val pblk: Long)

    /** 解码 EROFS Legacy(8B) / Compact(4B/2B VLE) 压缩簇索引并执行 LZ4 块解压（与 Linux fs/erofs/zmap.c 对齐）。 */
    private fun readCompressedInode(
        raf: RandomAccessFile,
        baseOffset: Long,
        blkSize: Int,
        blkSizeBits: Int,
        lz4ZeroPadding: Boolean,
        ino: Inode,
    ): ByteArray {
        val fileSize = ino.size.toInt()
        val nClusters = (fileSize + blkSize - 1) / blkSize
        // 注意：必须相对于分区起始 baseOffset 做 8B / 32B 对齐，避免嵌套在 update_full_base.zip 非对齐偏移时错位！
        val relInlinePos = ino.inlinePos - baseOffset
        val relHdrPos = (relInlinePos + 7L) and 7L.inv()
        val mapHdr = le(readAt(raf, baseOffset + relHdrPos, 8))
        val advise = mapHdr.getShort(4).toInt() and 0xffff
        val compact2B = (advise and 0x01) != 0

        val clusters = ArrayList<ClusterMeta>(nClusters)
        if (ino.layout == LAYOUT_COMP_LEGACY) {
            val raw = le(readAt(raf, baseOffset + relHdrPos + 8L, nClusters * 8))
            for (i in 0 until nClusters) {
                val o = i * 8
                val diAdvise = raw.getShort(o).toInt() and 0xffff
                val type = diAdvise and 3
                val cofs = raw.getShort(o + 2).toInt() and 0xffff
                val blk = raw.getInt(o + 4).toLong() and 0xffffffffL
                clusters += ClusterMeta(type, cofs, blk)
            }
        } else {
            // Compact VLE 解码（Linux fs/erofs/zmap.c）：
            //   1) compacted_4b_initial：从 relPackBase 起按 8B/2簇 填充至下一个 32 字节对齐边界；
            //   2) compacted_2b：按 32B/16簇（若 compact2B 开启且剩余 >=16 簇）；
            //   3) compacted_4b_end：剩余尾部继续按 8B/2簇。
            val relPackBase = relHdrPos + 8L
            val initial4bClusters = if (!compact2B) {
                nClusters
            } else {
                val mod32 = (relPackBase % 32L).toInt()
                val padClusters = if (mod32 == 0) 0 else ((32 - mod32) / 4)
                minOf(nClusters, padClusters)
            }
            val afterInitial = nClusters - initial4bClusters
            val packs2b = if (compact2B) afterInitial / 16 else 0
            val tail4bClusters = afterInitial - packs2b * 16

            val packs4bInit = (initial4bClusters + 1) / 2
            val packs4bTail = (tail4bClusters + 1) / 2
            val totalMapBytes = packs4bInit * 8 + packs2b * 32 + packs4bTail * 8
            val raw = readAt(raf, baseOffset + relPackBase, totalMapBytes)
            val bb = le(raw)
            val ofsMask = (1 shl blkSizeBits) - 1

            var curOff = 0
            fun decode4bPacks(lclusterCount: Int) {
                var rem = lclusterCount
                while (rem > 0) {
                    val take = minOf(2, rem)
                    // 4B pack（8 字节）：e0(u16), e1(u16), lo(u32 = 该包之前最后一个 HEAD 的物理块号)
                    var lo = bb.getInt(curOff + 4).toLong() and 0xffffffffL
                    for (j in 0 until take) {
                        val v = bb.getShort(curOff + j * 2).toInt() and 0xffff
                        val type = (v ushr blkSizeBits) and 3
                        val cofs = v and ofsMask
                        val pblk = if (type != 2 /* NONHEAD */) {
                            lo += 1L
                            lo
                        } else {
                            lo
                        }
                        clusters += ClusterMeta(type, cofs, pblk)
                    }
                    curOff += 8
                    rem -= take
                }
            }

            fun decode2bPacks(packCount: Int) {
                repeat(packCount) {
                    // 2B pack（32 字节）：16 个 14-bit (type<<12 | cofs) + 末尾 u32 lo
                    var lo = bb.getInt(curOff + 28).toLong() and 0xffffffffL
                    var bitPos = curOff * 8
                    for (j in 0 until 16) {
                        val v = readBitsLe(raw, bitPos, blkSizeBits + 2)
                        bitPos += blkSizeBits + 2
                        val type = (v ushr blkSizeBits) and 3
                        val cofs = v and ofsMask
                        val pblk = if (type != 2) {
                            lo += 1L
                            lo
                        } else {
                            lo
                        }
                        clusters += ClusterMeta(type, cofs, pblk)
                    }
                    curOff += 32
                }
            }

            decode4bPacks(initial4bClusters)
            decode2bPacks(packs2b)
            decode4bPacks(tail4bClusters)
        }

        // 将每个 HEAD 物理块解压后拼接为完整逻辑文件
        val out = ByteArray(fileSize)
        var i = 0
        while (i < nClusters) {
            val c = clusters[i]
            if (c.type == 2) { i++; continue }
            var endLcn = i + 1
            while (endLcn < nClusters && clusters[endLcn].type == 2) endLcn++
            val logicalStart = i * blkSize + c.clusterOfs
            val nextLogicalStart = if (endLcn < nClusters) {
                endLcn * blkSize + clusters[endLcn].clusterOfs
            } else {
                fileSize
            }
            val outLen = (nextLogicalStart - logicalStart).coerceAtLeast(0).coerceAtMost(fileSize - logicalStart)
            if (outLen > 0) {
                val pblkBytes = readAt(raf, baseOffset + c.pblk * blkSize, blkSize)
                if (c.type == 0 /* PLAIN */) {
                    System.arraycopy(pblkBytes, 0, out, logicalStart, minOf(outLen, pblkBytes.size))
                } else {
                    var srcOff = 0
                    if (lz4ZeroPadding) {
                        while (srcOff < pblkBytes.size && pblkBytes[srcOff].toInt() == 0) srcOff++
                    }
                    lz4DecompressBlock(pblkBytes, srcOff, pblkBytes.size - srcOff, out, logicalStart, outLen)
                }
            }
            i = endLcn
        }
        return out
    }

    /** 标准 LZ4 块解压器（兼容 EROFS LZ4 / LZ4HC 压缩簇）。 */
    internal fun lz4DecompressBlock(
        src: ByteArray,
        srcOff: Int,
        srcLen: Int,
        dst: ByteArray,
        dstOff: Int,
        dstLen: Int,
    ): Int {
        var sp = srcOff
        val sEnd = srcOff + srcLen
        var dp = dstOff
        val dEnd = dstOff + dstLen

        while (sp < sEnd && dp < dEnd) {
            val token = src[sp++].toInt() and 0xff
            var litLen = token ushr 4
            if (litLen == 15) {
                while (sp < sEnd) {
                    val b = src[sp++].toInt() and 0xff
                    litLen += b
                    if (b != 255) break
                }
            }
            val copyLit = minOf(litLen, dEnd - dp, sEnd - sp)
            if (copyLit > 0) {
                System.arraycopy(src, sp, dst, dp, copyLit)
                sp += copyLit
                dp += copyLit
            }
            if (dp >= dEnd || sp + 2 > sEnd) break

            val offset = (src[sp].toInt() and 0xff) or ((src[sp + 1].toInt() and 0xff) shl 8)
            sp += 2
            if (offset == 0 || dp - offset < dstOff) break

            var matchLen = (token and 0x0f) + 4
            if ((token and 0x0f) == 15) {
                while (sp < sEnd) {
                    val b = src[sp++].toInt() and 0xff
                    matchLen += b
                    if (b != 255) break
                }
            }
            var mp = dp - offset
            val mEnd = minOf(dp + matchLen, dEnd)
            while (dp < mEnd) dst[dp++] = dst[mp++]
        }
        return dp - dstOff
    }

    private fun readBitsLe(buf: ByteArray, bitPos: Int, count: Int): Int {
        var res = 0
        for (i in 0 until count) {
            val bp = bitPos + i
            val bit = (buf[bp ushr 3].toInt() ushr (bp and 7)) and 1
            res = res or (bit shl i)
        }
        return res
    }

    private fun readAt(raf: RandomAccessFile, pos: Long, len: Int): ByteArray {
        val b = ByteArray(len)
        raf.seek(pos)
        raf.readFully(b)
        return b
    }

    private fun le(b: ByteArray): ByteBuffer = ByteBuffer.wrap(b).order(ByteOrder.LITTLE_ENDIAN)
}

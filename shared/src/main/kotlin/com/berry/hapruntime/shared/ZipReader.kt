package com.berry.hapruntime.shared

import java.io.Closeable
import java.io.EOFException
import java.io.File
import java.io.IOException
import java.io.RandomAccessFile
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.zip.DataFormatException
import java.util.zip.Inflater

/**
 * 面向不可信 .hap / .hsp / .app 包的安全只读 ZIP 解析器。
 * 强制校验 EOCD、Central Directory 边界、条目数量上限并阻断 Zip Slip 路径穿越。
 */
class ZipReader(file: File) : Closeable {
    class Entry(
        val nameBytes: ByteArray,
        val cdHeader: ByteArray,
        val dataOffset: Long,
        val compressedSize: Long,
        val uncompressedSize: Long,
        val method: Int,
        val crc32: Int,
    ) {
        val name: String = String(nameBytes, Charsets.UTF_8)

        /** 鸿蒙 HAP 代码条目（直接 mmap 执行，签名时必须置于包前部并按 4 KB 页对齐）。 */
        val isCodeEntry: Boolean
            get() = method == METHOD_STORED && (
                name.startsWith("libs/") ||
                    name.endsWith(".so") ||
                    name.endsWith(".abc") ||
                    name.endsWith(".an") ||
                    ".so." in name
                )
    }

    private val raf = RandomAccessFile(file, "r")
    val entries: List<Entry>
    val centralDirOffset: Long
    val centralDirSize: Long
    val fileLength: Long = raf.length()

    init {
        try {
            if (fileLength < 22) throw IOException("不是有效的 ZIP/HAP 文件（长度不足）")
            val tailLen = minOf(fileLength, 65557L).toInt()
            val tail = le(readBytes(fileLength - tailLen, tailLen))
            val eocdPos = (tailLen - 22 downTo 0).firstOrNull {
                tail.getInt(it) == SIG_EOCD &&
                    (tail.getShort(it + 20).toInt() and 0xffff) == tailLen - 22 - it
            } ?: throw IOException("未找到 ZIP EOCD，不是有效的 HAP 文件")

            val entryCount = tail.getShort(eocdPos + 10).toInt() and 0xffff
            val cdSize = tail.getInt(eocdPos + 12).toLong() and 0xffffffffL
            val cdOff = tail.getInt(eocdPos + 16).toLong() and 0xffffffffL
            val eocdFilePos = fileLength - tailLen + eocdPos

            if (entryCount == 0xffff || entryCount > MAX_ENTRIES) {
                throw IOException("不支持的 ZIP64 或条目数超限: $entryCount")
            }
            if (cdSize > MAX_CD_SIZE || cdOff < 0 || cdOff + cdSize != eocdFilePos) {
                throw IOException("ZIP Central Directory 边界损坏")
            }
            centralDirOffset = cdOff
            centralDirSize = cdSize

            val cdBytes = readBytes(cdOff, cdSize.toInt())
            val cd = le(cdBytes)
            val list = ArrayList<Entry>(entryCount)
            var p = 0
            repeat(entryCount) {
                if (p + 46 > cdSize || cd.getInt(p) != SIG_CD) throw IOException("ZIP Central Directory 条目损坏")
                fun u16(off: Int) = cd.getShort(p + off).toInt() and 0xffff
                val flags = u16(8)
                if (flags and 1 != 0) throw IOException("不支持加密的 HAP 包")
                val method = u16(10)
                val crc = cd.getInt(p + 16)
                val comp = cd.getInt(p + 20).toLong() and 0xffffffffL
                val uncomp = cd.getInt(p + 24).toLong() and 0xffffffffL
                val nameLen = u16(28)
                val extraLen = u16(30)
                val commentLen = u16(32)
                val localOff = cd.getInt(p + 42).toLong() and 0xffffffffL
                val next = p + 46 + nameLen + extraLen + commentLen
                if (next > cdSize || localOff + 30 > cdOff) throw IOException("ZIP 条目越界")

                val nameRaw = cdBytes.copyOfRange(p + 46, p + 46 + nameLen)
                validateSafeEntryPath(String(nameRaw, Charsets.UTF_8))

                val lh = le(readBytes(localOff, 30))
                if (lh.getInt(0) != SIG_LOCAL) throw IOException("ZIP Local File Header 损坏")
                val dataOff = localOff + 30 +
                    (lh.getShort(26).toInt() and 0xffff) +
                    (lh.getShort(28).toInt() and 0xffff)
                if (dataOff + comp > cdOff) throw IOException("ZIP 条目数据区越界")

                list += Entry(
                    nameBytes = nameRaw,
                    cdHeader = cdBytes.copyOfRange(p, p + 46),
                    dataOffset = dataOff,
                    compressedSize = comp,
                    uncompressedSize = uncomp,
                    method = method,
                    crc32 = crc,
                )
                p = next
            }
            entries = list
        } catch (t: Throwable) {
            raf.close()
            throw t
        }
    }

    fun find(name: String): Entry? = entries.firstOrNull { it.name == name }

    fun readBytes(offset: Long, length: Int): ByteArray {
        if (offset < 0 || length < 0 || offset + length > fileLength) {
            throw IOException("读取区间越界: offset=$offset len=$length size=$fileLength")
        }
        val buf = ByteArray(length)
        raf.seek(offset)
        raf.readFully(buf)
        return buf
    }

    fun readEntryBytes(entry: Entry, maxBytes: Int = MAX_SMALL_ENTRY_BYTES): ByteArray {
        if (entry.uncompressedSize > maxBytes) {
            throw IOException("条目 ${entry.name} 解压体积超出上限 (${entry.uncompressedSize} > $maxBytes)")
        }
        val out = java.io.ByteArrayOutputStream(entry.uncompressedSize.toInt().coerceAtLeast(0))
        var total = 0L
        streamEntry(entry) { chunk, n ->
            total += n
            if (total > maxBytes) throw IOException("条目 ${entry.name} 实际解压体积超出上限 $maxBytes")
            out.write(chunk, 0, n)
        }
        return out.toByteArray()
    }

    fun readEntryText(name: String, maxBytes: Int = MAX_SMALL_ENTRY_BYTES): String? {
        val e = find(name) ?: return null
        return String(readEntryBytes(e, maxBytes), Charsets.UTF_8)
    }

    fun streamEntry(entry: Entry, sink: (ByteArray, Int) -> Unit) {
        val inBuf = ByteArray(65536)
        var left = entry.compressedSize
        raf.seek(entry.dataOffset)
        val inflater = when (entry.method) {
            METHOD_STORED -> null
            METHOD_DEFLATED -> Inflater(true)
            else -> throw IOException("条目 ${entry.name} 使用了不支持的压缩方法 ${entry.method}")
        }
        val outBuf = if (inflater != null) ByteArray(65536) else null
        try {
            while (left > 0) {
                val n = minOf(inBuf.size.toLong(), left).toInt()
                val read = raf.read(inBuf, 0, n)
                if (read <= 0) throw EOFException("条目 ${entry.name} 数据截断")
                left -= read
                if (inflater == null) {
                    sink(inBuf, read)
                } else {
                    inflater.setInput(inBuf, 0, read)
                    while (true) {
                        val k = inflater.inflate(outBuf!!)
                        if (k > 0) sink(outBuf, k) else break
                    }
                }
            }
        } catch (e: DataFormatException) {
            throw IOException("条目 ${entry.name} Deflate 数据损坏", e)
        } finally {
            inflater?.end()
        }
    }

    override fun close() = raf.close()

    companion object {
        const val METHOD_STORED = 0
        const val METHOD_DEFLATED = 8
        private const val SIG_EOCD = 0x06054b50
        private const val SIG_CD = 0x02014b50
        private const val SIG_LOCAL = 0x04034b50
        private const val MAX_ENTRIES = 65000
        private const val MAX_CD_SIZE = 64L shl 20
        private const val MAX_SMALL_ENTRY_BYTES = 16 shl 20

        /** 强制校验归档路径安全，阻断 Zip Slip（..、绝对路径、反斜杠、NUL 字节）。 */
        fun validateSafeEntryPath(path: String) {
            if (path.isEmpty() || '\u0000' in path || '\\' in path || path.startsWith('/')) {
                throw IOException("非法归档路径: $path")
            }
            for (seg in path.split('/')) {
                if (seg == "..") throw IOException("检测到路径穿越 (Zip Slip): $path")
            }
        }

        internal fun le(b: ByteArray): ByteBuffer = ByteBuffer.wrap(b).order(ByteOrder.LITTLE_ENDIAN)
    }
}

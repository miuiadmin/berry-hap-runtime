package com.berry.hapruntime.shared

import java.io.IOException
import java.nio.ByteBuffer
import java.nio.ByteOrder

/**
 * OpenHarmony / HarmonyOS 二进制资源索引表 (`resources.index`) 解析器。
 * 同时兼容 RestoolV2（HarmonyOS 5/6/7，DATA 区块索引）与 RestoolV1（OpenHarmony 经典格式），
 * 用于在未启动鸿蒙运行时时直接提取应用的真实中英文名称、图标路径与启动页配置。
 */
class ResourcesIndex private constructor(
    val version: String,
    private val byId: Map<Int, List<Candidate>>,
    private val namesById: Map<Int, String>,
) {
    data class KeyParam(val type: Int, val value: Int)
    data class Candidate(val params: List<KeyParam>, val value: String)

    /** 按偏好语言/地区解析资源值（默认优先简体中文 zh，其次无限定默认项）。 */
    fun resolve(resId: Int, preferredLang: String = "zh"): String? {
        val list = byId[resId] ?: return null
        if (list.isEmpty()) return null
        return list.maxByOrNull { score(it.params, preferredLang) }?.value
    }

    fun resourceName(resId: Int): String? = namesById[resId]

    fun allIds(): Set<Int> = byId.keys

    private fun score(params: List<KeyParam>, preferredLang: String): Int {
        if (params.isEmpty()) return 10 // base 默认资源作为兜底
        var s = 0
        for (p in params) {
            when (p.type) {
                KEY_LANGUAGE -> {
                    val lang = decodeAscii2(p.value)
                    s += if (lang.equals(preferredLang, ignoreCase = true)) 100
                    else if (lang.equals("en", ignoreCase = true)) 20
                    else -50
                }
                KEY_COLOR_MODE -> {
                    // 默认浅色图标优先（0=dark, 1=light 或按 OHOS 枚举）
                    s += if (p.value == 1) 5 else 0
                }
                KEY_SCREEN_DENSITY -> {
                    // 高分辨率图标优先
                    s += (p.value.coerceIn(0, 640)) / 40
                }
            }
        }
        return s
    }

    companion object {
        private const val HEADER_VERSION_LEN = 128
        private const val KEY_LANGUAGE = 0
        private const val KEY_COLOR_MODE = 4
        private const val KEY_SCREEN_DENSITY = 3

        fun parse(bytes: ByteArray): ResourcesIndex {
            if (bytes.size < HEADER_VERSION_LEN + 8) {
                throw IOException("resources.index 长度不足: ${bytes.size}")
            }
            val version = readCString(bytes, 0, HEADER_VERSION_LEN)
            val buf = ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN)
            return if (version.startsWith("RestoolV2") || hasTag(bytes, 140, "KEYS")) {
                parseV2(version, bytes, buf)
            } else {
                parseV1(version, bytes, buf)
            }
        }

        /**
         * RestoolV2（HarmonyOS 6.x/7.x 实测格式）：
         * - 0..127: version
         * - 128..131: fileSize
         * - 132..135: keyConfigCount
         * - 136..139: dataOffset (指向 "DATA" 区块)
         * - 140..: "KEYS" 区块 + "IDSS" 区块
         * - dataOffset..: "DATA" 区块（条目 -> (keyIdx, valueOffset) -> u16 len + UTF-8 字符串）
         */
        private fun parseV2(version: String, bytes: ByteArray, buf: ByteBuffer): ResourcesIndex {
            val fileSize = buf.getInt(128)
            val dataOff = buf.getInt(136)
            if (fileSize <= 0 || fileSize > bytes.size || dataOff < 140 || dataOff + 12 > bytes.size) {
                throw IOException("RestoolV2 resources.index 头校验失败")
            }

            // 1. 解析 KEYS 区块（位置 140）
            val keyConfigs = ArrayList<List<KeyParam>>()
            var pos = 140
            if (hasTag(bytes, pos, "KEYS")) {
                pos += 4
                val keysBlockSize = buf.getInt(pos); pos += 4
                val keysCount = buf.getInt(pos); pos += 4
                val keysEnd = (140 + 8 + keysBlockSize).coerceAtMost(dataOff)
                if (keysCount == 0) {
                    keyConfigs += emptyList<KeyParam>()
                } else {
                    for (i in 0 until keysCount) {
                        if (pos + 8 > keysEnd) break
                        val paramCount = buf.getInt(pos + 4)
                        pos += 8
                        val params = ArrayList<KeyParam>(paramCount.coerceAtLeast(0))
                        for (k in 0 until paramCount) {
                            if (pos + 8 > keysEnd) break
                            val kt = buf.getInt(pos)
                            val kv = buf.getInt(pos + 4)
                            pos += 8
                            params += KeyParam(kt, kv)
                        }
                        keyConfigs += params
                    }
                }
            }
            if (keyConfigs.isEmpty()) keyConfigs += emptyList<KeyParam>()

            // 2. 解析 IDSS 区块以提取资源名（可选辅助信息）
            val namesById = HashMap<Int, String>()
            val idssPos = findTag(bytes, 140, dataOff, "IDSS")
            if (idssPos >= 0 && idssPos + 16 <= dataOff) {
                val idssSize = buf.getInt(idssPos + 4)
                val typeCount = buf.getInt(idssPos + 8)
                val idssEnd = (idssPos + idssSize).coerceAtMost(dataOff)
                var ip = idssPos + 16
                for (t in 0 until typeCount) {
                    if (ip + 12 > idssEnd) break
                    val typeBlockSize = buf.getInt(ip + 4)
                    val itemCount = buf.getInt(ip + 8)
                    val nextType = (ip + typeBlockSize).coerceAtMost(idssEnd)
                    var ep = ip + 12
                    for (i in 0 until itemCount) {
                        if (ep + 12 > nextType) break
                        val rid = buf.getInt(ep)
                        val nameLen = buf.getInt(ep + 8)
                        ep += 12
                        if (nameLen < 0 || ep + nameLen > nextType) break
                        namesById[rid] = String(bytes, ep, nameLen, Charsets.UTF_8)
                        ep += nameLen
                    }
                    ip = nextType
                }
            }

            // 3. 解析 DATA 区块（核心：resId -> 各限定符下的资源字符串/文件路径）
            if (!hasTag(bytes, dataOff, "DATA")) {
                throw IOException("RestoolV2 缺少 DATA 区块，偏移 $dataOff")
            }
            val itemCount = buf.getInt(dataOff + 8)
            val byId = LinkedHashMap<Int, MutableList<Candidate>>(itemCount.coerceAtLeast(16))
            var dp = dataOff + 12
            for (i in 0 until itemCount) {
                if (dp + 12 > bytes.size) throw IOException("RestoolV2 DATA 条目越界")
                val rid = buf.getInt(dp)
                val entrySize = buf.getInt(dp + 4)
                val valueCount = buf.getInt(dp + 8)
                if (entrySize < 12 || dp + entrySize > bytes.size) {
                    throw IOException("RestoolV2 DATA 条目大小异常: $entrySize")
                }
                val list = byId.getOrPut(rid) { ArrayList(valueCount.coerceAtLeast(1)) }
                for (j in 0 until valueCount) {
                    val vp = dp + 12 + j * 8
                    if (vp + 8 > dp + entrySize) break
                    val keyIdx = buf.getInt(vp)
                    val valOff = buf.getInt(vp + 4)
                    if (valOff < 0 || valOff + 2 > bytes.size) continue
                    val vLen = buf.getShort(valOff).toInt() and 0xffff
                    if (valOff + 2 + vLen > bytes.size) continue
                    val str = trimTrailingNul(bytes, valOff + 2, vLen)
                    val params = keyConfigs.getOrElse(keyIdx) { emptyList() }
                    list += Candidate(params, str)
                }
                dp += entrySize
            }
            return ResourcesIndex(version, byId, namesById)
        }

        /**
         * RestoolV1（OpenHarmony 4.x/5.x 经典格式）：
         * - 0..127: version
         * - 128..131: fileSize
         * - 132..135: keyCount
         * - 136..: N 个 "KEYS" 区块，每个指向一个 "IDSS" 区块，IDSS 中 (resId, dataOffset) 指向 DataItem。
         */
        private fun parseV1(version: String, bytes: ByteArray, buf: ByteBuffer): ResourcesIndex {
            val keyCount = buf.getInt(132)
            if (keyCount < 0 || keyCount > 10000) throw IOException("RestoolV1 keyCount 异常: $keyCount")
            var pos = 136
            val keys = ArrayList<Pair<Int, List<KeyParam>>>(keyCount)
            for (i in 0 until keyCount) {
                if (pos + 12 > bytes.size || !hasTag(bytes, pos, "KEYS")) {
                    throw IOException("RestoolV1 KEYS 区块损坏，偏移 $pos")
                }
                val idssOff = buf.getInt(pos + 4)
                val paramCount = buf.getInt(pos + 8)
                pos += 12
                val params = ArrayList<KeyParam>(paramCount.coerceAtLeast(0))
                for (k in 0 until paramCount) {
                    if (pos + 8 > bytes.size) throw IOException("RestoolV1 KeyParam 截断")
                    params += KeyParam(buf.getInt(pos), buf.getInt(pos + 4))
                    pos += 8
                }
                keys += idssOff to params
            }

            val byId = LinkedHashMap<Int, MutableList<Candidate>>()
            val namesById = HashMap<Int, String>()
            for ((idssOff, params) in keys) {
                if (idssOff < 0 || idssOff + 8 > bytes.size || !hasTag(bytes, idssOff, "IDSS")) continue
                val count = buf.getInt(idssOff + 4)
                for (j in 0 until count) {
                    val ep = idssOff + 8 + j * 8
                    if (ep + 8 > bytes.size) break
                    val rid = buf.getInt(ep)
                    val dataOff = buf.getInt(ep + 4)
                    if (dataOff < 0 || dataOff + 14 > bytes.size) continue
                    // DataItem: size(u32), resType(u32), resId(u32), valueLen(u16), valueBytes..., nameLen(u16), nameBytes...
                    val vLen = buf.getShort(dataOff + 12).toInt() and 0xffff
                    if (dataOff + 14 + vLen > bytes.size) continue
                    val value = trimTrailingNul(bytes, dataOff + 14, vLen)
                    byId.getOrPut(rid) { ArrayList() } += Candidate(params, value)
                    val nameOff = dataOff + 14 + vLen
                    if (nameOff + 2 <= bytes.size) {
                        val nLen = buf.getShort(nameOff).toInt() and 0xffff
                        if (nameOff + 2 + nLen <= bytes.size) {
                            namesById.putIfAbsent(rid, trimTrailingNul(bytes, nameOff + 2, nLen))
                        }
                    }
                }
            }
            return ResourcesIndex(version, byId, namesById)
        }

        private fun hasTag(b: ByteArray, off: Int, tag: String): Boolean {
            if (off < 0 || off + tag.length > b.size) return false
            for (i in tag.indices) if (b[off + i].toInt().toChar() != tag[i]) return false
            return true
        }

        private fun findTag(b: ByteArray, from: Int, to: Int, tag: String): Int {
            val limit = (to - tag.length).coerceAtMost(b.size - tag.length)
            for (p in from..limit) if (hasTag(b, p, tag)) return p
            return -1
        }

        private fun readCString(b: ByteArray, off: Int, maxLen: Int): String {
            var end = off
            val limit = (off + maxLen).coerceAtMost(b.size)
            while (end < limit && b[end].toInt() != 0) end++
            return String(b, off, end - off, Charsets.UTF_8)
        }

        private fun trimTrailingNul(b: ByteArray, off: Int, len: Int): String {
            var n = len
            while (n > 0 && b[off + n - 1].toInt() == 0) n--
            return String(b, off, n, Charsets.UTF_8)
        }

        private fun decodeAscii2(v: Int): String {
            val c1 = ((v shr 8) and 0xff).toChar()
            val c2 = (v and 0xff).toChar()
            return if (c1.isLetter() && c2.isLetter()) "$c1$c2" else ""
        }
    }
}

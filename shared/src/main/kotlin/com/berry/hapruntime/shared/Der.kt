package com.berry.hapruntime.shared

import java.io.ByteArrayOutputStream
import java.math.BigInteger
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.TimeZone

/** 极简 ASN.1 DER 编码器，用于机端生成 X.509 证书与 PKCS#7 签名块。 */
internal object Der {
    fun tlv(tag: Int, vararg parts: ByteArray): ByteArray {
        val len = parts.sumOf { it.size }
        val out = ByteArrayOutputStream(len + 8)
        out.write(tag)
        when {
            len < 128 -> out.write(len)
            len < 256 -> {
                out.write(0x81)
                out.write(len)
            }
            len < 65536 -> {
                out.write(0x82)
                out.write(len shr 8)
                out.write(len)
            }
            else -> {
                out.write(0x83)
                out.write(len shr 16)
                out.write(len shr 8)
                out.write(len)
            }
        }
        parts.forEach { out.write(it) }
        return out.toByteArray()
    }

    fun seq(vararg parts: ByteArray): ByteArray = tlv(0x30, *parts)
    fun octets(b: ByteArray): ByteArray = tlv(0x04, b)
    fun utf8(s: String): ByteArray = tlv(0x0c, s.toByteArray(Charsets.UTF_8))
    fun int(v: Int): ByteArray = tlv(0x02, BigInteger.valueOf(v.toLong()).toByteArray())
    fun int(v: BigInteger): ByteArray = tlv(0x02, v.toByteArray())
    fun bits(b: ByteArray, unused: Int = 0): ByteArray = tlv(0x03, byteArrayOf(unused.toByte()), b)

    fun oid(dotted: String): ByteArray {
        val nums = dotted.split('.').map { it.toLong() }
        val out = ByteArrayOutputStream()
        out.write((nums[0] * 40 + nums[1]).toInt())
        for (i in 2 until nums.size) {
            var v = nums[i]
            val stack = ByteArray(10)
            var n = 0
            stack[n++] = (v and 0x7f).toByte()
            v = v ushr 7
            while (v > 0) {
                stack[n++] = ((v and 0x7f) or 0x80).toByte()
                v = v ushr 7
            }
            for (k in n - 1 downTo 0) out.write(stack[k].toInt())
        }
        return tlv(0x06, out.toByteArray())
    }

    fun time(d: Date): ByteArray {
        val cal = java.util.Calendar.getInstance(TimeZone.getTimeZone("UTC")).apply { time = d }
        val year = cal.get(java.util.Calendar.YEAR)
        val generalized = year < 1950 || year >= 2050
        val fmt = SimpleDateFormat(if (generalized) "yyyyMMddHHmmss'Z'" else "yyMMddHHmmss'Z'", Locale.US)
        fmt.timeZone = TimeZone.getTimeZone("UTC")
        return tlv(if (generalized) 0x18 else 0x17, fmt.format(d).toByteArray(Charsets.US_ASCII))
    }
}

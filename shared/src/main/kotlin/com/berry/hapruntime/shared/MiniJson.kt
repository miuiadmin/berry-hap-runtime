package com.berry.hapruntime.shared

import java.io.IOException

/** 保留字面格式的数字包装，避免序列化 JSON 时丢失整数/浮点形态。 */
data class JsonNum(val raw: String) {
    fun toLong(): Long = raw.toLong()
    fun toInt(): Int = raw.toInt()
    override fun toString(): String = raw
}

/**
 * 零外部依赖的轻量 JSON 解析与序列化器。
 * 用于解析 .hap 内 module.json、layered_image.json 以及读写安全信任表与空间元数据。
 */
object MiniJson {
    fun parse(text: String): Any? {
        val p = Parser(text)
        val v = p.value()
        p.skipWs()
        if (p.pos != text.length) throw IOException("JSON 尾部存在多余字符，位置 ${p.pos}")
        return v
    }

    fun stringify(value: Any?): String = StringBuilder().also { writeValue(it, value) }.toString()

    private fun writeValue(sb: StringBuilder, v: Any?) {
        when (v) {
            null -> sb.append("null")
            is Boolean -> sb.append(if (v) "true" else "false")
            is JsonNum -> sb.append(v.raw)
            is Number -> sb.append(v.toString())
            is String -> writeString(sb, v)
            is Map<*, *> -> {
                sb.append('{')
                var first = true
                for ((k, item) in v) {
                    if (!first) sb.append(',')
                    first = false
                    writeString(sb, k.toString())
                    sb.append(':')
                    writeValue(sb, item)
                }
                sb.append('}')
            }
            is Iterable<*> -> {
                sb.append('[')
                var first = true
                for (item in v) {
                    if (!first) sb.append(',')
                    first = false
                    writeValue(sb, item)
                }
                sb.append(']')
            }
            else -> writeString(sb, v.toString())
        }
    }

    private fun writeString(sb: StringBuilder, s: String) {
        sb.append('"')
        for (ch in s) {
            when (ch) {
                '"' -> sb.append("\\\"")
                '\\' -> sb.append("\\\\")
                '\b' -> sb.append("\\b")
                '\u000C' -> sb.append("\\f")
                '\n' -> sb.append("\\n")
                '\r' -> sb.append("\\r")
                '\t' -> sb.append("\\t")
                else -> if (ch.code < 0x20) {
                    sb.append("\\u").append(ch.code.toString(16).padStart(4, '0'))
                } else {
                    sb.append(ch)
                }
            }
        }
        sb.append('"')
    }

    private class Parser(private val s: String) {
        var pos = 0

        fun skipWs() {
            while (pos < s.length && s[pos] in " \t\r\n") pos++
        }

        fun value(): Any? {
            skipWs()
            if (pos >= s.length) throw IOException("JSON 意外结束")
            return when (s[pos]) {
                '{' -> obj()
                '[' -> arr()
                '"' -> str()
                't' -> expect("true", true)
                'f' -> expect("false", false)
                'n' -> expect("null", null)
                '-', in '0'..'9' -> num()
                else -> throw IOException("JSON 非法字符 '${s[pos]}'，位置 $pos")
            }
        }

        private fun obj(): Map<String, Any?> {
            pos++ // '{'
            val out = LinkedHashMap<String, Any?>()
            skipWs()
            if (pos < s.length && s[pos] == '}') {
                pos++
                return out
            }
            while (true) {
                skipWs()
                if (pos >= s.length || s[pos] != '"') throw IOException("JSON 对象键必须是字符串，位置 $pos")
                val k = str()
                skipWs()
                if (pos >= s.length || s[pos] != ':') throw IOException("JSON 对象缺少 ':'，位置 $pos")
                pos++
                out[k] = value()
                skipWs()
                if (pos >= s.length) throw IOException("JSON 对象未闭合")
                when (s[pos]) {
                    ',' -> pos++
                    '}' -> {
                        pos++
                        return out
                    }
                    else -> throw IOException("JSON 对象分隔符错误 '${s[pos]}'，位置 $pos")
                }
            }
        }

        private fun arr(): List<Any?> {
            pos++ // '['
            val out = ArrayList<Any?>()
            skipWs()
            if (pos < s.length && s[pos] == ']') {
                pos++
                return out
            }
            while (true) {
                out += value()
                skipWs()
                if (pos >= s.length) throw IOException("JSON 数组未闭合")
                when (s[pos]) {
                    ',' -> pos++
                    ']' -> {
                        pos++
                        return out
                    }
                    else -> throw IOException("JSON 数组分隔符错误 '${s[pos]}'，位置 $pos")
                }
            }
        }

        private fun str(): String {
            pos++ // '"'
            val sb = StringBuilder()
            while (pos < s.length) {
                val ch = s[pos++]
                when (ch) {
                    '"' -> return sb.toString()
                    '\\' -> {
                        if (pos >= s.length) throw IOException("JSON 字符串转义截断")
                        when (val e = s[pos++]) {
                            '"' -> sb.append('"')
                            '\\' -> sb.append('\\')
                            '/' -> sb.append('/')
                            'b' -> sb.append('\b')
                            'f' -> sb.append('\u000C')
                            'n' -> sb.append('\n')
                            'r' -> sb.append('\r')
                            't' -> sb.append('\t')
                            'u' -> {
                                if (pos + 4 > s.length) throw IOException("JSON \\u 转义截断")
                                val code = s.substring(pos, pos + 4).toIntOrNull(16)
                                    ?: throw IOException("JSON 非法 \\u 转义")
                                sb.append(code.toChar())
                                pos += 4
                            }
                            else -> throw IOException("JSON 未知转义 '\\$e'")
                        }
                    }
                    else -> sb.append(ch)
                }
            }
            throw IOException("JSON 字符串未闭合")
        }

        private fun num(): JsonNum {
            val start = pos
            if (s[pos] == '-') pos++
            if (pos >= s.length || s[pos] !in '0'..'9') throw IOException("JSON 非法数字，位置 $start")
            while (pos < s.length && s[pos] in '0'..'9') pos++
            if (pos < s.length && s[pos] == '.') {
                pos++
                if (pos >= s.length || s[pos] !in '0'..'9') throw IOException("JSON 小数部分缺失")
                while (pos < s.length && s[pos] in '0'..'9') pos++
            }
            if (pos < s.length && (s[pos] == 'e' || s[pos] == 'E')) {
                pos++
                if (pos < s.length && (s[pos] == '+' || s[pos] == '-')) pos++
                if (pos >= s.length || s[pos] !in '0'..'9') throw IOException("JSON 指数部分缺失")
                while (pos < s.length && s[pos] in '0'..'9') pos++
            }
            return JsonNum(s.substring(start, pos))
        }

        private fun expect(lit: String, v: Any?): Any? {
            if (!s.startsWith(lit, pos)) throw IOException("JSON 期望 '$lit'，位置 $pos")
            pos += lit.length
            return v
        }
    }
}

package com.camtransmitter.transport.rtmp

import java.io.ByteArrayOutputStream

/**
 * 最小 AMF0 编解码。
 *
 * 服务端只做「播放」这一半，所以真正需要解析的只有命令报文里最前面那几个值
 * （命令名、事务号），以及 `play` 后面那个用不上的流名 —— 但它们仍然必须能
 * **完整跳过**，否则一个多出来一个字段就会把后面的解析全带偏。
 *
 * 编码侧只覆盖我们真会发的那几种：`_result` / `onStatus` / `onMetaData`。
 *
 * 遇到不认识的类型一律抛 [AmfException]，由 `RtmpSession` 收掉并断开**这一条**连接。
 * 绝不能让它冒到服务器层 —— 一个坏客户端不该影响别的观看端。
 */
object Amf0 {

    class AmfException(message: String) : Exception(message)

    sealed class Value {
        data class Num(val value: Double) : Value()
        data class Bool(val value: Boolean) : Value()
        data class Str(val value: String) : Value()
        object Null : Value()
        object Undefined : Value()
        data class Obj(val fields: Map<String, Value>) : Value()
        data class EcmaArray(val fields: Map<String, Value>) : Value()
        data class StrictArray(val items: List<Value>) : Value()
    }

    // ---------------------------------------------------------------- 编码

    class Writer {
        private val out = ByteArrayOutputStream(128)

        fun number(v: Double) {
            out.write(0x00)
            val bits = java.lang.Double.doubleToLongBits(v)
            for (i in 7 downTo 0) out.write(((bits ushr (i * 8)) and 0xFF).toInt())
        }

        fun boolean(v: Boolean) {
            out.write(0x01)
            out.write(if (v) 1 else 0)
        }

        fun string(s: String) {
            val b = s.toByteArray(Charsets.UTF_8)
            if (b.size > 0xFFFF) throw AmfException("AMF0 字符串太长：${b.size}")
            out.write(0x02)
            u16(b.size)
            out.write(b)
        }

        fun nullValue() {
            out.write(0x05)
        }

        /** 对象 / ECMA 数组里的一项的**键**。不带类型标记。 */
        fun key(name: String) {
            val b = name.toByteArray(Charsets.UTF_8)
            if (b.size > 0xFFFF) throw AmfException("AMF0 键太长：${b.size}")
            u16(b.size)
            out.write(b)
        }

        fun objectStart() {
            out.write(0x03)
        }

        /** 对象和 ECMA 数组的结束标记都是 `00 00 09`。 */
        fun objectEnd() {
            out.write(0)
            out.write(0)
            out.write(0x09)
        }

        /**
         * ECMA 数组头。**count 只是提示**，解析方仍要读到结束标记为止 ——
         * 有些实现写的 count 根本不准。
         */
        fun ecmaArrayStart(count: Int) {
            out.write(0x08)
            u32(count)
        }

        fun toByteArray(): ByteArray = out.toByteArray()

        private fun u16(v: Int) {
            out.write((v ushr 8) and 0xFF)
            out.write(v and 0xFF)
        }

        private fun u32(v: Int) {
            out.write((v ushr 24) and 0xFF)
            out.write((v ushr 16) and 0xFF)
            out.write((v ushr 8) and 0xFF)
            out.write(v and 0xFF)
        }
    }

    // ---------------------------------------------------------------- 解码

    class Reader(
        private val buf: ByteArray,
        start: Int = 0,
        private val end: Int = buf.size,
    ) {
        var pos: Int = start
            private set

        val hasMore: Boolean get() = pos < end

        fun readString(): String {
            val type = readByte()
            if (type != 0x02) throw AmfException("期望 AMF0 字符串，实际类型 0x%02X".format(type))
            return readUtf8(readU16())
        }

        fun readNumber(): Double {
            val type = readByte()
            if (type != 0x00) throw AmfException("期望 AMF0 数字，实际类型 0x%02X".format(type))
            return readDouble()
        }

        fun readValue(): Value {
            return when (val type = readByte()) {
                0x00 -> Value.Num(readDouble())
                0x01 -> Value.Bool(readByte() != 0)
                0x02 -> Value.Str(readUtf8(readU16()))
                0x03 -> Value.Obj(readEntries())
                0x05 -> Value.Null
                0x06 -> Value.Undefined
                // Reference：类型 + 2 字节索引，没有内容可读
                0x07 -> { readU16(); Value.Undefined }
                0x08 -> { readU32(); Value.EcmaArray(readEntries()) }
                // ObjectEnd 只应出现在 entries 循环里；单独出现按 Undefined 处理
                0x09 -> Value.Undefined
                0x0A -> Value.StrictArray(readStrictArray())
                // Date：8 字节毫秒 + 2 字节时区
                0x0B -> { readDouble(); readU16(); Value.Undefined }
                0x0C -> Value.Str(readUtf8(readU32()))
                // Unsupported（如 AMF0 的 XML）
                0x0D -> Value.Undefined
                // XMLDocument：u32 长度 + 内容
                0x0F -> { skip(readU32()); Value.Undefined }
                // TypedObject：u16 类名 + 普通对象内容
                0x10 -> { skip(readU16()); Value.Obj(readEntries()) }
                // AMF3 命令我们会另行拒绝（消息类型 17），这里不该出现
                0x11 -> throw AmfException("不支持 AMF3 值")
                else -> throw AmfException("不认识的 AMF0 类型 0x%02X".format(type))
            }
        }

        private fun readEntries(): Map<String, Value> {
            val map = LinkedHashMap<String, Value>()
            while (true) {
                val keyLen = readU16()
                if (keyLen == 0) {
                    val marker = readByte()
                    if (marker == 0x09) return map
                    throw AmfException("对象结束标记不对：0x%02X".format(marker))
                }
                val key = readUtf8(keyLen)
                map[key] = readValue()
            }
        }

        private fun readStrictArray(): List<Value> {
            val count = readU32()
            // 上限防止坏客户端让我们分配一个巨大的列表
            if (count > 1024) throw AmfException("AMF0 数组元素太多：$count")
            val items = ArrayList<Value>(count)
            repeat(count) { items.add(readValue()) }
            return items
        }

        private fun readByte(): Int {
            if (pos >= end) throw AmfException("AMF0 数据提前结束")
            return buf[pos++].toInt() and 0xFF
        }

        private fun readU16(): Int = (readByte() shl 8) or readByte()

        private fun readU32(): Int =
            (readByte() shl 24) or (readByte() shl 16) or (readByte() shl 8) or readByte()

        private fun readDouble(): Double {
            var bits = 0L
            repeat(8) { bits = (bits shl 8) or readByte().toLong() }
            return java.lang.Double.longBitsToDouble(bits)
        }

        private fun readUtf8(len: Int): String {
            if (len < 0 || pos + len > end) throw AmfException("AMF0 字符串越界：len=$len")
            val s = String(buf, pos, len, Charsets.UTF_8)
            pos += len
            return s
        }

        private fun skip(n: Int) {
            if (n < 0 || pos + n > end) throw AmfException("AMF0 跳过越界：$n")
            pos += n
        }
    }
}

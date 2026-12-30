package com.berry.hapruntime.shared

import java.io.ByteArrayOutputStream
import java.io.IOException
import java.nio.ByteBuffer
import java.nio.ByteOrder

/**
 * ARM64 guest C 库 (`ld-musl-aarch64.so.1`) 的 `svc #0` 静态改写器与原件恢复器。
 *
 * 相对固定 4 KB 对齐的实现，这里将宿主页大小 ([hostPageSize]，4096 或 16384) 参数化，
 * 保证 `.stubs` 可执行页在 Android 15/16/17 的 4 KB 与 16 KB 页内核上都能无错映射。
 */
object MuslPatcher {
    data class PatchResult(
        val patchedLibc: ByteArray,
        val stubs: ByteArray,
        val patchedSites: Int,
        val skippedSites: Int,
        val alignedEndVa: Long,
    )

    private const val ELF_MAGIC = 0x464c457f
    private const val PT_LOAD = 1
    private const val PF_X = 1
    private const val INSN_SVC_0 = 0xd4000001.toInt()
    private const val INSN_B_MASK = 0xfc000000.toInt()
    private const val INSN_B_OP = 0x14000000
    private const val INSN_BL_OP = 0x94000000.toInt()
    private const val INSN_NOP = 0xd503201f.toInt()

    /**
     * 扫描 [pristineLibc] 可执行段中的 `svc #0`，将属于 [interceptedSyscalls] 或无法静态确定编号的调用
     * 改写为跳向紧跟 libc 末尾（按 [hostPageSize] 对齐）的 `.stubs` 页，经公共跳板进入运行时 [rtEntryAddr]。
     */
    fun patch(
        pristineLibc: ByteArray,
        rtEntryAddr: Long,
        interceptedSyscalls: Set<Int>,
        hostPageSize: Int = 4096,
    ): PatchResult {
        require(hostPageSize == 4096 || hostPageSize == 16384) {
            "仅支持 4096 或 16384 字节页大小，收到: $hostPageSize"
        }
        val out = pristineLibc.copyOf()
        val b = ByteBuffer.wrap(out).order(ByteOrder.LITTLE_ENDIAN)
        if (out.size < 64 || b.getInt(0) != ELF_MAGIC) {
            throw IOException("不是有效的 ARM64 ELF 动态库")
        }
        val phOff = b.getLong(32).toInt()
        val phNum = b.getShort(56).toInt() and 0xffff
        data class Seg(val type: Int, val flags: Int, val off: Long, val va: Long, val fsz: Long, val msz: Long)
        val segs = (0 until phNum).map { i ->
            val p = phOff + i * 56
            Seg(b.getInt(p), b.getInt(p + 4), b.getLong(p + 8), b.getLong(p + 16), b.getLong(p + 32), b.getLong(p + 40))
        }
        val loads = segs.filter { it.type == PT_LOAD }
        if (loads.isEmpty()) throw IOException("ELF 缺少 PT_LOAD 段")

        val pageMask = (hostPageSize - 1).toLong()
        val endVa = (loads.maxOf { it.va + it.msz } + pageMask) and pageMask.inv()

        val stubs = ByteArrayOutputStream()
        fun emit(vararg insns: Int) {
            val bb = ByteBuffer.allocate(insns.size * 4).order(ByteOrder.LITTLE_ENDIAN)
            insns.forEach { bb.putInt(it) }
            stubs.write(bb.array())
        }
        fun branch(opcode: Int, deltaBytes: Long): Int {
            if (deltaBytes < -(1L shl 27) || deltaBytes >= (1L shl 27) || (deltaBytes and 3L) != 0L) {
                throw IOException("ARM64 分支偏移超出 ±128 MB 范围: $deltaBytes")
            }
            return opcode or ((deltaBytes shr 2).toInt() and 0x03ffffff)
        }

        // .stubs 头部布局：
        //   +0: u64 rtEntryAddr (运行时校验此值与自身 rt_entry 一致)
        //   +8: stp x16, x17, [sp, #-16]! ; ldr x16, [pc, #-12] ; br x16 ; nop
        stubs.write(ByteBuffer.allocate(8).order(ByteOrder.LITTLE_ENDIAN).putLong(rtEntryAddr).array())
        emit(
            0xa9bf47f0.toInt(), // stp x16, x17, [sp, #-16]!
            0x58000010 or ((-3 and 0x7ffff) shl 5), // ldr x16, literal(+0)
            0xd61f0200.toInt(), // br x16
            INSN_NOP,
        )

        var patchedCount = 0
        var skippedCount = 0
        for (seg in loads) {
            if ((seg.flags and PF_X) == 0) continue
            val fileOff = seg.off.toInt()
            val wordCount = (seg.fsz / 4L).toInt()
            for (i in 0 until wordCount) {
                if (b.getInt(fileOff + i * 4) != INSN_SVC_0) continue
                // 向前最多 23 条指令回溯 mov x8/w8, #imm 确定静态 syscall 编号
                var nr = -1
                for (k in 1..23) {
                    if (i < k) break
                    val prev = b.getInt(fileOff + (i - k) * 4)
                    val movMask = prev and 0xffe0001f.toInt()
                    if (movMask == 0xd2800008.toInt() || movMask == 0x52800008) {
                        nr = (prev ushr 5) and 0xffff
                        break
                    }
                    // 若中间修改了 x8/w8 但不是立即数（mov reg / add / sub），放弃静态判定转入拦截
                    if ((prev and 31) == 8) {
                        val op = (prev ushr 24) and 0x7f
                        if (op == 0x2a || op == 0x11 || op == 0x0b) break
                    }
                }
                if (nr >= 0 && nr !in interceptedSyscalls) {
                    skippedCount++
                    continue
                }
                val stubOff = stubs.size()
                val siteVa = seg.va + i * 4L
                val stubVa = endVa + stubOff
                // stub: stp x29, x30, [sp, #-16]! ; bl common(+8) ; ldp x29, x30, [sp], #16 ; b site+4
                emit(
                    0xa9bf7bfd.toInt(),
                    branch(INSN_BL_OP, 8L - (stubOff + 4L)),
                    0xa8c17bfd.toInt(),
                    branch(INSN_B_OP, (siteVa + 4L) - (stubVa + 12L)),
                )
                b.putInt(fileOff + i * 4, branch(INSN_B_OP, stubVa - siteVa))
                patchedCount++
            }
        }
        return PatchResult(out, stubs.toByteArray(), patchedCount, skippedCount, endVa)
    }

    /** 将已被改写过的 libc 恢复为原件（任何跳向 ELF 末尾之后的 `b` 指令还原为 `svc #0`）。 */
    fun restorePristine(patchedLibc: ByteArray, hostPageSize: Int = 4096): ByteArray {
        val out = patchedLibc.copyOf()
        val b = ByteBuffer.wrap(out).order(ByteOrder.LITTLE_ENDIAN)
        if (out.size < 64 || b.getInt(0) != ELF_MAGIC) throw IOException("不是有效的 ELF")
        val phOff = b.getLong(32).toInt()
        val phNum = b.getShort(56).toInt() and 0xffff
        val loadOffsets = (0 until phNum).map { phOff + it * 56 }.filter { b.getInt(it) == PT_LOAD }
        val pageMask = (hostPageSize - 1).toLong()
        val endVa = (loadOffsets.maxOf { b.getLong(it + 16) + b.getLong(it + 40) } + pageMask) and pageMask.inv()
        for (p in loadOffsets) {
            if ((b.getInt(p + 4) and PF_X) == 0) continue
            val off = b.getLong(p + 8).toInt()
            val va = b.getLong(p + 16)
            val words = (b.getLong(p + 32) / 4L).toInt()
            for (i in 0 until words) {
                val insn = b.getInt(off + i * 4)
                if ((insn and INSN_B_MASK) == INSN_B_OP) {
                    val target = va + i * 4L + ((insn shl 6 shr 6) * 4L)
                    if (target >= endVa) b.putInt(off + i * 4, INSN_SVC_0)
                }
            }
        }
        return out
    }
}

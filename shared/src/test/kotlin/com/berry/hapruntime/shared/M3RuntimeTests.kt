package com.berry.hapruntime.shared

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File
import java.io.FileOutputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.file.Files
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

class M3RuntimeTests {
    @get:Rule
    val tmp = TemporaryFolder()

    @Test
    fun parseUpdateBinTlv5PartitionTable() {
        // 构造合法的 update.bin TLV type=5 头部（包含 system 和 vendor 两个 87 字节分区记录）
        val parts = listOf(
            Triple("system", 4096L, ByteArray(32) { 0x11 }),
            Triple("/vendor", 2048L, ByteArray(32) { 0x22 }),
        )
        val bodyLen = parts.size * 87
        val header = ByteArray(1024)
        val b = ByteBuffer.wrap(header).order(ByteOrder.LITTLE_ENDIAN)
        b.putShort(0, 5) // TLV type = 5
        b.putShort(2, bodyLen.toShort())
        parts.forEachIndexed { idx, (name, sz, sha) ->
            val o = 4 + idx * 87
            val nb = name.toByteArray()
            System.arraycopy(nb, 0, header, o, nb.size)
            b.putLong(o + 47, sz)
            System.arraycopy(sha, 0, header, o + 55, 32)
        }

        val totalSize = 10000L
        val parsed = FirmwareImporter.parseUpdateBinPartitions(header, totalSize)
        assertEquals(2, parsed.size)
        assertEquals("system", parsed[0].name)
        assertEquals(4096L, parsed[0].size)
        assertEquals(totalSize - 4096L - 2048L, parsed[0].offset)
        assertEquals("vendor", parsed[1].name)
        assertEquals(2048L, parsed[1].size)
        assertEquals(totalSize - 2048L, parsed[1].offset)
    }

    @Test
    fun importSlimRootfsZipSkipsLlmPatchesMuslAndInjectsCa() {
        val store = SpaceStore(tmp.newFolder("bhr-spaces"))
        store.createPrimarySpace("default", "默认空间", "init")

        // 构造最小合成 ARM64 ld-musl ELF（1 处拦截 getuid=174）
        val fakeMusl = ByteArray(4096)
        val mb = ByteBuffer.wrap(fakeMusl).order(ByteOrder.LITTLE_ENDIAN)
        mb.putInt(0, 0x464c457f)
        mb.putLong(32, 64L)
        mb.putShort(56, 1)
        mb.putInt(64, 1); mb.putInt(68, 5); mb.putLong(72, 0L); mb.putLong(80, 0L); mb.putLong(96, 1024L); mb.putLong(104, 1024L)
        mb.putInt(0x200, 0xd2800008.toInt() or (174 shl 5))
        mb.putInt(0x204, 0xd4000001.toInt())

        val rootfsZip = tmp.newFile("openharmony-slim.zip")
        ZipOutputStream(FileOutputStream(rootfsZip)).use { z ->
            fun add(name: String, bytes: ByteArray) {
                z.putNextEntry(ZipEntry(name))
                z.write(bytes)
                z.closeEntry()
            }
            add("system/bin/init", byteArrayOf(0x7f, 'E'.code.toByte(), 'L'.code.toByte(), 'F'.code.toByte()))
            add("system/lib/ld-musl-aarch64.so.1", fakeMusl)
            add("system/etc/security/trusted_root_ca.json", "{}".toByteArray())
            add("system/etc/security/trusted_apps_sources.json", """{"trust-app-source":[]}""".toByteArray())
            // 应当在瘦身导入阶段被自动跳过的超大 LLM 模型文件
            add("sys_prod/variant/region_comm/china/ai_model/llm/model.bin", ByteArray(64))
        }

        val keysDir = File(tmp.root, "keys")
        val summary = FirmwareImporter.importRootfsZip(
            store = store,
            spaceId = "default",
            zipFile = rootfsZip,
            overlayFiles = mapOf("vendor/etc/init.bhr.cfg" to "{}".toByteArray()),
            rtEntryAddr = 0x2000004000L,
            interceptedCalls = setOf(174),
            hostPageSize = 16384,
            keysDir = keysDir,
        )

        assertEquals(4, summary.extractedFiles)
        assertEquals(1, summary.skippedFiles)
        assertEquals(1, summary.muslPatchedSites)
        assertEquals(16384, summary.hostPageSize)

        val root = File(store.spaceDir("default"), "root")
        assertTrue(File(root, "system/lib/ld-musl-aarch64.so.1.stubs").isFile)
        assertTrue(File(root, "vendor/etc/init.bhr.cfg").isFile)
        assertFalse("4.7GB LLM 目录不应落盘", File(root, "sys_prod/variant/region_comm/china/ai_model/llm/model.bin").exists())
        assertTrue("顶层 /init 符号链接应建立", Files.isSymbolicLink(File(root, "init").toPath()))
        assertTrue("CA 信任表应已注入本机根证书", File(root, "system/etc/security/trusted_root_ca.json").readText().contains("Berry HAP Local Root"))
    }

    @Test
    fun runtimeLauncherDetectsBootProgressPhantomKillsAndLauncherFocusReturn() {
        val healthyLog = """
            [init] Start service samgr
            [init] bootevent.samgr.ready=true
            [init] Start service render_service
            [init] bootevent.render.ready=true
            [init] bootevent.boot.completed=true
        """.trimIndent()
        val ok = RuntimeLauncher.parseBootLog(healthyLog)
        assertTrue(ok.bootCompleted)
        assertEquals(100, ok.percent)
        assertEquals("render_service", ok.lastService)
        assertNull(ok.fatalReason)

        val phantomLog = """
            [init] Service 'render_service' (pid 101) exited with signal 9
            [init] Service 'render_service' (pid 102) exited with signal 9
            [init] Service 'render_service' (pid 103) exited with signal 9
        """.trimIndent()
        val killed = RuntimeLauncher.parseBootLog(phantomLog)
        assertFalse(killed.bootCompleted)
        assertNotNull("连续 3 次 SIGKILL 必须识别为 Phantom Process 强杀", killed.fatalReason)
        assertTrue(killed.fatalReason!!.contains("render_service"))

        assertEquals(RuntimeLauncher.InstallOutcome.OK, RuntimeLauncher.classifyBmInstallOutput("install bundle successfully."))
        assertEquals(RuntimeLauncher.InstallOutcome.PROFILE_DIR_PERMISSION, RuntimeLauncher.classifyBmInstallOutput("error: 9568404 failed to verify delivery sign profile"))
        assertEquals(RuntimeLauncher.InstallOutcome.NEEDS_RESIGN, RuntimeLauncher.classifyBmInstallOutput("error: 9568258 certificate not trusted"))

        assertFalse(RuntimeLauncher.hasReturnedToHiddenLauncher("com.berry.hapi", "com.berry.hapi"))
        assertTrue(RuntimeLauncher.hasReturnedToHiddenLauncher("com.ohos.sceneboard", "com.berry.hapi"))
    }
}

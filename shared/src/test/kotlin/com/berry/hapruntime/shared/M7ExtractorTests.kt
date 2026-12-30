package com.berry.hapruntime.shared

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File
import java.io.RandomAccessFile
import java.nio.file.Files

class M7ExtractorTests {
    @get:Rule
    val tmp = TemporaryFolder()

    private fun fixture(name: String): File {
        // Gradle :shared:test 的工作目录在 shared/，向上一层找 build/test-fixtures/
        val candidates = listOf(
            File("../build/test-fixtures/$name"),
            File("build/test-fixtures/$name"),
        )
        return candidates.firstOrNull { it.isFile } ?: candidates[0]
    }

    @Test
    fun extractRealMkfsErofsRawAndLz4Images() {
        val rawImg = fixture("system.erofs.raw.img")
        val lz4Img = fixture("system.erofs.lz4.img")
        if (!rawImg.isFile || !lz4Img.isFile) {
            println("跳过真实 EROFS 测试（请先运行 bash tests/gen-m7-fs-fixtures.sh）")
            return
        }
        val expectedBig = ("BERRY-EROFS-LZ4-LINE-0123456789\n").repeat(650).toByteArray()

        for ((label, img) in listOf("raw" to rawImg, "lz4hc" to lz4Img)) {
            val out = tmp.newFolder("erofs-$label")
            RandomAccessFile(img, "r").use { raf ->
                assertTrue("$label 应被识别为 EROFS", ErofsExtractor.isErofs(raf, 0L))
                val st = ErofsExtractor.extract(raf, 0L, img.length(), out, relPrefix = "system")
                assertTrue("$label 解包文件数应 >= 4", st.extractedFiles >= 4)
            }
            val initFile = File(out, "bin/init")
            assertTrue("$label/bin/init 必须存在且可执行", initFile.isFile && initFile.canExecute())
            assertTrue(initFile.readText().contains("bhr-init-ok"))
            val link = File(out, "bin/init-link")
            assertTrue("$label/bin/init-link 应保留符号链接", Files.isSymbolicLink(link.toPath()))
            assertEquals("init", Files.readSymbolicLink(link.toPath()).toString())
            assertArrayEquals("$label/etc/big.txt (20 KB 多簇内容) 必须逐字节还原", expectedBig, File(out, "etc/big.txt").readBytes())
        }
    }

    @Test
    fun extractRealAndroidSparseExt4Image() {
        val sparseImg = fixture("vendor.ext4.sparse.img")
        if (!sparseImg.isFile) {
            println("跳过真实 Sparse ext4 测试")
            return
        }
        val out = tmp.newFolder("ext4-vendor")
        RandomAccessFile(sparseImg, "r").use { raf ->
            assertTrue("应识别为 Sparse/ext4", Ext4Extractor.isExt4OrSparse(raf, 0L))
            val st = Ext4Extractor.extract(raf, 0L, out, relPrefix = "vendor")
            assertTrue("应提取 >= 3 个文件", st.extractedFiles >= 3)
        }
        val so = File(out, "lib64/test.so")
        assertTrue(so.isFile && so.canExecute())
        assertEquals("vendor-hal-payload-ok", so.readText())
        val link = File(out, "lib64/test-link.so")
        assertTrue(Files.isSymbolicLink(link.toPath()))
        assertEquals("test.so", Files.readSymbolicLink(link.toPath()).toString())
        val blob = File(out, "lib64/blob.bin").readBytes()
        assertEquals(18000, blob.size)
        for (i in blob.indices) assertEquals((i and 0xff).toByte(), blob[i])
    }

    @Test
    fun importRealUpdateFullBaseZipEndToEnd() {
        val updateZip = fixture("update_full_base.zip")
        if (!updateZip.isFile) {
            println("跳过真实 update_full_base.zip 测试")
            return
        }
        val store = SpaceStore(tmp.newFolder("bhr-update-spaces"))
        store.createPrimarySpace("default", "默认空间", "init")
        val keysDir = File(tmp.root, "keys")

        val summary = FirmwareImporter.importRootfsZip(
            store = store,
            spaceId = "default",
            zipFile = updateZip,
            overlayFiles = mapOf("vendor/etc/init.bhr.cfg" to "{\"ok\":true}".toByteArray()),
            rtEntryAddr = 0x2000004000L,
            interceptedCalls = setOf(174),
            hostPageSize = 4096,
            keysDir = keysDir,
        )

        assertEquals("phone", summary.detectedKind)
        assertTrue("应至少跳过 1 个 LLM 目录文件", summary.skippedFiles >= 1)
        val root = File(store.spaceDir("default"), "root")
        assertTrue(File(root, "system/bin/init").isFile)
        assertTrue(File(root, "vendor/lib64/test.so").isFile)
        assertTrue(File(root, "vendor/etc/init.bhr.cfg").isFile)
        assertFalse("4.7GB LLM 目录绝不能被展开", File(root, "sys_prod/variant/region_comm/china/ai_model/llm/model.bin").exists())
        assertTrue("本机 CA 必须注入到从 EROFS 解出的 trusted_root_ca.json",
            File(root, "system/etc/security/trusted_root_ca.json").readText().contains("Berry HAP Local Root"))
    }
}

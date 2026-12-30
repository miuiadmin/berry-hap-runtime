package com.berry.hapruntime.shared

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File
import java.io.FileOutputStream
import java.io.IOException
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.file.Files
import java.util.zip.CRC32
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

class SharedCoreTests {
    @get:Rule
    val tmp = TemporaryFolder()

    private fun makeSyntheticHap(
        file: File,
        bundleName: String = "com.example.demo",
        extraEntries: Map<String, Pair<ByteArray, Boolean>> = emptyMap(),
    ) {
        val moduleJson = """
            {
              "app": {
                "bundleName": "$bundleName",
                "versionName": "1.2.3",
                "versionCode": 123,
                "compileSdkType": "HarmonyOS",
                "targetAPIVersion": 60101024,
                "minAPIVersion": 60100023,
                "label": "Demo App",
                "icon": "resources/base/media/icon.png"
              },
              "module": {
                "name": "entry",
                "type": "entry",
                "mainElement": "MainAbility",
                "deviceTypes": ["phone", "tablet"],
                "abilities": [
                  {
                    "name": "MainAbility",
                    "startWindowIcon": "resources/base/media/splash.png",
                    "startWindowBackground": "#112233",
                    "skills": [
                      {"uris": [{"scheme": "demo", "host": "open"}]}
                    ]
                  }
                ],
                "requestPermissions": [
                  {"name": "ohos.permission.INTERNET"}
                ]
              }
            }
        """.trimIndent().toByteArray(Charsets.UTF_8)

        val fakeAbc = "PANDA\u0000\u0000\u0000".toByteArray() + ByteArray(5000) { (it and 0xff).toByte() }
        val fakeSo = byteArrayOf(0x7f, 'E'.code.toByte(), 'L'.code.toByte(), 'F'.code.toByte()) + ByteArray(8192) { 0x42 }
        val fakePng = byteArrayOf(0x89.toByte(), 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 1, 2, 3, 4)

        ZipOutputStream(FileOutputStream(file)).use { z ->
            fun put(name: String, data: ByteArray, stored: Boolean) {
                val e = ZipEntry(name)
                if (stored) {
                    e.method = ZipEntry.STORED
                    e.size = data.size.toLong()
                    e.compressedSize = data.size.toLong()
                    e.crc = CRC32().apply { update(data) }.value
                }
                z.putNextEntry(e)
                z.write(data)
                z.closeEntry()
            }
            put("module.json", moduleJson, stored = false)
            put("ets/modules.abc", fakeAbc, stored = true)
            put("libs/arm64-v8a/libdemo.so", fakeSo, stored = true)
            put("resources/base/media/icon.png", fakePng, stored = true)
            put("resources/base/media/splash.png", fakePng, stored = true)
            for ((k, v) in extraEntries) put(k, v.first, v.second)
        }
    }

    @Test(expected = IOException::class)
    fun zipReaderBlocksZipSlip() {
        val f = tmp.newFile("evil.hap")
        makeSyntheticHap(f, extraEntries = mapOf("../escape.txt" to ("bad".toByteArray() to false)))
        ZipReader(f).use { /* should throw */ }
    }

    @Test
    fun parseAndSignSyntheticHap() {
        val raw = tmp.newFile("demo-unsigned.hap")
        val signed = tmp.newFile("demo-signed.hap")
        makeSyntheticHap(raw)

        val meta = HapParser.parse(raw)
        assertEquals("com.example.demo", meta.bundleName)
        assertEquals("Demo App", meta.label)
        assertEquals("MainAbility", meta.mainAbility)
        assertEquals(listOf("ohos.permission.INTERNET"), meta.permissions)
        assertEquals(listOf("arm64-v8a"), meta.nativeAbis)
        assertEquals(listOf("demo"), meta.deepLinkSchemes)
        assertEquals("#112233", meta.startWindowBackground)
        assertFalse(meta.isSigned)
        assertNotNull(meta.iconBytes)
        assertNotNull(meta.startWindowIconBytes)

        val keyDir = File(tmp.root, "keys")
        val keys = HapSigner.loadOrCreateKeys(keyDir)
        // 验证二次加载幂等且不重新生成
        val keys2 = HapSigner.loadOrCreateKeys(keyDir)
        assertEquals(keys.leafSerial, keys2.leafSerial)
        assertArrayEquals(keys.rootCertDer, keys2.rootCertDer)

        val signedMeta = HapSigner.signHap(raw, signed, keys)
        assertTrue(signedMeta.isSigned)
        assertTrue(HapSigner.isSigned(signed))

        // 验证重签后的包仍可被 ZipReader 与 HapParser 完整读取，且代码段按 4 KB 页对齐
        ZipReader(signed).use { z ->
            for (e in z.entries) {
                if (e.isCodeEntry) {
                    assertEquals("代码条目 ${e.name} 必须按 4096 对齐", 0L, e.dataOffset % 4096L)
                }
            }
        }
        val reparsed = HapParser.parse(signed)
        assertEquals("com.example.demo", reparsed.bundleName)
        assertTrue(reparsed.isSigned)
    }

    @Test
    fun signerTrustInjectionIsIdempotentAndPreservesExistingEntries() {
        val secDir = tmp.newFolder("security")
        File(secDir, "trusted_root_ca.json").writeText("""{"C=CN, O=Existing, CN=KeepMe":"PEM"}""")
        File(secDir, "trusted_apps_sources.json").writeText("""{"trust-app-source":[{"name":"existing"}]}""")

        val keys = HapSigner.loadOrCreateKeys(File(tmp.root, "sign-keys"))
        assertTrue(HapSigner.ensureTrusted(secDir, keys))
        assertFalse("二次注入必须幂等返回 false", HapSigner.ensureTrusted(secDir, keys))

        val roots = MiniJson.parse(File(secDir, "trusted_root_ca.json").readText()) as Map<*, *>
        assertTrue(roots.containsKey("C=CN, O=Existing, CN=KeepMe"))
        assertEquals(2, roots.size)

        val sources = (MiniJson.parse(File(secDir, "trusted_apps_sources.json").readText()) as Map<*, *>)["trust-app-source"] as List<*>
        assertEquals(2, sources.size)
    }

    @Test
    fun muslPatcherSupports4kAnd16kPagesAndRestoresPristine() {
        for (pageSize in listOf(4096, 16384)) {
            // 构造最小合法 ARM64 ELF（1 个可执行 PT_LOAD 段，含 2 个 svc #0：getuid=174 被拦截，getpid=172 跳过）
            val elf = ByteArray(4096)
            val b = ByteBuffer.wrap(elf).order(ByteOrder.LITTLE_ENDIAN)
            b.putInt(0, 0x464c457f) // magic
            b.putLong(32, 64L) // e_phoff
            b.putShort(56, 1) // e_phnum
            // PT_LOAD at offset 64
            b.putInt(64, 1) // p_type = PT_LOAD
            b.putInt(68, 5) // p_flags = PF_R | PF_X
            b.putLong(72, 0L) // p_offset
            b.putLong(80, 0L) // p_vaddr
            b.putLong(96, 1024L) // p_filesz
            b.putLong(104, 1024L) // p_memsz

            // 代码位 1（@ 0x200）：mov x8, #174 (getuid) ; svc #0 -> 必须被改写
            b.putInt(0x200, 0xd2800008.toInt() or (174 shl 5))
            b.putInt(0x204, 0xd4000001.toInt())
            // 代码位 2（@ 0x210）：mov x8, #172 (getpid) ; svc #0 -> 未在拦截集合，保持 svc #0
            b.putInt(0x210, 0xd2800008.toInt() or (172 shl 5))
            b.putInt(0x214, 0xd4000001.toInt())

            val rtEntry = 0x2000001000L
            val res = MuslPatcher.patch(elf, rtEntry, setOf(174), hostPageSize = pageSize)
            assertEquals(1, res.patchedSites)
            assertEquals(1, res.skippedSites)
            assertEquals(pageSize.toLong(), res.alignedEndVa)
            assertEquals(rtEntry, ByteBuffer.wrap(res.stubs).order(ByteOrder.LITTLE_ENDIAN).getLong(0))

            // 确认位 1 已被改为向 endVa 之后的 B 指令，位 2 仍为 svc #0
            val pb = ByteBuffer.wrap(res.patchedLibc).order(ByteOrder.LITTLE_ENDIAN)
            assertFalse(pb.getInt(0x204) == 0xd4000001.toInt())
            assertEquals(0xd4000001.toInt(), pb.getInt(0x214))

            // 还原原件应逐字节与输入一致
            val restored = MuslPatcher.restorePristine(res.patchedLibc, hostPageSize = pageSize)
            assertArrayEquals("pageSize=$pageSize 还原原件必须逐字节一致", elf, restored)
        }
    }

    @Test
    fun spaceStoreMultiSpaceCloningAndReversibleOverlay() {
        val store = SpaceStore(tmp.newFolder("bhr-root"))
        val main = store.createPrimarySpace("default", "默认空间", "hash-v1", nowMs = 1000L)
        assertEquals("default", main.id)

        // 模拟底座已有原始系统文件
        val origFile = File(store.spaceDir("default"), "root/vendor/etc/audio.xml")
        origFile.parentFile.mkdirs()
        origFile.writeText("<orig/>")

        // 铺设 v1 覆盖层：替换 audio.xml + 新增 init.bhr.cfg
        store.applyOverlay(
            "default",
            mapOf(
                "vendor/etc/audio.xml" to "<patched/>".toByteArray(),
                "vendor/etc/init.bhr.cfg" to "{}".toByteArray(),
            ),
            newPartsHash = "hash-v2",
        )
        assertEquals("<patched/>", origFile.readText())
        assertTrue(File(store.spaceDir("default"), "original/vendor/etc/audio.xml").isFile)

        // 铺设 v2 覆盖层：不再覆盖 audio.xml -> 应自动还原 <orig/>
        store.applyOverlay(
            "default",
            mapOf("vendor/etc/init.bhr.cfg" to "{\"v\":2}".toByteArray()),
            newPartsHash = "hash-v3",
        )
        assertEquals("<orig/>", origFile.readText())
        assertEquals("hash-v3", store.loadSpace("default")!!.partsHash)

        // 克隆多开空间：验证只读 system 为符号链接，data 独立
        val work = store.createClonedSpace("default", "work", "工作空间", nowMs = 2000L)
        assertEquals("default", work.baseId)
        assertTrue(Files.isSymbolicLink(File(store.spaceDir("work"), "root/system").toPath()))
        assertFalse(Files.isSymbolicLink(File(store.spaceDir("work"), "root/data").toPath()))

        // 验证应用桌面元数据缓存与列表查询
        val raw = tmp.newFile("app.hap")
        makeSyntheticHap(raw)
        val meta = HapParser.parse(raw)
        store.cacheInstalledApp("work", meta, nowMs = 3000L)
        val listed = store.listInstalledApps("work")
        assertEquals(1, listed.size)
        assertEquals("Demo App", listed[0].label)
        assertTrue(listed[0].hasIcon)
        assertEquals(0, store.listInstalledApps("default").size)
    }

    @Test
    fun realHarmonyOsHapParseAndSignRoundtrip() {
        val realHap = File("/Users/murongcheng/code/hapi-hmos/entry/build/default/outputs/default/entry-default-unsigned.hap")
        if (!realHap.isFile) {
            println("跳过本机真包测试（文件不存在）: $realHap")
            return
        }
        val meta = HapParser.parse(realHap)
        println("真包解析结果: bundle=${meta.bundleName}, label=${meta.label}, ability=${meta.mainAbility}, " +
            "version=${meta.versionName}(${meta.versionCode}), iconBytes=${meta.iconBytes?.size}, " +
            "bg=${meta.layeredBackgroundBytes?.size}, fg=${meta.layeredForegroundBytes?.size}, " +
            "splash=${meta.startWindowIconBytes?.size}, splashBg=${meta.startWindowBackground}")

        assertEquals("com.berry.hapi", meta.bundleName)
        assertEquals("Hapi", meta.label)
        assertEquals("EntryAbility", meta.mainAbility)
        assertEquals("HarmonyOS", meta.compileSdkType)
        assertEquals(60101024L, meta.targetApiVersion)
        assertFalse(meta.isSigned)
        assertNotNull("应成功解析分层图标背景 PNG", meta.layeredBackgroundBytes)
        assertNotNull("应成功解析分层图标前景 PNG", meta.layeredForegroundBytes)
        assertNotNull("应成功解析启动页图标 PNG", meta.startWindowIconBytes)
        assertEquals("#FFFFFF", meta.startWindowBackground)
        assertTrue(meta.nativeAbis.contains("arm64-v8a"))
        assertTrue(meta.permissions.contains("ohos.permission.INTERNET"))
        assertTrue(meta.deepLinkSchemes.contains("hapi"))

        // 验证对真实 HarmonyOS 6.1.1 .hap 的机端 HAP v3 + fs-verity 签名闭环
        val signedOut = tmp.newFile("berry-hapi-signed.hap")
        val keys = HapSigner.loadOrCreateKeys(File(tmp.root, "real-keys"))
        val signedMeta = HapSigner.signHap(realHap, signedOut, keys)
        assertTrue(signedMeta.isSigned)
        assertTrue(HapSigner.isSigned(signedOut))

        val reparsed = HapParser.parse(signedOut)
        assertEquals("com.berry.hapi", reparsed.bundleName)
        assertEquals("Hapi", reparsed.label)
        assertTrue(reparsed.isSigned)

        // 验证所有原生库与 .abc 在签名后均按 4 KB 页对齐
        ZipReader(signedOut).use { z ->
            var codeCount = 0
            for (e in z.entries) {
                if (e.isCodeEntry) {
                    assertEquals("真包代码条目 ${e.name} 必须按 4096 对齐", 0L, e.dataOffset % 4096L)
                    codeCount++
                }
            }
            assertTrue("真包应包含多个已对齐代码条目", codeCount > 5)
            println("真包机端签名验证通过: size=${signedOut.length()} bytes, alignedCodeEntries=$codeCount")
        }
    }
}

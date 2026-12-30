package com.berry.hapruntime.shared

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File
import java.io.FileOutputStream
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

class M8PackageBundleTests {
    @get:Rule
    val tmp = TemporaryFolder()

    private fun buildModuleHap(file: File, bundleName: String, moduleName: String, moduleType: String, label: String) {
        val json = """
            {
              "app": {
                "bundleName": "$bundleName",
                "versionName": "2.0.0",
                "versionCode": 200,
                "label": "$label"
              },
              "module": {
                "name": "$moduleName",
                "type": "$moduleType",
                "mainElement": "EntryAbility",
                "abilities": [{"name": "EntryAbility"}]
              }
            }
        """.trimIndent().toByteArray()
        ZipOutputStream(FileOutputStream(file)).use { z ->
            z.putNextEntry(ZipEntry("module.json"))
            z.write(json)
            z.closeEntry()
        }
    }

    @Test
    fun prepareMultiModuleAppPackExtractsAndSignsAllModules() {
        val entryHap = tmp.newFile("entry-unsigned.hap")
        val libHsp = tmp.newFile("shared-unsigned.hsp")
        buildModuleHap(entryHap, "com.berry.multi", "entry", "entry", "Multi App")
        buildModuleHap(libHsp, "com.berry.multi", "common_lib", "shared", "Common Lib")

        val appPack = tmp.newFile("multi-release.app")
        ZipOutputStream(FileOutputStream(appPack)).use { z ->
            z.putNextEntry(ZipEntry("pack.info"))
            z.write("{}".toByteArray())
            z.closeEntry()
            z.putNextEntry(ZipEntry("common_lib.hsp"))
            z.write(libHsp.readBytes())
            z.closeEntry()
            z.putNextEntry(ZipEntry("entry.hap"))
            z.write(entryHap.readBytes())
            z.closeEntry()
        }

        assertTrue(AppPackageBundle.isAppPack(appPack))
        val pkgDir = tmp.newFolder("packages")
        val keysDir = File(tmp.root, "keys")

        val prepared = AppPackageBundle.preparePackage(appPack, pkgDir, keysDir)
        assertEquals("com.berry.multi", prepared.primaryMeta.bundleName)
        assertEquals("Multi App", prepared.primaryMeta.label)
        assertEquals("entry", prepared.primaryMeta.moduleType)
        assertTrue(prepared.primaryMeta.isSigned)
        assertEquals(2, prepared.signedModuleFiles.size)
        for (f in prepared.signedModuleFiles) {
            assertTrue("子模块 ${f.name} 必须已完成 HAP v3 签名", HapSigner.isSigned(f))
        }
    }

    @Test
    fun networkConfigSyncWritesResolvConfAndHostsWithFallback() {
        val root = tmp.newFolder("space-root")
        File(root, "system/etc").mkdirs()

        // 1. 传入真实宿主 DNS（自动过滤 loopback 并保留真实 DNS）
        NetworkConfigSync.syncResolvAndHosts(root, listOf("127.0.0.1", "10.0.0.53", "2400:3200::1%wlan0"))
        val resolv = File(root, "system/etc/resolv.conf").readText()
        assertTrue(resolv.contains("nameserver 10.0.0.53"))
        assertTrue(resolv.contains("nameserver 2400:3200::1"))
        assertTrue(!resolv.contains("127.0.0.1"))
        assertTrue(File(root, "system/etc/hosts").readText().contains("127.0.0.1 localhost"))

        // 2. 空 DNS 时回落公共 DNS
        NetworkConfigSync.syncResolvAndHosts(root, emptyList())
        assertTrue(File(root, "system/etc/resolv.conf").readText().contains("nameserver 223.5.5.5"))
    }

    @Test
    fun bmInstallMultiCommandAndRetryClassification() {
        val cmd = RuntimeLauncher.bmInstallMultiCommand(
            "/lib/libbhr_exec.so",
            "/spaces/default/root",
            listOf("/data/local/tmp/bhr/entry.hap", "/data/local/tmp/bhr/common.hsp"),
        )
        assertEquals(
            listOf(
                "/lib/libbhr_exec.so", "/spaces/default/root", "/system/bin/bm", "bm", "install", "-r",
                "-p", "/data/local/tmp/bhr/entry.hap", "-p", "/data/local/tmp/bhr/common.hsp",
            ),
            cmd,
        )
        assertEquals(
            RuntimeLauncher.InstallOutcome.PROFILE_DIR_PERMISSION,
            RuntimeLauncher.classifyBmInstallOutput("error: failed to install bundle. code:9568404"),
        )
        assertEquals(
            RuntimeLauncher.InstallOutcome.NEEDS_RESIGN,
            RuntimeLauncher.classifyBmInstallOutput("error: failed to verify signature of hap"),
        )
        assertEquals(
            RuntimeLauncher.InstallOutcome.OK,
            RuntimeLauncher.classifyBmInstallOutput("install bundle successfully."),
        )
    }
}

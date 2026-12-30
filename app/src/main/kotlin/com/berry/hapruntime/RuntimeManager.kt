package com.berry.hapruntime

import android.content.Context
import android.content.Intent
import android.content.pm.ShortcutInfo
import android.content.pm.ShortcutManager
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.Canvas
import android.graphics.Rect
import android.graphics.drawable.Icon
import android.net.ConnectivityManager
import android.net.Uri
import android.provider.OpenableColumns
import android.system.Os
import android.system.OsConstants
import com.berry.hapruntime.shared.AppPackageBundle
import com.berry.hapruntime.shared.FirmwareImporter
import com.berry.hapruntime.shared.HapSigner
import com.berry.hapruntime.shared.InstalledHapRecord
import com.berry.hapruntime.shared.NetworkConfigSync
import com.berry.hapruntime.shared.RuntimeLauncher
import com.berry.hapruntime.shared.SpaceStore
import com.berry.hapruntime.shared.VirtualSpace
import java.io.File
import java.io.IOException
import java.util.Locale
import java.util.TimeZone

/**
 * 虚拟空间运行时管家：
 * - 管理多空间列表、应用桌面图标合成与缓存；
 * - 异步导入、安全解析与机端签名 .hap 包；
 * - 托管无头 libbhr_exec.so 守护进程与生命周期状态。
 */
object RuntimeManager {
    private const val DEFAULT_SPACE_ID = "default"
    private const val DEFAULT_PARTS_HASH = "bhr-m2-base"

    @Volatile
    private var daemonProc: Process? = null

    @Volatile
    private var initProc: Process? = null

    @Volatile
    private var activeSpaceId: String? = null

    fun store(context: Context): SpaceStore = SpaceStore(context.filesDir)

    fun ensureDefaultSpace(context: Context): VirtualSpace {
        val st = store(context)
        return st.loadSpace(DEFAULT_SPACE_ID)
            ?: st.createPrimarySpace(
                id = DEFAULT_SPACE_ID,
                name = context.getString(R.string.default_space_name),
                partsHash = DEFAULT_PARTS_HASH,
            )
    }

    fun isDaemonAlive(spaceId: String): Boolean =
        activeSpaceId == spaceId && daemonProc?.isAlive == true

    /** 检查指定空间是否已经导入鸿蒙 / OpenHarmony 系统底座。 */
    fun hasRuntimeBase(context: Context, spaceId: String): Boolean {
        val root = File(store(context).spaceDir(spaceId), "root")
        return File(root, "system/bin/init").exists() ||
            File(root, "system/lib/ld-musl-aarch64.so.1").exists()
    }

    /** 启动或复用指定空间的无头 Arena 守护进程（libbhr_exec.so -d <spaceRoot>）。 */
    @Synchronized
    fun ensureDaemonStarted(context: Context, spaceId: String): Boolean {
        if (isDaemonAlive(spaceId)) return true
        stopDaemon()
        val exe = NativeBridge.runtimeExecutable(context)
        if (!exe.isFile) return false
        val rootDir = File(store(context).spaceDir(spaceId), "root").apply { mkdirs() }
        File(store(context).spaceDir(spaceId), "run").mkdirs()
        return try {
            daemonProc = ProcessBuilder(exe.absolutePath, "-d", rootDir.absolutePath)
                .redirectErrorStream(true)
                .start()
            activeSpaceId = spaceId
            true
        } catch (_: IOException) {
            false
        }
    }

    @Synchronized
    fun stopDaemon() {
        initProc?.destroy()
        initProc = null
        daemonProc?.destroy()
        daemonProc = null
        activeSpaceId = null
    }

    /** 读取空间内 run/kmsg 实时日志并解析启动里程碑进度与 Android 32 子进程强杀告警。 */
    fun readBootProgress(context: Context, spaceId: String): RuntimeLauncher.BootProgress {
        val kmsg = File(store(context).spaceDir(spaceId), "run/kmsg")
        if (!kmsg.isFile) {
            return RuntimeLauncher.BootProgress(emptySet(), null, emptyMap(), false, null)
        }
        val text = runCatching { kmsg.readText() }.getOrDefault("")
        return RuntimeLauncher.parseBootLog(text)
    }

    fun hostPageSizeBytes(): Int =
        runCatching { Os.sysconf(OsConstants._SC_PAGESIZE).toInt() }
            .getOrDefault(4096)
            .let { if (it == 16384) 16384 else 4096 }

    /** 将 Android 宿主当前活跃网络的 DNS 服务器同步到空间 `/etc/resolv.conf`，保障 musl 域名解析畅通。 */
    fun syncHostNetworkConfig(context: Context, spaceId: String) {
        val rootDir = File(store(context).spaceDir(spaceId), "root")
        val dnsList = runCatching {
            val cm = context.getSystemService(ConnectivityManager::class.java)
            val lp = cm?.getLinkProperties(cm.activeNetwork)
            lp?.dnsServers?.mapNotNull { it.hostAddress }.orEmpty()
        }.getOrDefault(emptyList())
        runCatching { NetworkConfigSync.syncResolvAndHosts(rootDir, dnsList) }
    }

    /** 拉起空间内的无头鸿蒙 init（仅当底座就绪且未运行时启动）。 */
    @Synchronized
    fun ensureHeadlessInitStarted(context: Context, spaceId: String): Boolean {
        if (!ensureDaemonStarted(context, spaceId)) return false
        if (!hasRuntimeBase(context, spaceId)) return false
        if (initProc?.isAlive == true && activeSpaceId == spaceId) return true
        syncHostNetworkConfig(context, spaceId)
        val exe = NativeBridge.runtimeExecutable(context)
        val rootDir = File(store(context).spaceDir(spaceId), "root")
        return try {
            val pb = ProcessBuilder(RuntimeLauncher.initCommand(exe.absolutePath, rootDir.absolutePath))
                .redirectErrorStream(true)
            pb.environment()["BHR_SPACE_ID"] = spaceId
            pb.environment()["TZ"] = TimeZone.getDefault().id
            pb.environment()["LANG"] = "${Locale.getDefault().language}_${Locale.getDefault().country}.UTF-8"
            initProc = pb.start()
            true
        } catch (_: IOException) {
            false
        }
    }

    /** 在运行中的虚拟空间里直接通过 aa start 拉起目标 .hap 的主 Ability。 */
    fun launchAbility(
        context: Context,
        spaceId: String,
        bundleName: String,
        mainAbility: String,
        appLabel: String = bundleName,
    ): Process? {
        syncHostNetworkConfig(context, spaceId)
        val exe = NativeBridge.runtimeExecutable(context)
        val rootDir = File(store(context).spaceDir(spaceId), "root")
        if (!exe.isFile || !File(rootDir, "system/bin/aa").exists()) return null
        return try {
            val pb = ProcessBuilder(RuntimeLauncher.aaStartCommand(exe.absolutePath, rootDir.absolutePath, bundleName, mainAbility))
                .redirectErrorStream(true)
            pb.environment()["BHR_SPACE_ID"] = spaceId
            pb.environment()["BHR_APP_LABEL"] = appLabel
            pb.environment()["TZ"] = TimeZone.getDefault().id
            pb.environment()["LANG"] = "${Locale.getDefault().language}_${Locale.getDefault().country}.UTF-8"
            pb.start()
        } catch (_: IOException) {
            null
        }
    }

    /**
     * 导入 OpenHarmony / 精简鸿蒙系统底座（.zip / .tar.gz / .tar）：
     * 自动探测真实宿主页大小（4 KB / 16 KB），铺设 bhr 显示 HAL 驱动与无头 overlay，改写 ld-musl，并注入本地 CA。
     */
    fun importRuntimeBaseFromUri(
        context: Context,
        spaceId: String,
        uri: Uri,
    ): FirmwareImporter.ImportSummary {
        val displayName = queryDisplayName(context, uri).lowercase(Locale.US)
        val pageSize = runCatching { Os.sysconf(OsConstants._SC_PAGESIZE).toInt() }
            .getOrDefault(4096)
            .let { if (it == 16384) 16384 else 4096 }

        val rtEntry = context.assets.open("bhr-overlay/bhr.entry").bufferedReader().use {
            it.readText().trim().removePrefix("0x").toLong(16)
        }
        val callsText = context.assets.open("bhr-overlay/calls.h").bufferedReader().use { it.readText() }
        val calls = Regex("""X\((\d+)\)""").findAll(callsText).map { it.groupValues[1].toInt() }.toSet()

        val overlay = LinkedHashMap<String, ByteArray>()
        fun addAsset(assetPath: String, guestRel: String) {
            runCatching { context.assets.open(assetPath).use { overlay[guestRel] = it.readBytes() } }
        }
        addAsset("bhr-overlay/init.bhr.cfg", "vendor/etc/init.bhr.cfg")
        addAsset("bhr-overlay/oobe_skip.para", "vendor/etc/param/bhr_oobe.para")
        addAsset("bhr-drivers/libdisplay_buffer_vdi_impl.z.so", "vendor/lib64/passthrough/indirect/libdisplay_buffer_vdi_impl.z.so")
        addAsset("bhr-drivers/libdisplay_composer_vdi_impl.z.so", "vendor/lib64/libdisplay_composer_vdi_impl.z.so")
        addAsset("bhr-drivers/libaudio_primary_impl.z.so", "vendor/lib64/libaudio_primary_impl.z.so")
        addAsset("bhr-drivers/libteec.so", "vendor/lib64/libteec.so")
        addAsset("bhr-drivers/vulkan.bhr.so", "vendor/lib64/passthrough/vulkan.bhr.so")
        addAsset("bhr-drivers/vulkan_driver_bhr.json", "vendor/etc/vulkan/icd.d/vulkan_driver_v200.json")
        addAsset("bhr-drivers/vulkan_driver_bhr.json", "vendor/etc/vulkan/icd.d/vulkan_driver_bhr.json")

        // 将 overlay/masked-app-mode 中声明的非核心服务屏蔽为空配置
        val maskedLines = runCatching {
            context.assets.open("bhr-overlay/masked-app-mode").bufferedReader().readLines()
        }.getOrDefault(emptyList())
        val emptyCfg = "{\"jobs\":[],\"services\":[]}\n".toByteArray(Charsets.UTF_8)
        for (line in maskedLines) {
            val p = line.trim().trimStart('/')
            if (p.isNotEmpty() && !p.startsWith("#") && p.endsWith(".cfg")) {
                overlay[p] = emptyCfg
            }
        }

        val keysDir = File(context.filesDir, "sign-keys")
        val st = store(context)
        return if (displayName.endsWith(".tar.gz") || displayName.endsWith(".tgz") || displayName.endsWith(".tar")) {
            val gz = !displayName.endsWith(".tar")
            (context.contentResolver.openInputStream(uri) ?: throw IOException("无法打开底座文件")).use { input ->
                FirmwareImporter.importRootfsTarGz(
                    store = st, spaceId = spaceId, input = input, gzipped = gz,
                    overlayFiles = overlay, rtEntryAddr = rtEntry, interceptedCalls = calls,
                    hostPageSize = pageSize, keysDir = keysDir,
                )
            }
        } else {
            val tmpZip = File(context.cacheDir, "base-import-${System.currentTimeMillis()}.zip")
            try {
                (context.contentResolver.openInputStream(uri) ?: throw IOException("无法打开底座 ZIP")).use { input ->
                    tmpZip.outputStream().use { out -> input.copyTo(out, 65536) }
                }
                FirmwareImporter.importRootfsZip(
                    store = st, spaceId = spaceId, zipFile = tmpZip,
                    overlayFiles = overlay, rtEntryAddr = rtEntry, interceptedCalls = calls,
                    hostPageSize = pageSize, keysDir = keysDir,
                )
            } finally {
                tmpZip.delete()
            }
        }
    }

    /** 从 Android Content URI 导入 .hap / .hsp / .app：安全拆包 -> 未签名模块机端签名 -> 缓存桌面图标/名称/启动图。 */
    fun importHapFromUri(
        context: Context,
        spaceId: String,
        uri: Uri,
        forceResign: Boolean = false,
    ): InstalledHapRecord {
        val st = store(context)
        val stagingDir = File(st.spaceDir(spaceId), "packages").apply { mkdirs() }
        val origName = queryDisplayName(context, uri)
        val suffix = when {
            origName.endsWith(".app", ignoreCase = true) -> ".app"
            origName.endsWith(".hsp", ignoreCase = true) -> ".hsp"
            else -> ".hap"
        }
        val tmpRaw = File(stagingDir, "import-${System.currentTimeMillis()}$suffix")
        try {
            (context.contentResolver.openInputStream(uri)
                ?: throw IOException("无法读取所选文件")).use { input ->
                tmpRaw.outputStream().use { out -> input.copyTo(out, 65536) }
            }
            val lang = Locale.getDefault().language.ifBlank { "zh" }
            val keysDir = File(context.filesDir, "sign-keys")
            val prepared = AppPackageBundle.preparePackage(
                inputFile = tmpRaw,
                packagesDir = stagingDir,
                keysDir = keysDir,
                preferredLang = lang,
                forceResign = forceResign,
            )
            // 若底座安全目录已存在，顺便幂等注入本机公钥 CA
            val secDir = File(st.spaceDir(spaceId), "root/system/etc/security")
            if (secDir.isDirectory) {
                HapSigner.ensureTrusted(secDir, HapSigner.loadOrCreateKeys(keysDir))
            }
            // 若空间内已有真实鸿蒙 /system/bin/bm 且无头系统正在运行，自动执行 bm install -r 并按错误码自愈重试
            tryInstallIntoRunningBase(context, spaceId, prepared, tmpRaw, stagingDir, keysDir, lang)
            return st.cacheInstalledApp(spaceId, prepared.primaryMeta)
        } finally {
            tmpRaw.delete()
        }
    }

    /** 在真实鸿蒙底座已就绪时自动通过 bm install -r -p 同步安装所有子模块（含 9568404 权限与签名失败自动重试）。 */
    private fun tryInstallIntoRunningBase(
        context: Context,
        spaceId: String,
        prepared: AppPackageBundle.PreparedPackage,
        rawInput: File,
        stagingDir: File,
        keysDir: File,
        lang: String,
    ) {
        val exe = NativeBridge.runtimeExecutable(context)
        val rootDir = File(store(context).spaceDir(spaceId), "root")
        if (!exe.isFile || !File(rootDir, "system/bin/bm").isFile || !isDaemonAlive(spaceId)) return

        fun runBm(moduleFiles: List<File>): RuntimeLauncher.InstallOutcome {
            val guestDir = File(rootDir, "data/local/tmp/bhr-install").apply { mkdirs() }
            val guestPaths = moduleFiles.map { src ->
                val dst = File(guestDir, src.name)
                src.copyTo(dst, overwrite = true)
                "/data/local/tmp/bhr-install/${src.name}"
            }
            return try {
                val proc = ProcessBuilder(
                    RuntimeLauncher.bmInstallMultiCommand(exe.absolutePath, rootDir.absolutePath, guestPaths),
                ).redirectErrorStream(true).start()
                val out = proc.inputStream.bufferedReader().readText()
                proc.waitFor()
                RuntimeLauncher.classifyBmInstallOutput(out)
            } catch (_: Throwable) {
                RuntimeLauncher.InstallOutcome.FAILED
            } finally {
                guestDir.deleteRecursively()
            }
        }

        when (runBm(prepared.signedModuleFiles)) {
            RuntimeLauncher.InstallOutcome.PROFILE_DIR_PERMISSION -> {
                // 9568404：补齐 profiles 目录 0755 权限后重试一次
                File(rootDir, "data/app/el1/bundle/public").apply { mkdirs(); setReadable(true, false); setExecutable(true, false) }
                File(rootDir, "data/service/el1/public/profiles").apply { mkdirs(); setReadable(true, false); setExecutable(true, false) }
                runBm(prepared.signedModuleFiles)
            }
            RuntimeLauncher.InstallOutcome.NEEDS_RESIGN -> {
                // 底座不认原签名：用本机已注入 CA 的密钥强制重签全部模块后重试
                val resigned = AppPackageBundle.preparePackage(rawInput, stagingDir, keysDir, lang, forceResign = true)
                runBm(resigned.signedModuleFiles)
            }
            else -> Unit
        }
    }

    /** 汇总本机诊断信息与 `<space>/run/kmsg` 末尾 80 行，供设置内「查看运行日志」弹窗展示。 */
    fun readDiagnosticsReport(context: Context, spaceId: String): String {
        val dir = store(context).spaceDir(spaceId)
        val arena = File(dir, "run/arena.shm")
        val kmsg = File(dir, "run/kmsg")
        val gpu = if (NativeBridge.loaded) NativeBridge.nativeProbeGpuBackend() else "unavailable"
        val abi = if (NativeBridge.loaded) NativeBridge.nativeProtocolVersion() else 0
        val tail = if (kmsg.isFile) {
            runCatching { kmsg.readLines().takeLast(80).joinToString("\n") }.getOrDefault("")
        } else {
            ""
        }
        return buildString {
            append("Space: ").append(spaceId).append('\n')
            append("PageSize: ").append(hostPageSizeBytes() / 1024).append(" KB | GPU: ").append(gpu)
                .append(" | ABI: v").append(abi).append('\n')
            append("Daemon: ").append(if (isDaemonAlive(spaceId)) "warm" else "idle")
                .append(" | Base: ").append(if (hasRuntimeBase(context, spaceId)) "ready" else "missing")
                .append(" | Arena: ").append(if (arena.isFile) "${arena.length() / (1024 * 1024)} MB" else "none")
                .append("\n--- run/kmsg ---\n")
            append(if (tail.isBlank()) "(no kmsg output yet)" else tail)
        }
    }

    fun queryDisplayName(context: Context, uri: Uri): String =
        runCatching {
            context.contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use { c ->
                if (c.moveToFirst()) c.getString(0) else null
            }
        }.getOrNull() ?: uri.lastPathSegment ?: "app.hap"

    /** 加载缓存的鸿蒙应用图标；若是分层图标（background + foreground），自动合成为完整方形位图。 */
    fun loadAppIconBitmap(context: Context, spaceId: String, bundleName: String): Bitmap? {
        val dir = File(store(context).spaceDir(spaceId), "apps/$bundleName")
        val bgFile = File(dir, "icon_bg.bin")
        val fgFile = File(dir, "icon_fg.bin")
        if (bgFile.isFile && fgFile.isFile) {
            val bg = BitmapFactory.decodeFile(bgFile.absolutePath)
            val fg = BitmapFactory.decodeFile(fgFile.absolutePath)
            if (bg != null && fg != null) {
                val size = maxOf(bg.width, fg.width, 192).coerceAtMost(512)
                val out = Bitmap.createBitmap(size, size, Bitmap.Config.ARGB_8888)
                val canvas = Canvas(out)
                val dst = Rect(0, 0, size, size)
                canvas.drawBitmap(bg, null, dst, null)
                canvas.drawBitmap(fg, null, dst, null)
                bg.recycle()
                fg.recycle()
                return out
            }
            bg?.recycle()
            fg?.recycle()
        }
        val single = File(dir, "icon.bin")
        return if (single.isFile) BitmapFactory.decodeFile(single.absolutePath) else null
    }

    fun loadSplashBitmap(context: Context, spaceId: String, bundleName: String): Bitmap? {
        val f = File(store(context).spaceDir(spaceId), "apps/$bundleName/splash.bin")
        return if (f.isFile) BitmapFactory.decodeFile(f.absolutePath) else null
    }

    /** 将虚拟空间内的鸿蒙应用固定为 Android 主屏幕桌面快捷方式，一点直接打开。 */
    fun pinShortcutToAndroidHome(context: Context, spaceId: String, app: InstalledHapRecord): Boolean {
        val sm = context.getSystemService(ShortcutManager::class.java) ?: return false
        if (!sm.isRequestPinShortcutSupported) return false
        val launchIntent = Intent(context, AppSessionActivity::class.java).apply {
            action = Intent.ACTION_VIEW
            putExtra(AppSessionActivity.EXTRA_SPACE_ID, spaceId)
            putExtra(AppSessionActivity.EXTRA_BUNDLE_NAME, app.bundleName)
            putExtra(AppSessionActivity.EXTRA_APP_LABEL, app.label)
            putExtra(AppSessionActivity.EXTRA_MAIN_ABILITY, app.mainAbility)
            putExtra(AppSessionActivity.EXTRA_SPLASH_BG, app.startWindowBackground)
        }
        val bmp = loadAppIconBitmap(context, spaceId, app.bundleName)
        val icon = if (bmp != null) {
            Icon.createWithAdaptiveBitmap(bmp)
        } else {
            Icon.createWithResource(context, R.mipmap.ic_launcher)
        }
        val info = ShortcutInfo.Builder(context, "bhr_${spaceId}_${app.bundleName}")
            .setShortLabel(app.label.ifBlank { app.bundleName })
            .setIcon(icon)
            .setIntent(launchIntent)
            .build()
        return sm.requestPinShortcut(info, null)
    }

    fun clearAppData(context: Context, spaceId: String, bundleName: String) {
        val root = File(store(context).spaceDir(spaceId), "root")
        for (rel in listOf("data/app/el1/100/base/$bundleName", "data/app/el2/100/base/$bundleName")) {
            File(root, rel).deleteRecursively()
        }
    }

    fun uninstallApp(context: Context, spaceId: String, bundleName: String) {
        clearAppData(context, spaceId, bundleName)
        File(store(context).spaceDir(spaceId), "packages/$bundleName.hap").delete()
        File(store(context).spaceDir(spaceId), "packages/$bundleName").deleteRecursively()
        store(context).removeInstalledApp(spaceId, bundleName)
    }
}

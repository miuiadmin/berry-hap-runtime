package com.berry.hapruntime.shared

import java.io.File
import java.io.IOException
import java.nio.file.Files
import java.nio.file.StandardCopyOption

/** 虚拟空间内已安装鸿蒙应用的桌面缓存卡片（Android 桌面零运行时启动直接渲染）。 */
data class InstalledHapRecord(
    val bundleName: String,
    val label: String,
    val mainAbility: String,
    val versionName: String,
    val versionCode: Long,
    val installedAtMs: Long,
    val hasIcon: Boolean,
    val hasSplashIcon: Boolean,
    val startWindowBackground: String?,
    val permissions: List<String>,
)

/** 虚拟空间描述符（多空间共享只读底座、独立 /data，实现应用隔离与多开）。 */
data class VirtualSpace(
    val id: String,
    val name: String,
    val baseId: String?,
    val runtimeLevel: Int,
    val partsHash: String,
    val createdAtMs: Long,
)

/**
 * 虚拟空间存储管理器：
 * - 管理多空间目录（共享只读系统目录符号链接 + 独立 `/data` 与 `dev/bhr_tee`）
 * - 缓存虚拟空间桌面应用卡片（`meta.json`、`icon.png`、`splash.png`），实现桌面秒开
 * - 维护可逆覆盖层（`laid`、`original/`）与单调幂等升级步骤（只增不改）
 */
class SpaceStore(private val rootDir: File) {
    private val spacesDir = File(rootDir, "spaces")

    fun spaceDir(spaceId: String): File {
        require(SAFE_ID.matches(spaceId)) { "非法空间 ID: $spaceId" }
        return File(spacesDir, spaceId)
    }

    /** 创建主虚拟空间（携带独立根文件系统目录）。 */
    fun createPrimarySpace(id: String, name: String, partsHash: String, nowMs: Long = System.currentTimeMillis()): VirtualSpace {
        val dir = spaceDir(id)
        if (dir.exists()) throw IOException("空间已存在: $id")
        val tmp = File(spacesDir, "part.$id")
        tmp.deleteRecursively()
        try {
            for (sub in listOf("root/system", "root/vendor", "root/data", "root/dev/bhr_tee", "apps", "original", "run")) {
                File(tmp, sub).mkdirs()
            }
            val space = VirtualSpace(id, name, baseId = null, runtimeLevel = CURRENT_LEVEL, partsHash = partsHash, createdAtMs = nowMs)
            writeSpaceMeta(tmp, space)
            if (!tmp.renameTo(dir)) throw IOException("原子创建空间失败: $dir")
            return space
        } catch (t: Throwable) {
            tmp.deleteRecursively()
            throw t
        }
    }

    /**
     * 基于已有主空间克隆轻量多开空间：
     * 只读系统目录（`system`、`vendor`、`sys_prod`、`chip_prod`）以符号链接共享，
     * 仅新建独立 `data/` 与 `dev/bhr_tee/`，实现低存储占用的鸿蒙应用多开。
     */
    fun createClonedSpace(baseId: String, newId: String, name: String, nowMs: Long = System.currentTimeMillis()): VirtualSpace {
        val base = loadSpace(baseId) ?: throw IOException("底座空间不存在: $baseId")
        val realBaseId = base.baseId ?: base.id
        val baseRoot = File(spaceDir(realBaseId), "root")
        val targetDir = spaceDir(newId)
        if (targetDir.exists()) throw IOException("目标空间已存在: $newId")

        val tmp = File(spacesDir, "part.$newId")
        tmp.deleteRecursively()
        try {
            val newRoot = File(tmp, "root").apply { mkdirs() }
            for (ro in SHARED_READONLY_DIRS) {
                val src = File(baseRoot, ro)
                if (src.exists()) {
                    Files.createSymbolicLink(File(newRoot, ro).toPath(), src.toPath())
                }
            }
            for (own in listOf("root/data", "root/dev/bhr_tee", "apps", "original", "run")) {
                File(tmp, own).mkdirs()
            }
            val space = VirtualSpace(newId, name, baseId = realBaseId, runtimeLevel = base.runtimeLevel, partsHash = base.partsHash, createdAtMs = nowMs)
            writeSpaceMeta(tmp, space)
            if (!tmp.renameTo(targetDir)) throw IOException("原子创建多开空间失败: $targetDir")
            return space
        } catch (t: Throwable) {
            tmp.deleteRecursively()
            throw t
        }
    }

    /** 将 .hap 的桌面展示元数据与图标/启动图原子写入虚拟空间缓存，供桌面秒开渲染。 */
    fun cacheInstalledApp(spaceId: String, meta: HapMetadata, nowMs: Long = System.currentTimeMillis()): InstalledHapRecord {
        val appDir = File(spaceDir(spaceId), "apps/${meta.bundleName}")
        val tmp = File(spaceDir(spaceId), "apps/.tmp-${meta.bundleName}")
        tmp.deleteRecursively()
        tmp.mkdirs()
        try {
            val icon = meta.iconBytes
            if (icon != null && icon.isNotEmpty()) File(tmp, "icon.bin").writeBytes(icon)
            meta.layeredBackgroundBytes?.takeIf { it.isNotEmpty() }?.let { File(tmp, "icon_bg.bin").writeBytes(it) }
            meta.layeredForegroundBytes?.takeIf { it.isNotEmpty() }?.let { File(tmp, "icon_fg.bin").writeBytes(it) }
            val splash = meta.startWindowIconBytes
            if (splash != null && splash.isNotEmpty()) File(tmp, "splash.bin").writeBytes(splash)

            val record = InstalledHapRecord(
                bundleName = meta.bundleName,
                label = meta.label,
                mainAbility = meta.mainAbility,
                versionName = meta.versionName,
                versionCode = meta.versionCode,
                installedAtMs = nowMs,
                hasIcon = icon != null && icon.isNotEmpty(),
                hasSplashIcon = splash != null && splash.isNotEmpty(),
                startWindowBackground = meta.startWindowBackground,
                permissions = meta.permissions,
            )
            val json = MiniJson.stringify(
                linkedMapOf(
                    "bundleName" to record.bundleName,
                    "label" to record.label,
                    "mainAbility" to record.mainAbility,
                    "versionName" to record.versionName,
                    "versionCode" to JsonNum(record.versionCode.toString()),
                    "installedAtMs" to JsonNum(record.installedAtMs.toString()),
                    "hasIcon" to record.hasIcon,
                    "hasSplashIcon" to record.hasSplashIcon,
                    "startWindowBackground" to record.startWindowBackground,
                    "permissions" to record.permissions,
                ),
            )
            File(tmp, "meta.json").writeText(json)
            appDir.deleteRecursively()
            if (!tmp.renameTo(appDir)) throw IOException("原子保存应用元数据失败: $appDir")
            return record
        } catch (t: Throwable) {
            tmp.deleteRecursively()
            throw t
        }
    }

    fun listInstalledApps(spaceId: String): List<InstalledHapRecord> {
        val appsRoot = File(spaceDir(spaceId), "apps")
        if (!appsRoot.isDirectory) return emptyList()
        return appsRoot.listFiles()
            ?.filter { it.isDirectory && !it.name.startsWith(".") }
            ?.mapNotNull { dir ->
                val f = File(dir, "meta.json")
                if (!f.isFile) return@mapNotNull null
                val m = MiniJson.parse(f.readText()) as? Map<*, *> ?: return@mapNotNull null
                InstalledHapRecord(
                    bundleName = m["bundleName"] as? String ?: return@mapNotNull null,
                    label = m["label"] as? String ?: "",
                    mainAbility = m["mainAbility"] as? String ?: "EntryAbility",
                    versionName = m["versionName"] as? String ?: "",
                    versionCode = (m["versionCode"] as? JsonNum)?.toLong() ?: 0L,
                    installedAtMs = (m["installedAtMs"] as? JsonNum)?.toLong() ?: 0L,
                    hasIcon = m["hasIcon"] as? Boolean ?: false,
                    hasSplashIcon = m["hasSplashIcon"] as? Boolean ?: false,
                    startWindowBackground = m["startWindowBackground"] as? String,
                    permissions = (m["permissions"] as? List<*>)?.filterIsInstance<String>().orEmpty(),
                )
            }
            ?.sortedBy { it.label.lowercase() }
            .orEmpty()
    }

    fun removeInstalledApp(spaceId: String, bundleName: String): Boolean {
        val dir = File(spaceDir(spaceId), "apps/$bundleName")
        return if (dir.exists()) dir.deleteRecursively() else false
    }

    fun loadSpace(spaceId: String): VirtualSpace? {
        val f = File(spaceDir(spaceId), "space.json")
        if (!f.isFile) return null
        val m = MiniJson.parse(f.readText()) as? Map<*, *> ?: return null
        return VirtualSpace(
            id = m["id"] as? String ?: return null,
            name = m["name"] as? String ?: spaceId,
            baseId = m["baseId"] as? String,
            runtimeLevel = (m["runtimeLevel"] as? JsonNum)?.toInt() ?: 0,
            partsHash = m["partsHash"] as? String ?: "",
            createdAtMs = (m["createdAtMs"] as? JsonNum)?.toLong() ?: 0L,
        )
    }

    fun listSpaces(): List<VirtualSpace> {
        if (!spacesDir.isDirectory) return emptyList()
        return spacesDir.listFiles()
            ?.filter { it.isDirectory && !it.name.startsWith("part.") && !it.name.startsWith("gone.") }
            ?.mapNotNull { loadSpace(it.name) }
            ?.sortedBy { it.createdAtMs }
            .orEmpty()
    }

    /**
     * 可逆覆盖层铺设：
     * 1. 新覆盖文件先将原件备份至 `original/`；
     * 2. 旧版本有、新版本移除的文件自动还原原件或清理；
     * 3. 更新 `laid` 清单与 `space.json` 摘要，保证升级幂等可重试且不碰 `/data`。
     */
    fun applyOverlay(spaceId: String, files: Map<String, ByteArray>, newPartsHash: String) {
        val dir = spaceDir(spaceId)
        val root = File(dir, "root")
        val aside = File(dir, "original")
        val laidFile = File(dir, "laid")
        val previous = if (laidFile.isFile) laidFile.readLines().filter { it.isNotBlank() }.toSet() else emptySet()
        val next = files.keys.toSet()

        // 1. 备份本次首次覆盖的原件
        for (rel in next) {
            ZipReader.validateSafeEntryPath(rel)
            val target = File(root, rel)
            val backup = File(aside, rel)
            if (rel !in previous && target.exists() && !backup.exists()) {
                backup.parentFile?.mkdirs()
                Files.copy(target.toPath(), backup.toPath(), StandardCopyOption.REPLACE_EXISTING)
            }
        }
        // 2. 原子写入新文件
        for ((rel, bytes) in files) {
            val target = File(root, rel)
            target.parentFile?.mkdirs()
            val tmp = File(target.path + ".bhr-new")
            tmp.writeBytes(bytes)
            Files.move(tmp.toPath(), target.toPath(), StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE)
        }
        // 3. 归还不再由本运行时覆盖的原件
        for (removed in previous - next) {
            val target = File(root, removed)
            val backup = File(aside, removed)
            if (backup.exists()) {
                target.parentFile?.mkdirs()
                Files.move(backup.toPath(), target.toPath(), StandardCopyOption.REPLACE_EXISTING)
            } else if (target.exists()) {
                target.delete()
            }
        }

        val tmpLaid = File(dir, "laid.tmp")
        tmpLaid.writeText(next.sorted().joinToString("\n") + if (next.isEmpty()) "" else "\n")
        Files.move(tmpLaid.toPath(), laidFile.toPath(), StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE)

        val space = loadSpace(spaceId) ?: throw IOException("空间不存在: $spaceId")
        writeSpaceMeta(dir, space.copy(partsHash = newPartsHash, runtimeLevel = CURRENT_LEVEL))
    }

    private fun writeSpaceMeta(dir: File, s: VirtualSpace) {
        val json = MiniJson.stringify(
            linkedMapOf(
                "id" to s.id,
                "name" to s.name,
                "baseId" to s.baseId,
                "runtimeLevel" to JsonNum(s.runtimeLevel.toString()),
                "partsHash" to s.partsHash,
                "createdAtMs" to JsonNum(s.createdAtMs.toString()),
            ),
        )
        val tmp = File(dir, "space.json.tmp")
        tmp.writeText(json)
        Files.move(tmp.toPath(), File(dir, "space.json").toPath(), StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE)
    }

    companion object {
        const val CURRENT_LEVEL = 1
        private val SAFE_ID = Regex("^[a-z0-9][a-z0-9_-]{0,31}$")
        private val SHARED_READONLY_DIRS = listOf("system", "vendor", "sys_prod", "chip_prod")
    }
}

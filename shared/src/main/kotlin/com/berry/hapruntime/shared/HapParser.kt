package com.berry.hapruntime.shared

import java.io.File
import java.io.IOException

/** 从 .hap 包中提取的完整虚拟空间展示与启动元数据（无需启动鸿蒙运行时即可解析）。 */
data class HapMetadata(
    val bundleName: String,
    val moduleName: String,
    val moduleType: String,
    val versionName: String,
    val versionCode: Long,
    val compileSdkType: String,
    val targetApiVersion: Long,
    val minApiVersion: Long,
    val mainAbility: String,
    val label: String,
    val iconPath: String?,
    val iconBytes: ByteArray?,
    val layeredBackgroundBytes: ByteArray?,
    val layeredForegroundBytes: ByteArray?,
    val startWindowIconBytes: ByteArray?,
    val startWindowBackground: String?,
    val permissions: List<String>,
    val deviceTypes: List<String>,
    val nativeAbis: List<String>,
    val deepLinkSchemes: List<String>,
    val isSigned: Boolean,
)

/**
 * 解析 .hap 包的 module.json / config.json 与 resources.index，
 * 提取虚拟空间桌面所需的真实应用名、图标（含分层图标 layered_image）、启动页与主 Ability。
 */
object HapParser {
    private val BUNDLE_NAME_REGEX = Regex("^[A-Za-z][A-Za-z0-9_.]{0,127}$")
    private val MEDIA_ID_REF = Regex("^\\\$media:(\\d+)$")

    fun parse(hapFile: File, preferredLang: String = "zh"): HapMetadata {
        ZipReader(hapFile).use { zip ->
            val rawJson = zip.readEntryText("module.json")
                ?: zip.readEntryText("config.json")
                ?: throw IOException("不是有效的 HAP 包（缺少 module.json / config.json）")
            val root = MiniJson.parse(rawJson) as? Map<*, *>
                ?: throw IOException("module.json 根节点不是对象")
            val app = root["app"] as? Map<*, *>
                ?: throw IOException("module.json 缺少 app 节点")
            val mod = root["module"] as? Map<*, *>
                ?: throw IOException("module.json 缺少 module 节点")

            val bundleName = app["bundleName"] as? String
                ?: throw IOException("module.json 缺少 app.bundleName")
            if (!BUNDLE_NAME_REGEX.matches(bundleName)) {
                throw IOException("非法 bundleName: $bundleName")
            }

            val moduleName = (mod["name"] as? String).orEmpty().ifEmpty { "entry" }
            val moduleType = (mod["type"] as? String).orEmpty().ifEmpty { "entry" }
            val versionName = (app["versionName"] as? String).orEmpty()
            val versionCode = (app["versionCode"] as? JsonNum)?.toLong() ?: 0L
            val compileSdkType = (app["compileSdkType"] as? String).orEmpty()
            val targetApi = (app["targetAPIVersion"] as? JsonNum)?.toLong() ?: 0L
            val minApi = (app["minAPIVersion"] as? JsonNum)?.toLong() ?: 0L

            val abilities = (mod["abilities"] as? List<*>)?.filterIsInstance<Map<*, *>>().orEmpty()
            val mainAbilityName = (mod["mainElement"] as? String)
                ?: (mod["mainAbility"] as? String)
                ?: (abilities.firstOrNull()?.get("name") as? String)
                ?: "EntryAbility"
            val mainAbilityObj = abilities.firstOrNull { it["name"] == mainAbilityName } ?: abilities.firstOrNull()

            // 解析 resources.index（容错：若不存在则回退使用字面值）
            val resIndex = zip.find("resources.index")?.let {
                ResourcesIndex.parse(zip.readEntryBytes(it))
            }

            fun resolveRes(idVal: Any?, fallbackStr: Any?): String? {
                val id = (idVal as? JsonNum)?.toInt()
                if (id != null && id > 0 && resIndex != null) {
                    resIndex.resolve(id, preferredLang)?.let { return it }
                }
                return fallbackStr as? String
            }

            fun loadZipMedia(resPath: String?): ByteArray? {
                if (resPath.isNullOrBlank()) return null
                val candidates = linkedSetOf(
                    resPath.trimStart('/'),
                    resPath.removePrefix("$moduleName/"),
                    if ("/" in resPath) resPath.substringAfter('/') else resPath,
                )
                for (c in candidates) {
                    val e = zip.find(c)
                    if (e != null) return zip.readEntryBytes(e)
                }
                return null
            }

            val label = resolveRes(app["labelId"], app["label"])
                ?: resolveRes(mainAbilityObj?.get("labelId"), mainAbilityObj?.get("label"))
                ?: bundleName

            val iconPath = resolveRes(app["iconId"], app["icon"])
                ?: resolveRes(mainAbilityObj?.get("iconId"), mainAbilityObj?.get("icon"))
            var iconBytes: ByteArray? = null
            var layeredBg: ByteArray? = null
            var layeredFg: ByteArray? = null

            val rawIconBytes = loadZipMedia(iconPath)
            if (rawIconBytes != null && iconPath?.endsWith(".json", ignoreCase = true) == true) {
                // 鸿蒙分层图标：{"layered-image":{"background":"$media:16777217","foreground":"$media:16777218"}}
                val obj = runCatching { MiniJson.parse(String(rawIconBytes, Charsets.UTF_8)) as? Map<*, *> }.getOrNull()
                val layered = obj?.get("layered-image") as? Map<*, *>
                fun resolveMediaRef(ref: Any?): ByteArray? {
                    val s = ref as? String ?: return null
                    val m = MEDIA_ID_REF.matchEntire(s) ?: return loadZipMedia(s)
                    val id = m.groupValues[1].toIntOrNull() ?: return null
                    return loadZipMedia(resIndex?.resolve(id, preferredLang))
                }
                layeredBg = resolveMediaRef(layered?.get("background"))
                layeredFg = resolveMediaRef(layered?.get("foreground"))
                // 若找不到直接单图，优先保留前景图作为 iconBytes 兜底
                iconBytes = layeredFg ?: layeredBg
            } else {
                iconBytes = rawIconBytes
            }

            val startIconPath = resolveRes(
                mainAbilityObj?.get("startWindowIconId"),
                mainAbilityObj?.get("startWindowIcon"),
            )
            val startWindowIconBytes = loadZipMedia(startIconPath)
            val startWindowBg = resolveRes(
                mainAbilityObj?.get("startWindowBackgroundId"),
                mainAbilityObj?.get("startWindowBackground"),
            )

            val perms = ((mod["requestPermissions"] ?: mod["reqPermissions"]) as? List<*>)
                ?.mapNotNull { (it as? Map<*, *>)?.get("name") as? String }
                ?.distinct()
                .orEmpty()

            val deviceTypes = (mod["deviceTypes"] as? List<*>)
                ?.filterIsInstance<String>()
                .orEmpty()

            val nativeAbis = zip.entries
                .asSequence()
                .map { it.name }
                .filter { it.startsWith("libs/") }
                .map { it.removePrefix("libs/").substringBefore('/') }
                .filter { it.isNotEmpty() }
                .distinct()
                .sorted()
                .toList()

            val schemes = abilities
                .flatMap { (it["skills"] as? List<*>).orEmpty() }
                .filterIsInstance<Map<*, *>>()
                .flatMap { (it["uris"] as? List<*>).orEmpty() }
                .filterIsInstance<Map<*, *>>()
                .mapNotNull { it["scheme"] as? String }
                .distinct()

            return HapMetadata(
                bundleName = bundleName,
                moduleName = moduleName,
                moduleType = moduleType,
                versionName = versionName,
                versionCode = versionCode,
                compileSdkType = compileSdkType,
                targetApiVersion = targetApi,
                minApiVersion = minApi,
                mainAbility = mainAbilityName,
                label = label,
                iconPath = iconPath,
                iconBytes = iconBytes,
                layeredBackgroundBytes = layeredBg,
                layeredForegroundBytes = layeredFg,
                startWindowIconBytes = startWindowIconBytes,
                startWindowBackground = startWindowBg,
                permissions = perms,
                deviceTypes = deviceTypes,
                nativeAbis = nativeAbis,
                deepLinkSchemes = schemes,
                isSigned = HapSigner.isSigned(zip),
            )
        }
    }
}

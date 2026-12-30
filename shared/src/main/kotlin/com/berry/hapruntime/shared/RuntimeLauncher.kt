package com.berry.hapruntime.shared

/**
 * 无头虚拟空间启动编排器与状态诊断解析器（纯 Kotlin，支持 JVM 单测）：
 * - 构造 `bhr` 启动 `init`、`bm install`、`aa start` 的标准命令行；
 * - 解析 `kmsg` 中的 `bootevent.*` 进度与服务强杀事件（识别 Android 32 Phantom Process 限制）；
 * - 解析 `bm install` 错误码并给出明确诊断；
 * - 判定前台窗口焦点是否从目标 `.hap` 回落到 `com.ohos.sceneboard`（触发自动关窗回虚拟空间桌面）。
 */
object RuntimeLauncher {
    data class BootProgress(
        val reachedMilestones: Set<String>,
        val lastService: String?,
        val externalKillsByService: Map<String, Int>,
        val bootCompleted: Boolean,
        val fatalReason: String?,
    ) {
        val percent: Int
            get() = when {
                bootCompleted -> 100
                reachedMilestones.isEmpty() -> 5
                else -> (reachedMilestones.size * 100 / EXPECTED_MILESTONES).coerceIn(5, 95)
            }
    }

    enum class InstallOutcome {
        OK,
        NEEDS_RESIGN,
        PROFILE_DIR_PERMISSION,
        SIGNATURE_CONFLICT,
        FAILED,
    }

    private const val EXPECTED_MILESTONES = 12
    private const val PHANTOM_KILL_THRESHOLD = 3
    private val CRITICAL_SERVICES = setOf("render_service", "foundation", "appspawn", "composer_host", "allocator_host")
    private val BOOTEVENT_RE = Regex("""bootevent\.([A-Za-z0-9_.-]+)=true""")
    private val START_SVC_RE = Regex("""Start service\s+([A-Za-z0-9_.-]+)""")
    private val KILLED_SVC_RE = Regex("""Service\s+'?([A-Za-z0-9_.-]+)'?\s+.*signal\s+(9|SIGKILL)""", RegexOption.IGNORE_CASE)

    /** 构造启动无头鸿蒙 init 的 bhr 命令行（前缀 '1' 告知 Arena 记录 init_pid）。 */
    fun initCommand(bhrExecutable: String, spaceRoot: String): List<String> =
        listOf(bhrExecutable, "1$spaceRoot", "/system/bin/init", "/system/bin/init")

    /** 构造在空间内通过 bm 安装已签好 .hap 的命令。 */
    fun bmInstallCommand(bhrExecutable: String, spaceRoot: String, guestHapPath: String): List<String> =
        bmInstallMultiCommand(bhrExecutable, spaceRoot, listOf(guestHapPath))

    /** 构造多模块（.app 拆出的 entry.hap + shared.hsp）原子安装 `bm install -r -p ...` 命令。 */
    fun bmInstallMultiCommand(bhrExecutable: String, spaceRoot: String, guestModulePaths: List<String>): List<String> =
        buildList {
            add(bhrExecutable)
            add(spaceRoot)
            add("/system/bin/bm")
            add("bm")
            add("install")
            add("-r")
            for (p in guestModulePaths) {
                add("-p")
                add(p)
            }
        }

    /** 构造直接全屏启动指定 .hap 主 Ability 的命令。 */
    fun aaStartCommand(bhrExecutable: String, spaceRoot: String, bundleName: String, mainAbility: String): List<String> =
        listOf(bhrExecutable, spaceRoot, "/system/bin/aa", "aa", "start", "-b", bundleName, "-a", mainAbility)

    /** 解析运行时 kmsg 日志流，输出启动进度、最近服务名以及是否触发 Android 32 子进程强杀告警。 */
    fun parseBootLog(kmsgText: String): BootProgress {
        val milestones = LinkedHashSet<String>()
        var lastService: String? = null
        val kills = LinkedHashMap<String, Int>()
        var completed = false

        for (line in kmsgText.lineSequence()) {
            BOOTEVENT_RE.find(line)?.let { m ->
                val name = m.groupValues[1]
                milestones += name
                if (name == "boot.completed" || name == "wms.fullscreen.ready") completed = true
            }
            if ("bhr.space.ready=true" in line) completed = true
            START_SVC_RE.find(line)?.let { lastService = it.groupValues[1] }
            KILLED_SVC_RE.find(line)?.let { m ->
                val svc = m.groupValues[1]
                kills[svc] = (kills[svc] ?: 0) + 1
            }
        }

        val phantomVictim = kills.entries.firstOrNull { (svc, cnt) ->
            svc in CRITICAL_SERVICES && cnt >= PHANTOM_KILL_THRESHOLD
        }
        val fatal = phantomVictim?.let { (svc, cnt) ->
            "关键服务 $svc 被 Android 外部强杀 $cnt 次（大概率触发了 Android 32 子进程 Phantom Process 限制，请在开发者选项中关闭子进程限制）"
        }

        return BootProgress(
            reachedMilestones = milestones,
            lastService = lastService,
            externalKillsByService = kills,
            bootCompleted = completed,
            fatalReason = fatal,
        )
    }

    /** 分类 `bm install` 的输出文本，决定是否提示重签或目录权限修复。 */
    fun classifyBmInstallOutput(output: String): InstallOutcome = when {
        "install bundle successfully" in output.lowercase() || "successfully" in output.lowercase() ->
            InstallOutcome.OK
        "9568332" in output || "sign info inconsistent" in output.lowercase() ->
            InstallOutcome.SIGNATURE_CONFLICT
        "9568404" in output || "delivery sign profile" in output.lowercase() ->
            InstallOutcome.PROFILE_DIR_PERMISSION
        Regex("signature|not trusted|pkcs7|provision|certificate|95682(5[7-9]|6[0-6])|956832[0-9]|9568423", RegexOption.IGNORE_CASE)
            .containsMatchIn(output) ->
            InstallOutcome.NEEDS_RESIGN
        else -> InstallOutcome.FAILED
    }

    /**
     * 判断当前窗口焦点是否已离开目标应用并回落至隐藏的系统桌面层（SceneBoard / Launcher）。
     * 一旦返回 true，Android 宿主 `AppSessionActivity` 立即关闭并平滑退回虚拟空间桌面。
     */
    fun hasReturnedToHiddenLauncher(focusedBundle: String, targetBundle: String): Boolean {
        if (focusedBundle.isBlank() || focusedBundle == targetBundle) return false
        return focusedBundle == "com.ohos.sceneboard" ||
            focusedBundle == "com.ohos.launcher" ||
            focusedBundle == "com.huawei.hmos.launcher"
    }
}

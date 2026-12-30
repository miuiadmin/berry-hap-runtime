package com.berry.hapruntime

import android.content.Intent
import android.graphics.Bitmap
import android.net.Uri
import android.os.Bundle
import android.provider.Settings
import android.widget.Toast
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.ExperimentalFoundationApi
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.combinedClickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.foundation.lazy.grid.GridCells
import androidx.compose.foundation.lazy.grid.LazyVerticalGrid
import androidx.compose.foundation.lazy.grid.items
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.berry.hapruntime.shared.InstalledHapRecord
import com.berry.hapruntime.shared.VirtualSpace
import java.util.concurrent.Executors

/**
 * Berry HAP Runtime 主界面 — Android 虚拟空间桌面。
 * 冷态打开零后台进程，直接呈现已安装鸿蒙应用的图标网格；点击图标全屏打开对应应用。
 */
class SpaceHomeActivity : ComponentActivity() {
    private val io = Executors.newSingleThreadExecutor()

    private var spacesState by mutableStateOf<List<VirtualSpace>>(emptyList())
    private var currentSpaceId by mutableStateOf("default")
    private var appsState by mutableStateOf<List<InstalledHapRecord>>(emptyList())
    private var iconsState by mutableStateOf<Map<String, Bitmap>>(emptyMap())
    private var busyText by mutableStateOf<String?>(null)

    private val pickHapLauncher = registerForActivityResult(
        ActivityResultContracts.OpenDocument(),
    ) { uri ->
        if (uri != null) importHap(uri)
    }

    private val pickBaseLauncher = registerForActivityResult(
        ActivityResultContracts.OpenDocument(),
    ) { uri ->
        if (uri != null) importRuntimeBase(uri)
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enableEdgeToEdge()
        RuntimeManager.ensureDefaultSpace(this)
        refreshSpaceState()

        // 支持从系统文件管理器直接点击 .hap 打开安装，或经 Intent 导入底座包
        handleIncomingIntent(intent)

        setContent {
            BerrySpaceTheme {
                VirtualSpaceDesktop(
                    spaces = spacesState,
                    currentSpaceId = currentSpaceId,
                    apps = appsState,
                    icons = iconsState,
                    busyMessage = busyText,
                    daemonWarm = RuntimeManager.isDaemonAlive(currentSpaceId),
                    gpuBackend = remember { if (NativeBridge.loaded) NativeBridge.nativeProbeGpuBackend() else "unavailable" },
                    protocolAbi = remember { if (NativeBridge.loaded) NativeBridge.nativeProtocolVersion() else 0 },
                    hostPageSize = remember { RuntimeManager.hostPageSizeBytes() },
                    runtimeExecPresent = remember { NativeBridge.runtimeExecutable(this).isFile },
                    hasRuntimeBase = RuntimeManager.hasRuntimeBase(this, currentSpaceId),
                    onSelectSpace = { sid ->
                        currentSpaceId = sid
                        refreshSpaceState()
                    },
                    onCreateClonedSpace = { newName ->
                        val slug = "s" + (System.currentTimeMillis() % 1000000L)
                        RuntimeManager.store(this).createClonedSpace(currentSpaceId, slug, newName.trim())
                        currentSpaceId = slug
                        refreshSpaceState()
                    },
                    onPickHap = {
                        pickHapLauncher.launch(arrayOf("*/*"))
                    },
                    onLaunchApp = { app ->
                        launchHapSession(currentSpaceId, app)
                    },
                    onPinShortcut = { app ->
                        RuntimeManager.pinShortcutToAndroidHome(this, currentSpaceId, app)
                        Toast.makeText(this, getString(R.string.shortcut_pinned), Toast.LENGTH_SHORT).show()
                    },
                    onClearData = { app ->
                        RuntimeManager.clearAppData(this, currentSpaceId, app.bundleName)
                        Toast.makeText(this, getString(R.string.data_cleared), Toast.LENGTH_SHORT).show()
                    },
                    onUninstall = { app ->
                        RuntimeManager.uninstallApp(this, currentSpaceId, app.bundleName)
                        refreshSpaceState()
                        Toast.makeText(this, getString(R.string.app_uninstalled, app.label), Toast.LENGTH_SHORT).show()
                    },
                    onOpenBatterySettings = {
                        runCatching { startActivity(Intent(Settings.ACTION_IGNORE_BATTERY_OPTIMIZATION_SETTINGS)) }
                    },
                    onOpenDevSettings = {
                        runCatching { startActivity(Intent(Settings.ACTION_APPLICATION_DEVELOPMENT_SETTINGS)) }
                    },
                    onImportRuntimeBase = {
                        pickBaseLauncher.launch(arrayOf("*/*"))
                    },
                    onStopWarmEngine = {
                        RuntimeManager.stopDaemon()
                        if (NativeBridge.loaded) NativeBridge.nativeStopDisplayHost()
                        refreshSpaceState()
                        Toast.makeText(this, getString(R.string.engine_stopped), Toast.LENGTH_SHORT).show()
                    },
                    onLoadDiagnostics = { RuntimeManager.readDiagnosticsReport(this, currentSpaceId) },
                )
            }
        }
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        handleIncomingIntent(intent)
    }

    private fun handleIncomingIntent(inIntent: Intent?) {
        val data = inIntent?.data ?: return
        when (inIntent.action) {
            ACTION_IMPORT_BASE -> importRuntimeBase(data)
            Intent.ACTION_VIEW -> importHap(data)
        }
    }

    private fun refreshSpaceState() {
        val st = RuntimeManager.store(this)
        val spaces = st.listSpaces()
        spacesState = spaces
        if (spaces.none { it.id == currentSpaceId } && spaces.isNotEmpty()) {
            currentSpaceId = spaces.first().id
        }
        val apps = st.listInstalledApps(currentSpaceId)
        appsState = apps
        val map = LinkedHashMap<String, Bitmap>()
        for (a in apps) {
            RuntimeManager.loadAppIconBitmap(this, currentSpaceId, a.bundleName)?.let { map[a.bundleName] = it }
        }
        iconsState = map
    }

    private fun importHap(uri: Uri) {
        val name = RuntimeManager.queryDisplayName(this, uri)
        busyText = getString(R.string.installing_hap, name)
        val targetSpace = currentSpaceId
        io.execute {
            val result = runCatching { RuntimeManager.importHapFromUri(this, targetSpace, uri) }
            runOnUiThread {
                busyText = null
                result.onSuccess { rec ->
                    refreshSpaceState()
                    Toast.makeText(this, getString(R.string.install_success, rec.label), Toast.LENGTH_SHORT).show()
                }.onFailure { err ->
                    Toast.makeText(this, getString(R.string.install_failed, err.message ?: "$err"), Toast.LENGTH_LONG).show()
                }
            }
        }
    }

    private fun importRuntimeBase(uri: Uri) {
        val name = RuntimeManager.queryDisplayName(this, uri)
        busyText = getString(R.string.importing_base, name)
        val targetSpace = currentSpaceId
        io.execute {
            val result = runCatching { RuntimeManager.importRuntimeBaseFromUri(this, targetSpace, uri) }
            runOnUiThread {
                busyText = null
                result.onSuccess { sum ->
                    refreshSpaceState()
                    Toast.makeText(
                        this,
                        getString(R.string.import_base_success, sum.extractedFiles, sum.muslPatchedSites),
                        Toast.LENGTH_LONG,
                    ).show()
                }.onFailure { err ->
                    android.util.Log.e("bhr_app", "importRuntimeBase failed", err)
                    Toast.makeText(this, getString(R.string.import_base_failed, err.message ?: "$err"), Toast.LENGTH_LONG).show()
                }
            }
        }
    }

    private fun launchHapSession(spaceId: String, app: InstalledHapRecord) {
        startActivity(
            Intent(this, AppSessionActivity::class.java).apply {
                putExtra(AppSessionActivity.EXTRA_SPACE_ID, spaceId)
                putExtra(AppSessionActivity.EXTRA_BUNDLE_NAME, app.bundleName)
                putExtra(AppSessionActivity.EXTRA_APP_LABEL, app.label)
                putExtra(AppSessionActivity.EXTRA_MAIN_ABILITY, app.mainAbility)
                putExtra(AppSessionActivity.EXTRA_SPLASH_BG, app.startWindowBackground)
            },
        )
    }

    companion object {
        const val ACTION_IMPORT_BASE = "com.berry.hapruntime.ACTION_IMPORT_BASE"
    }
}

@OptIn(ExperimentalFoundationApi::class)
@Composable
private fun VirtualSpaceDesktop(
    spaces: List<VirtualSpace>,
    currentSpaceId: String,
    apps: List<InstalledHapRecord>,
    icons: Map<String, Bitmap>,
    busyMessage: String?,
    daemonWarm: Boolean,
    gpuBackend: String,
    protocolAbi: Int,
    hostPageSize: Int,
    runtimeExecPresent: Boolean,
    hasRuntimeBase: Boolean,
    onSelectSpace: (String) -> Unit,
    onCreateClonedSpace: (String) -> Unit,
    onPickHap: () -> Unit,
    onLaunchApp: (InstalledHapRecord) -> Unit,
    onPinShortcut: (InstalledHapRecord) -> Unit,
    onClearData: (InstalledHapRecord) -> Unit,
    onUninstall: (InstalledHapRecord) -> Unit,
    onOpenBatterySettings: () -> Unit,
    onOpenDevSettings: () -> Unit,
    onImportRuntimeBase: () -> Unit,
    onStopWarmEngine: () -> Unit,
    onLoadDiagnostics: () -> String,
) {
    val currentSpace = spaces.firstOrNull { it.id == currentSpaceId }
    var showSpaceDialog by remember { mutableStateOf(false) }
    var showCreateSpaceDialog by remember { mutableStateOf(false) }
    var showSettingsDialog by remember { mutableStateOf(false) }
    var diagnosticsText by remember { mutableStateOf<String?>(null) }
    var selectedAppForMenu by remember { mutableStateOf<InstalledHapRecord?>(null) }
    var infoApp by remember { mutableStateOf<InstalledHapRecord?>(null) }

    Scaffold(
        containerColor = MaterialTheme.colorScheme.background,
    ) { innerPadding ->
        Column(
            modifier = Modifier
                .fillMaxSize()
                .padding(innerPadding)
                .padding(horizontal = 20.dp),
        ) {
            Spacer(Modifier.height(12.dp))

            // 顶部虚拟空间栏：标题 + 空间切换胶囊 + 设置
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                Column(modifier = Modifier.weight(1f)) {
                    Text(
                        text = stringResource(R.string.app_name),
                        style = MaterialTheme.typography.titleLarge,
                        fontWeight = FontWeight.Bold,
                        color = MaterialTheme.colorScheme.onBackground,
                    )
                    Spacer(Modifier.height(2.dp))
                    Text(
                        text = if (daemonWarm) {
                            stringResource(R.string.status_ready, apps.size)
                        } else {
                            stringResource(R.string.status_idle, apps.size)
                        },
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }

                Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    FilledTonalButton(
                        onClick = { showSpaceDialog = true },
                        shape = RoundedCornerShape(20.dp),
                        contentPadding = PaddingValues(horizontal = 14.dp, vertical = 8.dp),
                    ) {
                        Text(
                            text = (currentSpace?.name ?: stringResource(R.string.default_space_name)) + " ▾",
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }
                    OutlinedButton(
                        onClick = { showSettingsDialog = true },
                        shape = RoundedCornerShape(20.dp),
                        contentPadding = PaddingValues(horizontal = 14.dp, vertical = 8.dp),
                    ) {
                        Text("⚙")
                    }
                }
            }

            if (busyMessage != null) {
                Spacer(Modifier.height(12.dp))
                Card(
                    shape = RoundedCornerShape(16.dp),
                    colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.primaryContainer),
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Column(Modifier.padding(14.dp)) {
                        Text(
                            text = busyMessage,
                            style = MaterialTheme.typography.bodyMedium,
                            color = MaterialTheme.colorScheme.onPrimaryContainer,
                        )
                        Spacer(Modifier.height(8.dp))
                        LinearProgressIndicator(modifier = Modifier.fillMaxWidth())
                    }
                }
            }

            Spacer(Modifier.height(20.dp))

            if (apps.isEmpty()) {
                // 空虚拟空间引导卡片
                Box(
                    modifier = Modifier.fillMaxSize(),
                    contentAlignment = Alignment.Center,
                ) {
                    Card(
                        shape = RoundedCornerShape(20.dp),
                        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceVariant),
                        modifier = Modifier.fillMaxWidth(),
                    ) {
                        Column(
                            modifier = Modifier.padding(24.dp),
                            horizontalAlignment = Alignment.CenterHorizontally,
                        ) {
                            Text(
                                text = stringResource(R.string.empty_title),
                                style = MaterialTheme.typography.titleMedium,
                                fontWeight = FontWeight.SemiBold,
                            )
                            Spacer(Modifier.height(8.dp))
                            Text(
                                text = stringResource(R.string.empty_body),
                                style = MaterialTheme.typography.bodyMedium,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                                textAlign = TextAlign.Center,
                            )
                            Spacer(Modifier.height(20.dp))
                            Button(
                                onClick = onPickHap,
                                shape = RoundedCornerShape(20.dp),
                                contentPadding = PaddingValues(horizontal = 24.dp, vertical = 12.dp),
                            ) {
                                Text("+ " + stringResource(R.string.install_hap))
                            }
                        }
                    }
                }
            } else {
                // 虚拟空间 4 列应用图标网格（最后一格为 + 添加应用）
                LazyVerticalGrid(
                    columns = GridCells.Fixed(4),
                    verticalArrangement = Arrangement.spacedBy(20.dp),
                    horizontalArrangement = Arrangement.spacedBy(12.dp),
                    contentPadding = PaddingValues(bottom = 32.dp),
                    modifier = Modifier.fillMaxSize(),
                ) {
                    items(apps, key = { it.bundleName }) { app ->
                        val bmp = icons[app.bundleName]
                        Column(
                            horizontalAlignment = Alignment.CenterHorizontally,
                            modifier = Modifier
                                .clip(RoundedCornerShape(16.dp))
                                .combinedClickable(
                                    onClick = { onLaunchApp(app) },
                                    onLongClick = { selectedAppForMenu = app },
                                )
                                .padding(vertical = 6.dp, horizontal = 4.dp),
                        ) {
                            Surface(
                                shape = RoundedCornerShape(16.dp),
                                tonalElevation = 2.dp,
                                modifier = Modifier.size(60.dp),
                            ) {
                                if (bmp != null) {
                                    Image(
                                        bitmap = bmp.asImageBitmap(),
                                        contentDescription = app.label,
                                        contentScale = ContentScale.Crop,
                                        modifier = Modifier.fillMaxSize(),
                                    )
                                } else {
                                    Box(
                                        modifier = Modifier
                                            .fillMaxSize()
                                            .background(MaterialTheme.colorScheme.primaryContainer),
                                        contentAlignment = Alignment.Center,
                                    ) {
                                        Text(
                                            text = app.label.take(1).uppercase(),
                                            fontSize = 24.sp,
                                            fontWeight = FontWeight.Bold,
                                            color = MaterialTheme.colorScheme.onPrimaryContainer,
                                        )
                                    }
                                }
                            }
                            Spacer(Modifier.height(6.dp))
                            Text(
                                text = app.label,
                                style = MaterialTheme.typography.bodySmall,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                                textAlign = TextAlign.Center,
                            )
                        }
                    }

                    // 末尾 “+ 添加应用” 图标格
                    item(key = "__add_tile__") {
                        Column(
                            horizontalAlignment = Alignment.CenterHorizontally,
                            modifier = Modifier
                                .clip(RoundedCornerShape(16.dp))
                                .combinedClickable(onClick = onPickHap, onLongClick = {})
                                .padding(vertical = 6.dp, horizontal = 4.dp),
                        ) {
                            Box(
                                modifier = Modifier
                                    .size(60.dp)
                                    .clip(RoundedCornerShape(16.dp))
                                    .background(MaterialTheme.colorScheme.surfaceVariant),
                                contentAlignment = Alignment.Center,
                            ) {
                                Text(
                                    text = "+",
                                    fontSize = 28.sp,
                                    fontWeight = FontWeight.Medium,
                                    color = MaterialTheme.colorScheme.primary,
                                )
                            }
                            Spacer(Modifier.height(6.dp))
                            Text(
                                text = stringResource(R.string.add_app_tile),
                                style = MaterialTheme.typography.bodySmall,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                        }
                    }
                }
            }
        }
    }

    // 居中弹窗：长按应用操作菜单
    selectedAppForMenu?.let { app ->
        AlertDialog(
            onDismissRequest = { selectedAppForMenu = null },
            title = { Text(app.label) },
            text = {
                Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                    Text(
                        text = "${app.bundleName} · v${app.versionName}",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    Spacer(Modifier.height(8.dp))
                    TextButton(
                        onClick = { selectedAppForMenu = null; onLaunchApp(app) },
                        modifier = Modifier.fillMaxWidth(),
                    ) { Text(stringResource(R.string.action_open)) }
                    TextButton(
                        onClick = { selectedAppForMenu = null; onPinShortcut(app) },
                        modifier = Modifier.fillMaxWidth(),
                    ) { Text(stringResource(R.string.action_pin_shortcut)) }
                    TextButton(
                        onClick = { selectedAppForMenu = null; infoApp = app },
                        modifier = Modifier.fillMaxWidth(),
                    ) { Text(stringResource(R.string.action_app_info)) }
                    TextButton(
                        onClick = { selectedAppForMenu = null; onClearData(app) },
                        modifier = Modifier.fillMaxWidth(),
                    ) { Text(stringResource(R.string.action_clear_data)) }
                    TextButton(
                        onClick = { selectedAppForMenu = null; onUninstall(app) },
                        modifier = Modifier.fillMaxWidth(),
                    ) { Text(stringResource(R.string.action_uninstall), color = MaterialTheme.colorScheme.error) }
                }
            },
            confirmButton = {
                TextButton(onClick = { selectedAppForMenu = null }) { Text(stringResource(R.string.close)) }
            },
        )
    }

    // 居中弹窗：应用详情
    infoApp?.let { app ->
        AlertDialog(
            onDismissRequest = { infoApp = null },
            title = { Text(app.label) },
            text = {
                Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                    Text("Bundle: ${app.bundleName}", style = MaterialTheme.typography.bodySmall)
                    Text("Ability: ${app.mainAbility}", style = MaterialTheme.typography.bodySmall)
                    Text("Version: ${app.versionName} (${app.versionCode})", style = MaterialTheme.typography.bodySmall)
                    if (app.permissions.isNotEmpty()) {
                        HorizontalDivider(Modifier.padding(vertical = 4.dp))
                        Text(
                            text = app.permissions.joinToString("\n"),
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                }
            },
            confirmButton = {
                TextButton(onClick = { infoApp = null }) { Text(stringResource(R.string.close)) }
            },
        )
    }

    // 居中弹窗：多空间切换 / 多开管理
    if (showSpaceDialog) {
        AlertDialog(
            onDismissRequest = { showSpaceDialog = false },
            title = { Text(stringResource(R.string.spaces_title)) },
            text = {
                Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                    for (sp in spaces) {
                        val active = sp.id == currentSpaceId
                        FilledTonalButton(
                            onClick = { showSpaceDialog = false; onSelectSpace(sp.id) },
                            shape = RoundedCornerShape(14.dp),
                            modifier = Modifier.fillMaxWidth(),
                        ) {
                            Text(if (active) "● ${sp.name}" else sp.name)
                        }
                    }
                    HorizontalDivider(Modifier.padding(vertical = 6.dp))
                    OutlinedButton(
                        onClick = { showSpaceDialog = false; showCreateSpaceDialog = true },
                        shape = RoundedCornerShape(20.dp),
                        modifier = Modifier.fillMaxWidth(),
                    ) {
                        Text("+ " + stringResource(R.string.create_space))
                    }
                }
            },
            confirmButton = {
                TextButton(onClick = { showSpaceDialog = false }) { Text(stringResource(R.string.close)) }
            },
        )
    }

    // 居中弹窗：新建多开空间
    if (showCreateSpaceDialog) {
        var nameInput by remember { mutableStateOf("") }
        AlertDialog(
            onDismissRequest = { showCreateSpaceDialog = false },
            title = { Text(stringResource(R.string.create_space)) },
            text = {
                Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    Text(
                        text = stringResource(R.string.create_space_desc),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    OutlinedTextField(
                        value = nameInput,
                        onValueChange = { nameInput = it },
                        singleLine = true,
                        label = { Text(stringResource(R.string.create_space_hint)) },
                    )
                }
            },
            confirmButton = {
                Button(
                    onClick = {
                        if (nameInput.isNotBlank()) {
                            onCreateClonedSpace(nameInput)
                            showCreateSpaceDialog = false
                        }
                    },
                    shape = RoundedCornerShape(20.dp),
                ) { Text(stringResource(R.string.confirm)) }
            },
            dismissButton = {
                TextButton(onClick = { showCreateSpaceDialog = false }) { Text(stringResource(R.string.cancel)) }
            },
        )
    }

    // 居中弹窗：运行时状态与系统权限引导
    if (showSettingsDialog) {
        AlertDialog(
            onDismissRequest = { showSettingsDialog = false },
            title = { Text(stringResource(R.string.settings_title)) },
            text = {
                Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    Text("${stringResource(R.string.gpu_backend)}: $gpuBackend", style = MaterialTheme.typography.bodySmall)
                    Text(
                        "${stringResource(R.string.runtime_binary)}: ${if (runtimeExecPresent) "OK (libbhr_exec.so)" else "missing"}",
                        style = MaterialTheme.typography.bodySmall,
                    )
                    Text("${stringResource(R.string.protocol_abi)}: v$protocolAbi", style = MaterialTheme.typography.bodySmall)
                    Text("${stringResource(R.string.host_page_size)}: ${hostPageSize / 1024} KB", style = MaterialTheme.typography.bodySmall)
                    Text(
                        "${stringResource(R.string.runtime_base_status)}: " +
                            if (hasRuntimeBase) stringResource(R.string.runtime_base_ready)
                            else stringResource(R.string.runtime_base_missing),
                        style = MaterialTheme.typography.bodySmall,
                    )
                    HorizontalDivider(Modifier.padding(vertical = 4.dp))
                    Button(
                        onClick = { showSettingsDialog = false; onImportRuntimeBase() },
                        shape = RoundedCornerShape(20.dp),
                        modifier = Modifier.fillMaxWidth(),
                    ) { Text(stringResource(R.string.import_runtime_base)) }
                    if (daemonWarm) {
                        OutlinedButton(
                            onClick = { showSettingsDialog = false; onStopWarmEngine() },
                            shape = RoundedCornerShape(20.dp),
                            modifier = Modifier.fillMaxWidth(),
                        ) { Text(stringResource(R.string.stop_warm_engine)) }
                    }
                    OutlinedButton(
                        onClick = {
                            showSettingsDialog = false
                            diagnosticsText = onLoadDiagnostics()
                        },
                        shape = RoundedCornerShape(20.dp),
                        modifier = Modifier.fillMaxWidth(),
                    ) { Text(stringResource(R.string.view_runtime_logs)) }
                    OutlinedButton(
                        onClick = onOpenBatterySettings,
                        shape = RoundedCornerShape(20.dp),
                        modifier = Modifier.fillMaxWidth(),
                    ) { Text(stringResource(R.string.open_battery_settings)) }
                    OutlinedButton(
                        onClick = onOpenDevSettings,
                        shape = RoundedCornerShape(20.dp),
                        modifier = Modifier.fillMaxWidth(),
                    ) { Text(stringResource(R.string.open_dev_settings)) }
                }
            },
            confirmButton = {
                TextButton(onClick = { showSettingsDialog = false }) { Text(stringResource(R.string.close)) }
            },
        )
    }

    diagnosticsText?.let { report ->
        AlertDialog(
            onDismissRequest = { diagnosticsText = null },
            title = { Text(stringResource(R.string.runtime_logs_title)) },
            text = {
                Box(
                    modifier = Modifier
                        .fillMaxWidth()
                        .heightIn(min = 120.dp, max = 360.dp)
                        .verticalScroll(rememberScrollState()),
                ) {
                    Text(
                        text = report,
                        style = MaterialTheme.typography.bodySmall,
                        fontFamily = androidx.compose.ui.text.font.FontFamily.Monospace,
                    )
                }
            },
            confirmButton = {
                TextButton(onClick = { diagnosticsText = null }) { Text(stringResource(R.string.close)) }
            },
        )
    }
}

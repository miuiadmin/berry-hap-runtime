package com.berry.hapruntime

import android.content.Intent
import android.graphics.Color as AndroidColor
import android.os.Bundle
import android.provider.Settings
import android.view.Choreographer
import android.view.MotionEvent
import android.view.SurfaceHolder
import android.view.SurfaceView
import androidx.activity.ComponentActivity
import androidx.activity.OnBackPressedCallback
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import java.io.File
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.fadeOut
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Text
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp
import androidx.compose.ui.viewinterop.AndroidView

/**
 * 单个鸿蒙应用的全屏承载窗口：
 * 1) 立即渲染该 .hap 自己的启动图 (startWindowIcon + startWindowBackground)，无鸿蒙锁屏/桌面闪屏；
 * 2) 挂载全屏 SurfaceView 与 NativeBridge 零拷贝显示宿主、推送 Choreographer VSync；
 * 3) 首帧提交后淡出启动图；退出时回到虚拟空间桌面。
 */
class AppSessionActivity : ComponentActivity(), Choreographer.FrameCallback {
    private var spaceId: String = "default"
    private var bundleName: String = ""
    private var appLabel: String = ""
    private var mainAbility: String = "EntryAbility"
    private var firstFrameReady by mutableStateOf(false)
    private var baseMissing by mutableStateOf(false)
    private var bootPercent by mutableStateOf(5)
    private var bootStatusLine by mutableStateOf<String?>(null)
    private var bootFatalReason by mutableStateOf<String?>(null)
    private var vsyncActive = false
    private var frameTick = 0
    private var abilityProc: Process? = null

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enableEdgeToEdge()

        spaceId = intent.getStringExtra(EXTRA_SPACE_ID) ?: "default"
        bundleName = intent.getStringExtra(EXTRA_BUNDLE_NAME) ?: ""
        appLabel = intent.getStringExtra(EXTRA_APP_LABEL) ?: bundleName
        mainAbility = intent.getStringExtra(EXTRA_MAIN_ABILITY) ?: "EntryAbility"
        val splashBgHex = intent.getStringExtra(EXTRA_SPLASH_BG)
        val splashColor = parseHexColor(splashBgHex) ?: Color(0xFFFFFFFF)
        val splashBmp = RuntimeManager.loadSplashBitmap(this, spaceId, bundleName)
            ?: RuntimeManager.loadAppIconBitmap(this, spaceId, bundleName)
        val gpuBackend = if (NativeBridge.loaded) NativeBridge.nativeProbeGpuBackend() else "unknown"

        // 启动零拷贝显示宿主 + 虚拟输入管道 + 无头 bhr Arena 守护进程
        val dm = resources.displayMetrics
        val spaceRoot = File(RuntimeManager.store(this).spaceDir(spaceId), "root")
        if (NativeBridge.loaded) {
            NativeBridge.nativeSetupInputPipes(spaceRoot.absolutePath, dm.widthPixels, dm.heightPixels)
            NativeBridge.nativeStartDisplayHost(spaceId, dm.widthPixels, dm.heightPixels, 60, dm.densityDpi)
        }
        RuntimeManager.ensureDaemonStarted(this, spaceId)
        baseMissing = !RuntimeManager.hasRuntimeBase(this, spaceId)
        if (!baseMissing) {
            RuntimeManager.ensureHeadlessInitStarted(this, spaceId)
            abilityProc = RuntimeManager.launchAbility(this, spaceId, bundleName, mainAbility, appLabel)
        }

        // 系统返回手势：运行中转发 KEY_BACK(158) 给鸿蒙应用，底座未就绪或未上屏时直接退回虚拟空间桌面
        onBackPressedDispatcher.addCallback(
            this,
            object : OnBackPressedCallback(true) {
                override fun handleOnBackPressed() {
                    if (baseMissing || !firstFrameReady || !NativeBridge.loaded) {
                        finish()
                    } else {
                        NativeBridge.nativeSendKey(158, true)
                        NativeBridge.nativeSendKey(158, false)
                    }
                }
            },
        )

        setContent {
            BerrySpaceTheme {
                Box(modifier = Modifier.fillMaxSize()) {
                    // 底层全屏鸿蒙应用渲染面（SurfaceView -> NativeBridge ANativeWindow）
                    AndroidView(
                        modifier = Modifier.fillMaxSize(),
                        factory = { ctx ->
                            SurfaceView(ctx).apply {
                                setOnTouchListener { _, ev ->
                                    if (!NativeBridge.loaded) return@setOnTouchListener false
                                    when (ev.actionMasked) {
                                        MotionEvent.ACTION_DOWN, MotionEvent.ACTION_POINTER_DOWN -> {
                                            val idx = ev.actionIndex
                                            NativeBridge.nativeSendTouch(0, ev.getPointerId(idx), ev.getX(idx).toInt(), ev.getY(idx).toInt())
                                        }
                                        MotionEvent.ACTION_MOVE -> {
                                            for (i in 0 until ev.pointerCount) {
                                                NativeBridge.nativeSendTouch(1, ev.getPointerId(i), ev.getX(i).toInt(), ev.getY(i).toInt())
                                            }
                                        }
                                        MotionEvent.ACTION_UP, MotionEvent.ACTION_POINTER_UP, MotionEvent.ACTION_CANCEL -> {
                                            val idx = ev.actionIndex
                                            NativeBridge.nativeSendTouch(2, ev.getPointerId(idx), ev.getX(idx).toInt(), ev.getY(idx).toInt())
                                        }
                                    }
                                    true
                                }
                                holder.addCallback(
                                    object : SurfaceHolder.Callback {
                                        override fun surfaceCreated(h: SurfaceHolder) {
                                            if (NativeBridge.loaded) NativeBridge.nativeAttachSurface(h.surface)
                                            startVsync()
                                        }

                                        override fun surfaceChanged(h: SurfaceHolder, f: Int, w: Int, ht: Int) = Unit

                                        override fun surfaceDestroyed(h: SurfaceHolder) {
                                            stopVsync()
                                            if (NativeBridge.loaded) NativeBridge.nativeDetachSurface()
                                        }
                                    },
                                )
                            }
                        },
                    )

                    // 顶层启动页：展示该 .hap 自己的启动图，首帧到达后自动淡出
                    AnimatedVisibility(
                        visible = !firstFrameReady,
                        exit = fadeOut(),
                        modifier = Modifier.fillMaxSize(),
                    ) {
                        Box(
                            modifier = Modifier
                                .fillMaxSize()
                                .background(splashColor)
                                .padding(28.dp),
                            contentAlignment = Alignment.Center,
                        ) {
                            Column(
                                horizontalAlignment = Alignment.CenterHorizontally,
                                verticalArrangement = Arrangement.Center,
                            ) {
                                if (splashBmp != null) {
                                    Image(
                                        bitmap = splashBmp.asImageBitmap(),
                                        contentDescription = appLabel,
                                        modifier = Modifier.size(96.dp),
                                    )
                                    Spacer(Modifier.height(16.dp))
                                }
                                Text(
                                    text = stringResource(R.string.session_starting, appLabel),
                                    style = MaterialTheme.typography.titleMedium,
                                    fontWeight = FontWeight.SemiBold,
                                    color = Color(0xFF18151F),
                                )
                                if (!baseMissing && bootFatalReason == null) {
                                    Spacer(Modifier.height(14.dp))
                                    LinearProgressIndicator(
                                        progress = { (bootPercent / 100f).coerceIn(0.05f, 1f) },
                                        modifier = Modifier.fillMaxWidth(0.55f),
                                    )
                                    bootStatusLine?.let { line ->
                                        Spacer(Modifier.height(6.dp))
                                        Text(
                                            text = line,
                                            style = MaterialTheme.typography.bodySmall,
                                            color = Color(0xFF5A5366),
                                        )
                                    }
                                }
                                bootFatalReason?.let { fatal ->
                                    Spacer(Modifier.height(20.dp))
                                    Card(
                                        shape = RoundedCornerShape(16.dp),
                                        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.errorContainer),
                                        modifier = Modifier.fillMaxWidth(),
                                    ) {
                                        Column(
                                            modifier = Modifier.padding(18.dp),
                                            horizontalAlignment = Alignment.CenterHorizontally,
                                        ) {
                                            Text(
                                                text = fatal,
                                                style = MaterialTheme.typography.bodySmall,
                                                textAlign = TextAlign.Center,
                                                color = MaterialTheme.colorScheme.onErrorContainer,
                                            )
                                            Spacer(Modifier.height(12.dp))
                                            OutlinedButton(
                                                onClick = {
                                                    runCatching { startActivity(Intent(Settings.ACTION_APPLICATION_DEVELOPMENT_SETTINGS)) }
                                                },
                                                shape = RoundedCornerShape(20.dp),
                                            ) {
                                                Text(stringResource(R.string.open_dev_settings))
                                            }
                                            Spacer(Modifier.height(8.dp))
                                            Button(onClick = { finish() }, shape = RoundedCornerShape(20.dp)) {
                                                Text(stringResource(R.string.back_to_space))
                                            }
                                        }
                                    }
                                }
                                if (baseMissing) {
                                    Spacer(Modifier.height(24.dp))
                                    Card(
                                        shape = RoundedCornerShape(16.dp),
                                        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceVariant),
                                        modifier = Modifier.fillMaxWidth(),
                                    ) {
                                        Column(
                                            modifier = Modifier.padding(18.dp),
                                            horizontalAlignment = Alignment.CenterHorizontally,
                                        ) {
                                            Text(
                                                text = stringResource(R.string.session_base_missing_title),
                                                style = MaterialTheme.typography.titleSmall,
                                                fontWeight = FontWeight.Bold,
                                            )
                                            Spacer(Modifier.height(8.dp))
                                            Text(
                                                text = stringResource(R.string.session_base_missing_body, gpuBackend),
                                                style = MaterialTheme.typography.bodySmall,
                                                textAlign = TextAlign.Center,
                                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                                            )
                                            Spacer(Modifier.height(14.dp))
                                            Button(
                                                onClick = { finish() },
                                                shape = RoundedCornerShape(20.dp),
                                            ) {
                                                Text(stringResource(R.string.back_to_space))
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    private fun startVsync() {
        if (vsyncActive) return
        vsyncActive = true
        Choreographer.getInstance().postFrameCallback(this)
    }

    private fun stopVsync() {
        vsyncActive = false
        Choreographer.getInstance().removeFrameCallback(this)
    }

    override fun doFrame(frameTimeNanos: Long) {
        if (!vsyncActive) return
        if (NativeBridge.loaded) {
            NativeBridge.nativeSendVsync(frameTimeNanos)
            if (!firstFrameReady && NativeBridge.nativePresentedFrames() > 0L) {
                firstFrameReady = true
            }
            // 启动阶段每 30 帧（约 0.5 秒）轮询一次 kmsg 启动里程碑与 Phantom Process 强杀检测
            if (!firstFrameReady && !baseMissing && (++frameTick % 30 == 0)) {
                val p = RuntimeManager.readBootProgress(this, spaceId)
                bootPercent = p.percent
                bootStatusLine = p.lastService?.let { "$it · ${p.percent}%" }
                if (p.fatalReason != null) bootFatalReason = p.fatalReason
            }
            // 目标鸿蒙应用退出、焦点回落到隐藏的 sceneboard 桌面层时，自动关窗回到虚拟空间桌面
            if (firstFrameReady && !NativeBridge.nativeIsAppForeground()) {
                finish()
                return
            }
        }
        Choreographer.getInstance().postFrameCallback(this)
    }

    override fun onDestroy() {
        stopVsync()
        abilityProc?.destroy()
        abilityProc = null
        if (NativeBridge.loaded) NativeBridge.nativeDetachSurface()
        super.onDestroy()
    }

    private fun parseHexColor(raw: String?): Color? {
        if (raw.isNullOrBlank()) return null
        return runCatching { Color(AndroidColor.parseColor(raw.trim())) }.getOrNull()
    }

    companion object {
        const val EXTRA_SPACE_ID = "space_id"
        const val EXTRA_BUNDLE_NAME = "bundle_name"
        const val EXTRA_APP_LABEL = "app_label"
        const val EXTRA_MAIN_ABILITY = "main_ability"
        const val EXTRA_SPLASH_BG = "splash_bg"
    }
}

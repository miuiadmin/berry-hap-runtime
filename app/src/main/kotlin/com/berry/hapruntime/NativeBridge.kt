package com.berry.hapruntime

import android.content.Context
import android.view.Surface
import java.io.File

/** Android 宿主原生桥接（JNI -> libbhr_native.so）与 libbhr_exec.so 运行时定位。 */
object NativeBridge {
    @Volatile
    var loaded: Boolean = false
        private set

    init {
        loaded = try {
            System.loadLibrary("bhr_native")
            true
        } catch (_: UnsatisfiedLinkError) {
            false
        }
    }

    /** Android 10+ 要求 execve 只能执行 nativeLibraryDir 下打包释放的 lib*.so。 */
    fun runtimeExecutable(context: Context): File =
        File(context.applicationInfo.nativeLibraryDir, "libbhr_exec.so")

    external fun nativeProtocolVersion(): Int
    external fun nativeProbeGpuBackend(): String
    external fun nativeStartDisplayHost(spaceId: String, width: Int, height: Int, refreshHz: Int, dpi: Int): Boolean
    external fun nativeAttachSurface(surface: Surface)
    external fun nativeDetachSurface()
    external fun nativeSendVsync(timestampNs: Long)
    external fun nativePresentedFrames(): Long
    external fun nativeIsAppForeground(): Boolean
    external fun nativeStopDisplayHost()
    external fun nativeSetupInputPipes(spaceRoot: String, width: Int, height: Int): Boolean
    external fun nativeSendTouch(action: Int, slot: Int, x: Int, y: Int)
    external fun nativeSendKey(linuxKeyCode: Int, pressed: Boolean)
}

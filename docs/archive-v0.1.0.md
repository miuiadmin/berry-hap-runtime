# Berry HAP Runtime — v0.1.0 归档状态备忘

- **归档日期**：2026-12-31
- **仓库**：`https://github.com/miuiadmin/berry-hap-runtime`（Public，`main`）
- **正式发布 Tag**：[`v0.1.0`](https://github.com/miuiadmin/berry-hap-runtime/releases/tag/v0.1.0)（附 `berry-hap-runtime-debug.apk`、`bhr-demo-base.zip`、`SHA256SUMS.txt`）
- **CI 状态**：GitHub Actions 3/3 全绿（原生 `ubuntu-24.04-arm` 内核测试 + 15/15 JVM 真文件系统测试 + Debug APK 构建与审计）

## 已完成并实测验证的里程碑（M0–M13）

1. **Android 虚拟空间桌面 APK（`app/`，`shared/`）**
   - 无 Root 安装至 arm64 Android 12–16，Material 3 Compose 虚拟空间桌面、多开克隆空间、可逆 overlay、内置 `kmsg` 日志诊断与热驻留引擎启停；
   - 机端 `.hap` / `.hsp` / `.app` 安全解析（RestoolV1/V2 + 分层图标合成 + 防 Zip Slip）与机端 EC P-256 + 4 KB 代码段对齐 + HAP v3 + fs-verity 签名（实测真实 79.4 MB HarmonyOS 6.1.1 `com.berry.hapi`）；
   - 纯 Kotlin 机端 EROFS（Compact/Extended + FLAT_PLAIN/INLINE + LZ4/LZ4HC + 0padding）与 Android Sparse + ext4 解包器、`update_full_base.zip`（`update.bin` TLV-5）零落盘流式导入；
   - 宿主 DNS（`ConnectivityManager` → `/etc/resolv.conf`）、时区（`TZ`）与语言（`LANG`）自动同步；`bm install -r -p` 自动重试（`9568404` 权限修复 + `NEEDS_RESIGN` 重签）。

2. **无 Root ARM64 用户态运行时（`runtime/bhr`）**
   - 70 KB freestanding 静态 ARM64 二进制，支持动态 `AT_PAGESZ`（4 KB / 16 KB）、`ld-musl` `.stubs` 快路径 + `seccomp-bpf` `SIGSYS` 兜底、虚拟挂载表、`execve`/`#!` 重入；
   - 64 位用户态共享内存 Binder：1 MB/进程 `BC_FREE_BUFFER` Slab 回收、每线程事务栈零串扰、`BINDER_TYPE_FD`（`SCM_RIGHTS`）、`BR_DEAD_BINDER`、`BC_TRANSACTION_SG`/`BC_REPLY_SG` + `BINDER_TYPE_PTR`/`BINDER_TYPE_FDA`；
   - 虚拟设备与凭据兼容：`/dev/ashmem`、`/dev/kmsg`、`/sys/fs/selinux/*`、`/proc/*/cmdline`、`/proc/*/status` 虚拟 `Uid/Gid/CapEff`、`SO_PEERCRED`、`recvmsg` `SCM_CREDENTIALS`、`appspawn` `unshare/chroot/pivot_root/setns`、按虚拟空间隔离的超长 `AF_UNIX`（`bind`/`connect`/`sendto` + 标记文件）。
   - 实测在 `bhr` 非特权沙箱内直接加载并执行真实 HarmonyOS 6.1.1 `libsecurec.so` 与 1.26 MB `libc++_shared.so`（见 `docs/harmonyos-abi-probe.md`）。

3. **显示、音频、输入与真实 Vulkan 1.3 WSI 桥接（`protocol/`、`native/`、`drivers/`、`chip/`）**
   - 12 层原子 `ASurfaceControl` 硬件合成 + `BHR_USAGE_GPU_DIRECT` 零拷贝通道 + `AAudio` 低延迟共享内存环 + `/dev/input/event0`/`event1` 触摸/返回键；
   - `vulkan.bhr.so` 完整 Khronos Vulkan ICD v5 + `VK_OHOS_surface` + `VK_KHR_swapchain` + `VkRenderPass(PRESENT_SRC_KHR)` 兼容 + `vkCmdBlitImage` 零宽夹紧 + Flutter Impeller 重复 semaphore wait 剥离；
   - 在真实 Android 15（API 35, `u0_a148`，无 Root）上实测跑通：① `bhr-demo-base.zip` 首帧 + 触摸 + 返回键回桌面；② 真实 Mesa 24.x Lavapipe（LLVM 19.1.4，Vulkan 1.3.289）`VkRenderPass` → `VK_KHR_swapchain` → `ASurfaceControl` 上屏与实时触摸。

## 后续恢复开发时的下一步（Bring-up 清单）

1. 导入一份真实的开源 **OpenHarmony 5.x/6.x arm64 系统镜像**（`system.img` + `vendor.img`）或用户自备 **HarmonyOS `update_full_base.zip`**；
2. 拉起真实 `/system/bin/init` → `samgr` → `foundation` → `render_service` → `appspawn`，对照 App 内「查看运行日志与诊断」（`<space>/run/kmsg`）逐条对齐具体系统版本的 `libdisplay_composer`/`libdisplay_buffer` VDI 虚表、参数服务与 `masked-app-mode` 屏蔽项；
3. 按 `drivers/mesa/build-mesa.sh` 编入真机 Turnip（Adreno）/ PanVK（Mali）硬件 Vulkan 后端替换 Lavapipe。

## 恢复本地构建

工作区已清理所有派生构建产物以瘦身，需要重编时只需执行：

```bash
bash build.sh
bash tools/build-demo-base.sh
```

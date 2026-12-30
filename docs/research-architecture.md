# Berry HAP Runtime — 技术调研与虚拟空间架构方案

> 日期：2026-12-30  
> 状态：架构定案（以「Android 虚拟空间 / 多开容器」为核心产品形态）  
> 参考项目：[NarYuki/Droidmony](https://github.com/NarYuki/Droidmony)、[tiann/iDroid](https://github.com/tiann/iDroid)、OpenHarmony / Mesa（Turnip & PanVK）

---

## 1. 产品形态定位：鸿蒙版「Android 虚拟空间 / 多开软件」

用户打开 `Berry HAP Runtime` APK 后的完整交互闭环：

```text
+-------------------------------------------------------+
|  Berry HAP Runtime · 虚拟空间桌面 (Android Compose)    |
|  [空间切换: 默认空间 v]                    [+ 安装] [⚙] |
|                                                       |
|   +--------+   +--------+   +--------+   +--------+   |
|   | [图标] |   | [图标] |   | [图标] |   |   +    |   |
|   | Berry  |   | 微信   |   | 哔哩   |   | 导入   |   |
|   | HAPI   |   | (HAP)  |   | (HAP)  |   | .hap   |   |
|   +--------+   +--------+   +--------+   +--------+   |
|                                                       |
|  状态条: 运行时休眠中 / 热态就绪 · 长按图标管理/多开    |
+-------------------------------------------------------+
                         │ 点击任意鸿蒙应用图标
                         ▼
+-------------------------------------------------------+
|  AppSessionActivity (Android 全屏窗口)                 |
|  1. 瞬间展示该 .hap 自己的启动图 (startWindowIcon)     |
|  2. 后台按需启动/复用无头鸿蒙运行时（无锁屏/无向导）    |
|  3. aa start -b <bundle> -a <mainAbility>             |
|  4. 目标应用首帧提交 -> 无缝淡出启动图，进入原生画面    |
|  5. 退出应用/焦点退回系统桌面 -> 自动关窗回到虚拟空间   |
+-------------------------------------------------------+
```

**核心体验差异**：
- **像多开/虚拟空间，不像“虚拟机套手机”**：没有二次锁屏、没有华为开机向导、没有嵌套手机桌面；打开就是你的鸿蒙应用图标网格，点谁直接全屏进谁。
- **冷态秒开、零偷电**：已装 `.hap` 的真实图标、中英文名称、启动图在安装阶段由 Kotlin 直接从 `.hap` 提取并缓存，打开虚拟空间桌面不启动任何鸿蒙进程；只有点击应用时才按需拉起运行时并在活跃期热驻留，切应用几乎秒开。
- **天然支持多空间 / 多开**：多个虚拟空间共享只读运行时系统文件（符号链接），各自持有独立 `/data` 与软件安全芯片密钥，同一 `.hap` 应用可在不同空间独立登录多开。

---

## 2. 实证调研：为什么底层必须是用户态 ARM64 ELF 运行时

对本机真实构建的 HarmonyOS 6.1.1（API 24）应用包 `com.berry.hapi`（`/Users/murongcheng/code/hapi-hmos/entry/build/default/outputs/default/entry-default-unsigned.hap`）进行解包与 `llvm-readelf -d` 依赖分析：

- **`module.json` 关键信息**：
  - `compileSdkType: "HarmonyOS"`、`targetAPIVersion: 60101024`、`virtualMachine: "ark13.0.1.0"`
  - `bundleName: "com.berry.hapi"`、`mainElement: "EntryAbility"`
  - 直接给出 `iconId`（`16777219`）、`labelId`（`16777216`）、`startWindowIconId`（`16777236`）、`startWindowBackgroundId`（`16777228`），可配合包内 `resources.index` 在 Android 侧直接提取图标、名称与启动页，无需启动鸿蒙系统。
- **原生 `.so` 真实依赖**：
  - `libs/arm64-v8a/liblatex.so` 直接依赖 `libnative_drawing.so` 与 HarmonyOS **musl `libc.so`**；
  - `libs/arm64-v8a/runtime/libohos.ability.so` 直接依赖 40+ 个 HarmonyOS 系统 `.z.so`（含 `libabilitykit_native.z.so`、`libappkit_native.z.so`、`libuiabilitykit_native.z.so` 及 HarmonyOS 6.x 特有 `*_diff.z.so`、`libcj_*_ffi.z.so`）。

**结论**：
- 纯 Bionic / ArkUI-X 封装无法运行已编译商业 `.hap`；
- **免 root 用户态 ARM64 ELF + Syscall 改写 + 共享内存 Binder + Android HAL 桥接**（Droidmony / iDroid 路线）是让 Android 单 APK 真正跑通鸿蒙 `.hap` 的唯一工程正解；
- 我们在这一底座之上，把产品层重构为 **Android 虚拟空间桌面 + 无感无头运行时托管 + 应用直达全屏窗口**。

---

## 3. 核心架构分层

```text
+-----------------------------------------------------------------------+
|  app/ · Android 虚拟空间宿主壳 (Kotlin + Jetpack Compose Material 3)   |
|  · SpaceHomeScreen (图标网格 / +安装 / 多空间切换 / 长按管理)          |
|  · AppSessionActivity (Splash 过渡 -> 全屏鸿蒙 Surface -> 退出即回桌面) |
|  · Android 快捷方式 / 返回手势 / IME / 权限与电源引导                   |
+-----------------------------------+-----------------------------------+
                                    |
+-----------------------------------v-----------------------------------+
|  shared/ · 纯 Kotlin 领域层 (支持宿主 JVM 单测)                        |
|  · HapParser (ZIP 安全校验 + module.json + resources.index 图标/名称)  |
|  · HapSigner (HAP v3 <hap sign block> + PKCS#7 + 4KB fs-verity 树)    |
|  · SpaceStore (共享只读底座 + 独立 /data 多空间 + 可逆 overlay 升级)   |
|  · RuntimeMonitor (启动进度、应用窗口前台状态、外部强杀检测)           |
+-----------------------------------+-----------------------------------+
                                    | JNI
+-----------------------------------v-----------------------------------+
|  native/ · Android 原生桥接 (C++)                                     |
|  · AHardwareBuffer / SurfaceControl 零拷贝呈像  · AAudio 低延迟音频    |
|  · MediaCodec 硬编解码  · Camera2  · 只读镜像流式解包                  |
+-----------------------------------^-----------------------------------+
                                    | Unix Socket + SCM_RIGHTS + SHM
                                    | (唯一 ABI 真相源: protocol/*.h)
+-----------------------------------v-----------------------------------+
|  drivers/ · Guest 侧 HAL 驱动 (aarch64-linux-musl)                    |
|  · vulkan.bhr.so ICD -> Mesa Turnip (Adreno) / PanVK (Mali) / Lavapipe|
|  · display (composer/gralloc) · audio · video · camera · net          |
+-----------------------------------+-----------------------------------+
                                    | 运行于用户态兼容层内
+-----------------------------------v-----------------------------------+
|  runtime/ · 用户态内核运行时 bhr (freestanding static ARM64 ELF)       |
|  · 动态页大小 ELF 加载与 exec 重入  · musl svc #0 静态改写 + seccomp   |
|  · 固定基址 SHM Arena (Binder / 虚拟挂载表 / AccessToken / QoS / 守护) |
+-----------------------------------------------------------------------+
```

---

## 4. 关键技术专题拆解

### 4.1 关键难点：如何隐藏鸿蒙 OOBE、锁屏与桌面，做到“点图标直进应用”
这是虚拟空间体验成败的**第一核心技术问题**：
1. **一次性预置跳过 OOBE 与锁屏**：
   - 创建空间时，在 `/data` 与系统参数层预置已完成引导与关闭锁屏的状态，让运行时启动后直接进入可用窗口态，永不弹开机向导与锁屏密码页。
2. **隐藏式托管 SceneBoard（绝不能盲目干掉它）**：
   - 在 HarmonyOS 6/7 上，`com.ohos.sceneboard` 不只是桌面图标网格，还承载了 `SceneSessionManager`（窗口会话、焦点、Ability 生命周期协调）。盲目屏蔽 `sceneboard` 会导致 `aa start` 建不出应用窗口。
   - **正确机制（Hidden Session Host）**：
     - 保留 `sceneboard` 在后台作为窗口会话宿主，但 Android 端**在未打开目标 `.hap` 前不显示其画面**；
     - 用户点击虚拟空间里的某个应用图标 → `AppSessionActivity` 先展示该 `.hap` 自己的 `startWindowIcon` + 背景色 Splash → 后台执行 `aa start -b <bundle> -a <mainAbility>` → 通过窗口/Ability 状态与 `composer` 首帧提交确认目标应用已全屏前台 → 淡出 Splash；
     - 用户在鸿蒙应用内按 Android 返回手势退出根页面（或窗口焦点回落到 `sceneboard` 桌面层）→ `AppSessionActivity` 立即结束，用户无缝回到 **Berry HAP Runtime 的虚拟空间桌面**；
     - 整个过程用户**从头到尾看不到鸿蒙锁屏和鸿蒙桌面**，感知上就是标准的“虚拟空间多开软件”。
3. **OpenHarmony 开源底座（无 SceneBoard）**：
   - OpenHarmony 标准系统由 `foundation`（WMS）直接管理应用窗口，无需 `sceneboard`，进一步适合 CI 自动化测试与轻量开源 `.hap` 运行。

### 4.2 虚拟空间桌面零启动开销：`.hap` 元数据与 `resources.index` 解析
要让虚拟空间桌面秒开、且像原生多开软件一样展示真实图标与中文应用名：
- `shared/HapParser` 在安装 `.hap` 时直接解析 ZIP 内的 `module.json` 与二进制 `resources.index`（OpenHarmony `ResourceTable` 索引格式：128 字节头 + KeyParams 索引表 + DataItem 列表，按 `resId` + 语言/分辨率限定符匹配）；
- 提取出：
  - `bundleName`、`versionName`、`versionCode`、`mainAbility`
  - 本地化应用名称（`labelId` → 中文/英文回退）
  - 应用图标（`iconId` → PNG/WebP 或 `layered_image.json` 前景+背景合成图标）
  - 启动页图标与背景色（`startWindowIconId`、`startWindowBackgroundId`）
  - 声明权限列表与 Deep Link `skills`
- 缓存到空间元数据目录 `spaces/<spaceId>/apps/<bundle>/meta.json` + `icon.png`，桌面直接渲染，无需唤醒运行时。

### 4.3 用户态内核运行时（`runtime/bhr`）
- **独立静态二进制**：`-ffreestanding -static --image-base=0x2000000000 -z separate-code -mgeneral-regs-only`，零 Bionic/musl 依赖。
- **动态 4 KB / 16 KB 页适配（相对 Droidmony 的首日升级）**：读取 `auxv` 的 `AT_PAGESZ` 对齐 ELF 段与 `.stubs` 映射，避免硬编码 `4096` 在 Android 15/16/17 16 KB 页新机上失败。
- **双轨 Syscall 拦截**：
  - **快路径（~2 ns）**：静态扫描 `ld-musl-aarch64.so.1`，把需拦截的 ~100 个 syscall 的 `svc #0` 改写为跳向尾部 `.stubs` 页 → `entry.S` → `rt_sys()`；其余调用保持原生零开销。
  - **兜底路径（~450 ns）**：二分查找 `seccomp-bpf` 过滤器拦截其他 `.so`/内联 syscall，经 `SIGSYS` 转 `rt_sys()`，并把 Android 自身 seccomp 拒绝的调用转为 `-ENOSYS`。
- **固定基址 SHM Arena（`0x2100000000`）**：
  - 用户态 Binder（`/dev/binder`、`/dev/hwbinder`、`/dev/vndbinder`，单拷贝事务、futex 唤醒、`SCM_RIGHTS` 传 fd、死亡通知、`bhr -d` 进程死亡监测）；
  - 全局+每进程虚拟挂载表（支持 `hmdfs`/`sharefs` 与每应用沙箱隔离）；
  - 虚拟设备：`/dev/ashmem`（`memfd` + seal）、`/dev/access_token_id`、`/dev/code_sign`（xattr 标记）、`/sys/fs/selinux/*`、`/proc/*/cmdline`、`/proc/thread-self/sched_qos_ctrl`（QoS→受控 nice）。

### 4.4 图形、媒体与 `.hap` 机端签名
- **图形零拷贝**：`drivers/display`（`composer` / `gralloc`）↔ `protocol/disp.h` ↔ `native/`（`AHardwareBuffer` + `SurfaceControl`），Vulkan 经 `vulkan.bhr.so` ICD 对接 **Mesa Turnip（Adreno）**、**PanVK（Mali/Immortalis）** 与 **Lavapipe（开发/CI 软渲染兜底）**。
- **`.hap` 安装与机端签名**：
  - 兼容 `.hap`、`.hsp` 与多包 `.app`（zip 内含多个 `.hap`/`.hsp`）；
  - 保留已签名包原签名，仅对未签名包或用户显式重签时在机端生成 **HAP v3 `<hap sign block>` + PKCS#7 Profile + 4 KB fs-verity Merkle 树**，并把每台手机独立的本地公钥 CA 注入 `/system/etc/security/trusted_root_ca.json` 与 `trusted_apps_sources.json`；
  - 底层调用空间内 `bm install -r -p ...` 完成注册，安装前自动修复 `/data/service/el1/public/profiles/{debug,release}` 权限。
- **瘦身底座与多空间**：
  - 流式解包用户提供的固件包，跳过 4.7 GB AI LLM、非核心预装系统应用、开机视频与壁纸；
  - 屏蔽电话/短信/NearLink/WisePlay/遥测等无关守护进程以压低常驻进程数；
  - 新建空间通过只读目录符号链接共享同一份底座，仅独立 `/data` 与 `dev/bhr_tee`，实现低占用的多空间与应用多开。

---

## 5. 高危踩坑清单（必须从第一行代码规避）

1. **Android 12+ Phantom Process 32 进程硬限**：最小化常驻进程 + 首次引导解除限制 + 监控关键服务外部强杀次数并报明确原因。
2. **行步长（Row Stride）双语义冲突**：Android 展示缓冲回避 2048 字节倍数，鸿蒙 CPU 快照（`PixelMap::clone`）假设 64 字节紧密对齐；严格拆分 `d_screen` 与 `d_tight`。
3. **Sync Fence FD 泄漏**：鸿蒙 `render_service` dup 走 fence 不关原 fd，120 Hz 下几分钟耗尽 fd；交出 fence 时打标（`F_SETSIG`）并在 N 帧后按 `SYNC_IOC_FILE_INFO` 安全回收。
4. **Mali / MediaTek 非缓存显存原子操作致整机 Kernel Panic**：严禁对显存共享缓冲区做原子指令；Mali 侧请求 cached 缓冲且导入不启用 CPU 缓存共享（防 64 字节拖影）。
5. **DDGR 零宽/零高 `vkCmdBlitImage` 挂死 GPU**：Vulkan 前端强制夹紧最小边长为 1。
6. **Flutter Impeller 重复 wait 同一 swapchain semaphore**：Vulkan 前端拦截已消费 semaphore 的二次 wait，防 `VK_ERROR_DEVICE_LOST`。
7. **Adreno 740/8xx 特定缺陷**：Adreno 740 探测 `TPL1_DBG_ECO_CNTL1` 压缩位传 Turnip；Adreno 8xx 关 bindless 描述符预取防丢背景，加强 tile 屏障防毛玻璃闪烁。
8. **SELinux 文件标签重算耗时 20 秒**：持久化 `user.bhr.sehash` 扩展属性避免每次启动全盘重标 `/data`。
9. **AAudio 低延迟模式与欠载破音**：强制 `AAUDIO_PERFORMANCE_MODE_LOW_LATENCY` + 自适应缓冲片数（起 3 片，欠载 +1，静默回落）。
10. **启动期 VSync 节拍与厂商绑核**：启动未见屏前也要 30 Hz 推 vsync 推进首帧；进程首启重置 `sched_setaffinity` 为全核。

---

## 6. 本机环境与立即开工顺序（M0 → M1）

### 6.1 本机环境（2026-12-30 实测）
- **已就绪**：Apple Silicon `arm64` macOS、`/opt/homebrew/opt/llvm@21`（clang/ld.lld/llvm-readelf）、`/opt/homebrew/opt/openjdk@21`、**原生 `arm64` Docker 29.8.2**、`meson`/`ninja`/`adb`、DevEco Studio（含真实测试包 `hapi-hmos/.../entry-default-unsigned.hap`）。
- **M2 打包 APK 前待补**：Android SDK/NDK、`glslangValidator`（`brew install glslang`）与一台开启调试的 arm64 Android 12+ 真机。

### 6.2 开工落地顺序
1. **M0（工程骨架 + `shared/` 虚拟空间资产与签名引擎）**：
   - 搭建 Gradle 多模块骨架；
   - 实现 `HapParser`（安全 ZIP + `module.json` + **`resources.index` 二进制资源表解析**，直接从真包 `entry-default-unsigned.hap` 提取出真实图标、中文名称与启动页配置）与 `HapSigner`（HAP v3 + fs-verity 机端签名），全部跑通宿主 JVM 单测。
2. **M1（`runtime/bhr` 零真机闭环）**：
   - 用 `llvm@21` 编译 freestanding ARM64 `build/bhr`（含动态 `AT_PAGESZ`）；
   - 在本机 `arm64` Linux Docker 中跑通真实 musl ELF 加载、syscall 改写快路径、`seccomp-bpf` 慢路径、虚拟挂载表与双进程 SHM Binder 往返测试。
3. **M2（虚拟空间桌面 APK + 首帧显示）**：
   - 落地 `app/` 虚拟空间图标桌面（网格桌面 + `+` 导入 `.hap` + 长按管理 + 多空间）与 `AppSessionActivity`（Splash + 全屏 Surface），接入 `protocol/disp.h`、`native/`、`drivers/display` 打通首帧。
4. **M3（真 `.hap` 无感直开闭环）**：
   - 接通无头运行时 OOBE/锁屏跳过、隐藏 SceneBoard 托管、`bm install` / `aa start` 直达应用全屏与退出自动回桌面，跑通 `com.berry.hapi` 真包。

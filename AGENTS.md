# AGENTS.md — Berry HAP Runtime 开发与协作守则

本文件是给所有人类贡献者与 AI 编码代理的硬约束。**先读完本文件，再改代码。**

---

## 1. 产品形态与项目定位

- **项目名**：`berry-hap-runtime`（应用显示名：`Berry HAP Runtime`，建议包名：`com.berry.hap.runtime`）
- **核心产品形态（类 Android 虚拟空间 / 多开软件）**：
  - 打开 APK 直接进入 **虚拟空间应用桌面**（类似 Parallel Space / BlackBox / VirtualApp 的图标网格界面），里面展示所有已安装的鸿蒙应用真实图标与名称，并提供 **`+ 安装 .hap/.hsp/.app`** 入口与空间管理。
  - 点击虚拟空间里的任意鸿蒙应用图标 → **直接全屏进入该应用本身**（显示该 `.hap` 自带启动图过渡 → 首帧就绪后无缝切入应用画面），**绝不把鸿蒙锁屏、OOBE 开机向导、鸿蒙系统桌面暴露给普通用户**。
  - 退出应用后平滑回到 Berry HAP Runtime 的虚拟空间桌面；支持将单个鸿蒙应用固定为 Android 桌面快捷方式，以及通过共享只读底座 + 独立 `/data` 实现多空间 / 鸿蒙应用多开。
- **目标平台**：**arm64 Android 12+（Linux ≥ 4.19）**，普通 APK 安装，**免 root、免虚拟机、免 `adb` 提权**。
- **技术参考与致敬**：底层执行机制参考并致敬 [`NarYuki/Droidmony`](https://github.com/NarYuki/Droidmony)（guest C 库 syscall 改写 + `seccomp-bpf` 兜底 + 用户态共享内存 Binder + Mesa Turnip/PanVK Vulkan ICD + Android 原生 HAL 桥接）。
- **工作语言**：沟通、文档与代码注释使用简体中文；代码标识符、协议字段、日志标签与构建命令保持英文。

---

## 2. 最高原则：边界清单

### 做
- **虚拟空间体验第一**：
  - 虚拟空间桌面必须在底层运行时**完全休眠时也能秒开**（图标、应用名、启动图在安装阶段由 `shared/` 直接解析 `.hap` 并缓存，不依赖运行时在线）；
  - 底层鸿蒙运行时对用户保持**无感托管**：自动跳过 OOBE 与锁屏、隐藏系统桌面层、按需冷启并在空间活跃期热驻留、闲置超时后自动休眠释放资源；
  - 交互顺应 Android 习惯：系统返回手势映射到鸿蒙 Back，退出应用根页自动回到虚拟空间桌面，优先桥接 Android 输入法与剪贴板。
- **免 root、免 VM**：所有机制必须跑在普通 Android App 沙箱内（兼容现代 `targetSdk` 与 SELinux `untrusted_app` 约束）。
- **宿主隔离与 fail-closed**：
  - 鸿蒙进程只允许向本运行时管理的进程发信号；
  - 严禁写入宿主真实 `/proc/sys` 或 `/sys`；
  - `reboot` / 关机类系统调用只作用于运行时实例本身；
  - Android 权限（定位、相机、麦克风、通知等）按需申请，拒绝时降级而非崩溃。
- **分层单向依赖**：协议独立、运行时无 Android UI 依赖、UI 不触碰底层字节流与二进制补丁细节。
- **证据优先**：未实际构建、未运行测试或真机验证过的能力，一律不得写成“已支持”或“已验证”。

### 不做
- **不做“机中机”默认交互**：默认绝不让用户进鸿蒙锁屏、开机向导或鸿蒙桌面去二次找图标（完整桌面仅可作为开发者排障选项，绝非主路径）。
- **严禁提交任何专有固件或闭源资产**：不得将华为官方固件、提取自真机的闭源 `.so`/镜像、闭源 `.hap`、华为设备证书或任何签名私钥提交进仓库。
- **不硬编码一次性机型偏移糊弄根因**：固件或 GPU 差异用显式探测、特性开关与可逆覆盖层（overlay）解决。
- **不在 `app/` UI 层写协议解析或二进制修补逻辑**：共享业务逻辑归 `shared/`，底层桥接归 `native/` / `drivers/` / `runtime/`。
- **不擅自提交或发版**：编辑文件不等于获准 `git commit`、`git push` 或发布 Release，除非用户明确指令。

---

## 3. 规划目录拓扑（单向依赖）

后续落地代码按以下职责切分，禁止反向依赖或循环引用：

```text
berry-hap-runtime/
├── app/         # Android APK 壳：Compose Material 3 虚拟空间桌面、+安装 .hap、AppSessionActivity 全屏应用窗口、多空间管理、快捷方式、权限与资源 (res/values*/strings.xml)
├── shared/      # 纯 Kotlin 领域逻辑：.hap 解析（module.json + resources.index 图标/名称/启动图提取）、机端 HAP v3/fs-verity 签名、多空间底座链接与可逆升级、启动与窗口状态监控（不含 Android 字符串资源）
├── runtime/     # 用户态内核兼容运行时（C/C++/ARM64 ASM）：ELF 加载、exec 重入、musl syscall 改写、seccomp-bpf 兜底、虚拟挂载表、共享内存 Binder、ashmem-on-memfd、SELinux/AccessToken 桩
├── drivers/     # guest 侧（鸿蒙/OHOS）HAL 驱动适配：Vulkan ICD 适配层 + Mesa Turnip/PanVK 构建与补丁、显示合成/分配、输入、音频、视频、相机、网络
├── native/      # Android 宿主侧 JNI 与原生桥接：ANativeWindow/AHardwareBuffer 呈像、AAudio、MediaCodec、Camera2、只读镜像解包
├── protocol/    # drivers/ 与 native/ 共享的二进制/共享内存 ABI 头文件（唯一协议真相源）
├── overlay/     # 叠加到运行时根文件系统的配置、精简服务屏蔽表、OOBE/锁屏跳过预置与最小 init 脚本
├── chip/        # 软件安全芯片 / TEE 桩实现（仅基于开源 OpenHarmony 源码构建）
├── tools/       # sysroot 准备、交叉编译辅助、.hap 检查与签名工具、打包脚本
├── tests/       # 原生单元测试、syscall/Binder 正确性与微基准、.hap 解析/图标提取/签名回归测试
└── docs/        # 架构调研（research-architecture.md）、构建手册、GPU 兼容记录与视觉资源（header.svg）
```

**依赖方向铁律**：
- `app/` → `shared/`、`native/`
- `native/` → `protocol/`
- `drivers/` → `protocol/`
- `runtime/` 独立编译，不依赖 Android Java/Kotlin 层
- `shared/` 保持纯 Kotlin（尽量不绑死 Android Framework），确保核心逻辑能在宿主 JVM 直接跑单测

---

## 4. 工程红线（虚拟空间、运行时、GPU 与 Android 专项）

### 4.1 虚拟空间启动与隐藏系统壳（`app/` + `overlay/`）
- **不要盲杀 SceneBoard**：HarmonyOS 6/7 的 `com.ohos.sceneboard` 同时承担窗口会话管理（`SceneSessionManager`），盲目屏蔽会导致 `aa start` 无法创建应用窗口。正确做法是**预置跳过 OOBE/锁屏并让其后台静默托管窗口会话**，宿主 `AppSessionActivity` 仅在目标 `.hap` Ability 首帧上屏时揭开 Splash，并在焦点退回 `sceneboard` 桌面层时立即关闭 `AppSessionActivity` 回到 Android 虚拟空间桌面。
- **冷态零后台**：虚拟空间桌面页打开但尚未启动任何 `.hap` 时，可选择按需启动或后台预热，用户全部退出并闲置后应回收运行时进程，不长期后台偷电。
- **多空间共享底座**：创建新空间时，系统只读目录以符号链接复用同一份底座（避免每开一个空间再吃 10 GB），每个空间只保留独立 `/data` 与软件 TEE 密钥。

### 4.2 Syscall 改写与信号安全（`runtime/`）
- `seccomp-bpf` 信号处理器与汇编 syscall 蹦床必须 **async-signal-safe**：禁止调用 `malloc`/非可重入锁/C++ 异常/带缓冲 stdio。
- **动态宿主页大小**：ELF `PT_LOAD` 映射与 `.stubs` 页必须读取 `auxv` `AT_PAGESZ`（同时兼容 4 KB 与 Android 15/16/17 16 KB 页内核），禁止硬编码 `4096`。
- 改写 guest C 库调用点必须从备份原件生成，保证升级时可重放。

### 4.3 零拷贝、GPU 与内存安全（`drivers/` + `native/`）
- 图形帧传递走 `AHardwareBuffer` / `dma-buf` + sync fence 零拷贝呈像，严格区分展示用步长（`d_screen`，回避 2048 倍数）与 CPU 读用紧密步长（`d_tight`，64 字节对齐）。
- **Mali / 非缓存显存红线**：严禁对图形缓冲区共享内存执行原子指令（防 SError 触发整机内核 panic）；Mali 导入屏幕缓冲时不启用 CPU 缓存共享（防 64 字节拖影）。
- **FD 生命周期铁律**：所有交出的 `dma-buf` 与 sync fence fd 必须有明确所有权与回收机制（防 `render_service` dup 后不关原 fd 致 120 Hz 下几分钟耗尽 fd）。
- **Vulkan 前端防御**：夹紧零宽/零高 `vkCmdBlitImage` 到 1；拦截 Flutter Impeller 对同一 swapchain semaphore 的重复 wait；处理好 Adreno 740/8xx 寄存器与预取缺陷。

### 4.4 Android 进程、电源与调度约束
- Android 12+ 存在 **Phantom Process（32 子进程）** 限制：
  1. 通过 `overlay/` 屏蔽非应用必要守护进程，尽可能压低常驻进程基线；
  2. 首次初始化明确引导用户解除电池优化与子进程数限制；
  3. 监控关键服务被系统强杀次数并给出清晰提示，不无限黑屏死等。
- 应用切到后台或屏幕不可见时停止发送 vsync 节拍（启动期除外，启动期持续 30 Hz 推进首帧）；首次启动重置进程 CPU 亲和性为全核，收敛 guest 服务的极端 nice 值。

### 4.5 `.hap` 安全解析、资源提取与机端签名（`shared/`）
- 外部 `.hap` / `.hsp` / `.app`（ZIP / `module.json` / `resources.index` / `.so`）一律视为**不可信输入**：强制路径规范化阻断 Zip Slip，限制条目数与解压体积。
- 机端签名遵循 HAP v3（`<hap sign block>`）+ PKCS#7 Profile + 4 KB fs-verity Merkle 树；默认保留原包有效签名，仅对未签名包或用户显式勾选重签时执行机端签名；安装前修正 `/data/service/el1/public/profiles/{debug,release}` 属主权限。
- 运行时覆盖层维护 `laid` 清单与 `original/` 备份，迁移步骤只增不改、幂等可重试，失败绝不破坏已装 `.hap` 与用户数据。

### 4.6 协议单一真相源与安全隐私（`protocol/`）
- `drivers/` 与 `native/` 之间只通过 `protocol/` 头文件定义的 ABI 通信，显式定宽类型 + 版本号 + `static_assert` 守门。
- 签名密钥（`*.jks`、`*.keystore`）、本地环境文件（`local.env`、`local.properties`）绝不入库；日志导出绝不打包用户应用数据、账号凭据或安全芯片密钥。

---

## 5. 分阶段里程碑（Roadmap）

- **M0 — 工程骨架与 `.hap` 资产层**：建立 Gradle 多模块骨架；落地 `shared/` 的 `.hap` 安全解析、`resources.index` 真实图标/名称/启动图提取、HAP v3 + fs-verity 机端签名，用真实 `.hap` 跑通 JVM 单测。
- **M1 — 用户态运行时闭环（零真机 Docker 验证）**：落地 `runtime/bhr`（动态页大小 ELF 加载、musl syscall 改写、`seccomp-bpf` 兜底、虚拟挂载表、共享内存 Arena Binder），在本机 `arm64` Linux Docker 中跑通真实 musl ELF 与跨进程 Binder 测试。
- **M2 — 虚拟空间桌面 APK + 首帧渲染闭环**：落地 `app/` 虚拟空间图标桌面（Compose Material 3）、`AppSessionActivity` 启动图与全屏承载、`protocol/disp.h` + `native/` `AHardwareBuffer` 呈像 + `drivers/display` + Lavapipe/Turnip 首帧上屏。
- **M3 — 真 `.hap` 安装与无感直开闭环**：完成无头运行时 OOBE/锁屏跳过、隐藏 SceneBoard 会话托管、`bm install` + `aa start` 直达应用全屏、退出回到虚拟空间桌面、AAudio 音频与网络桥接。
- **M4 — 多空间多开、Android 体验融合与多 GPU**：落地共享底座多空间/多开、Android 桌面快捷方式、IME/剪贴板互通、PanVK（Mali/Immortalis）、MediaCodec 硬解与 Camera2 相机桥接。

---

## 6. 验证与测试纪律

1. **纯逻辑必有 JVM 单测**：`shared/` 中所有 `.hap` 解析、`resources.index` 读取、路径安全校验、签名结构生成与升级状态机必须配 JVM 单测。
2. **原生改动必有回归验证**：`runtime/`、`protocol/`、`drivers/` 的改动须附原生测试或基准（syscall、Binder、挂载表、fd 回收）；修 bug 先写能红的回归用例。
3. **真机测试记录规范**：真机验证必须写明：**机型、SoC、GPU、Android 版本、Linux 内核版本、内存页大小（4 KB / 16 KB）** 与实际现象。
4. **诚实交付**：每次交付简明说明改了什么、跑了哪些检查与结果、未验证项与剩余局限。

---

## 7. 提交与协作规范

- 一次提交只做一件事，说明“为什么”，不只写“改了什么”。
- 逐文件显式 `git add`，避免 `git add -A` 误带固件、密钥或临时产物。
- 不把无关格式化噪音混进功能或修复提交。
- 新增第三方开源组件或补丁时，同步登记来源仓库、提交哈希与许可证。

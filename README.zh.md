<p align="center">
  <img src="docs/header.svg" alt="Berry HAP Runtime" width="880">
</p>

<p align="center">
  <a href="https://github.com/miuiadmin/berry-hap-runtime/actions/workflows/ci.yml"><img src="https://github.com/miuiadmin/berry-hap-runtime/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
</p>

<p align="center">
  面向 arm64 Android 手机的鸿蒙应用虚拟空间：装一个普通 APK，在桌面里安装并点开鸿蒙 <code>.hap</code> 应用，无需 root，也不使用虚拟机。
</p>

<p align="center">
  <a href="#开始使用">开始使用</a> ·
  <a href="#工作原理">工作原理</a> ·
  <a href="AGENTS.md">AGENTS.md</a> ·
  <a href="README.md">English</a>
</p>

---

Berry HAP Runtime 的形态类似于 Android 多开 / 虚拟空间软件。打开 APK 进去就是一个简洁的应用桌面，里面排布着你安装的鸿蒙应用图标，并可以直接导入安装新的 `.hap` 应用。点开任意图标，应用就会像原生鸿蒙应用一样全屏打开——中间没有第二套锁屏、开机向导或嵌套手机桌面挡路。

底层上，每个鸿蒙应用及其所需的运行时服务都作为普通 Linux 进程直接运行在手机 CPU 上，Android 内核缺失或应用无权调用的接口由 Berry HAP Runtime 的用户态运行时代为处理。

> **仍在开发中。** 项目目前处于早期基础构建阶段，尚未发布预编译 APK。初期优先面向搭载 Adreno GPU 的 arm64 Android 12+ 手机，随后适配 Mali 与 Immortalis GPU。

## 功能

- **虚拟空间应用桌面。** 打开应用即进入图标网格桌面，直接展示各个已安装鸿蒙应用的真实图标与名称，支持长按管理、清理数据、卸载或固定到 Android 桌面快捷方式。
- **点开即用的原生体验。** 点击虚拟空间里的应用图标直接全屏启动该鸿蒙应用；退出应用后平滑回到虚拟空间桌面。
- **一键安装 `.hap` / `.hsp` / `.app`。** 支持从手机本地或系统分享菜单导入安装包；未签名的包会在手机端自动完成签名。
- **免 root、免虚拟机。** 全部运行在普通 Android 应用沙箱内，不需要 Magisk、KernelSU、`adb` 提权或硬件虚拟化。
- **后台无感热驻留。** 鸿蒙底层运行时藏在虚拟空间背后：首次就绪后保持热态，在同一虚拟空间里切换打开不同鸿蒙应用几乎秒开；无应用运行时可彻底休眠。
- **多空间隔离与多开。** 多个空间共享只读运行时底座、各自独立 `/data` 数据目录，可实现多空间隔离或同一鸿蒙应用多开。
- **GPU 图形渲染与原生硬件桥接。** 通过 Vulkan（Adreno 使用 Mesa Turnip，Mali 使用 PanVK）由手机 GPU 绘制 ArkUI、Rosen、毛玻璃和 WebGL，并将画面、触摸、音频、视频、相机与网络直接桥接到 Android。

## 尚未支持

以下是尚未实现的内容，也是接下来的演进方向，没有固定顺序，欢迎参与。

- **预编译 APK 发布包。** 虚拟空间桌面、用户态运行时与 HAL 驱动仍在从源码推进。
- **Adreno 与 Mali 以外的 GPU。** 搭载 Xclipse、PowerVR 以及较旧 Mali（如 G57、G68、G77、G78）的手机暂不支持。
- **非 arm64 设备。** 不面向 32 位 ARM 及 x86/x86_64 Android 设备。
- **从 AppGallery 下载应用。** AppGallery 校验只有华为真机才持有的设备证书；应用需要通过虚拟空间导入 `.hap` 文件安装。
- **通话、短信、蓝牙、NFC 与生物识别。** 电话、短信、短距无线及指纹/人脸传感器尚未桥接。
- **USB 调试。** 鸿蒙应用无法直接访问 USB 设备，暂不支持通过 USB 使用 `hdc`。
- **Android 休眠时的闹钟唤醒。** 运行时无法唤醒休眠中的 Android。
- **依赖硬件 TEE 或专有 DRM 认证的应用。** 软件级安全芯片无法替代华为真机硬件证书校验。

## 工作原理

Android 端负责呈现虚拟空间桌面与管理应用生命周期。导入 `.hap` 时，Berry HAP Runtime 会直接解析包内的 `module.json` 与 `resources.index`，提取应用真实图标、名称、启动页与主 Ability 信息，因此即使底层运行时处于休眠状态，虚拟空间桌面也能瞬间打开。

点击某个应用图标时，Berry HAP Runtime 会在后台启动（或复用已热驻留的）无头鸿蒙运行时实例。每个鸿蒙进程都是应用内的普通 arm64 Linux 进程：guest C 库中需要自定义语义或应用无权发起的系统调用会被改写并直接进入用户态运行时，其余调用由 `seccomp-bpf` 信号处理器兜底；Binder IPC、服务管理、ashmem、每应用虚拟挂载表沙箱与权限令牌都在用户态基于共享内存、futex、`memfd` 与 Unix 套接字实现。目标 Ability 启动后，渲染画面经 Mesa Turnip（Adreno）或 PanVK（Mali）由手机 GPU 绘制，并通过 `AHardwareBuffer` 零拷贝交给 Android 合成器全屏显示。

`.hap` 应用依赖的系统运行库来自 OpenHarmony 运行时镜像或用户在应用内一次性准备的固件包；本仓库不包含任何厂商专有固件。

## 开始使用

预编译 APK 尚未发布。首个可用里程碑完成后，使用流程为：

1. 在 arm64 Android 手机上安装 Berry HAP Runtime APK。
2. 打开应用，完成一次性初始化（解除电池与子进程限制，准备运行时底座）。
3. 在虚拟空间桌面点击 **+** 导入并安装 `.hap` 应用。
4. 点击图标直接像原生应用一样打开，也可以把常用应用固定到 Android 主屏幕。

目标运行环境：**arm64-v8a**、**Android 12 或更高版本**、**Linux 4.19 或更高版本内核**。

## 参与项目

欢迎通过 Issue 与 Pull Request 提交问题反馈、机型测试报告或代码改进。人类贡献者与 AI 编码代理在动手前请先阅读 [AGENTS.md](AGENTS.md)。

## 权利声明

Berry HAP Runtime 是独立开源项目，与华为（Huawei）、开放原子开源基金会（OpenAtom Foundation）及 Google 无任何关联，亦未获得其背书。HarmonyOS、HUAWEI 和 AppGallery 是华为的商标，OpenHarmony 是开放原子开源基金会的商标，Android 是 Google LLC 的商标。本仓库不包含任何华为专有固件或闭源 `.hap` 应用包。

## 许可证

AGPL-3.0。第三方开源组件继续适用其各自原有许可证。

## 致谢

Berry HAP Runtime 的理念与技术路线深受 [Droidmony](https://github.com/NarYuki/Droidmony) 启发，在此向 Droidmony 的作者与贡献者致敬——是它证明了在普通 Android 应用内无需 root 与虚拟机也能原生运行鸿蒙系统。

同时感谢 [iDroid](https://github.com/tiann/iDroid) 开创的免 root 用户态运行时思路，以及 Mesa（Turnip / PanVK）与 OpenHarmony 社区的开源贡献。

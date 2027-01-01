<p align="center">
  <img src="docs/header.svg" alt="Berry HAP Runtime" width="880">
</p>

<p align="center">
  <a href="https://github.com/miuiadmin/berry-hap-runtime/actions/workflows/ci.yml"><img src="https://github.com/miuiadmin/berry-hap-runtime/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
</p>

<p align="center">
  A virtual space app for arm64 Android phones that installs and launches HarmonyOS <code>.hap</code> apps directly, without root or a virtual machine.
</p>

<p align="center">
  <a href="#getting-started">Getting started</a> ·
  <a href="#how-it-works">How it works</a> ·
  <a href="AGENTS.md">AGENTS.md</a> ·
  <a href="README.zh.md">简体中文</a>
</p>

---

Berry HAP Runtime works like an Android virtual space for HarmonyOS apps. Open the APK and you get an app desktop holding your installed HarmonyOS app icons and an installer for `.hap` packages. Tap any icon and the app opens full-screen like a native HarmonyOS app—no second lock screen, no setup wizard, and no nested phone desktop in the way.

Under the hood, each HarmonyOS app and its supporting runtime services run directly on the phone's CPU as ordinary Linux processes, while Berry HAP Runtime's user-space runtime handles the kernel interfaces an Android app cannot call.

> **Work in progress.** This project is in early bring-up and does not ship a prebuilt APK yet. The primary target is arm64 Android 12+ phones with Adreno GPUs, with Mali and Immortalis GPUs planned next.

## What it aims to do

- **Virtual space desktop.** Open the app straight into a clean icon grid of your installed HarmonyOS apps, complete with each `.hap`'s own icon and name.
- **Direct native-feel launch.** Tap an app icon to open that HarmonyOS app directly in full screen; leaving the app returns you cleanly to the virtual space desktop.
- **Install `.hap`, `.hsp`, and `.app` packages.** Import packages from Android storage or the system share sheet. Unsigned packages are signed on the phone automatically.
- **No root, no VM.** Runs inside an ordinary Android app sandbox without Magisk, KernelSU, `adb` privileges, or hardware virtualization.
- **Warm background engine.** The HarmonyOS runtime stays hidden behind the virtual space: once initialized, switching between installed HarmonyOS apps launches them in seconds.
- **Multi-space isolation.** Share the read-only runtime base across spaces with separate app data directories, allowing isolated spaces or multiple instances of the same `.hap` app.
- **GPU graphics and Android bridges.** Render ArkUI, Rosen, glass effects, and WebGL on the phone's GPU via Vulkan (Mesa Turnip for Adreno, PanVK for Mali), while connecting display, touch, audio, video, cameras, and network to Android.

## Not supported yet

These are not ready yet and form the current roadmap, in no fixed order. Help is welcome.

- **Prebuilt release APK.** The virtual space shell, user-space runtime, and HAL drivers are still being brought up from source.
- **GPUs other than Adreno and Mali.** Phones with Xclipse or PowerVR, as well as older Mali GPUs (such as G57, G68, G77, and G78), are not supported.
- **Non-arm64 devices.** 32-bit ARM and x86/x86_64 Android devices are not targeted.
- **Downloads from AppGallery.** AppGallery requires a device attestation certificate present only on genuine Huawei hardware. Apps are installed by importing `.hap` files into the virtual space.
- **Calls, SMS, Bluetooth, NFC, and biometrics.** Hardware telephony, short-range radios, and fingerprint/face sensors are not bridged.
- **USB debugging.** HarmonyOS apps do not see USB devices; `hdc` over USB is unavailable.
- **Alarms while Android sleeps.** The runtime cannot wake Android from deep sleep.
- **Apps requiring hardware TEE or proprietary DRM.** Software attestation cannot satisfy genuine Huawei hardware key checks.

## How it works

The Android app acts as the launcher and manager of the virtual space. When you import a `.hap`, Berry HAP Runtime reads its `module.json` and `resources.index` to extract its icon, label, splash screen, and main ability so the virtual space desktop loads instantly even while the runtime engine is idle.

When you tap an app icon, Berry HAP Runtime starts (or reuses) a headless HarmonyOS runtime instance running as ordinary arm64 Linux processes inside the app. Restricted and HarmonyOS-specific system calls in the guest C library are rewritten to enter the user-space runtime, backed by a `seccomp-bpf` signal handler for any remaining call sites. Binder IPC, service discovery, ashmem, per-app mount sandboxes, and access-token checks run in user space on shared memory, futexes, `memfd`, and Unix sockets. The target ability is launched directly and its window is handed to Android's compositor with zero-copy `AHardwareBuffer` surfaces via Mesa Turnip (Adreno) or PanVK (Mali).

System libraries required by `.hap` packages come from an OpenHarmony runtime image or a user-supplied firmware package prepared once inside the app; this repository ships no proprietary firmware.

## Getting started

Prebuilt APKs are not published yet. Once the initial milestones land, the workflow will be:

1. Install the Berry HAP Runtime APK on an arm64 Android phone.
2. Open it, complete the one-time setup (battery/process limits and runtime base preparation).
3. Tap **+** on the virtual space desktop to install `.hap` packages.
4. Tap any app icon to open it directly, or pin a shortcut to your Android home screen.

Target requirements: **arm64-v8a**, **Android 12 or newer**, and **Linux kernel 4.19 or newer**.

## Taking part

Bug reports, device notes, and technical discussions are welcome through issues and pull requests. Contributors and coding agents should read [AGENTS.md](AGENTS.md) before changing code.

## Legal

Berry HAP Runtime is an independent project and is not affiliated with or endorsed by Huawei, the OpenAtom Foundation, or Google. HarmonyOS, HUAWEI, and AppGallery are trademarks of Huawei; OpenHarmony is a trademark of the OpenAtom Foundation; Android is a trademark of Google LLC. This repository contains no proprietary Huawei firmware or closed-source `.hap` packages.

## License

AGPL-3.0. Third-party components remain under their own licenses.

## Acknowledgements

Berry HAP Runtime is deeply inspired by [Droidmony](https://github.com/NarYuki/Droidmony). Our sincere tribute and thanks go to its author and contributors for proving that HarmonyOS can run natively inside an ordinary Android app without root or a virtual machine.

We also thank [iDroid](https://github.com/tiann/iDroid) for pioneering the rootless user-space runtime approach on Android, as well as the Mesa (Turnip / PanVK) and OpenHarmony communities.

## 签名

使用 Berry Android 私有统一发布密钥（别名 `berry-release`，证书 SHA-256 `45f23f2e…5a39`，密钥不随公开仓库分发，由私有仓库 `miuiadmin/berry-android-signing` 备份），debug 与 release 统一签名，详见 [docs/signing.md](docs/signing.md)。

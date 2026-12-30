# Building Berry HAP Runtime

Berry HAP Runtime can be built on Apple Silicon macOS and Ubuntu 24.04 (arm64 or x86_64 with Docker binfmt).

## Requirements

- **JDK 21** (e.g. `/opt/homebrew/opt/openjdk@21` on macOS)
- **LLVM 21** (`clang`, `clang++`, `ld.lld`) for the freestanding ARM64 user-space runtime `runtime/bhr`
- **Android SDK (API 36)** and **Android NDK (r28+)** with `local.properties` containing `sdk.dir=<path>`
- **Docker** (used to build `aarch64-linux-musl` guest HAL `.z.so` drivers and run the rootless Linux runtime test suite)
- **Python 3** (used to extract `rt_entry` and patch `ld-musl-aarch64.so.1` in tests)

## Full build

```bash
bash build.sh
```

This runs four steps in order:
1. `native/build.sh` — builds freestanding `build/bhr` (copied as `libbhr_exec.so`) and NDK JNI bridge `libbhr_native.so` (16 KB ELF aligned).
2. `drivers/build.sh` — builds guest `aarch64-linux-musl` HAL drivers (`libdisplay_buffer_vdi_impl.z.so`, `libdisplay_composer_vdi_impl.z.so`, `libaudio_primary_impl.z.so`, `vulkan.bhr.so`) and runs the M3 display + M4 Vulkan/Audio end-to-end tests.
3. `chip/build.sh` — builds the software TEEC stub `libteec.so`.
4. `./gradlew :shared:test :app:assembleDebug` — runs all pure-Kotlin JVM tests and outputs `build/berry-hap-runtime-debug.apk`.

## Tests

- **Pure Kotlin domain tests** (`.hap` parsing, `resources.index` RestoolV1/V2, HAP v3 + fs-verity signing, 4 KB/16 KB `MuslPatcher`, `SpaceStore`, `FirmwareImporter`, `RuntimeLauncher`):
  ```bash
  ./gradlew :shared:test --rerun-tasks --no-daemon
  ```
- **Rootless ARM64 user-space runtime tests** (runs as unprivileged `nobody` UID 65534 inside an arm64 Linux Docker container — tests ELF loading, patched `ld-musl` fast-path + `seccomp-bpf` `SIGSYS` fallback, virtual mounts, `/dev/ashmem`, `/dev/input/event0`, `execve` re-entry, 2-process SHM Binder + `BINDER_TYPE_FD` + `BR_DEAD_BINDER`, and 4 concurrent Binder clients):
  ```bash
  bash tests/run-m1-docker.sh
  ```

## Optional Mesa GPU backends

Mesa Vulkan drivers are built separately from a clean Mesa checkout:

```bash
MESA_SRC=/path/to/mesa BACKEND=turnip   bash drivers/mesa/build-mesa.sh
MESA_SRC=/path/to/mesa BACKEND=panvk    bash drivers/mesa/build-mesa.sh
MESA_SRC=/path/to/mesa BACKEND=lavapipe bash drivers/mesa/build-mesa.sh
```

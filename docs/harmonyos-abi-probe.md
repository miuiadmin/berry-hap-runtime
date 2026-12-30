# HarmonyOS 6.1.1 (API 24) ARM64 Native ABI Probe

Empirical inspection of a real HarmonyOS 6.1.1 (API 24) `.hap` (`com.berry.hapi`, 216 `libs/arm64-v8a/*.so` libraries including ArkTS/NAPI + Cangjie runtime + C++ STL) executed inside `build/bhr` on a rootless arm64 Linux sandbox (`nobody`, UID 65534).

## Key Findings

1. **Standard ARM64 ELF Relocations Only**
   - `libsecurec.so` (63 KB), `libc++_shared.so` (1.26 MB), `liblatex.so` (2.20 MB) use only standard relocations:
     - `R_AARCH64_RELATIVE`, `R_AARCH64_GLOB_DAT`, `R_AARCH64_ABS64`, `R_AARCH64_JUMP_SLOT`
   - `BIND_NOW` / `DF_1_NOW` enabled; no proprietary relocation extensions.

2. **Pure musl C Library ABI (`DT_NEEDED: libc.so`)**
   - Every native `.so` links against HarmonyOS musl (`libc.so`), not glibc or Android Bionic.
   - The only symbol delta observed against stock upstream Alpine musl `1.2.5` is HarmonyOS musl's `_FORTIFY_SOURCE` `*_chk` wrappers (e.g. `__fgets_chk`, `__memcpy_chk`, `__vsnprintf_chk`), which are natively exported by OpenHarmony/HarmonyOS `ld-musl-aarch64.so.1`.

3. **Live Execution Verified Inside `bhr`**
   - Loading the real HarmonyOS 6.1.1 `libsecurec.so` (`snprintf_s` / `memcpy_s`) and `libc++_shared.so` (`__cxa_demangle("_ZN5berry10HapRuntime4bootEv")` → `"berry::HapRuntime::boot()"`) inside `build/bhr` with patched `ld-musl-aarch64.so.1` + `.stubs` + `seccomp-bpf` succeeded cleanly under unprivileged UID 65534 with virtual sandbox `uid=0`.

4. **System Library Surface Required by Full ArkTS/Cangjie Apps**
   - Core NDK & runtime libraries come from the imported OpenHarmony / HarmonyOS system base (`/system/lib64/`):
     `libc.so` (`ld-musl`), `libace_napi.z.so`, `libark_jsruntime.so`, `libuv.so`, `libnative_drawing.so`, `libhilog_ndk.z.so`, `libhitrace_ndk.z.so`, `libabilitykit_native.z.so`, `libappkit_native.z.so`, `libcj_frontend_ohos.z.so`.

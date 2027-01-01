# 签名

Berry HAP Runtime 使用 Berry Android 私有统一发布密钥（由私有仓库 `miuiadmin/berry-android-signing` 备份，**不再**提交到公开仓库）：

- 本地路径：`~/.berry-keys/berry-android/berry-release.p12`（PKCS12，别名 `berry-release`，口令在同目录 `password.txt`；也可用 `BERRY_KEYSTORE` / `BERRY_KEYSTORE_PASSWORD` / `BERRY_KEY_ALIAS` / `BERRY_KEY_PASSWORD` 覆盖）
- 证书：`CN=Berry Android, OU=Release, O=Berry, L=Local, ST=Local, C=CN`
- 证书 SHA-256：`45f23f2ecbdb7b7829f25ac2d48763d67d1546b8f798f0a3843e84ff7a055a39`（`keystore/berry-release.sha256` 不在仓库内，私仓备份里有指纹文件）
- `debug` 与 `release` build type 统一签名；本地 `./gradlew :app:assembleDebug` 直接使用 `~/.berry-keys` 下的密钥，CI 在 `release.yml` 中从 `BERRY_KEYSTORE_BASE64` 等 secrets 解码后传入并在构建后用 `apksigner` 校验指纹。

旧版本使用的 Android Debug 签名 / 公开 `1b994e58…` 密钥已被替换；老用户升级需要卸载重装一次。

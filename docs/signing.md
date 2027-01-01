# 签名

Berry HAP Runtime 使用 Berry Android 统一发布密钥（与 `berry-ipa-runtime`、`berryos-android` 相同）：

- 文件：`keystore/berry-release.p12`（PKCS12，别名 `berry-release`，默认口令 `berry-ipa-runtime`，可用 `BERRY_KEYSTORE_PASSWORD` / `BERRY_KEY_ALIAS` / `BERRY_KEY_PASSWORD` 覆盖）
- 证书 SHA-256：`1b994e58a033fc62c50255f542b56018afa41cad4acc7e1be4e6e668852d368f`（`keystore/berry-release.sha256`）
- `debug` 与 `release` build type 统一签名；`build.sh` / `release.yml` 产出的 APK 均为统一签名。

完整盘点见 `berryos-android` 仓库 `docs/signing.md`。

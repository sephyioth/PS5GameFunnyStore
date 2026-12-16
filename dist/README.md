# Release 产物目录（`dist/`）

本目录存放**可分发安装包**，由上级主仓 `client/package-all.sh` 或本目录 `package.sh` 等生成。

## 文件一览

| 子目录 | 典型文件名 | 给谁用 | 说明 |
| --- | --- | --- | --- |
| `ps5/` | `GameFunStore_v*.elf` | PS5 真机 | 单文件商店；Payload Manager / elfldr 加载 |
| `desktop/` | `GameFun-*-macOS-universal.dmg` | macOS | Universal（内含 arm64 + x64 Node） |
| `desktop/` | `GameFun-*-windows-x64.zip` 或 `*-windows-bundle-src.zip` | Windows | 完整 EXE 需在 Windows 上编；Mac 上多为预打包 bundle |
| `synology/` | `GameFunBackend-*-x86_64.spk` | 群晖 NAS | 套件中心手动安装；提供目录 API + 管理后台 |

## 快速复现

```bash
# 在 GameFun 主仓根目录
./client/package-all.sh
# 产物 → client/ps5-client/dist/{ps5,desktop,synology}/
```

使用说明见上级 [`../README.md`](../README.md)。

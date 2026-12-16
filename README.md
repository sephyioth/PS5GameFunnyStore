# GameFun Store · 开源商店客户端

**把朋友家闲置的云盘 / NAS 空间，变成大家能一起玩的数字游戏库。**

朋友在 NAS（或 PC）上挂好游戏目录 → 你在 PS5 / Mac / Windows 打开商店 → 浏览封面墙、下载、加心愿单。少搬硬盘、少解压，闲置容量真正用起来。

本仓库是**商店 UI + 本机 BFF + PS5 ELF** 源码，以及 Release 产物与说明素材。

---

## 效果演示

### PS5 / 商店客户端

![PS5 客户端演示](doc/image/ps5-client.gif)

### NAS 管理后台（朋友家服务端）

![NAS 管理后台演示](doc/image/nas-admin.gif)

### 界面一览

| 连接服务器 | 商店封面墙 |
| :---: | :---: |
| ![连接](doc/screenshots/01-connect-server.png) | ![商店](doc/screenshots/02-store-grid.png) |

| 游戏详情 / 心愿单 | 下载队列 |
| :---: | :---: |
| ![详情](doc/screenshots/03-game-detail.png) | ![下载](doc/screenshots/04-download-queue.png) |

| 筛选浏览 | NAS 后台 |
| :---: | :---: |
| ![浏览](doc/screenshots/05-browse-filter.png) | ![后台](doc/screenshots/06-nas-admin.png) |

---

## 项目由哪些部分组成

| 组成部分 | 位置 | 作用 |
| --- | --- | --- |
| **商店前端** | `frontend/` | Vue 3 封面墙、详情、收藏、心愿单、下载页 |
| **本机 BFF** | `server/` | Node：本机队列 / 收藏 / 磁盘，代理公开 API |
| **PS5 真机宿主** | `native/` | 单文件 ELF：自解压页面 + 本机 HTTP |
| **Release 安装包** | [`dist/`](dist/) | ELF / DMG / Windows / SPK |
| **截图 / 动图 / 打赏码** | [`doc/`](doc/) | 本页素材与示例包 |

```
朋友家闲置 NAS / 云盘
        │  GameFunBackend SPK
        ▼
  共享数字游戏库
        ▲
┌───────┴───────┬────────────────┐
│ PS5 · ELF     │ Mac · DMG      │ Windows · EXE
└───────────────┴────────────────┘
```

---

## 下载地址（[`dist/`](dist/)）

| 平台 | 文件 | 说明 |
| --- | --- | --- |
| **PS5** | [GameFunStore_v0.0.1.elf](dist/ps5/GameFunStore_v0.0.1.elf) | Payload Manager / elfldr |
| **macOS** | [GameFun-0.0.1-macOS-universal.dmg](dist/desktop/GameFun-0.0.1-macOS-universal.dmg) | Universal |
| **Windows** | [GameFun-0.0.1-windows-bundle-src.zip](dist/desktop/GameFun-0.0.1-windows-bundle-src.zip) | 预打包 / EXE |
| **群晖 NAS** | [GameFunBackend-1.4.2-1-x86_64.spk](dist/synology/GameFunBackend-1.4.2-1-x86_64.spk) | 朋友家服务端 |

```bash
./package.sh                  # PS5 ELF → dist/ps5/
# 若在 GameFun 主仓内，也可用：
# ./client/package-all.sh
```

详见 [`dist/README.md`](dist/README.md)。

---

## 使用步骤

### 1 · 朋友家：闲置盘装上 NAS 服务端

安装 [GameFunBackend SPK](dist/synology/GameFunBackend-1.4.2-1-x86_64.spk)，把闲置云盘变成可共享的游戏库。

<p align="center">
  <img src="doc/screenshots/06-nas-admin.png" alt="NAS 管理后台" width="720" />
</p>

### 2 · 你：安装客户端

从上面的 **下载地址** 取 ELF / DMG / EXE。

### 3 · 连接朋友家的服务器

填 **IP/域名**、**端口**、朋友给的 **Token**（可选；一 Token 通常绑一台设备）。连通后进商店。

<p align="center">
  <img src="doc/screenshots/01-connect-server.png" alt="连接服务器" width="560" />
</p>

### 4 · 浏览共享游戏库

<p align="center">
  <img src="doc/screenshots/02-store-grid.png" alt="商店封面墙" width="720" />
</p>

<p align="center">
  <img src="doc/screenshots/05-browse-filter.png" alt="筛选浏览" width="720" />
</p>

### 5 · 下载，或加入心愿单

<p align="center">
  <img src="doc/screenshots/03-game-detail.png" alt="游戏详情" width="720" />
</p>

### 6 · 下载队列

断点续传 · `.gamefun` 临时文件 · 多通道并行 · 取消清理临时文件。

<p align="center">
  <img src="doc/screenshots/04-download-queue.png" alt="下载队列" width="720" />
</p>

---

## 网速说明

单点 NAS 公网速度受朋友家**运营商上行**限制；局域网通常更快。  
后续计划支持**多节点类 P2P** 并行下载。

---

## 源码与开发

| 路径 | 说明 |
| --- | --- |
| `frontend/` | Vue 商店 UI |
| `server/` | Node BFF |
| `native/` | PS5 ELF |
| `doc/` | 演示图 / 截图 / 打赏码 / 示例包 |
| `dist/` | Release 安装包 |
| `package.sh` | 打包 ELF → `dist/ps5/` |

```bash
# 在 GameFun 主仓根目录预览
./start-ps5-client.sh

# 本目录打 PS5 ELF（需主仓 SDK 与 package-ps5-client.sh）
API_ORIGIN=http://<nas-ip>:31021 ./package.sh
```

真机安装细节见 [`resources/INSTALL.md`](resources/INSTALL.md)。

---

## 喜欢就打赏作者挣点辛苦费

开源维护要花不少业余时间。觉得有用的话，欢迎打赏请杯咖啡 ☕（微信支付）：

<p align="center">
  <img src="doc/image/wechat-donate.png" alt="微信支付打赏" width="280" />
</p>

打赏自愿，与功能授权无关。

---

## 相关链接

| 链接 | 说明 |
| --- | --- |
| [`dist/`](dist/) | Release 下载 |
| [`doc/`](doc/) | 截图 / 动图 / 示例 |
| [`doc/samples/`](doc/samples/) | 示例数据包 |

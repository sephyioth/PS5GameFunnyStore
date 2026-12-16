# GameFun 商店 · PS5 安装说明（单 ELF）

**只需一个文件**：`GameFunStore_v*.elf`  
ELF 内嵌商店页面；首次运行自动解压到本机目录，并在 `127.0.0.1:31020` 打开 WebApp。目录接口走局域网 **proxy-backend**。

```
Payload Manager / elfldr 加载 GameFunStore_v*.elf
   ├─ 自解压 www → /data/homebrew/GameFunStore/
   ├─ 本机 :31020 打开 WebApp
   └─ /api/games … → config.json 的 api_origin
                        ↓
              电脑/NAS · proxy-backend :31021
                        ↓
              Flask :31019
```

---

## 1. 你需要准备什么

| 端 | 要求 |
| --- | --- |
| PS5 | 已能跑 Payload Manager 或 elfldr |
| 电脑/NAS | 同局域网；Flask(:31019) + proxy-backend(:31021) |
| 文件 | **仅** `dist/ps5/GameFunStore_v*.elf` |

---

## 2. 维护者如何打包

```bash
API_ORIGIN=http://192.168.1.10:31021 ./package-ps5-client.sh
```

产物（只有一个文件）：

```
dist/ps5/GameFunStore_v0.0.1.elf
```

---

## 3. 真机安装

### ① 拷贝 ELF（唯一运行时）

把 `GameFunStore_v*.elf` 放到 PS5（任意路径均可；Payload Manager 常用）：

```text
/data/pldmgr/payloads/local/gamefunstore/GameFunStore.elf
```

或用 elfldr 直接发送该 ELF。

部署脚本默认还会同步**同一份** ELF 到 Homebrew/多媒体入口（仿 Jellyfin / PKGMANAGER 布局，不再需要单独 launcher）：

```text
/data/homebrew/GameFunStore/eboot.elf          # = GameFunStore.elf
/data/homebrew/GameFunStore/param.json         # 显示名 GameFunStore，category 65536
/data/homebrew/GameFunStore/sce_sys/icon0.png  # resources/icons/icon0.png
```

可选：`./deploy-ps5-client.sh --media-icon` 再用 AppInstUtil 往多媒体栏注册图标（仍指向同一商店 URL，不是第二个 ELF）。

### ② 加载

打开 **Payload Manager** / Homebrew → 选中 **GameFunStore** → Load（或 elfldr 推送）。

首次会自动写出：

```text
/data/homebrew/GameFunStore/www/
/data/homebrew/GameFunStore/config.json   # 仅当还不存在
```

并打开本机商店：`http://127.0.0.1:31020/`。

### ③ 改后端地址（如需要）

编辑：

```text
/data/homebrew/GameFunStore/config.json
```

示例：

```json
{ "api_origin": "http://192.168.1.10:31021" }
```

必须指向 **proxy-backend**，不要写 `127.0.0.1`，也不要直连 Flask `:31019`。

### ④ 升级

只替换新的 `GameFunStore_v*.elf` 再 Load。`www` 会随内嵌 stamp 刷新；已有 `config.json` **不会**被覆盖。

---

## 4. 排查

| 检查 | 期望 |
| --- | --- |
| `/data/homebrew/GameFunStore/www/index.html` | 存在 |
| 浏览器/WebApp 打开 `http://127.0.0.1:31020/` | 能出商店页 |
| `config.json` 的 `api_origin` | 电脑/NAS 的 `:31021` 可达 |

边车端口可能被旧进程占用（`:31020` 起往后试）。重启 PS5 后再只 Load 一次即可。

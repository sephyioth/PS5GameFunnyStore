# PS5 native · localhost Edge

`boot/GameFun_boot.elf` 在真机上：

1. 监听 `http://127.0.0.1:31020/`
2. 提供 `www/` 静态前端 + `/api/client/*`（本机 JSON）
3. 把 `/api/games`、`/images/*` 等代理到 `config.json` 的 `api_origin`（电脑/NAS 上的 Flask）
4. 优先 `sceSystemServiceLaunchWebApp`（更接近全屏应用），失败再退回 `sceSystemServiceLaunchWebBrowser`

## 目录布局（真机）

```
/data/homebrew/GameFunStore/
├── www/           # Vue build 产物
├── data/          # favorites / session 等
├── cache/
│   ├── home-list.json   # 首页末帧列表
│   └── covers/          # 封面，文件名=地址哈希_路径
├── config.json    # {"api_origin":"http://<LAN>:5001"}
└── （eboot 由 elfldr 加载，或打进 PKG）
```

## 本机 smoke

```bash
./deploy-ps5-client.sh --host-only
# 浏览器打开 http://127.0.0.1:31020/
```

## 真机部署

```bash
./deploy-ps5-client.sh
# 需：Docker、PS5_PAYLOAD_SDK、WFM :8888、elfldr :9021
```

默认只有一个 `GameFun_boot.elf`；`/data/homebrew/GameFunStore/eboot.elf` 是同一份拷贝（显示名 GameFunStore，图标用 `resources/icons`）。deeplink `http://127.0.0.1:31020/` **需先加载 ELF 起边车**，否则图标打开会连不上。

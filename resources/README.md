# ps5-client 资源

静态资源与打包模板（不含 Vue / Node 源码）。

| 路径 | 用途 |
| --- | --- |
| `icons/icon0_1024.png` | 官方 GameFun 图标（主源，1024） |
| `icons/icon0.png` | 由 1024 同步的 512（前端 / 打包用） |
| `sce_sys/` | PS5 主页安装用 `param.json` + `icon0.png` |
| `INSTALL.md` | 真机安装说明 |
| `generate_icon0.py` | 旧版程序化生成图标（可选；日常以 `icons/` 为准） |

改图标时：只替换 `icons/icon0_1024.png`，再跑 `./server/package-synology.sh`（或 `server/synology/build-spk.sh`），会自动：

- 生成 `icon0.png` / `sce_sys` / `native/launcher/assets/`
- 同步各前端 `public/icon.png`
- 生成群晖 `PACKAGE_ICON*.PNG` 与主菜单圆角图标 `gf-v3-*.png` / `dc-v3-*.png`

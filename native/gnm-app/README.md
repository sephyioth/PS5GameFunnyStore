# GNM native P0 骨架(PS5 独占显示 Go/No-Go)

`GameFun_gnm_p0.elf` 在真机上验证一件事:**payload 能否拿到独占 display surface**。
这一项通过(屏幕显示测试图案、OPTIONS 可退出),P1(纹理/shader/字体)才值得投入。

## 与现有架构的关系

- `boot/`(WebView 边车)不受影响,继续是商店主链路
- 本目录是 GNM 原生渲染的起点,验证失败则整条原生路线止损

## 构建

```bash
./build.sh          # Docker(gamefun-ps5-sdk 镜像)→ out/GameFun_gnm_p0.elf
make host           # macOS 宿主逻辑冒烟,无 SCE 依赖
make deploy     # 需 PS5_PAYLOAD_SDK,推 ELF 到 elfldr(默认 192.168.1.10:9021)
```

## 真机部署(推荐走根目录脚本)

```bash
./deploy-gnm-p0.sh              # 编译 + WFM 上传 + Payload Manager 加载
./deploy-gnm-p0.sh --elfldr     # 编译 + elfldr :9021 直推
./deploy-gnm-p0.sh --no-load    # 只编译上传,手动加载
./deploy-gnm-p0.sh --host-only  # 本机逻辑冒烟
```

## 日志读法(stdout 走 klog/串口)

| 输出 | 含义 |
| --- | --- |
| `display 1920x1080 pane ...` | VideoOut 打开成功,分辨率正常 |
| `FAIL sceVideoOutOpen rc=...` | **一票否决**:当前 loader 无显示权限 |
| `FAIL allocate/map direct memory` | 显存分配失败(检查 kstuff/etaHEN 状态) |
| `FAIL register buffers` | 布局/格式不匹配,可尝试把 `tiling` 改 0(tile) |
| `frames=N` 每几秒一条 | 帧循环活着,翻页正常 |

## 已知校准点(失败时按序排查)

1. **按钮位定义**:按 ✕ 应全屏红一帧。不红或误触发 → `PAD_BUTTON_*` 位序错
2. **像素格式**:颜色不对但图案在 → A8B8G8R8/A8R8G8B8 换一下(改 `g_fmt`)
3. **tiling**:`register buffers` 失败 → linear(1)↔tile(0) 互换
4. **flip 死等**:`flip_pending_num` 不降 → 去掉 vblank 等待改成隔帧写(P0 只需验证显示权)

## 下一步(P1 预告)

显示权验证通过后:`sceGnmInitialize` + command buffer + EOP flip(替代 CPU 直写),
再进入纹理/字体。参考目录规划:
```
gnm-app/
├── main.c        # P0(现在)
├── render/       # P1: gnm init / cb / eop flip
├── ui/           # P2: 文本(stb_truetype)/焦点/键盘
└── net/          # P3: 从 http_edge.c 抽 http client
```

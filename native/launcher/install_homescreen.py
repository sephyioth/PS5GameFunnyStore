#!/usr/bin/env python3
"""Install GameFun Store home-screen shortcut via AppInstUtil (WFM-style).

Does NOT edit app.db / appinfo.db. Flow matches ps5-web-file-manager:
  1) Build/upload GameFun_launcher_install.elf
  2) Launch via Payload Manager /loadpayload:
  3) ELF writes /user/app/GFNS00001/sce_sys/* and calls
     sceAppInstUtilAppInstallTitleDir

Requires on PS5: Payload Manager (:8084). Web File Manager optional for logs.
"""
from __future__ import annotations

import argparse
import json
import os
import subprocess
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

TITLE = "GFNS00001"
NAME = "GameFun-Launcher"
ROOT = Path(__file__).resolve().parent


def api_get(base: str, path: str, params=None):
    qs = ("?" + urllib.parse.urlencode(params)) if params else ""
    with urllib.request.urlopen(base + path + qs, timeout=60) as r:
        raw = r.read()
        try:
            return json.loads(raw)
        except json.JSONDecodeError:
            return raw


def upload_file(base: str, dirpath: str, name: str, data: bytes):
    """PS5 Web File Manager: prepare → upload-file → finish."""
    body = urllib.parse.urlencode(
        {
            "path": dirpath,
            "src": name,
            "total": str(len(data)),
            "count": "1",
            "rels": name,
            "sizes": str(len(data)),
            "overwrite": "1",
        }
    ).encode()
    prep_req = urllib.request.Request(
        base + "/api/upload/prepare",
        data=body,
        method="POST",
        headers={
            "User-Agent": "Mozilla/5.0 GameFunDeploy",
            "Content-Type": "application/x-www-form-urlencoded",
        },
    )
    with urllib.request.urlopen(prep_req, timeout=60) as r:
        prep = json.loads(r.read())
    if not prep.get("ok", True) and "task_id" not in prep:
        raise RuntimeError(f"upload prepare failed: {prep}")
    tid = prep["task_id"]
    up_req = urllib.request.Request(
        base + "/api/upload-file",
        data=data,
        method="POST",
        headers={
            "User-Agent": "Mozilla/5.0 GameFunDeploy",
            "Content-Type": "application/octet-stream",
            "X-WFM-Task-ID": str(tid),
            "X-WFM-Path": urllib.parse.quote(dirpath, safe=""),
            "X-WFM-Rel": urllib.parse.quote(name, safe=""),
            "X-WFM-Size": str(len(data)),
            "X-WFM-Overwrite": "1",
        },
    )
    with urllib.request.urlopen(up_req, timeout=180) as r:
        r.read()
    finish = urllib.request.Request(
        base + "/api/upload/finish?" + urllib.parse.urlencode({"task_id": tid}),
        data=b"",
        method="POST",
        headers={"User-Agent": "Mozilla/5.0 GameFunDeploy"},
    )
    with urllib.request.urlopen(finish, timeout=60) as r:
        raw = r.read()
    try:
        return json.loads(raw)
    except json.JSONDecodeError:
        return raw


def ensure_param_json(store_url: str):
    """Deeplink icon：直接 http deeplink 打开全屏 WebApp（与 Payload Manager / WFM 同模式）。"""
    path = ROOT / "assets" / "param.json"
    param = {
        # 65536 + deeplinkUri → 点图标直接打开 URL（全屏浏览器，非浮层）
        "applicationCategoryType": 65536,
        "titleId": TITLE,
        "contentBadgeType": 2,
        "applicationDrmType": "free",
        "deeplinkUri": store_url,
        "localizedParameters": {
            "defaultLanguage": "en-US",
            "en-US": {"titleName": "GameFunStore"},
            "zh-Hans": {"titleName": "GameFunStore"},
            "zh-Hant": {"titleName": "GameFunStore"},
        },
    }
    path.write_text(json.dumps(param, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(f"  param.json → deeplink {store_url}")


def build_elf(store_url: str) -> Path:
    env = {**dict(**{k: v for k, v in __import__("os").environ.items()}), "STORE_URL": store_url}
    bash = "/bin/bash" if __import__("os").path.isfile("/bin/bash") else "bash"
    subprocess.check_call([bash, str(ROOT / "build.sh")], cwd=ROOT, env=env)
    elf = ROOT / "out" / "GameFun_launcher_install.elf"
    if not elf.is_file():
        raise SystemExit(f"build missing: {elf}")
    return elf


def upload_to_pldmgr(wfm: str, elf: Path) -> str:
    # 0.6 只列出 payloads/local/<slug>/。GameFun-Launcher_v0.0.1.elf → gamefun-launcher
    slot = "gamefun-launcher"
    fn = f"{NAME}_v0.0.1.elf"
    dirpath = f"/data/pldmgr/payloads/local/{slot}"
    for parent, name in (
        ("/data/pldmgr/payloads", "local"),
        ("/data/pldmgr/payloads/local", slot),
    ):
        try:
            api_get(wfm, "/api/mkdir", {"path": parent, "name": name})
        except Exception:
            pass
    upload_file(wfm, dirpath, fn, elf.read_bytes())
    meta = {
        "schema": 2,
        "kind": "local",
        "filename": fn,
        "installed_at": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
        "origin": "web_upload",
        "origin_detail": "GameFun homescreen installer",
    }
    upload_file(
        wfm,
        dirpath,
        "meta.json",
        (json.dumps(meta, ensure_ascii=False, indent=2) + "\n").encode(),
    )
    return f"{dirpath}/{fn}"


def launch_pldmgr(pldmgr: str, rel: str):
    # Payload Manager 0.6.x：POST /loadpayload:<path> + X-PLDMGR-Request:1
    url = pldmgr + "/loadpayload:" + urllib.parse.quote(rel, safe="/")
    req = urllib.request.Request(
        url,
        data=b"",
        method="POST",
        headers={
            "User-Agent": "Mozilla/5.0 GameFunDeploy",
            "X-PLDMGR-Request": "1",
            "Origin": pldmgr,
            "Referer": pldmgr + "/",
            "Content-Type": "application/octet-stream",
        },
    )
    with urllib.request.urlopen(req, timeout=30) as r:
        print(f"  loadpayload → {r.status} {r.read()[:80]!r}")


def read_log(wfm: str) -> str | None:
    try:
        with urllib.request.urlopen(
            wfm + "/api/text?path=%2Fdata%2Fgamefun%2Flauncher_install.log", timeout=5
        ) as r:
            return r.read().decode(errors="replace")
    except Exception:
        return None


def verify_store(store: str) -> bool:
    try:
        with urllib.request.urlopen(store, timeout=5) as r:
            print(f"  store OK {store} → HTTP {r.status}")
            return True
    except Exception as e:
        print(f"  WARNING: store not reachable: {e}")
        return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default=os.environ.get("PS5_HOST", "192.168.1.10"))
    ap.add_argument("--wfm-port", type=int, default=8888)
    ap.add_argument("--pldmgr-port", type=int, default=8084)
    ap.add_argument("--store-url", default="")
    ap.add_argument("--skip-build", action="store_true")
    args = ap.parse_args()

    store = args.store_url.strip()
    if not store:
        # 默认 localhost edge：图标打开本机边车（需先加载 GameFun_boot.elf）
        store = "http://127.0.0.1:31100/"
    if not store.endswith("/"):
        store += "/"

    wfm = f"http://{args.host}:{args.wfm_port}"
    pldmgr = f"http://{args.host}:{args.pldmgr_port}"

    print(f"[1/4] 商店入口 {store}")
    if store.startswith("http://127.0.0.1") or store.startswith("http://localhost"):
        print("  (localhost edge — 跳过电脑侧连通性检查；请先在 PS5 加载 eboot)")
    else:
        verify_store(store)

    print("[2/4] 编译 AppInstUtil 安装器（WFM 同款，不改数据库）")
    ensure_param_json(store)
    if args.skip_build:
        elf = ROOT / "out" / "GameFun_launcher_install.elf"
    else:
        elf = build_elf(store)
    print(f"  elf {elf} ({elf.stat().st_size} bytes)")

    print("[3/4] 上传到 Payload Manager payloads")
    # Prefer WFM for upload; if down, tell user to start it
    try:
        urllib.request.urlopen(wfm + "/api/list?path=%2Fdata%2Fpldmgr%2Fpayloads", timeout=5)
    except Exception as e:
        raise SystemExit(
            f"Web File Manager 不可用 ({wfm}): {e}\n"
            "请先在 Payload Manager 里启动 Web File Manager，再重跑本脚本。"
        ) from e

    # 确保目录存在（POST /api/mkdir?path=&name=）
    for parent, name in [("/data", "gamefun"), ("/data/pldmgr", "payloads"), ("/data/pldmgr/payloads", "local")]:
        try:
            urllib.request.urlopen(
                urllib.request.Request(
                    wfm
                    + "/api/mkdir?"
                    + urllib.parse.urlencode({"path": parent, "name": name}),
                    data=b"",
                    method="POST",
                    headers={"User-Agent": "Mozilla/5.0 GameFunDeploy"},
                ),
                timeout=10,
            ).read()
        except Exception:
            pass
    try:
        body = urllib.parse.urlencode(
            {"paths": "/data/gamefun/launcher_install.log"}
        ).encode()
        urllib.request.urlopen(
            urllib.request.Request(
                wfm + "/api/delete",
                data=body,
                method="POST",
                headers={
                    "User-Agent": "Mozilla/5.0 GameFunDeploy",
                    "Content-Type": "application/x-www-form-urlencoded",
                },
            ),
            timeout=5,
        ).read()
    except Exception:
        pass

    rel = upload_to_pldmgr(wfm, elf)

    print("[4/4] 经 Payload Manager 启动安装器")
    try:
        urllib.request.urlopen(pldmgr + "/list_payloads", timeout=5)
    except Exception as e:
        raise SystemExit(f"Payload Manager 不可用 ({pldmgr}): {e}") from e

    launch_pldmgr(pldmgr, rel)
    time.sleep(3)
    log = read_log(wfm)
    if log:
        print("--- installer log ---")
        print(log.rstrip())
        print("---------------------")
    else:
        print("  （暂无日志；请确认 Payload Manager 已加载成功）")

    print()
    print("=" * 60)
    print("已安装主页「GameFunStore」（WebMediaApp + eboot→LaunchWebApp）。")
    print(f"  Title: {TITLE}")
    print(f"  Edge 默认 URL: {store}")
    print()
    print("请在 PS5：回到主页（或重启）→ 找「GameFunStore」")
    print("先加载 GameFun_boot.elf 起边车，再点图标（全屏 WebApp，非悬浮浏览器）。")
    print("=" * 60)


if __name__ == "__main__":
    main()

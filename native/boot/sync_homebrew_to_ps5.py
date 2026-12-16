#!/usr/bin/env python3
"""把单一 GameFun_boot.elf 同步成 Homebrew 入口（仿 Jellyfin / PKGMANAGER）。

布局（与边车 www 同目录，websrv Homebrew / 多媒体侧扫描）：
  /data/homebrew/GameFunStore/
  ├── eboot.elf          # = GameFun_boot.elf（起边车 + 打开 WebApp）
  ├── param.json         # applicationCategoryType=65536（Media）
  ├── sce_sys/icon0.png  # resources/icons/icon0.png
  ├── www/ …
  └── config.json

不再依赖单独的 launcher 安装器；图标侧只是指向同一 ELF。
"""
from __future__ import annotations

import argparse
import json
import os
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

REMOTE = "/data/homebrew/GameFunStore"


class Wfm:
    def __init__(self, base: str):
        self.base = base.rstrip("/")

    def _open(self, req: urllib.request.Request, timeout: int = 180):
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return r.read()

    def api(self, path: str, params: dict | None = None, method: str = "POST"):
        qs = urllib.parse.urlencode({k: v for k, v in (params or {}).items() if v is not None})
        url = self.base + path + (("?" + qs) if qs else "")
        req = urllib.request.Request(
            url,
            data=b"" if method == "POST" else None,
            method=method,
            headers={"User-Agent": "Mozilla/5.0 GameFunDeploy"},
        )
        return self._open(req)

    def api_form(self, path: str, params: dict):
        body = urllib.parse.urlencode({k: str(v) for k, v in params.items()}).encode()
        req = urllib.request.Request(
            self.base + path,
            data=body,
            method="POST",
            headers={
                "User-Agent": "Mozilla/5.0 GameFunDeploy",
                "Content-Type": "application/x-www-form-urlencoded",
            },
        )
        raw = self._open(req)
        data = json.loads(raw)
        if isinstance(data, dict) and data.get("ok") is False:
            raise RuntimeError(data.get("error") or data)
        return data

    def mkdir_p(self, path: str):
        parts = [p for p in path.strip("/").split("/") if p]
        cur = ""
        for part in parts:
            parent = cur or "/"
            cur = f"{cur}/{part}" if cur else f"/{part}"
            try:
                self.api("/api/mkdir", {"path": parent, "name": part})
            except Exception:
                pass

    def upload_file(self, dirpath: str, name: str, data: bytes, retries: int = 4):
        import time

        for attempt in range(retries):
            try:
                prep = self.api_form(
                    "/api/upload/prepare",
                    {
                        "path": dirpath,
                        "src": name,
                        "total": str(len(data)),
                        "count": "1",
                        "rels": name,
                        "sizes": str(len(data)),
                        "overwrite": "1",
                    },
                )
                tid = prep.get("task_id")
                if tid is None:
                    raise RuntimeError(f"prepare missing task_id: {prep}")
                req = urllib.request.Request(
                    self.base + "/api/upload-file",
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
                self._open(req, timeout=180)
                self.api("/api/upload/finish", {"task_id": tid}, method="POST")
                print(f"  + {dirpath}/{name} ({len(data)} bytes)")
                return
            except Exception as e:
                print(f"  ! {name} attempt {attempt + 1}: {e}")
                time.sleep(0.6 * (attempt + 1))
        raise RuntimeError(f"upload failed: {dirpath}/{name}")


def media_param(store_url: str) -> bytes:
    payload = {
        "applicationCategoryType": 65536,
        "titleId": "GFNS00001",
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
    return (json.dumps(payload, ensure_ascii=False, indent=2) + "\n").encode()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default=os.environ.get("PS5_HOST", "192.168.1.10"))
    ap.add_argument("--port", type=int, default=8888)
    ap.add_argument("--elf", type=Path, required=True, help="GameFun_boot.elf")
    ap.add_argument("--icon", type=Path, default=None, help="icon0.png（默认 resources/icons）")
    ap.add_argument("--store-url", default="http://127.0.0.1:31020/")
    args = ap.parse_args()

    if not args.elf.is_file():
        raise SystemExit(f"missing elf: {args.elf}")

    root = Path(__file__).resolve().parents[2]
    icon = args.icon
    if icon is None:
        for cand in (
            root / "resources" / "icons" / "icon0.png",
            root / "resources" / "sce_sys" / "icon0.png",
            root / "native" / "launcher" / "assets" / "icon0.png",
        ):
            if cand.is_file():
                icon = cand
                break
    if icon is None or not icon.is_file():
        raise SystemExit("missing icon0.png（期望 resources/icons/icon0.png）")

    wfm = Wfm(f"http://{args.host}:{args.port}")
    print(f"[homebrew] → {args.host}:{args.port}:{REMOTE}")
    print(f"[homebrew] icon → {icon}")
    wfm.mkdir_p(REMOTE)
    wfm.mkdir_p(f"{REMOTE}/sce_sys")

    wfm.upload_file(REMOTE, "eboot.elf", args.elf.read_bytes())
    wfm.upload_file(REMOTE, "param.json", media_param(args.store_url.rstrip("/") + "/"))
    wfm.upload_file(f"{REMOTE}/sce_sys", "icon0.png", icon.read_bytes())
    print("[homebrew] done — GameFunStore 入口已同步到 /data/homebrew/GameFunStore/")


if __name__ == "__main__":
    main()

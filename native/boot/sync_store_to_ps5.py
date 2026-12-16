#!/usr/bin/env python3
"""Upload GameFunStore/{www,config.json} to PS5 via Web File Manager.

Supports current PS5 Web File Manager (prepare / upload-file / finish):
  POST /api/mkdir?path=&name=
  POST /api/delete  (form: paths=\\n joined)
  POST /api/upload/prepare (form)
  POST /api/upload-file (raw + X-WFM-* headers)
  GET/POST /api/upload/finish?task_id=
"""
from __future__ import annotations

import argparse
import json
import os
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

REMOTE_ROOT = "/data/homebrew/GameFunStore"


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
        raw = self._open(req)
        try:
            return json.loads(raw)
        except json.JSONDecodeError:
            return raw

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

    def remove(self, path: str, recursive: bool = False):
        # recursive flag unused by this WFM; deleting a dir removes tree
        return self.api_form("/api/delete", {"paths": path})

    def list_dir(self, path: str):
        qs = urllib.parse.urlencode({"path": path})
        req = urllib.request.Request(
            self.base + "/api/list?" + qs,
            method="GET",
            headers={"User-Agent": "Mozilla/5.0 GameFunDeploy"},
        )
        raw = self._open(req, timeout=30)
        try:
            return json.loads(raw)
        except json.JSONDecodeError:
            return {}

    def remote_exists(self, path: str) -> bool:
        parent = str(Path(path).parent).replace("\\", "/")
        name = Path(path).name
        if parent == ".":
            parent = "/"
        try:
            data = self.list_dir(parent)
        except Exception:
            return False
        for entry in data.get("entries") or []:
            if entry.get("name") == name or entry.get("path") == path:
                return True
        return False

    def upload_file(self, dirpath: str, name: str, data: bytes, retries: int = 4):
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
                # finish: query param
                self.api("/api/upload/finish", {"task_id": tid}, method="POST")
                print(f"  + {dirpath}/{name} ({len(data)} bytes)")
                return
            except Exception as e:
                print(f"  ! {name} attempt {attempt + 1}: {e}")
                time.sleep(0.6 * (attempt + 1))
        raise RuntimeError(f"upload failed: {dirpath}/{name}")


def upload_tree(wfm: Wfm, local: Path, remote_dir: str):
    wfm.mkdir_p(remote_dir)
    for path in sorted(local.rglob("*")):
        if path.is_dir():
            rel = path.relative_to(local).as_posix()
            wfm.mkdir_p(f"{remote_dir}/{rel}")
            continue
        rel = path.relative_to(local).as_posix()
        parent = f"{remote_dir}/{Path(rel).parent.as_posix()}".rstrip("/")
        if parent.endswith("/."):
            parent = remote_dir
        wfm.mkdir_p(parent)
        wfm.upload_file(parent, Path(rel).name, path.read_bytes())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default=os.environ.get("PS5_HOST", "192.168.1.10"))
    ap.add_argument("--port", type=int, default=8888)
    ap.add_argument("--local", required=True, help="Local GameFunStore directory")
    ap.add_argument("--api-origin", default="", help="Write config.json api_origin")
    ap.add_argument(
        "--content-origin",
        default="",
        help="Write config.json content_origin (game file relay)",
    )
    ap.add_argument(
        "--replace-www",
        action="store_true",
        help="Delete remote www/ before upload (recommended)",
    )
    ap.add_argument(
        "--force-config",
        action="store_true",
        help="Overwrite remote config.json (default: keep existing PS5 config)",
    )
    args = ap.parse_args()

    local = Path(args.local)
    if not local.is_dir():
        raise SystemExit(f"local store missing: {local}")

    # 本地 staging 仍可写入本次编译默认，但默认不会覆盖真机已保存的 config
    if args.api_origin or args.content_origin:
        cfg = {}
        if (local / "config.json").is_file():
            try:
                cfg = json.loads((local / "config.json").read_text(encoding="utf-8"))
            except Exception:
                cfg = {}
        if not isinstance(cfg, dict):
            cfg = {}
        if args.api_origin:
            cfg["api_origin"] = args.api_origin.rstrip("/")
        if args.content_origin:
            cfg["content_origin"] = args.content_origin.rstrip("/")
        (local / "config.json").write_text(
            json.dumps(cfg, ensure_ascii=False) + "\n", encoding="utf-8"
        )
        print(f"config.json (local staging) → {cfg}")

    wfm = Wfm(f"http://{args.host}:{args.port}")
    print(f"[sync] {local} → {args.host}:{args.port}:{REMOTE_ROOT}")

    # ensure store root
    wfm.mkdir_p(REMOTE_ROOT)
    wfm.mkdir_p(f"{REMOTE_ROOT}/data")

    www = local / "www"
    if www.is_dir():
        if args.replace_www:
            try:
                wfm.remove(f"{REMOTE_ROOT}/www")
                print("  - removed remote www/")
            except Exception as e:
                print(f"  ! remove www failed: {e}")
        upload_tree(wfm, www, f"{REMOTE_ROOT}/www")

    cfg = local / "config.json"
    remote_cfg = f"{REMOTE_ROOT}/config.json"
    if cfg.is_file():
        keep_remote = (not args.force_config) and wfm.remote_exists(remote_cfg)
        if keep_remote:
            print(f"  = keep remote {remote_cfg}（不覆盖用户已保存的 IP/端口）")
        else:
            print(f"  + {remote_cfg}")
            wfm.upload_file(REMOTE_ROOT, "config.json", cfg.read_bytes())

    print("[sync] done")


if __name__ == "__main__":
    main()

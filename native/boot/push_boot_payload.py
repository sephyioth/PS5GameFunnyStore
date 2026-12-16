#!/usr/bin/env python3
"""把 GameFunStore ELF 写进 Payload Manager 并尝试加载。

PS5 上 31020 若已被旧边车占用，新 ELF 无法接管端口。
此时必须重启主机，再从 Payload Manager 加载本脚本刚上传的 ELF。
"""
from __future__ import annotations

import argparse
import json
import os
import urllib.error
import urllib.parse
import urllib.request
from datetime import datetime, timezone
from pathlib import Path

ROOT = Path(__file__).resolve().parent
DEFAULT_ELF = ROOT / "out" / "GameFun_boot.elf"
# Payload Manager 0.6 只扫描 payloads/local 与 payloads/repo。
# 列表显示名来自文件名：GameFunStore.elf → GameFunStore
SLOT = "gamefunstore"
FILENAME = "GameFunStore.elf"


def api_get(wfm: str, path: str, params=None):
    qs = ("?" + urllib.parse.urlencode(params)) if params else ""
    with urllib.request.urlopen(wfm + path + qs, timeout=60) as r:
        raw = r.read()
        try:
            return json.loads(raw)
        except json.JSONDecodeError:
            return raw


def api_form(wfm: str, path: str, params: dict):
    body = urllib.parse.urlencode(params).encode()
    req = urllib.request.Request(
        wfm + path,
        data=body,
        method="POST",
        headers={"Content-Type": "application/x-www-form-urlencoded"},
    )
    with urllib.request.urlopen(req, timeout=60) as r:
        return json.loads(r.read())


def mkdir_p(wfm: str, path: str):
    parts = [p for p in path.strip("/").split("/") if p]
    cur = ""
    for part in parts:
        parent = cur or "/"
        cur = f"{cur}/{part}" if cur else f"/{part}"
        try:
            api_get(wfm, "/api/mkdir", {"path": parent, "name": part})
        except Exception:
            pass


def upload(wfm: str, dirpath: str, name: str, data: bytes):
    prep = api_form(
        wfm,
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
    tid = prep["task_id"]
    req = urllib.request.Request(
        wfm + "/api/upload-file",
        data=data,
        method="POST",
        headers={
            "Content-Type": "application/octet-stream",
            "X-WFM-Task-ID": str(tid),
            "X-WFM-Path": urllib.parse.quote(dirpath, safe=""),
            "X-WFM-Rel": urllib.parse.quote(name, safe=""),
            "X-WFM-Size": str(len(data)),
            "X-WFM-Overwrite": "1",
        },
    )
    with urllib.request.urlopen(req, timeout=180) as r:
        r.read()
    api_get(wfm, "/api/upload/finish", {"task_id": tid})


def loadpayload(pld: str, abs_path: str):
    url = pld + "/loadpayload:" + urllib.parse.quote(abs_path, safe="/")
    req = urllib.request.Request(
        url,
        data=b"",
        method="POST",
        headers={
            "User-Agent": "Mozilla/5.0 GameFunDeploy",
            "X-PLDMGR-Request": "1",
            "Origin": pld,
            "Referer": pld + "/",
            "Content-Type": "application/octet-stream",
        },
    )
    with urllib.request.urlopen(req, timeout=30) as r:
        print(f"  loadpayload → {r.status} {r.read()[:120]!r}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default=os.environ.get("PS5_HOST", "192.168.1.10"))
    ap.add_argument("--elf", type=Path, default=DEFAULT_ELF)
    ap.add_argument("--load", action="store_true")
    args = ap.parse_args()

    wfm = f"http://{args.host}:8888"
    pld = f"http://{args.host}:8084"
    dirpath = f"/data/pldmgr/payloads/local/{SLOT}"

    if not args.elf.is_file():
        raise SystemExit(f"missing elf: {args.elf}")

    mkdir_p(wfm, dirpath)
    data = args.elf.read_bytes()
    installed_at = datetime.now(timezone.utc).astimezone().strftime("%Y-%m-%dT%H:%M:%S%z")
    meta = {
        "schema": 2,
        "kind": "local",
        "filename": FILENAME,
        "installed_at": installed_at,
        "origin": "web_upload",
        "origin_detail": "GameFunStore",
        "title": "GameFunStore",
        "name": "GameFunStore",
    }
    upload(wfm, dirpath, FILENAME, data)
    upload(
        wfm,
        dirpath,
        "meta.json",
        (json.dumps(meta, ensure_ascii=False, indent=2) + "\n").encode(),
    )
    print(f"uploaded {len(data)} bytes -> {dirpath}/{FILENAME}")

    if args.load:
        abs_path = f"{dirpath}/{FILENAME}"
        try:
            loadpayload(pld, abs_path)
        except Exception as exc:
            print("loadpayload failed:", exc)
            print(f"请在 Payload Manager 手动加载: {abs_path}")

    for label, path in [
        ("edge_version", "/data/homebrew/GameFunStore/data/edge_version.json"),
        ("bind_failed", "/data/homebrew/GameFunStore/data/edge_bind_failed.json"),
        ("embed_stamp", "/data/homebrew/GameFunStore/data/embed_stamp"),
    ]:
        try:
            with urllib.request.urlopen(
                wfm + "/api/text?" + urllib.parse.urlencode({"path": path}),
                timeout=8,
            ) as r:
                text = r.read().decode(errors="replace").strip()[:300]
                print(f"{label}:", text)
                if label == "bind_failed" and "port_in_use" in text:
                    print(
                        "  → 31020 仍被旧边车占用：请【重启 PS5】后，"
                        "在 Payload Manager 加载 local/gamefunstore（GameFunStore）"
                    )
        except Exception as exc:
            # 新边车没起来时 stamp/json 常不存在，WFM 会回 400 — 不是编译失败
            print(f"{label}: (暂不可读: {exc})")
            if label == "embed_stamp":
                print("  → 通常因 port_in_use，新 ELF 未能接管；重启后再查 stamp")


if __name__ == "__main__":
    main()

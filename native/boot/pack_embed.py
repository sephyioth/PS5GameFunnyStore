#!/usr/bin/env python3
"""Pack www/ + config.json into store_embed.bin for .incbin into GameFun_boot.elf.

Format (little-endian):
  magic[4] = b'GFS1'
  stamp_len:u16, stamp:utf8          # version stamp written to data/embed_stamp
  nfiles:u32
  for each:
    path_len:u16, path:utf8          # relative under GAMEFUN_ROOT, e.g. www/index.html
    size:u32, data:bytes
"""
from __future__ import annotations

import argparse
import hashlib
import json
import struct
from pathlib import Path


def add_file(entries: list, rel: str, data: bytes):
    rel = rel.replace("\\", "/").lstrip("/")
    if not rel or ".." in rel.split("/"):
        raise SystemExit(f"bad path: {rel}")
    entries.append((rel, data))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--www", type=Path, required=True, help="frontend dist dir")
    ap.add_argument("--api-origin", required=True)
    ap.add_argument("--stamp", default="", help="embed stamp (default: hash)")
    ap.add_argument("-o", "--output", type=Path, required=True)
    args = ap.parse_args()

    www = args.www.resolve()
    if not www.is_dir():
        raise SystemExit(f"missing www: {www}")

    entries: list[tuple[str, bytes]] = []
    for path in sorted(www.rglob("*")):
        if not path.is_file():
            continue
        rel = "www/" + path.relative_to(www).as_posix()
        entries.append((rel, path.read_bytes()))

    cfg = (json.dumps({"api_origin": args.api_origin.rstrip("/")}, ensure_ascii=False) + "\n").encode()
    entries.append(("config.json", cfg))

    h = hashlib.sha256()
    for rel, data in entries:
        h.update(rel.encode())
        h.update(data)
    stamp = (args.stamp or h.hexdigest()[:16]).encode("utf-8")

    out = bytearray()
    out += b"GFS1"
    out += struct.pack("<H", len(stamp))
    out += stamp
    out += struct.pack("<I", len(entries))
    for rel, data in entries:
        pb = rel.encode("utf-8")
        out += struct.pack("<H", len(pb))
        out += pb
        out += struct.pack("<I", len(data))
        out += data

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(out)
    print(
        f"[embed] {args.output}  files={len(entries)}  bytes={len(out)}  stamp={stamp.decode()}"
    )


if __name__ == "__main__":
    main()

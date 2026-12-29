#!/usr/bin/env python3
"""Erzeugt das deterministische GPL-/LGPL-Quelltextarchiv <slug>-<version>-quellen.tar.xz
direkt aus dem oeffentlichen Repository (ohne out/, .git/, Binaries oder Privates).
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import tarfile
from pathlib import Path

SKIP_DIRS = {".git", "out", "__pycache__", ".cache"}
SKIP_EXTS = (".pyc", ".o", ".so", ".a", ".zst", ".gz", ".img", ".key")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--repo", required=True, type=Path)
    ap.add_argument("--output", required=True, type=Path)
    args = ap.parse_args()

    repo = args.repo.resolve()
    prod = json.loads((repo / "produkt.json").read_text(encoding="utf-8"))
    prefix = f"{prod['slug']}-{prod['version']}-quellen"

    files: list[tuple[str, Path]] = []
    for root, dirs, fnames in os.walk(repo):
        dirs[:] = sorted(d for d in dirs if d not in SKIP_DIRS)
        for fn in sorted(fnames):
            if fn.endswith(SKIP_EXTS) or fn in ("karte.bin", "karte-diag.bin", "operator.pub"):
                continue
            p = Path(root) / fn
            if p.is_symlink() or not p.is_file():
                continue
            rel = p.relative_to(repo).as_posix()
            files.append((rel, p))

    files.sort(key=lambda kv: kv[0])
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with tarfile.open(args.output, mode="w:xz", preset=6) as tf:
        for rel, p in files:
            data = p.read_bytes()
            ti = tarfile.TarInfo(f"{prefix}/{rel}")
            ti.size = len(data)
            ti.mode = 0o755 if (os.stat(p).st_mode & 0o111) else 0o644
            ti.mtime = 0
            ti.uid = 0
            ti.gid = 0
            ti.uname = "root"
            ti.gname = "root"
            import io
            tf.addfile(ti, io.BytesIO(data))

    raw = args.output.read_bytes()
    sha = hashlib.sha256(raw).hexdigest()
    (args.output.parent / f"{args.output.name}.sha256").write_text(
        f"{sha}  {args.output.name}\n", encoding="utf-8"
    )
    print(f"[pack_sources] OK: {args.output.name} ({len(raw)/(1024*1024):.2f} MiB, {len(files)} Dateien, sha256={sha})")


if __name__ == "__main__":
    main()

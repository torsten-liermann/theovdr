#!/usr/bin/env python3
"""Offline-Signier- und Manifest-Werkzeug fuer den Betreiber von daten/.

Der private Ed25519-Schluessel liegt NIEMALS im Projekt, niemals in daten/
und niemals auf der ReelBox. Dieses Skript verweigert das Anlegen eines privaten
Schluessels innerhalb eines Git-Repositorys oder des Projektverzeichnisses.
"""
from __future__ import annotations

import argparse
import base64
import hashlib
import json
import os
import stat
import subprocess
import sys
from datetime import date
from pathlib import Path

TRACKED_FILES = [
    "anbieter.json",
    "reihenfolgen.json",
    "logos/index.json",
    "versionen.json",
]


def is_inside_git_or_repo(path: Path, repo_root: Path) -> bool:
    resolved = path.resolve()
    if repo_root in resolved.parents or resolved == repo_root:
        return True
    cur = resolved.parent
    while cur != cur.parent:
        if (cur / ".git").exists():
            return True
        cur = cur.parent
    return False


def cmd_gen_key(args: argparse.Namespace, repo_root: Path) -> None:
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

    priv_path = Path(args.priv).expanduser()
    pub_path = Path(args.pub).expanduser()
    if not args.allow_tmp and is_inside_git_or_repo(priv_path, repo_root):
        raise SystemExit("FEHLER: Privater Schluessel darf niemals in einem Git-Repository liegen!")
    if priv_path.exists():
        raise SystemExit(f"FEHLER: Datei existiert bereits (kein Ueberschreiben): {priv_path}")

    priv_path.parent.mkdir(parents=True, exist_ok=True)
    pub_path.parent.mkdir(parents=True, exist_ok=True)

    priv = Ed25519PrivateKey.generate()
    priv_raw = priv.private_bytes(
        encoding=serialization.Encoding.Raw,
        format=serialization.PrivateFormat.Raw,
        encryption_algorithm=serialization.NoEncryption(),
    )
    pub_raw = priv.public_key().public_bytes(
        encoding=serialization.Encoding.Raw,
        format=serialization.PublicFormat.Raw,
    )

    fd = os.open(priv_path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    try:
        os.write(fd, base64.b64encode(priv_raw) + b"\n")
    finally:
        os.close(fd)
    os.chmod(priv_path, stat.S_IRUSR | stat.S_IWUSR)
    pub_path.write_text(base64.b64encode(pub_raw).decode("ascii") + "\n", encoding="utf-8")
    print(f"[signiere_daten] Ed25519-Schluesselpaar erzeugt:\n  privat (0600, offline verwahren): {priv_path}\n  oeffentlich (fuer Box-Abbild):    {pub_path}")


def cmd_rebuild_manifest(args: argparse.Namespace, repo_root: Path) -> None:
    mpath = repo_root / "manifest.json"
    generation = 1
    if mpath.is_file():
        old = json.loads(mpath.read_text(encoding="utf-8"))
        generation = int(old.get("generation", 1))
        if args.bump_generation:
            generation += 1

    entries: dict[str, dict] = {}
    for rel in TRACKED_FILES:
        p = repo_root / rel
        if not p.is_file():
            raise SystemExit(f"FEHLER: Datei fehlt: {p}")
        raw = p.read_bytes()
        entries[rel] = {
            "sha256": hashlib.sha256(raw).hexdigest(),
            "groesse_bytes": len(raw),
        }

    # Include any cleared logo files referenced by logos/index.json
    logos_idx = json.loads((repo_root / "logos/index.json").read_text(encoding="utf-8"))
    for entry in logos_idx.get("logos", []):
        rel = "logos/" + entry["datei"]
        p = repo_root / rel
        raw = p.read_bytes()
        entries[rel] = {
            "sha256": hashlib.sha256(raw).hexdigest(),
            "groesse_bytes": len(raw),
        }

    manifest = {
        "schema": 1,
        "generation": generation,
        "stand": args.stand or date.today().isoformat(),
        "dateien": entries,
    }
    mpath.write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    print(f"[signiere_daten] manifest.json aktualisiert (generation={generation}, dateien={len(entries)})")


def cmd_sign(args: argparse.Namespace, repo_root: Path) -> None:
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

    # Always validate data before signing
    subprocess.run(
        [sys.executable, "-B", str(repo_root / "tools/pruefe_daten.py"), "--root", str(repo_root)],
        check=True,
    )
    priv_path = Path(args.priv).expanduser()
    priv_raw = base64.b64decode(priv_path.read_text(encoding="utf-8").strip(), validate=True)
    if len(priv_raw) != 32:
        raise SystemExit("FEHLER: Privater Ed25519-Schluessel muss 32 Bytes (Base64) haben")
    priv = Ed25519PrivateKey.from_private_bytes(priv_raw)
    target = Path(args.file) if args.file else (repo_root / "manifest.json")
    sig_out = Path(args.out) if args.out else Path(str(target) + ".sig")
    sig = priv.sign(target.read_bytes())
    sig_out.write_text(base64.b64encode(sig).decode("ascii") + "\n", encoding="utf-8")
    print(f"[signiere_daten] Signatur geschrieben: {sig_out}")


def main() -> None:
    repo_root = Path(__file__).resolve().parent.parent
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_gen = sub.add_parser("gen-key")
    p_gen.add_argument("--priv", required=True)
    p_gen.add_argument("--pub", required=True)
    p_gen.add_argument("--allow-tmp", action="store_true", help="Nur fuer automatisierte Tests in /tmp")

    p_reb = sub.add_parser("rebuild-manifest")
    p_reb.add_argument("--bump-generation", action="store_true")
    p_reb.add_argument("--stand", default="2026-12-27")

    p_sig = sub.add_parser("sign")
    p_sig.add_argument("--priv", required=True)
    p_sig.add_argument("--file", help="Zu signierende Datei (Standard: manifest.json)")
    p_sig.add_argument("--out", help="Ausgabedatei (Standard: <file>.sig)")

    args = ap.parse_args()
    if args.cmd == "gen-key":
        cmd_gen_key(args, repo_root)
    elif args.cmd == "rebuild-manifest":
        cmd_rebuild_manifest(args, repo_root)
    elif args.cmd == "sign":
        cmd_sign(args, repo_root)


if __name__ == "__main__":
    main()

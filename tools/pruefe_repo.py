#!/usr/bin/env python3
"""Vollstaendige Datenschutz-, Lizenz-, Firmware-, Einmalquellen- und Pruefsummenpruefung
ueber das gesamte oeffentliche Repository (Ziel: 0 Funde).
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import subprocess
import sys
from pathlib import Path

SKIP_DIRS = {".git", "out", ".cache", "__pycache__"}

FORBIDDEN_FILENAMES = {
    "karte.bin",
    "karte-diag.bin",
    "linux.bin",
    "operator.pub",
    "sshd",
    "ssh-keygen",
    "sshd-sync",
    "sshd_config.tpl",
}

FORBIDDEN_PATH_PARTS = ("rtl_nic", "private-patterns")

UPSTREAM_SRC_PREFIXES = (
    "src/vdr/src/",
    "src/plugins/reelbox/src/",
    "src/plugins/mcli/src/",
    "src/plugins/tvguide/src/",
    "src/plugins/epgsearch/src/",
    "src/plugins/osdteletext/src/",
    "src/plugins/femon/src/",
    "src/plugins/streamdev/src/",
    "src/netceiver/libnetceiver/",
    "src/ehd/upstream/",
)

# Dateien ausserhalb von src/, die Benutzerdokumentation/Metadaten sind (duerfen Produktname/Repo-URL nennen)
DOC_OR_META_PREFIXES = (
    "README.md",
    "CHANGELOG.md",
    "LIZENZEN-UND-QUELLEN.md",
    "LICENSE",
    "LICENSES/",
    "docs/",
    "daten/",
    ".github/",
    "produkt.json",
)

PRIVACY_PATTERNS = [
    (re.compile(b"BEGIN " + rb"[A-Z0-9 ]*PRIVATE KEY"), "Privater Schluessel"),
    (re.compile(rb"/(?:home|Users|srv)/[A-Za-z0-9._-]+/"), "Lokaler Server-/Benutzerpfad"),
    (re.compile(rb"\b(?:[0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}\b"), "MAC-Adresse"),
    # Eigene Begriffe (Rechnernamen, Projektnamen) kommen aus einer privaten Datei ausserhalb des Repositorys.
] + [
    (re.compile(re.escape(z.strip()).encode(), re.IGNORECASE), "Eigener Begriff aus privater Liste")
    for z in (Path(os.environ["PRIVATE_BEGRIFFE_DATEI"]).read_text().splitlines() if os.environ.get("PRIVATE_BEGRIFFE_DATEI") else [])
    if z.strip()
]

EMAIL_RE = re.compile(rb"\b[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}\b")
ALLOWED_EMAILS = {b"vdr@tvdr.de"}


def tree_sha256(base: Path) -> str:
    h = hashlib.sha256()
    for p in sorted(base.rglob("*")):
        rel = p.relative_to(base).as_posix()
        if p.is_symlink():
            h.update(f"L {rel} -> {os.readlink(p)}\n".encode("utf-8"))
        elif p.is_file():
            fh = hashlib.sha256(p.read_bytes()).hexdigest()
            h.update(f"F {fh} {rel}\n".encode("utf-8"))
    return h.hexdigest()


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--repo", required=True, type=Path)
    args = ap.parse_args()

    repo = args.repo.resolve()
    errors: list[str] = []

    prod_path = repo / "produkt.json"
    if not prod_path.is_file():
        raise SystemExit("FEHLER: produkt.json fehlt im Repository-Wurzelverzeichnis")
    prod = json.loads(prod_path.read_text(encoding="utf-8"))
    prod_name_re = re.compile(re.escape(prod["name"]).encode("utf-8"), re.IGNORECASE)
    prod_slug_re = re.compile(re.escape(prod["slug"]).encode("utf-8"), re.IGNORECASE)
    prod_repo_re = re.compile(re.escape(prod["repo"]).encode("utf-8"), re.IGNORECASE)
    priv_ipv4_re = re.compile(
        rb"\b(?:192\.168\.\d{1,3}\.\d{1,3}|10\.\d{1,3}\.\d{1,3}\.\d{1,3}|172\.(?:1[6-9]|2\d|3[01])\.\d{1,3}\.\d{1,3})\b"
    )

    # Pflichtdateien im Repository
    for req in (
        "produkt.json",
        "README.md",
        "CHANGELOG.md",
        "LICENSE",
        "LIZENZEN-UND-QUELLEN.md",
        "build.sh",
        "daten/anbieter.json",
        "daten/reihenfolgen.json",
        "daten/logos/index.json",
        "daten/versionen.json",
        "daten/manifest.json",
        "src/HERKUNFT.sha256",
        "docs/INSTALLATION.md",
        "docs/HARDWARE.md",
        "docs/BAUEN.md",
        "docs/KURZANLEITUNG.html",
        ".github/ISSUE_TEMPLATE/fehlerbericht.yml",
    ):
        if not (repo / req).is_file():
            errors.append(f"Pflichtdatei fehlt: {req}")

    # 1. Drittquellen-Pruefsummen gegen src/HERKUNFT.sha256 verifizieren
    herkunft_p = repo / "src/HERKUNFT.sha256"
    if herkunft_p.is_file():
        for ln in herkunft_p.read_text(encoding="utf-8").splitlines():
            ln = ln.strip()
            if not ln or ln.startswith("#"):
                continue
            parts = ln.split()
            if len(parts) < 2:
                continue
            want_sha, rel_dir = parts[0], parts[1]
            target = repo / "src" / rel_dir
            if not target.is_dir():
                errors.append(f"Drittquellen-Verzeichnis fehlt: src/{rel_dir}")
                continue
            got_sha = tree_sha256(target)
            if got_sha != want_sha:
                errors.append(f"SHA-256-Abweichung fuer Drittquelle src/{rel_dir} ({got_sha} != {want_sha})")

    # 2. daten/ pruefen
    daten_check = subprocess.run(
        [sys.executable, "-B", str(repo / "daten/tools/pruefe_daten.py"), "--root", str(repo / "daten")],
        capture_output=True, text=True,
    )
    if daten_check.returncode != 0:
        errors.append("daten/tools/pruefe_daten.py fehlgeschlagen: " + (daten_check.stderr or daten_check.stdout).strip())

    # 3. Vollstaendiger Dateiscan ueber das gesamte Repository
    scanned = 0
    for root, dirs, fnames in os.walk(repo):
        dirs[:] = sorted(d for d in dirs if d not in SKIP_DIRS)
        for fn in sorted(fnames):
            p = Path(root) / fn
            rel = p.relative_to(repo).as_posix()
            scanned += 1

            if fn in FORBIDDEN_FILENAMES or fn.endswith((".key", ".pem")):
                errors.append(f"Verbotene Datei im Repository: {rel}")
                continue
            if any(part in rel for part in FORBIDDEN_PATH_PARTS):
                errors.append(f"Verbotener Pfadteil im Repository: {rel}")
                continue
            if p.is_symlink() or not p.is_file():
                continue

            sz = p.stat().st_size
            if sz > 5 * 1024 * 1024:
                continue
            data = p.read_bytes()

            is_upstream = any(rel.startswith(pref) for pref in UPSTREAM_SRC_PREFIXES)
            is_doc_or_meta = any(rel == pref or rel.startswith(pref) for pref in DOC_OR_META_PREFIXES)
            is_self_audit = rel in ("tools/pruefe_repo.py", "src/pack/pack_image.py", "src/pack/pack_sources.py", "daten/tools/pruefe_daten.py")

            # Privatschluesselpruefung gilt fuer ALLE Dateien (ausser Regex-Literal in Audit-Skripten)
            for pat, desc in PRIVACY_PATTERNS:
                if is_self_audit and desc == "Privater Schluessel":
                    continue
                if is_upstream and desc != "Privater Schluessel":
                    continue
                if rel.startswith("LICENSES/") and desc == "Privater Schluessel":
                    continue
                # Erlaubte Erwaehnung in build.sh-Kommentar oder docs/BAUEN.md? Nein: auch dort keine alten Namen!
                if rel == "src/avgphone/server/diagnose_test.go" and desc == "MAC-Adresse":
                    continue
                if rel == "src/usb/installer/installer_test.go" and desc == "MAC-Adresse":
                    continue
                if rel == "src/avgphone/review3_regression_test.go" and desc == "MAC-Adresse":
                    continue
                m = pat.search(data)
                if m:
                    errors.append(f"{rel}: {desc} ({m.group(0)[:48]!r})")

            # E-Mail-Pruefung auf eigenen Dateien (nicht Upstream, nicht Lizenztexte)
            if not is_upstream and not rel.startswith("LICENSES/") and rel not in ("LICENSE", "src/avgphone/server/diagnose_test.go"):
                for em in EMAIL_RE.finditer(data):
                    if em.group(0).lower() not in ALLOWED_EMAILS:
                        errors.append(f"{rel}: E-Mail-Adresse gefunden ({em.group(0)[:48]!r})")

            # Einmalquellen-Pruefung: Softwarename, Slug und Repo-Adresse im Quelltext NUR in produkt.json!
            if not is_doc_or_meta and not is_upstream:
                if prod_name_re.search(data):
                    errors.append(f"{rel}: Softwarename '{prod['name']}' im Quelltext ausserhalb von produkt.json!")
                if prod_slug_re.search(data):
                    errors.append(f"{rel}: Software-Slug '{prod['slug']}' im Quelltext ausserhalb von produkt.json!")
                if prod_repo_re.search(data):
                    errors.append(f"{rel}: Repository-Adresse '{prod['repo']}' im Quelltext ausserhalb von produkt.json!")
            # Private IPv4-Pruefung (ausser Unit-Tests, RFC1918-Subnetz-ACLs, UI-Placeholder und Upstream)
            if not is_upstream and not rel.endswith("_test.go") and not is_self_audit and rel not in (
                "src/avgphone/server/web/tv.html",
                "src/avgphone/nas/helper.go",
                "src/avgphone/nas/nas.go",
                "src/rootfs/etc/vdr/plugins/streamdev-server/streamdevhosts.conf",
            ):
                m_ip = priv_ipv4_re.search(data)
                if m_ip:
                    errors.append(f"{rel}: Private IPv4-Adresse gefunden ({m_ip.group(0).decode('ascii')})")

    if errors:
        print(f"FEHLER bei Repository-Pruefung ({len(errors)} Fund(e)):", file=sys.stderr)
        for e in errors:
            print(f"  - {e}", file=sys.stderr)
        sys.exit(1)

    print(f"[pruefe_repo] OK: {scanned} Dateien geprueft, 0 Datenschutz-/Lizenz-/Firmware-/Einmalquellen-Funde.")


if __name__ == "__main__":
    main()

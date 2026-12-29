#!/usr/bin/env python3
"""Pruefskript fuer daten/:
  - Schema-, Bereichs- und Quellenpruefung fuer anbieter.json (DVB-C und DVB-S/S2)
  - Format- und Referenzpruefung fuer reihenfolgen.json
  - Lizenz-, Groessen- und SHA-256-Pruefung fuer logos/index.json
  - Format-, SemVer- und karte.bin-Ausschlusspruefung fuer versionen.json
  - Integritaetspruefung von manifest.json (SHA-256, Dateigroessen, Generation)
  - Datenschutz- & Geheimnisschutzpruefung (keine Privatschluessel, Namen, IPs, MACs, Pfade)
  - Optionale Ed25519-Signaturpruefung (--sig + --pubkey)
"""
from __future__ import annotations

import argparse
import base64
import hashlib
import json
import os
import re
import sys
from pathlib import Path

LIMITS = {
    "manifest.json": 64 * 1024,
    "anbieter.json": 256 * 1024,
    "reihenfolgen.json": 128 * 1024,
    "logos/index.json": 64 * 1024,
    "versionen.json": 64 * 1024,
}
MAX_LOGO_BYTES = 32 * 1024
ALLOWED_LOGO_SPDX = {"CC0-1.0", "CC-BY-4.0", "MIT", "BSD-3-Clause"}
ALLOWED_CABLE_MOD = {"QAM16", "QAM32", "QAM64", "QAM128", "QAM256"}
ALLOWED_SAT_MOD = {"QPSK", "8PSK", "16APSK", "32APSK"}
SEMVER_RE = re.compile(r"^\d+\.\d+\.\d+$")
SHA256_RE = re.compile(r"^[0-9a-f]{64}$")
DATE_RE = re.compile(r"^\d{4}-\d{2}-\d{2}$")

PRIVACY_PATTERNS = [
    (re.compile("BEGIN " + r"[A-Z0-9 ]*PRIVATE KEY"), "Privater Schluessel gefunden"),
    (re.compile(r"/(?:home|Users|srv)/[A-Za-z0-9._-]+/"), "Lokaler Server-/Benutzerpfad gefunden"),
    (re.compile(r"\b[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}\b"), "E-Mail-Adresse gefunden"),
    (
        re.compile(r"\b(?:192\.168\.\d{1,3}\.\d{1,3}|10\.\d{1,3}\.\d{1,3}\.\d{1,3}|172\.(?:1[6-9]|2\d|3[01])\.\d{1,3}\.\d{1,3})\b"),
        "Private IPv4-Adresse gefunden",
    ),
    (re.compile(r"\b(?:[0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}\b"), "MAC-Adresse gefunden"),
]

DEFAULT_EXTRA_PATTERNS = Path.home() / ".config" / "vdr-release" / "private-patterns.txt"


def load_extra_patterns(root: Path, extra_path: Path | None, errors: list[str]) -> list[tuple[re.Pattern, str]]:
    """Liest eine optionale private Zusatzliste AUSSERHALB von daten/.

    Jede nicht-leere Zeile (ohne '#' am Zeilenanfang) ist ein privater Suchbegriff
    (ohne Praefix: Gross-/Kleinschreibung egal, literaler Treffer; mit 're:': Regex).
    """
    cand: Path | None = extra_path
    if cand is None:
        env_p = os.environ.get("VDR_PRIVACY_PATTERNS", "").strip()
        if env_p:
            cand = Path(env_p).expanduser()
        elif DEFAULT_EXTRA_PATTERNS.is_file():
            cand = DEFAULT_EXTRA_PATTERNS
    if cand is None:
        return []
    resolved = cand.resolve()
    if resolved == root or root in resolved.parents:
        errors.append(f"Private Zusatzliste darf niemals innerhalb von daten/ liegen: {resolved}")
        return []
    if not resolved.is_file():
        errors.append(f"Angegebene Zusatzliste nicht gefunden: {resolved}")
        return []

    out: list[tuple[re.Pattern, str]] = []
    for lineno, raw in enumerate(resolved.read_text(encoding="utf-8").splitlines(), 1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if line.startswith("re:"):
            expr = line[3:].strip()
            if not expr:
                continue
            out.append((re.compile(expr, re.IGNORECASE), f"Treffer aus privater Zusatzliste (Zeile {lineno})"))
        elif re.fullmatch(r"[A-Za-z0-9_-]+", line):
            out.append((re.compile(r"\b" + re.escape(line) + r"\b", re.IGNORECASE), f"Treffer aus privater Zusatzliste (Zeile {lineno})"))
        else:
            out.append((re.compile(re.escape(line), re.IGNORECASE), f"Treffer aus privater Zusatzliste (Zeile {lineno})"))
    return out


def load_json(path: Path, max_bytes: int, errors: list[str]) -> dict | None:
    if not path.is_file():
        errors.append(f"Datei fehlt: {path.name}")
        return None
    raw = path.read_bytes()
    if len(raw) == 0 or len(raw) > max_bytes:
        errors.append(f"{path}: Groesse {len(raw)} B ausserhalb 1..{max_bytes} B")
        return None
    try:
        obj = json.loads(raw.decode("utf-8"))
    except Exception as exc:
        errors.append(f"{path}: ungueltiges UTF-8/JSON: {exc}")
        return None
    if not isinstance(obj, dict):
        errors.append(f"{path}: Wurzel muss ein JSON-Objekt sein")
        return None
    return obj


def check_reihenfolgen(root: Path, errors: list[str]) -> set[str]:
    obj = load_json(root / "reihenfolgen.json", LIMITS["reihenfolgen.json"], errors)
    ids: set[str] = set()
    if not obj:
        return ids
    if obj.get("schema") != 1:
        errors.append("reihenfolgen.json: schema != 1")
    if not DATE_RE.match(str(obj.get("stand", ""))):
        errors.append("reihenfolgen.json: ungueltiges Datum 'stand'")
    arr = obj.get("reihenfolgen")
    if not isinstance(arr, list) or not arr:
        errors.append("reihenfolgen.json: 'reihenfolgen' muss nicht-leeres Array sein")
        return ids
    for idx, item in enumerate(arr):
        if not isinstance(item, dict):
            errors.append(f"reihenfolgen.json[{idx}]: kein Objekt")
            continue
        rid = item.get("id", "")
        if not isinstance(rid, str) or not re.match(r"^[a-z0-9-]+$", rid):
            errors.append(f"reihenfolgen.json[{idx}]: ungueltige id {rid!r}")
            continue
        if rid in ids:
            errors.append(f"reihenfolgen.json: doppelte id {rid!r}")
        ids.add(rid)
        if not isinstance(item.get("name"), str) or not item["name"].strip():
            errors.append(f"reihenfolgen.json[{rid}]: name fehlt")
        for key in ("tv", "radio"):
            lst = item.get(key)
            if not isinstance(lst, list) or not lst or not all(isinstance(x, str) and x.strip() for x in lst):
                errors.append(f"reihenfolgen.json[{rid}]: '{key}' muss nicht-leere String-Liste sein")
    return ids


def check_anbieter(root: Path, order_ids: set[str], errors: list[str]) -> None:
    obj = load_json(root / "anbieter.json", LIMITS["anbieter.json"], errors)
    if not obj:
        return
    if obj.get("schema") != 1:
        errors.append("anbieter.json: schema != 1")
    if not DATE_RE.match(str(obj.get("stand", ""))):
        errors.append("anbieter.json: ungueltiges Datum 'stand'")

    countries: set[str] = set()
    laender = obj.get("laender")
    if not isinstance(laender, list) or not laender:
        errors.append("anbieter.json: 'laender' fehlt oder leer")
    else:
        for l in laender:
            if not isinstance(l, dict) or not re.match(r"^[A-Z]{2}$", str(l.get("code", ""))) or not l.get("name"):
                errors.append(f"anbieter.json: ungueltiges Land {l!r}")
            else:
                countries.add(l["code"])

    anb = obj.get("anbieter")
    if not isinstance(anb, list) or not anb:
        errors.append("anbieter.json: 'anbieter' fehlt oder leer")
        return

    seen_ids: set[str] = set()
    for a in anb:
        if not isinstance(a, dict):
            errors.append("anbieter.json: Eintrag kein Objekt")
            continue
        aid = a.get("id", "")
        if not isinstance(aid, str) or not re.match(r"^[a-z0-9-]+$", aid):
            errors.append(f"anbieter.json: ungueltige id {aid!r}")
            continue
        if aid in seen_ids:
            errors.append(f"anbieter.json: doppelte id {aid!r}")
        seen_ids.add(aid)

        if a.get("land") not in countries:
            errors.append(f"anbieter[{aid}]: unbekanntes Land {a.get('land')!r}")
        if not isinstance(a.get("name"), str) or not a["name"].strip():
            errors.append(f"anbieter[{aid}]: name fehlt")
        empf = a.get("empfangsart")
        if empf not in ("dvb-c", "dvb-s"):
            errors.append(f"anbieter[{aid}]: empfangsart muss dvb-c oder dvb-s sein")
        oid = a.get("reihenfolge_id")
        if oid not in order_ids:
            errors.append(f"anbieter[{aid}]: unbekannte reihenfolge_id {oid!r}")

        quellen = a.get("quellen")
        if not isinstance(quellen, list) or not quellen:
            errors.append(f"anbieter[{aid}]: mindestens eine belegte Quelle erforderlich")
        else:
            for q in quellen:
                if not isinstance(q, dict):
                    errors.append(f"anbieter[{aid}]: Quelle kein Objekt")
                    continue
                url = str(q.get("url", ""))
                if not (url.startswith("https://") or url.startswith("http://")):
                    errors.append(f"anbieter[{aid}]: Quellen-URL muss oeffentliche http(s)-URL sein: {url!r}")
                if not str(q.get("bezeichnung", "")).strip():
                    errors.append(f"anbieter[{aid}]: Quellen-Bezeichnung fehlt")
                if not DATE_RE.match(str(q.get("geprueft", ""))):
                    errors.append(f"anbieter[{aid}]: Quellen-Pruefdatum fehlt/ungueltig")

        sfs = a.get("startfrequenzen")
        if not isinstance(sfs, list) or not sfs:
            errors.append(f"anbieter[{aid}]: startfrequenzen fehlt oder leer")
            continue
        for sf in sfs:
            if not isinstance(sf, dict):
                errors.append(f"anbieter[{aid}]: Startfrequenz kein Objekt")
                continue
            fk = sf.get("frequenz_khz")
            sr = sf.get("symbolrate")
            mod = sf.get("modulation")
            if empf == "dvb-c":
                if not isinstance(fk, int) or not (47000 <= fk <= 1002000):
                    errors.append(f"anbieter[{aid}]: DVB-C frequenz_khz ausserhalb Bereich: {fk!r}")
                if not isinstance(sr, int) or not (1000 <= sr <= 7200):
                    errors.append(f"anbieter[{aid}]: DVB-C symbolrate ausserhalb Bereich: {sr!r}")
                if mod not in ALLOWED_CABLE_MOD:
                    errors.append(f"anbieter[{aid}]: ungueltige DVB-C Modulation {mod!r}")
            else:
                if not isinstance(a.get("orbital_position"), str) or not re.match(r"^S\d+(\.\d+)?[EW]$", a["orbital_position"]):
                    errors.append(f"anbieter[{aid}]: DVB-S orbital_position ungueltig")
                if not isinstance(fk, int) or not (10700000 <= fk <= 12750000):
                    errors.append(f"anbieter[{aid}]: DVB-S frequenz_khz ausserhalb Ku-Band: {fk!r}")
                if not isinstance(sr, int) or not (1000 <= sr <= 45000):
                    errors.append(f"anbieter[{aid}]: DVB-S symbolrate ausserhalb Bereich: {sr!r}")
                if sf.get("polarisation") not in ("H", "V"):
                    errors.append(f"anbieter[{aid}]: DVB-S polarisation muss H oder V sein")
                if mod not in ALLOWED_SAT_MOD:
                    errors.append(f"anbieter[{aid}]: ungueltige DVB-S Modulation {mod!r}")


def check_logos(root: Path, errors: list[str]) -> None:
    obj = load_json(root / "logos/index.json", LIMITS["logos/index.json"], errors)
    if not obj:
        return
    if obj.get("schema") != 1:
        errors.append("logos/index.json: schema != 1")
    logos = obj.get("logos")
    if not isinstance(logos, list):
        errors.append("logos/index.json: 'logos' muss Array sein")
        return
    for idx, entry in enumerate(logos):
        if not isinstance(entry, dict):
            errors.append(f"logos[{idx}]: kein Objekt")
            continue
        spdx = entry.get("spdx")
        if spdx not in ALLOWED_LOGO_SPDX:
            errors.append(f"logos[{idx}]: nicht zugelassene Lizenz {spdx!r}")
        for req in ("kanal_schluessel", "datei", "rechteinhaber", "quelle", "markenfreigabe"):
            if not isinstance(entry.get(req), str) or not entry[req].strip():
                errors.append(f"logos[{idx}]: Pflichtfeld {req!r} fehlt")
        rel = str(entry.get("datei", ""))
        if ".." in rel or rel.startswith("/") or not rel.endswith((".png", ".svg")):
            errors.append(f"logos[{idx}]: ungueltiger Dateipfad {rel!r}")
            continue
        fpath = root / "logos" / rel
        if not fpath.is_file():
            errors.append(f"logos[{idx}]: Datei fehlt: logos/{rel}")
            continue
        raw = fpath.read_bytes()
        if len(raw) == 0 or len(raw) > MAX_LOGO_BYTES or len(raw) != entry.get("groesse_bytes"):
            errors.append(f"logos[{idx}]: Groesse ungueltig ({len(raw)} B)")
        if hashlib.sha256(raw).hexdigest() != entry.get("sha256"):
            errors.append(f"logos[{idx}]: SHA-256 stimmt nicht ueberein")


def check_versionen(root: Path, errors: list[str]) -> None:
    obj = load_json(root / "versionen.json", LIMITS["versionen.json"], errors)
    if not obj:
        return
    if obj.get("schema") != 1:
        errors.append("versionen.json: schema != 1")
    vers = obj.get("versionen")
    if not isinstance(vers, list):
        errors.append("versionen.json: 'versionen' muss Array sein")
        return
    seen: set[str] = set()
    for idx, v in enumerate(vers):
        if not isinstance(v, dict):
            errors.append(f"versionen[{idx}]: kein Objekt")
            continue
        ver = str(v.get("version", ""))
        if not SEMVER_RE.match(ver):
            errors.append(f"versionen[{idx}]: ungueltige SemVer {ver!r}")
        if ver in seen:
            errors.append(f"versionen[{idx}]: doppelte Version {ver!r}")
        seen.add(ver)
        if not DATE_RE.match(str(v.get("datum", ""))):
            errors.append(f"versionen[{ver}]: ungueltiges Datum")
        aend = v.get("aenderungen")
        if not isinstance(aend, list) or not aend:
            errors.append(f"versionen[{ver}]: aenderungen fehlt")
        abbild = v.get("abbild")
        if not isinstance(abbild, dict):
            errors.append(f"versionen[{ver}]: 'abbild' fehlt")
        else:
            if abbild.get("enthaelt_karte_bin") is not False:
                errors.append(f"versionen[{ver}]: enthaelt_karte_bin muss explizit false sein!")
            if not SHA256_RE.match(str(abbild.get("sha256", ""))):
                errors.append(f"versionen[{ver}]: ungueltige abbild.sha256")
            url = str(abbild.get("url", ""))
            if not url.startswith("https://"):
                errors.append(f"versionen[{ver}]: abbild.url muss https:// sein")
            sz = abbild.get("groesse_bytes")
            if not isinstance(sz, int) or sz <= 0 or sz > 64 * 1024 * 1024:
                errors.append(f"versionen[{ver}]: abbild.groesse_bytes ungueltig")
        gpl = v.get("quellen_gpl")
        if not isinstance(gpl, dict) or not SHA256_RE.match(str(gpl.get("sha256", ""))) or not str(gpl.get("url", "")).startswith("https://"):
            errors.append(f"versionen[{ver}]: gueltiger quellen_gpl-Eintrag (url + sha256) erforderlich")


def check_manifest(root: Path, errors: list[str]) -> None:
    obj = load_json(root / "manifest.json", LIMITS["manifest.json"], errors)
    if not obj:
        return
    if obj.get("schema") != 1:
        errors.append("manifest.json: schema != 1")
    gen = obj.get("generation")
    if not isinstance(gen, int) or gen < 1:
        errors.append("manifest.json: generation muss >= 1 sein")
    dateien = obj.get("dateien")
    if not isinstance(dateien, dict):
        errors.append("manifest.json: 'dateien' fehlt")
        return
    required = ["anbieter.json", "reihenfolgen.json", "logos/index.json", "versionen.json"]
    for rel in required:
        if rel not in dateien:
            errors.append(f"manifest.json: Pflichtdatei fehlt im Manifest: {rel}")
    for rel, meta in dateien.items():
        if ".." in rel or rel.startswith("/"):
            errors.append(f"manifest.json: ungueltiger Pfad {rel!r}")
            continue
        p = root / rel
        if not p.is_file():
            errors.append(f"manifest.json: Datei fehlt: {rel}")
            continue
        raw = p.read_bytes()
        sha = hashlib.sha256(raw).hexdigest()
        if not isinstance(meta, dict):
            errors.append(f"manifest.json[{rel}]: Metadaten kein Objekt")
            continue
        if meta.get("sha256") != sha:
            errors.append(f"manifest.json[{rel}]: SHA-256 abweichend (Manifest {meta.get('sha256')}, Ist {sha})")
        if meta.get("groesse_bytes") != len(raw):
            errors.append(f"manifest.json[{rel}]: Groesse abweichend (Manifest {meta.get('groesse_bytes')}, Ist {len(raw)})")


def check_privacy(root: Path, extra_patterns: list[tuple[re.Pattern, str]], errors: list[str]) -> None:
    all_patterns = [*PRIVACY_PATTERNS, *extra_patterns]
    for p in sorted(root.rglob("*")):
        if not p.is_file() or p.is_symlink():
            continue
        rel = p.relative_to(root).as_posix()
        try:
            text = p.read_text(encoding="utf-8", errors="ignore")
        except OSError:
            continue
        for pat, desc in all_patterns:
            if pat.search(text):
                errors.append(f"Datenschutz-/Schluesselpruefung ({rel}): {desc}")


def verify_ed25519(manifest_path: Path, sig_path: Path, pubkey_path: Path, errors: list[str]) -> None:
    try:
        from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PublicKey
    except ImportError as exc:
        errors.append(f"Ed25519-Pruefung erfordert python3-cryptography: {exc}")
        return
    try:
        pub_raw = base64.b64decode(pubkey_path.read_text(encoding="utf-8").strip(), validate=True)
        sig_raw = base64.b64decode(sig_path.read_text(encoding="utf-8").strip(), validate=True)
        if len(pub_raw) != 32:
            errors.append(f"Oeffentlicher Schluessel muss 32 Bytes haben (ist {len(pub_raw)})")
            return
        if len(sig_raw) != 64:
            errors.append(f"Signatur muss 64 Bytes haben (ist {len(sig_raw)})")
            return
        pub = Ed25519PublicKey.from_public_bytes(pub_raw)
        pub.verify(sig_raw, manifest_path.read_bytes())
    except Exception as exc:
        errors.append(f"Ed25519-Signaturpruefung fehlgeschlagen: {exc}")


def main() -> None:
    ap = argparse.ArgumentParser(description="Prueft daten/ auf Format, Quellen, Lizenzen, Pruefsummen und Signatur.")
    ap.add_argument("--root", type=Path, default=Path(__file__).resolve().parent.parent)
    ap.add_argument("--sig", type=Path, help="Pfad zu manifest.json.sig fuer Ed25519-Pruefung")
    ap.add_argument("--pubkey", type=Path, help="Pfad zum oeffentlichen Ed25519-Schluessel (Base64, 32 B)")
    ap.add_argument(
        "--extra-patterns",
        type=Path,
        help="Optionale private Zusatzliste ausserhalb von daten/ (auch via VDR_PRIVACY_PATTERNS)",
    )
    args = ap.parse_args()

    root = args.root.resolve()
    errors: list[str] = []

    order_ids = check_reihenfolgen(root, errors)
    check_anbieter(root, order_ids, errors)
    check_logos(root, errors)
    check_versionen(root, errors)
    check_manifest(root, errors)
    extra_patterns = load_extra_patterns(root, args.extra_patterns, errors)
    check_privacy(root, extra_patterns, errors)

    if args.sig or args.pubkey:
        if not (args.sig and args.pubkey):
            errors.append("Fuer die Signaturpruefung muessen --sig und --pubkey zusammen angegeben werden")
        else:
            verify_ed25519(root / "manifest.json", args.sig, args.pubkey, errors)

    if errors:
        print("FEHLER in daten:", file=sys.stderr)
        for e in errors:
            print(f"  - {e}", file=sys.stderr)
        sys.exit(1)

    manifest = json.loads((root / "manifest.json").read_text(encoding="utf-8"))
    anb = json.loads((root / "anbieter.json").read_text(encoding="utf-8"))
    print(
        f"[pruefe_daten] OK: generation={manifest['generation']} stand={manifest['stand']} "
        f"anbieter={len(anb['anbieter'])} reihenfolgen={len(order_ids)} dateien={len(manifest['dateien'])}"
        + (" ed25519=OK" if args.sig else "")
    )


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Erzeugt bzw. prüft den gemeinsamen Farb- und Schriftsatz (design/signal.json)
sowie Produktmetadaten aus der einzigen Produktquelle (design/produkt.json bzw. produkt.json).

Aufruf:
  python3 -B design/generate.py                          # Designdateien schreiben
  python3 -B design/generate.py --check                  # Abweichungen prüfen
  python3 -B design/generate.py --emit-build <dir>       # Bauzeit-Artefakte (Header, env, quelle.json, version, ldflags)
"""

from __future__ import annotations

import argparse
import json
import shlex
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DESIGN_DIR = Path(__file__).resolve().parent
SPEC_PATH = DESIGN_DIR / "signal.json"
DEFAULT_PRODUKT_PATH = ROOT.parent / "produkt.json" if (ROOT.parent / "produkt.json").is_file() else DESIGN_DIR / "produkt.json"


def load_produkt(path: Path) -> dict:
    raw = json.loads(path.read_text(encoding="utf-8"))
    for key in ("name", "slug", "subtitle", "version", "repo", "daten_dir", "daten_branch"):
        if not isinstance(raw.get(key), str) or not raw[key].strip():
            raise ValueError(f"Pflichtfeld '{key}' fehlt in {path}")
    repo = raw["repo"].strip().strip("/")
    daten_dir = raw["daten_dir"].strip().strip("/")
    branch = raw["daten_branch"].strip()
    major = raw["version"].strip().split(".")[0] or "1"
    raw["repo"] = repo
    raw["repo_url"] = f"https://github.com/{repo}"
    raw["daten_url"] = f"https://raw.githubusercontent.com/{repo}/{branch}/{daten_dir}"
    raw["releases_url"] = f"https://github.com/{repo}/releases"
    raw["name_version"] = f"{raw['name']} {raw['version']}"
    raw["user_agent"] = f"{raw['name']}/{major}"
    return raw


def argb(hex_rgb: str, alpha: str = "FF") -> str:
    h = hex_rgb.lstrip("#").upper()
    if len(h) != 6:
        raise ValueError(f"Ungültige RGB-Farbe: {hex_rgb}")
    return f"{alpha.upper()}{h}"


def render_skinavg_theme(spec: dict, prod: dict, desc_suffix: str = "") -> str:
    c = spec["colors"]
    theme_title = f"{prod['name']} {spec['name']}{desc_suffix}"
    rows = [
        ("Description", theme_title),
        ("clrBackground", argb(c["bg"])),
        ("clrBackgroundOSD", argb(c["bg"], c["bg_osd_alpha"])),
        ("clrPanelCard", argb(c["bg"], c["panel_card_alpha"])),
        ("clrSurface", argb(c["surface"])),
        ("clrSurfaceAlt", argb(c["surface_alt"])),
        ("clrHighlight", argb(c["highlight"])),
        ("clrHighlightTrack", argb(c["highlight_track"])),
        ("clrText", argb(c["text"])),
        ("clrTextActive", argb(c["text_active"])),
        ("clrTextActiveSoft", argb(c["text_active_soft"])),
        ("clrTextSoft", argb(c["text_soft"])),
        ("clrTextMuted", argb(c["text_muted"])),
        ("clrBorder", argb(c["border"])),
        ("clrButtonRed", argb(c["red"])),
        ("clrButtonGreen", argb(c["green"])),
        ("clrButtonYellow", argb(c["yellow"])),
        ("clrButtonBlue", argb(c["blue"])),
        ("clrRecActive", argb(c["rec_active"])),
        ("clrRecText", argb(c["rec_text"])),
        ("clrMessageStatusFg", argb(c["msg_status_fg"])),
        ("clrMessageStatusBg", argb(c["msg_status_bg"])),
        ("clrMessageStatusAccent", argb(c["msg_status_accent"])),
        ("clrMessageInfoFg", argb(c["msg_info_fg"])),
        ("clrMessageInfoBg", argb(c["msg_info_bg"])),
        ("clrMessageInfoAccent", argb(c["msg_info_accent"])),
        ("clrMessageWarningFg", argb(c["msg_warn_fg"])),
        ("clrMessageWarningBg", argb(c["msg_warn_bg"])),
        ("clrMessageWarningAccent", argb(c["msg_warn_accent"])),
        ("clrMessageErrorFg", argb(c["msg_err_fg"])),
        ("clrMessageErrorBg", argb(c["msg_err_bg"])),
        ("clrMessageErrorAccent", argb(c["msg_err_accent"])),
        ("clrProgressSeen", argb(c["progress_seen"])),
        ("clrProgressRest", argb(c["progress_rest"])),
        ("clrProgressCut", argb(c["progress_cut"])),
        ("clrProgressMark", argb(c["progress_mark"])),
        ("clrProgressMarkCurrent", argb(c["progress_mark_current"])),
        ("clrProgressError", argb(c["progress_error"])),
    ]
    return "\n".join(f"{k} = {v}" for k, v in rows) + "\n"


def render_tvguide_theme(spec: dict, prod: dict, desc_suffix: str = "") -> str:
    c = spec["colors"]
    theme_title = f"{prod['name']} {spec['name']}{desc_suffix}"
    rows = [
        ("Description", theme_title),
        ("clrStyle", "00000000"),
        ("clrBackground", argb(c["bg"])),
        ("clrBackgroundOSD", argb(c["bg"], c["bg_osd_alpha"])),
        ("clrGrid1", argb(c["surface_alt"])),
        ("clrGrid1Blending", argb(c["surface_alt"])),
        ("clrGrid2", argb(c["surface"])),
        ("clrGrid2Blending", argb(c["surface"])),
        ("clrHighlight", argb(c["highlight"])),
        ("clrHighlightBlending", argb(c["highlight"])),
        ("clrGridFontBack", "00000000"),
        ("clrGridActiveFontBack", argb(c["highlight"])),
        ("clrFont", argb(c["text"])),
        ("clrFontActive", argb(c["text_active"])),
        ("clrFontHeader", argb(c["text_soft"])),
        ("clrFontButtons", argb(c["text_muted"])),
        ("clrHeader", "00000000"),
        ("clrHeaderBlending", "00000000"),
        ("clrBorder", argb(c["border"])),
        ("clrStatusHeader", "00000000"),
        ("clrStatusHeaderBlending", "00000000"),
        ("clrTimeline1", argb(c["text_soft"])),
        ("clrTimeline1Blending", argb(c["bg"])),
        ("clrTimeline2", argb(c["text_soft"])),
        ("clrTimeline2Blending", argb(c["bg"])),
        ("clrTimeBase", argb(c["highlight"])),
        ("clrTabInactive", argb(c["surface"])),
        ("clrButtonRed", argb(c["red"])),
        ("clrButtonRedBorder", "00000000"),
        ("clrButtonGreen", argb(c["green"])),
        ("clrButtonGreenBorder", "00000000"),
        ("clrButtonYellow", argb(c["yellow"])),
        ("clrButtonYellowBorder", "00000000"),
        ("clrButtonBlue", argb(c["blue"])),
        ("clrButtonBlueBorder", "00000000"),
        ("clrButtonBlend", "00000000"),
        ("clrRecMenuBackground", argb(c["bg"], c["bg_osd_alpha"])),
        ("clrRecMenuTimerConflictBackground", argb(c["surface"])),
        ("clrRecMenuTimerConflictBar", argb(c["surface_alt"])),
        ("clrRecMenuTimerConflictOverlap", argb(c["red"])),
        ("clrRecMenuDayActive", argb(c["green"])),
        ("clrRecMenuDayInactive", argb(c["red"])),
        ("clrRecMenuDayHighlight", "44FFFFFF"),
        ("clrRecMenuTextBack", argb(c["bg"])),
        ("clrRecMenuTextActiveBack", argb(c["highlight"])),
        ("clrRecMenuKeyboardBack", argb(c["bg"])),
        ("clrRecMenuKeyboardBorder", argb(c["text"])),
        ("clrRecMenuKeyboardHigh", argb(c["red"], "40")),
        ("clrButtonRedKeyboard", argb(c["red"])),
        ("clrButtonGreenKeyboard", argb(c["green"])),
        ("clrButtonYellowKeyboard", argb(c["yellow"])),
        ("clrRecMenuTimelineTimer", argb(c["bg"], c["bg_osd_alpha"])),
        ("clrRecMenuTimelineBack", argb(c["surface"])),
        ("clrRecMenuTimelineActive", argb(c["surface_alt"])),
        ("clrRecMenuTimelineConflict", argb(c["red"], "30")),
        ("clrRecMenuTimelineConflictOverlap", argb(c["red"], "90")),
    ]
    return "\n".join(f"{k} = {v}" for k, v in rows) + "\n"


def render_web_theme_css(spec: dict) -> str:
    f_sans = spec["fonts"]["sans"]
    f_mono = spec["fonts"]["mono"]
    c = spec["colors"]
    return f"""/* Automatisch erzeugt aus design/signal.json – nicht manuell bearbeiten */
@font-face {{
  font-family: '{f_sans["family"]}';
  src: url('/fonts/{f_sans["regular_file"]}') format('truetype');
  font-weight: 400;
  font-style: normal;
  font-display: swap;
}}
@font-face {{
  font-family: '{f_sans["family"]}';
  src: url('/fonts/{f_sans["heavy_file"]}') format('truetype');
  font-weight: 700 900;
  font-style: normal;
  font-display: swap;
}}
@font-face {{
  font-family: '{f_mono["family"]}';
  src: url('/fonts/{f_mono["bold_file"]}') format('truetype');
  font-weight: 700;
  font-style: normal;
  font-display: swap;
}}

:root {{
  --font-sans: {f_sans["css_stack"]};
  --font-mono: {f_mono["css_stack"]};
  --bg: {c["bg"]};
  --surface: {c["surface"]};
  --surface-alt: {c["surface_alt"]};
  --highlight: {c["highlight"]};
  --highlight-track: {c["highlight_track"]};
  --text: {c["text"]};
  --text-active: {c["text_active"]};
  --text-active-soft: {c["text_active_soft"]};
  --text-soft: {c["text_soft"]};
  --text-muted: {c["text_muted"]};
  --border: {c["border"]};
  --red: {c["red"]};
  --green: {c["green"]};
  --yellow: {c["yellow"]};
  --blue: {c["blue"]};
  --msg-status-bg: {c["msg_status_bg"]};
  --msg-err-bg: {c["msg_err_bg"]};
  --msg-ok-bg: {c["msg_info_bg"]};
  --msg-warn-bg: {c["msg_warn_bg"]};
}}
"""


def render_migrate_go(spec: dict) -> str:
    f_sans = spec["fonts"]["sans"]
    f_mono = spec["fonts"]["mono"]
    return f"""// Code generated from design/signal.json by design/generate.py; DO NOT EDIT.
package main

const (
\tdesignOSDSkin     = {json.dumps(spec["skin"])}
\tdesignOSDTheme    = {json.dumps(spec["theme"])}
\tdesignFontOsd     = {json.dumps(f_sans["vdr_osd"])}
\tdesignFontOsdSize = {json.dumps(str(f_sans["vdr_osd_size"]))}
\tdesignFontSml     = {json.dumps(f_sans["vdr_sml"])}
\tdesignFontSmlSize = {json.dumps(str(f_sans["vdr_sml_size"]))}
\tdesignFontFix     = {json.dumps(f_mono["vdr_fix"])}
\tdesignFontFixSize = {json.dumps(str(f_mono["vdr_fix_size"]))}
)
"""


def c_escape(s: str) -> str:
    return json.dumps(s, ensure_ascii=False)


def emit_build_artifacts(prod: dict, spec: dict, out_dir: Path) -> None:
    out_dir.mkdir(parents=True, exist_ok=True)
    hdr = f"""/* Automatisch erzeugt aus produkt.json – nicht manuell bearbeiten */
#ifndef PRODUKT_GEN_H
#define PRODUKT_GEN_H
#define PRODUKT_NAME         {c_escape(prod["name"])}
#define PRODUKT_SLUG         {c_escape(prod["slug"])}
#define PRODUKT_SUBTITLE     {c_escape(prod["subtitle"])}
#define PRODUKT_VERSION      {c_escape(prod["version"])}
#define PRODUKT_NAME_VERSION {c_escape(prod["name_version"])}
#define PRODUKT_REPO         {c_escape(prod["repo"])}
#define PRODUKT_REPO_URL     {c_escape(prod["repo_url"])}
#define PRODUKT_DATEN_URL    {c_escape(prod["daten_url"])}
#define PRODUKT_RELEASES_URL {c_escape(prod["releases_url"])}
#define PRODUKT_USER_AGENT   {c_escape(prod["user_agent"])}
#define PRODUKT_THEME_TITLE  {c_escape(prod["name"] + " " + spec["name"])}
#endif
"""
    (out_dir / "produkt_gen.h").write_text(hdr, encoding="utf-8")

    env_lines = [
        "# Automatisch erzeugt aus produkt.json – nicht manuell bearbeiten",
        f"PRODUKT_NAME={shlex.quote(prod['name'])}",
        f"PRODUKT_SLUG={shlex.quote(prod['slug'])}",
        f"PRODUKT_SUBTITLE={shlex.quote(prod['subtitle'])}",
        f"PRODUKT_VERSION={shlex.quote(prod['version'])}",
        f"PRODUKT_NAME_VERSION={shlex.quote(prod['name_version'])}",
        f"PRODUKT_REPO={shlex.quote(prod['repo'])}",
        f"PRODUKT_REPO_URL={shlex.quote(prod['repo_url'])}",
        f"PRODUKT_DATEN_DIR={shlex.quote(prod['daten_dir'])}",
        f"PRODUKT_DATEN_BRANCH={shlex.quote(prod['daten_branch'])}",
        f"PRODUKT_DATEN_URL={shlex.quote(prod['daten_url'])}",
        f"PRODUKT_RELEASES_URL={shlex.quote(prod['releases_url'])}",
        f"PRODUKT_USER_AGENT={shlex.quote(prod['user_agent'])}",
    ]
    (out_dir / "produkt.env").write_text("\n".join(env_lines) + "\n", encoding="utf-8")

    quelle = {
        "schema": 1,
        "url": prod["daten_url"],
        "releases_url": prod["releases_url"],
        "min_intervall_sekunden": 86400,
    }
    (out_dir / "quelle.json").write_text(json.dumps(quelle, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    (out_dir / "version").write_text(prod["version"] + "\n", encoding="utf-8")
    (out_dir / "produkt.json").write_text(json.dumps(prod, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")

    # Go ldflags for any package (avgphone or usb-installer)
    pkg_base = "vdrsystem.local/avgphone/produkt"
    ld_pairs = [
        ("Name", prod["name"]),
        ("Slug", prod["slug"]),
        ("Subtitle", prod["subtitle"]),
        ("Version", prod["version"]),
        ("Repo", prod["repo"]),
        ("DatenDir", prod["daten_dir"]),
        ("DatenBranch", prod["daten_branch"]),
    ]
    ldflags = " ".join(f"-X '{pkg_base}.{k}={v}'" for k, v in ld_pairs)
    (out_dir / "go_ldflags.txt").write_text(ldflags + "\n", encoding="utf-8")

    # Theme files in build dir (avoids committing product name into generated theme files if desired)
    (out_dir / "avg-reelbox.theme").write_text(render_skinavg_theme(spec, prod), encoding="utf-8")
    (out_dir / "avg-default.theme").write_text(render_skinavg_theme(spec, prod, " (Standard)"), encoding="utf-8")
    (out_dir / "tvguide-reelbox.theme").write_text(render_tvguide_theme(spec, prod), encoding="utf-8")
    (out_dir / "tvguide-default.theme").write_text(render_tvguide_theme(spec, prod, " (Standard)"), encoding="utf-8")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--check", action="store_true", help="Nur prüfen, nichts schreiben")
    ap.add_argument("--produkt", type=Path, default=DEFAULT_PRODUKT_PATH, help="Pfad zu produkt.json")
    ap.add_argument("--emit-build", type=Path, help="Bauzeit-Artefakte in dieses Verzeichnis erzeugen")
    args = ap.parse_args()

    spec = json.loads(SPEC_PATH.read_text(encoding="utf-8"))
    prod = load_produkt(args.produkt)

    if args.emit_build:
        emit_build_artifacts(prod, spec, args.emit_build)
        return

    skin_theme = render_skinavg_theme(spec, prod)
    skin_default = render_skinavg_theme(spec, prod, " (Standard)")
    tvg_theme = render_tvguide_theme(spec, prod)
    tvg_default = render_tvguide_theme(spec, prod, " (Standard)")
    web_css = render_web_theme_css(spec)
    mig_go = render_migrate_go(spec)

    targets: list[tuple[Path, str]] = [
        (ROOT / "plugins/skinavg/themes/avg-reelbox.theme", skin_theme),
        (ROOT / "plugins/skinavg/themes/avg-default.theme", skin_default),
        (ROOT / "design/out/tvguide-reelbox.theme", tvg_theme),
        (ROOT / "design/out/tvguide-default.theme", tvg_default),
        (ROOT / "avgphone/server/web/theme.css", web_css),
        (ROOT / "migrate/design_gen.go", mig_go),
    ]

    mismatches: list[str] = []
    for path, content in targets:
        if args.check:
            cur = path.read_text(encoding="utf-8") if path.is_file() else None
            if cur != content:
                mismatches.append(path.relative_to(ROOT).as_posix())
        else:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(content, encoding="utf-8")

    if args.check:
        if mismatches:
            sys.stderr.write(
                "FEHLER: Farb-/Schriftsatz weicht von design/signal.json + produkt.json ab:\n  "
                + "\n  ".join(mismatches)
                + "\nBitte ausführen: python3 -B design/generate.py\n"
            )
            raise SystemExit(1)
        print("[design] Farb-, Schriftsatz und Produktquelle konsistent.")
    else:
        print(f"[design] {len(targets)} Dateien aus signal.json + produkt.json erzeugt.")


if __name__ == "__main__":
    main()

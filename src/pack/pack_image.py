#!/usr/bin/env python3
"""Eigenstaendiger, deterministischer Packer fuer oeffentliche Systemabbilder
(<slug>-<version>-public.zst) und das USB-Live-/Installationsabbild (USBINST.ZST).

Loest alle ELF-DT_NEEDED-Bibliotheken automatisch aus dem Debian-12-System auf,
erzeugt BusyBox-Applets und /etc/checks, prueft strikt auf Abwesenheit von
karte.bin, rtl_nic, SSH, Privatschluesseln und verbotenen Werkzeugen (R1-R3 im
Festplattenabbild) und komprimiert deterministisch mit zstd -19.
"""
from __future__ import annotations

import argparse
import base64
import hashlib
import os
import re
import shutil
import stat
import subprocess
import sys
from pathlib import Path

REQUIRED_PLUGINS = [
    "libvdr-reelbox.so.14",
    "libvdr-mcli.so.14",
    "libvdr-skinavg.so.14",
    "libvdr-tvguide.so.14",
    "libvdr-avgweb.so.14",
    "libvdr-avgsetup.so.14",
    "libvdr-epgsearch.so.14",
    "libvdr-osdteletext.so.14",
    "libvdr-femon.so.14",
    "libvdr-streamdev-server.so.14",
]

BUSYBOX_BIN_APPLETS = [
    "sh", "ash", "cat", "chmod", "chown", "cp", "cut", "date", "dd", "df",
    "dmesg", "echo", "env", "false", "grep", "egrep", "fgrep", "gzip", "gunzip",
    "head", "hostname", "kill", "ln", "ls", "mkdir", "mknod", "mktemp", "mount",
    "mv", "nc", "pidof", "ping", "ps", "pwd", "readlink", "rm", "rmdir", "sed",
    "seq", "sleep", "sort", "stat", "sync", "tail", "tar", "tee", "test", "[",
    "timeout", "touch", "tr", "true", "umount", "uname", "uniq", "usleep", "wc",
    "which", "xargs", "zcat", "awk", "basename", "dirname", "expr", "find",
    "ionice", "logger", "nice", "nohup", "printf", "renice", "setsid", "sha256sum",
    "cmp", "cpio", "wc",
]

BUSYBOX_SBIN_APPLETS = [
    "halt", "hwclock", "ifconfig", "init", "insmod", "ip", "klogd", "logread",
    "lsmod", "modprobe", "poweroff", "reboot", "rmmod", "route", "syslogd",
    "udhcpc",
]

FORBIDDEN_PUBLIC_PATHS = (
    "fw/karte.bin",
    "fw/karte-diag.bin",
    "lib/firmware/rtl_nic",
    "etc/operator.pub",
    "usr/sbin/sshd",
    "usr/bin/ssh-keygen",
    "usr/bin/sshd-sync",
    "etc/sshd_config.tpl",
    "usr/bin/avg-switch-378",
)

FORBIDDEN_DISK_INIT_FILES = (
    "usr/bin/avg-disk-init",
    "usr/bin/avg-disk-probe",
    "usr/sbin/mke2fs",
    "usr/sbin/mkfs.fat",
    "usr/sbin/sfdisk",
    "sbin/mke2fs",
    "sbin/mkfs.fat",
    "sbin/sfdisk",
    "etc/mke2fs.conf",
)

PRIVATE_KEY_MARKERS = [
    b"BEGIN " + b"OPENSSH PRIVATE KEY",
    b"BEGIN " + b"RSA PRIVATE KEY",
    b"BEGIN " + b"EC PRIVATE KEY",
    b"BEGIN " + b"PRIVATE KEY",
]

PUBLIC_FORBIDDEN_REGEX = [
    (re.compile(rb"/(?:home|Users|srv)/[A-Za-z0-9._-]+/"), "Lokaler Benutzer-/Serverpfad"),
    (re.compile(rb"\b(?:[0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}\b"), "MAC-Adresse"),
    (re.compile(rb"reelbox-daten"), "Alter Name reelbox-daten"),
]

MAX_PUBLIC_IMAGE_BYTES = 39 * 1024 * 1024


def is_elf(path: Path) -> bool:
    try:
        with path.open("rb") as f:
            return f.read(4) == b"\x7fELF"
    except OSError:
        return False


def elf_needed(path: Path) -> list[str]:
    out = subprocess.check_output(["readelf", "-d", str(path)], text=True, stderr=subprocess.DEVNULL)
    needed: list[str] = []
    for ln in out.splitlines():
        m = re.search(r"\(NEEDED\)\s+Shared library:\s+\[([^\]]+)\]", ln)
        if m:
            needed.append(m.group(1))
    return needed


def elf_interp(path: Path) -> str | None:
    out = subprocess.check_output(["readelf", "-l", str(path)], text=True, stderr=subprocess.DEVNULL)
    for ln in out.splitlines():
        m = re.search(r"Requesting program interpreter:\s+([^\]]+)\]", ln)
        if m:
            return m.group(1).strip()
    return None


def find_lib(name: str, search_dirs: list[Path]) -> Path | None:
    for d in search_dirs:
        p = d / name
        if p.exists():
            return p
    return None


def resolve_libs(stage: Path, search_dirs: list[Path]) -> None:
    dst_lib = stage / "lib" / "x86_64-linux-gnu"
    dst_lib.mkdir(parents=True, exist_ok=True)
    lib64 = stage / "lib64"
    lib64.mkdir(parents=True, exist_ok=True)

    ld_src = find_lib("ld-linux-x86-64.so.2", [Path("/lib64"), *search_dirs])
    if ld_src is None:
        raise SystemExit("FEHLER: ld-linux-x86-64.so.2 nicht gefunden")
    ld_dst = lib64 / "ld-linux-x86-64.so.2"
    if not ld_dst.exists():
        shutil.copy2(ld_src.resolve(), ld_dst)
        os.chmod(ld_dst, 0o755)

    queue: list[Path] = []
    seen: set[Path] = set()
    for p in sorted(stage.rglob("*")):
        if p.is_file() and not p.is_symlink() and not p.name.endswith(".ko") and is_elf(p):
            queue.append(p)
            seen.add(p)

    # Also ensure NSS libraries needed by glibc DNS/files resolution are present
    extra_nss = ["libnss_files.so.2", "libnss_dns.so.2", "libresolv.so.2"]
    for lib_name in extra_nss:
        src = find_lib(lib_name, search_dirs)
        if src is not None:
            real = src.resolve()
            dst = dst_lib / lib_name
            if not dst.exists() and not dst.is_symlink():
                real_dst = dst_lib / real.name
                if not real_dst.exists():
                    shutil.copy2(real, real_dst)
                    os.chmod(real_dst, 0o644)
                    if is_elf(real_dst) and real_dst not in seen:
                        queue.append(real_dst)
                        seen.add(real_dst)
                if real.name != lib_name:
                    os.symlink(real.name, dst)

    missing: list[tuple[str, str]] = []
    idx = 0
    while idx < len(queue):
        cur = queue[idx]
        idx += 1
        rel = cur.relative_to(stage).as_posix()
        interp = elf_interp(cur)
        if interp and not (stage / interp.lstrip("/")).exists():
            missing.append((rel, interp))
        for needed in elf_needed(cur):
            if needed == "ld-linux-x86-64.so.2":
                continue
            dst = dst_lib / needed
            if not dst.exists() and not dst.is_symlink():
                src = find_lib(needed, search_dirs)
                if src is None:
                    missing.append((rel, needed))
                    continue
                if src.is_symlink():
                    real = src.resolve()
                    real_dst = dst_lib / real.name
                    if not real_dst.exists():
                        shutil.copy2(real, real_dst)
                        os.chmod(real_dst, 0o644)
                        if is_elf(real_dst) and real_dst not in seen:
                            queue.append(real_dst)
                            seen.add(real_dst)
                    os.symlink(real.name, dst)
                else:
                    shutil.copy2(src, dst)
                    os.chmod(dst, 0o644)
                    if is_elf(dst) and dst not in seen:
                        queue.append(dst)
                        seen.add(dst)

    if missing:
        lines = [f"  {b} -> {lib}" for b, lib in sorted(set(missing))]
        raise SystemExit("FEHLER: Fehlende Bibliotheken:\n" + "\n".join(lines))


def install_busybox_links(stage: Path) -> None:
    bin_dir = stage / "bin"
    sbin_dir = stage / "sbin"
    bin_dir.mkdir(parents=True, exist_ok=True)
    sbin_dir.mkdir(parents=True, exist_ok=True)
    for app in sorted(set(BUSYBOX_BIN_APPLETS)):
        p = bin_dir / app
        if not p.exists() and not p.is_symlink():
            os.symlink("/usr/bin/busybox", p)
    for app in sorted(set(BUSYBOX_SBIN_APPLETS)):
        p = sbin_dir / app
        if not p.exists() and not p.is_symlink():
            os.symlink("/usr/bin/busybox", p)


def write_checks(stage: Path) -> int:
    rows: list[str] = []
    for p in sorted(stage.rglob("*")):
        if p.is_file() and not p.is_symlink():
            rel = "/" + p.relative_to(stage).as_posix()
            if rel == "/etc/checks":
                continue
            digest = hashlib.sha256(p.read_bytes()).hexdigest()
            rows.append(f"{digest}  {rel}\n")
    chk = stage / "etc" / "checks"
    chk.write_text("".join(rows), encoding="utf-8")
    os.chmod(chk, 0o644)
    return len(rows)


def build_cpio_newc(stage: Path) -> bytes:
    """Deterministic POSIX SVR4 newc CPIO archive (mtime=0, uid=0, gid=0, sorted paths)."""
    out = bytearray()
    ino = 1

    def pad4(buf: bytearray) -> None:
        rem = len(buf) & 3
        if rem:
            buf.extend(b"\x00" * (4 - rem))

    def add_entry(name: str, mode: int, data: bytes, nlink: int = 1) -> None:
        nonlocal ino
        name_b = name.encode("utf-8") + b"\x00"
        hdr = (
            f"070701"
            f"{ino:08x}{mode:08x}{0:08x}{0:08x}{nlink:08x}{0:08x}"
            f"{len(data):08x}{0:08x}{0:08x}{0:08x}{0:08x}{len(name_b):08x}{0:08x}"
        ).encode("ascii")
        out.extend(hdr)
        out.extend(name_b)
        pad4(out)
        if data:
            out.extend(data)
            pad4(out)
        ino += 1

    entries: list[Path] = sorted(stage.rglob("*"), key=lambda p: p.relative_to(stage).as_posix())
    for p in entries:
        rel = p.relative_to(stage).as_posix()
        st = p.lstat()
        if stat.S_ISDIR(st.st_mode):
            add_entry(rel, stat.S_IFDIR | (stat.S_IMODE(st.st_mode) & 0o7777), b"", nlink=2)
        elif stat.S_ISLNK(st.st_mode):
            target = os.readlink(p).encode("utf-8")
            add_entry(rel, stat.S_IFLNK | 0o777, target)
        elif stat.S_ISREG(st.st_mode):
            add_entry(rel, stat.S_IFREG | (stat.S_IMODE(st.st_mode) & 0o7777), p.read_bytes())

    add_entry("TRAILER!!!", 0, b"", nlink=1)
    # Pad to 512-byte boundary
    rem512 = len(out) % 512
    if rem512:
        out.extend(b"\x00" * (512 - rem512))
    return bytes(out)


def verify_stage(stage: Path, kind: str) -> None:
    errors: list[str] = []
    for plug in REQUIRED_PLUGINS:
        if not (stage / "usr/lib/vdr" / plug).is_file():
            errors.append(f"Plugin fehlt: usr/lib/vdr/{plug}")

    for fp in FORBIDDEN_PUBLIC_PATHS:
        if (stage / fp).exists() or (stage / fp).is_symlink():
            errors.append(f"Verbotene Datei im Abbild: {fp}")

    if kind == "public":
        for fp in FORBIDDEN_DISK_INIT_FILES:
            if (stage / fp).exists() or (stage / fp).is_symlink():
                errors.append(f"R1-R3-Verstoss: Platteneinrichtungswerkzeug im oeffentlichen Festplattenabbild: {fp}")

    pk_file = stage / "etc/vdr-daten/pubkey.ed25519"
    if not pk_file.is_file():
        errors.append("etc/vdr-daten/pubkey.ed25519 fehlt")
    else:
        pk_text = pk_file.read_text(encoding="utf-8").strip()
        try:
            if len(base64.b64decode(pk_text, validate=True)) != 32:
                errors.append("etc/vdr-daten/pubkey.ed25519 muss 32 Byte lang sein")
        except Exception as exc:
            errors.append(f"etc/vdr-daten/pubkey.ed25519 ungueltiges Base64: {exc}")

    # BusyBox shell syntax check on all shell scripts
    bb = stage / "usr/bin/busybox"
    for p in sorted(stage.rglob("*")):
        if not p.is_file() or p.is_symlink():
            continue
        rel = p.relative_to(stage).as_posix()
        if "ssh" in p.name.lower():
            errors.append(f"SSH-Datei im oeffentlichen Abbild: {rel}")
        if p.stat().st_size <= 256 * 1024 and not rel.startswith(("lib/", "usr/lib/", "modules/", "usr/share/fonts/")):
            data = p.read_bytes()
            if data.startswith(b"#!/bin/sh"):
                r = subprocess.run([str(bb), "sh", "-n", str(p)], capture_output=True, text=True)
                if r.returncode != 0:
                    errors.append(f"Shell-Syntaxfehler in {rel}: {r.stderr.strip()}")
            for mk in PRIVATE_KEY_MARKERS:
                if mk in data:
                    errors.append(f"Privater Schluessel in {rel}")
            for pat, desc in PUBLIC_FORBIDDEN_REGEX:
                if pat.search(data):
                    errors.append(f"{desc} in {rel}")

    if errors:
        raise SystemExit("FEHLER bei Abbildpruefung:\n  " + "\n  ".join(errors))


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--stage", required=True, type=Path)
    ap.add_argument("--kind", choices=["public", "usb"], required=True)
    ap.add_argument("--output", required=True, type=Path)
    ap.add_argument("--report", type=Path)
    args = ap.parse_args()

    stage = args.stage.resolve()
    install_busybox_links(stage)
    resolve_libs(
        stage,
        [
            stage / "lib/x86_64-linux-gnu",
            Path("/lib/x86_64-linux-gnu"),
            Path("/usr/lib/x86_64-linux-gnu"),
        ],
    )
    verify_stage(stage, args.kind)
    n_checks = write_checks(stage)
    cpio_raw = build_cpio_newc(stage)

    zst_raw = subprocess.check_output(["zstd", "-19", "-q", "-T4"], input=cpio_raw)
    dc = subprocess.check_output(["zstd", "-dc", "-q"], input=zst_raw)
    if dc != cpio_raw:
        raise SystemExit("FEHLER: Zstandard-Ruecklesepruefung fehlgeschlagen")

    if args.kind == "public" and len(zst_raw) > MAX_PUBLIC_IMAGE_BYTES:
        raise SystemExit(
            f"FEHLER: {args.output.name} ueberschreitet {MAX_PUBLIC_IMAGE_BYTES} B ({len(zst_raw)} B)"
        )

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(zst_raw)
    digest = hashlib.sha256(zst_raw).hexdigest()
    (args.output.parent / f"{args.output.name}.sha256").write_text(
        f"{digest}  {args.output.name}\n", encoding="utf-8"
    )
    rep = (
        f"=== Abbild ({args.kind}: {args.output.name}) ===\n"
        f"SHA-256 : {digest}\n"
        f"Zstd-19 : {len(zst_raw):>10d} B ({len(zst_raw) / (1024*1024):.2f} MiB)\n"
        f"CPIO    : {len(cpio_raw):>10d} B ({len(cpio_raw) / (1024*1024):.2f} MiB)\n"
        f"Checks  : {n_checks} Dateien\n"
    )
    if args.report:
        args.report.write_text(rep, encoding="utf-8")
    sys.stdout.write(rep)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Erzeugt ein bootfaehiges, rohes MBR-USB-Stick-Abbild (<slug>-<version>-usb.img)
fuer die ReelBox Avantgarde II (BIOS: Kontron KT690/mITX und 986LCD-M/mITX).

Schreibbar unter Windows (Rufus/Etcher), macOS (Etcher/dd) und Linux (dd).
Benoetigt KEINE Root-Rechte und KEINE Loop-Mounts (nutzt mkfs.fat, mtools, syslinux).
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import struct
import subprocess
import tempfile
from pathlib import Path

SECTOR_SIZE = 512
PART_START_LBA = 2048  # 1 MiB alignment


def write_mbr(img_path: Path, mbr_bin: Path, total_sectors: int, part_sectors: int) -> None:
    code = mbr_bin.read_bytes()
    if len(code) < 440:
        raise SystemExit(f"FEHLER: {mbr_bin} zu kurz ({len(code)} B)")
    mbr = bytearray(512)
    mbr[:440] = code[:440]
    # Disk signature (deterministic)
    mbr[440:444] = b"\x54\x56\x44\x52"
    # Partition 1 entry at offset 446: bootable (0x80), FAT32 LBA (0x0C)
    entry = struct.pack(
        "<B3sB3sII",
        0x80,              # bootable
        b"\xFE\xFF\xFF",   # CHS start (LBA)
        0x0C,              # W95 FAT32 (LBA)
        b"\xFE\xFF\xFF",   # CHS end (LBA)
        PART_START_LBA,
        part_sectors,
    )
    mbr[446:462] = entry
    mbr[510:512] = b"\x55\xAA"
    with img_path.open("r+b") as f:
        f.seek(0)
        f.write(mbr)


def sha256_file(p: Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as f:
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--produkt", required=True, type=Path)
    ap.add_argument("--linux", required=True, type=Path)
    ap.add_argument("--usb-initrd", required=True, type=Path)
    ap.add_argument("--system-image", required=True, type=Path)
    ap.add_argument("--mbr-bin", type=Path, default=Path("/usr/lib/SYSLINUX/mbr.bin"))
    ap.add_argument("--output", required=True, type=Path)
    ap.add_argument("--extra-append", default="", help="Optionale Bootparameter (z.B. console=ttyS0)")
    args = ap.parse_args()

    prod = json.loads(args.produkt.read_text(encoding="utf-8"))
    prod_name = prod["name"]
    prod_ver = prod["version"]

    mbr_bin = args.mbr_bin
    if not mbr_bin.is_file():
        for cand in (
            Path("/usr/lib/syslinux/mbr/mbr.bin"),
            Path("/usr/share/syslinux/mbr.bin"),
            Path("/usr/lib/SYSLINUX/mbr.bin"),
        ):
            if cand.is_file():
                mbr_bin = cand
                break
    if not mbr_bin.is_file():
        raise SystemExit("FEHLER: SYSLINUX mbr.bin nicht gefunden (Paket syslinux-common installieren)")

    linux_sz = args.linux.stat().st_size
    usb_sz = args.usb_initrd.stat().st_size
    sys_sz = args.system_image.stat().st_size
    # Size partition cleanly: payload + 48 MiB margin (minimum 128 MiB so FAT32 is valid & roomy for test backups)
    payload_mb = (linux_sz + usb_sz + sys_sz) // (1024 * 1024) + 1
    part_mb = max(128, payload_mb + 48)
    part_sectors = (part_mb * 1024 * 1024) // SECTOR_SIZE
    total_sectors = PART_START_LBA + part_sectors

    linux_sha = sha256_file(args.linux)
    sys_sha = sha256_file(args.system_image)

    extra = (" " + args.extra_append.strip()) if args.extra_append.strip() else ""
    sub_ascii = (
        prod["subtitle"]
        .replace("ä", "ae").replace("ö", "oe").replace("ü", "ue").replace("ß", "ss")
        .replace("Ä", "Ae").replace("Ö", "Oe").replace("Ü", "Ue")
    )
    syslinux_cfg = (
        f"SERIAL 0 115200\n"
        f"CONSOLE 1\n"
        f"DEFAULT menu\n"
        f"ONTIMEOUT menu\n"
        f"PROMPT 1\n"
        f"TIMEOUT 30\n"
        f"SAY {prod_name} {prod_ver} ({sub_ascii}) - USB-Start\n"
        f"SAY 1) menu (Vorgabe): Ausprobieren oder installieren (Platte unveraendert)\n"
        f"SAY 2) live: Direkt vom USB-Stick ausprobieren\n"
        f"LABEL menu\n"
        f" KERNEL LINUX\n"
        f" APPEND initrd=USBINST.ZST rdinit=/init-usb vdr.usb_mode=menu console=tty0 vga=normal loglevel=3 nomodeset pcie_aspm=off consoleblank=0 panic=15{extra}\n"
        f"LABEL live\n"
        f" KERNEL LINUX\n"
        f" APPEND initrd=USBINST.ZST rdinit=/init-usb vdr.usb_mode=live console=tty0 vga=normal loglevel=3 nomodeset pcie_aspm=off consoleblank=0 panic=15{extra}\n"
    )

    with tempfile.TemporaryDirectory(prefix="mkusb-") as td_str:
        td = Path(td_str)
        part_img = td / "part1.fat"
        with part_img.open("wb") as f:
            f.truncate(part_sectors * SECTOR_SIZE)

        subprocess.run(
            ["mkfs.fat", "-F", "32", "-n", "VDR_USB", "-i", "20261228", str(part_img)],
            check=True,
            stdout=subprocess.DEVNULL,
        )
        subprocess.run(["syslinux", "-i", str(part_img)], check=True)

        cfg_file = td / "SYSLINUX.CFG"
        cfg_file.write_text(syslinux_cfg, encoding="utf-8")
        linux_sha_f = td / "LINUX.SHA"
        linux_sha_f.write_text(f"{linux_sha}  LINUX\n", encoding="utf-8")
        sys_sha_f = td / "SYSTEM.SHA"
        sys_sha_f.write_text(f"{sys_sha}  SYSTEM.ZST\n", encoding="utf-8")
        readme_usb = td / "LIESMICH.TXT"
        readme_usb.write_text(
            f"{prod_name} {prod_ver} - {prod['subtitle']}\n"
            f"Dieser USB-Stick startet {prod_name} zum Ausprobieren oder zur Installation.\n"
            f"Ihre interne Festplatte wird beim Start NICHT veraendert.\n"
            f"Optional: Falls Ihre HD-Karten-Firmware (linux.bin) nicht auf der Box liegt,\n"
            f"koennen Sie sie als linux.bin in dieses Verzeichnis kopieren.\n",
            encoding="utf-8",
        )

        env = dict(os.environ, MTOOLS_SKIP_CHECK="1")
        for src, dst in [
            (cfg_file, "::SYSLINUX.CFG"),
            (args.linux, "::LINUX"),
            (linux_sha_f, "::LINUX.SHA"),
            (args.usb_initrd, "::USBINST.ZST"),
            (args.system_image, "::SYSTEM.ZST"),
            (sys_sha_f, "::SYSTEM.SHA"),
            (readme_usb, "::LIESMICH.TXT"),
        ]:
            subprocess.run(["mcopy", "-o", "-i", str(part_img), str(src), dst], check=True, env=env)
        subprocess.run(["mmd", "-i", str(part_img), "::BACKUP"], check=True, env=env)

        args.output.parent.mkdir(parents=True, exist_ok=True)
        with args.output.open("wb") as out_f:
            out_f.truncate(total_sectors * SECTOR_SIZE)
            out_f.seek(PART_START_LBA * SECTOR_SIZE)
            with part_img.open("rb") as pf:
                shutil.copyfileobj(pf, out_f, 1024 * 1024)

        write_mbr(args.output, mbr_bin, total_sectors, part_sectors)

    out_sha = sha256_file(args.output)
    (args.output.parent / f"{args.output.name}.sha256").write_text(
        f"{out_sha}  {args.output.name}\n", encoding="utf-8"
    )
    print(
        f"[mkusb] OK: {args.output.name} ({args.output.stat().st_size / (1024*1024):.2f} MiB, "
        f"FAT32 {part_mb} MiB, sha256={out_sha})"
    )


if __name__ == "__main__":
    main()

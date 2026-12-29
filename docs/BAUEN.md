# TheoVDR selbst bauen (Debian 12)

TheoVDR lässt sich auf jedem gewöhnlichen **Debian 12 (bookworm, amd64)** ohne spezielle Hilfsskripte oder Zusatzlaufwerke vollständig aus den Quellen bauen.

## 1. Pakete installieren (Debian 12)

Stellen Sie sicher, dass `deb-src` in `/etc/apt/sources.list` bzw. `/etc/apt/sources.list.d/debian.sources` aktiviert ist (für das minimale LGPL-`ffmpeg` `reel-media`):

```bash
sudo apt-get update
sudo apt-get install -y \
  build-essential pkg-config gettext patch python3 dpkg-dev \
  golang-go libfreetype-dev libfontconfig-dev libjpeg-dev libpng-dev \
  libxml2-dev libcap-dev zlib1g-dev zstd xz-utils cpio nasm \
  busybox util-linux fdisk ethtool e2fsprogs dosfstools \
  syslinux syslinux-common mtools ca-certificates \
  fonts-lato fonts-dejavu-core locales linux-image-amd64
```

## 2. Bau starten

```bash
./build.sh deps   # Prüft alle Werkzeuge und Bibliotheken
./build.sh all    # Baut Festplattenabbild, USB-Stick-Abbild & GPL-Quelltextarchiv
```

Erzeugte Dateien in `out/`:
- `theovdr-<VERSION>-public.zst` (+ `.sha256`) – öffentliches Systemabbild für A/B-Updates (ohne `karte.bin`)
- `theovdr-<VERSION>-usb.img` (+ `.sha256`) – bootfähiges USB-Stick-Abbild (BIOS MBR + FAT32)
- `theovdr-<VERSION>-quellen.tar.xz` (+ `.sha256`) – vollständiges GPL-/LGPL-Quelltextarchiv
- `SHA256SUMS`

## 3. Bau im frischen Debian-12-Container

```bash
docker build -f Dockerfile.build -t theovdr-build .
docker run --rm -v "$PWD:/src" theovdr-build
```

## 4. Prüfungen ausführen

```bash
./build.sh check
```

Dies führt `tools/pruefe_repo.py` (Datenschutz-, Lizenz-, Einmalquellen- und Drittquellen-Prüfsummenprüfung), alle Go-Unit-Tests (`avgphone`, `migrate`, `usb-installer`) sowie den vollständigen Bau aus.

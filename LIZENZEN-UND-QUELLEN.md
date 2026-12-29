# Lizenzen, Herkunft und Prüfsummen – TheoVDR

Diese Übersicht dokumentiert alle Bestandteile von **TheoVDR** (VDR für die ReelBox Avantgarde II), ihre Lizenzen, Original-Quellen Dritter sowie Prüfsummen und begründet den Ausschluss proprietärer Firmware.

## Grundsatz für öffentliche Releases

- Öffentliche Abbilder (`theovdr-<VERSION>-public.zst` und `theovdr-<VERSION>-usb.img`) enthalten ausschließlich freie Software mit dem Urteil **`ja`**.
- Proprietäre oder lizenzrechtlich ungeklärte Firmware (`karte.bin` / `linux.bin`, `karte-diag.bin`, `lib/firmware/rtl_nic/*.fw`) sowie persönliche Entwicklerzugänge (`sshd`, SSH-Schlüssel) tragen das Urteil **`nein`** und sind weder im Repository noch in öffentlichen Abbildern enthalten.
- Zu jedem Release gehört das vollständige GPL-/LGPL-Quelltextarchiv `theovdr-<VERSION>-quellen.tar.xz`.

## 1. Enthalten im Repository (`src/`) – Drittquellen mit Herkunft & SHA-256

Die Verzeichnis-Prüfsummen (SHA-256 über die sortierte Dateiliste `F <sha256> <pfad>`) liegen maschinenprüfbar in [`src/HERKUNFT.sha256`](src/HERKUNFT.sha256).

| Komponente | Version / Stand | Lizenz (SPDX) | Original-Quelle | Verzeichnis-SHA-256 (`src/HERKUNFT.sha256`) |
| --- | --- | --- | --- | --- |
| **VDR** (`src/vdr/src/`) + Patches `01`–`05` | 2.8.4 | GPL-2.0-or-later | Klaus Schmidinger – https://www.tvdr.de/ | `1643f4d7d914a1d6f7dabd88d747c1f85ee818273bb3f2e7e371a15ff8a7b07c` |
| **vdr-plugin-reelbox** (`src/plugins/reelbox/src/`) + Patches `01`–`13` | VDR 2.8 / AVG II | GPL-2.0-or-later | https://github.com/vdr-projects/vdr-plugin-reelbox | `0beda2d616bbbf2a32db7fbd6c41b7262420065aa630e8db1ae51430f7eb3137` |
| **ReelBoxNG Header** (`src/ehd/upstream/`, `hdshm3`/`bspshm`) | main | GPL-2.0-or-later | Peter Bieringer (`pbiering`) – https://github.com/pbiering/ReelBoxNG | `d14bcb703d0409e9e6712fea8186d8bfff97abb2bd6c73a93da3790c96ad61f7` |
| **vdr-plugin-mcli** (`src/plugins/mcli/src/`) + Patches `01`–`05` | NetCeiver | GPL-2.0-or-later | https://github.com/vdr-projects/vdr-plugin-mcli | `9dfd899916b4f7ee66622ed6d3d004e6d8e5c1db5b31e281764698ecd559ba12` |
| **libnetceiver** (`src/netceiver/libnetceiver/`) + Patch `01` | NetCeiver | GPL-2.0-or-later | BayCom / Reel Multimedia – http://www.baycom.de/hardware/netceiver/ | `770b68b229d8c1d585f3f2a792c0034a18535059eba616e853b0a16e43a30e21` |
| **vdr-plugin-tvguide** (`src/plugins/tvguide/src/`) + Patches `01`–`03` | 1.3.14 | GPL-2.0-or-later | Louis Braun / kamel5 – https://gitlab.com/kamel5/tvguide | `3a55231f41b4c7ee31e2423a1786c4de1f3b48f4fe7330944b3912089e83d637` |
| **vdr-plugin-epgsearch** (`src/plugins/epgsearch/src/`) | 2.4.7 (`13edd032f2fb`) | GPL-2.0-or-later | Christian Wieninger – https://github.com/vdr-projects/vdr-plugin-epgsearch | `65b4bc91e3c6357a35dd8ee9b2c2ac6fb5ad7688ddc639277b2ce5a22bd46146` |
| **vdr-plugin-osdteletext** (`src/plugins/osdteletext/src/`) + Patch `01` | 2.4.0 (`6e1a7976c636`) | GPL-2.0-or-later | Marcel Wiesweg / VDR-Community – https://github.com/vdr-projects/vdr-plugin-osdteletext | `36cea989d34e62d11483c213367edf7702832eff1681c6a6d6297863b97464c7` |
| **vdr-plugin-femon** (`src/plugins/femon/src/`) + Patch `01` | 2.4.0 (`d366856c7198`) | GPL-2.0-or-later | Rolf Ahrenberg – https://github.com/rofafor/vdr-plugin-femon | `c8939911a43273614303653913bfe7c5aad4caa1a63e4efec45b8d1e10c00552` |
| **vdr-plugin-streamdev** (`src/plugins/streamdev/src/`) + Patches `01`–`02` | VDR 2.8 | GPL-2.0-or-later | Sascha Volkenandt / Frank Schmirler – https://github.com/vdr-projects/vdr-plugin-streamdev | `011d7d273a40b413d1026d5cb30641603d07339df8b637dd09a84b4d6ad2150b` |
| **Ursprüngliche Reel-Software (ReelVDR)** (Referenz) | historisch | GPL-2.0-or-later | Reel Multimedia AG (Archiv: https://github.com/suborb/reelvdr) | Hardware-/Frontpanel-Referenz (nicht binär eingebunden) |

## 2. Eigenentwicklungen in diesem Repository

| Bestandteil | Lizenz (SPDX) | Beschreibung |
| --- | --- | --- |
| `src/plugins/skinavg/`, `src/plugins/avgweb/`, `src/plugins/avgsetup/` | GPL-2.0-only | VDR-Skin (Signal), Web-App-Brücke, 6-Schritt-Ersteinrichtung & Sendersuche |
| `src/ehd/src/`, `src/ehd/hdshm/`, `src/panel/`, `src/watchdog/`, `src/bootctl/` | GPL-2.0-only | eHD-Steuerung & Userspace-PCI-SHM, Frontpanel/IR/Wecker, Watchdog, SYSLINUX-A/B-Steuerung |
| `src/avgphone/`, `src/migrate/`, `src/usb/` | GPL-2.0-only | Go-Web-App, Migration, USB-Live-/Installationsassistent & USB-Abbildbauer |
| `src/rootfs/`, `src/design/`, `src/pack/`, `build.sh`, `tools/` | GPL-2.0-only | Start-, Schutz-, Diagnose-, OTA- und Bauskripte |
| `daten/` (`anbieter.json`, `reihenfolgen.json`, `logos/index.json`, `versionen.json`) | CC0-1.0 / MIT | Anbieter-Startfrequenzen (mit Quellenangaben, u. a. `dtv-scan-tables`), Senderreihenfolgen & Versionsliste |

## 3. Unverändert aus Debian 12 (`bookworm`, `main`) übernommene Komponenten

Beim Bau mit `./build.sh` werden folgende freie Software-Pakete aus Debian 12 `main` (Quellpakete über https://snapshot.debian.org/ bzw. `apt-get source <paket>`) eingebunden:

| Paket / Bestandteil | Lizenz (SPDX) | Einsatz |
| --- | --- | --- |
| `linux-image-amd64` (Linux 6.1) & Kernelmodule | GPL-2.0-only | Systemkernel, SATA/IDE/USB/NIC/Dateisystem-/Watchdog-Module |
| `ffmpeg` (5.1.x, minimaler LGPL-Build `reel-media` ohne GPL/nonfree) | LGPL-2.1-or-later | fMP4-HLS-Remuxing für Webplayer (Lizenztext `LICENSES/LGPL-2.1.txt`) |
| `busybox` | GPL-2.0-only | Basis-Shell und Systemwerkzeuge |
| `util-linux` (`blockdev`, `blkid`, im USB-Abbild zusätzlich `sfdisk`) | GPL-2.0-or-later / LGPL-2.1 | Blockgeräteschutz und Partitionserkennung |
| `ethtool` | GPL-2.0-only | Netzwerkschnittstellen-Erkennung |
| `e2fsprogs` (`e2fsck`, `dumpe2fs`, im USB-Abbild `mke2fs`) | GPL-2.0-only | ext4-Prüfung und -Einrichtung |
| `dosfstools` (`fsck.fat`, im USB-Abbild `mkfs.fat`) | GPL-3.0-or-later | FAT16/FAT32-Prüfung und -Einrichtung |
| `syslinux`, `syslinux-common`, `mtools` (nur im USB-Abbild) | GPL-2.0-or-later / GPL-3.0-or-later | BIOS-Bootloader auf USB-Stick und Zielplatte |
| `glibc`, `locales`, `gconv`, `gcc-12` Laufzeitbibliotheken | LGPL-2.1 / GPL-3.0+GCC-Exc. | Standard-Laufzeitbibliotheken |
| `libxml2`, `freetype`, `fontconfig`, `libpng`, `libjpeg-turbo`, `zlib`, `libcap`, `zstd` | MIT / FTL / libpng / IJG / Zlib / BSD | Laufzeitbibliotheken für VDR und Plugins |
| `ca-certificates` | MPL-2.0 / GPL-2.0 | HTTPS-Wurzelzertifikate |
| `fonts-lato` (`Lato-Regular.ttf`, `Lato-Heavy.ttf`) | OFL-1.1 | Bildschirmschrift (TV & Web-App, siehe `LICENSES/OFL-1.1-Lato.txt`) |
| `fonts-dejavu-core` (`DejaVuSansMono-Bold.ttf`) | Bitstream Vera / Arev | Festbreitenschrift (siehe `LICENSES/DejaVu.txt`) |

## 4. Ausdrücklich NICHT enthalten (`darf öffentlich: nein`)

| Bestandteil | Grund des Ausschlusses |
| --- | --- |
| **`karte.bin` / `linux.bin`** (HD-Karten-Firmware DeCypher 8100 / eHD) | Proprietäre Binärfirmware unklarer Weiterverbreitungslizenz. Der USB-Installer liest sie bei Bedarf lokal von der vorhandenen Box-Installation und prüft SHA-256 (`5b1fc8899281741f5e3b9e316d13019726dfbd3669403b892f079ceb8e8a48c0`, 6.581.368 B). Ohne Fund Betrieb „Nur Netzwerk“. |
| **`karte-diag.bin`** | Abgeleitet von `karte.bin`; nicht öffentlich. |
| **`lib/firmware/rtl_nic/*.fw`** | Proprietäre Realtek-`non-free-firmware`; der RTL8168b-Chip der AVG II arbeitet ohne sie. |
| **Entwickler-SSH (`sshd`, `operator.pub`, private Schlüssel)** | Persönlicher Entwicklerzugang; strikt entfernt. |
| **Markenlogos kommerzieller Sender** | Marken-/Urheberrecht Dritter; `daten/logos/index.json` erlaubt nur geklärte freie Lizenzen. |

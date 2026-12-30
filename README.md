# TheoVDR

**VDR für die ReelBox Avantgarde II**

Projektseite mit Bildern: <https://theovdr.liermann-it.de> · Repository: `https://github.com/torsten-liermann/theovdr` · Aktuelle Version: **1.0.6**

TheoVDR ist ein eigenständiges, aus dem RAM startendes Linux-/VDR-System auf Basis von **VDR 2.8.4** und **Debian 12 (bookworm)** für die **ReelBox Avantgarde II**. Die Box läuft vollständig ohne externen Server, NAS oder Netzstart – mit Fernsehbild über die HD-Erweiterungskarte (eHD), Original-Reel-Fernbedienung, kompakter Programm-Matrix, Timern, Suchtimern, Aufnahmearchiv, Web-App im Heimnetz und A/B-Aktualisierungen mit automatischem Rückfall.

---

## Unterstützte Hardware – ehrlicher Stand

- **Am Gerät geprüft:** bisher ausschließlich **eine** ReelBox Avantgarde II mit Hauptplatine **Kontron KT690/mITX** (AMD RS690 / SB600, PCI `1002:7910`), verbauter HD-Erweiterungskarte **Reel eHD / Micronas DeCypher 8100** (PCI `1905:8100`), Frontpanel an `/dev/ttyS1` und internem **NetCeiver mit drei DVB-C-Tunern**.
- **USB-Stick:** Start über F11, Ersteinrichtung, Sendersuche, Bild, Ton und Fernbedienung vom Stick sind auf dieser Box geprüft (29.12.2026, Version 1.0.3), Sicherung, Installation und Aktualisierung der Festplatte vom Stick bisher nur in QEMU.
- **Bildausgabe:** Die automatische Umschaltung zwischen 720p50 und 1080i50 ist auf dieser Box mit Version 1.0.6 am Bildschirm geprüft (30.12.2026).
- **CI-Module (CAM):** Zwei Module im NetCeiver (Troja 3.19, AlphaCrypt Light) werden erkannt, das Menü des Moduls lässt sich über **Menü → CI-Modul** öffnen. Die Entschlüsselung ist mangels Abo-Karte nicht geprüft.
- **Aus Quellen belegt, aber noch nicht an realer Hardware geprüft:** ältere Avantgarde-Hauptplatinen vom Typ **Kontron 986LCD-M/mITX** (Intel 945GM, PCI `8086:27a0`, Frontpanel an `/dev/ttyS2`, Treiber `ata_piix`/`ahci`/`e1000`/`e1000e`/`sky2`/`iTCO_wdt` sind enthalten) sowie DVB-S/S2-Tuner im NetCeiver (bisher nur im Labor-Simulator geprüft).
- **Nicht unterstützt:** ReelBox Avantgarde III / NetClient 2 (Intel CE4100/ICE, PCI `8086:0709`).
- **Abweichende Ausstattungen** werden beim Start, im USB-Assistenten und in der Web-App automatisch erkannt und ehrlich gemeldet. Für Fehlerberichte erzeugt TheoVDR einen **Diagnosebericht ohne persönliche Angaben** (keine IP-/MAC-Adressen, Seriennummern, Aufnahmenamen oder Kennwörter) über `http://<Box-IP>:8089/api/diagnose` oder im USB-Startmenü.

Details siehe [`docs/HARDWARE.md`](docs/HARDWARE.md).

---

## Wichtiger Hinweis zur HD-Karten-Firmware (`linux.bin` / `karte.bin`)

Die proprietäre Firmware der HD-Erweiterungskarte (Micronas DeCypher 8100 / Reel eHD, `linux.bin` bzw. `karte.bin`, 6.581.368 Byte) ist aus urheber- und lizenzrechtlichen Gründen **nicht** in diesem Repository und **nicht** in öffentlichen Releases enthalten.

- Beim Start vom USB-Stick sucht der Installer **rein lesend** auf der vorhandenen Installation der Box (Original ReelBox-Software, BM2LTS, 378 oder optional direkt auf dem USB-Stick) nach `linux.bin` / `karte.bin` und prüft die bekannte SHA-256-Prüfsumme (`5b1fc8899281741f5e3b9e316d13019726dfbd3669403b892f079ceb8e8a48c0`).
- Wird eine geprüfte Firmware gefunden, wird sie lokal auf der Box gesichert und für die HDMI-Ausgabe genutzt; bei späteren Online-Updates bleibt sie lokal erhalten.
- Wird **keine** geprüfte Firmware gefunden, zeigt der Assistent einen verständlichen Hinweis und richtet automatisch die Betriebsart **„Nur Netzwerk“** ein (Live-TV, Radio, Programmführer, Timer und Aufnahmen über Web-App, M3U-Wiedergabeliste `/tv.m3u` und XMLTV-EPG `/epg.xml` funktionieren auch ohne HD-Karte).

---

## Schnellstart ohne Netzstart (USB-Stick)

1. Das USB-Stick-Abbild **`theovdr-1.0.6-usb.img`** aus den [Releases](https://github.com/torsten-liermann/theovdr/releases) laden (oder selbst mit `./build.sh all` auf Debian 12 bauen).
2. Abbild unter **Windows** (Rufus / balenaEtcher), **macOS** (balenaEtcher / `dd`) oder **Linux** (`dd`) auf einen USB-Stick schreiben.
3. ReelBox Avantgarde II vom USB-Stick starten (BIOS-Bootmenü). Die Schritte erscheinen am Fernseher (sofern Firmware vorhanden) und am VGA-Ausgang und lassen sich per **Reel-Fernbedienung** oder **Tastatur** bedienen.
4. **Zuerst ausprobieren:** Im Startmenü *„Zuerst vom USB-Stick ausprobieren“* wählen – alle internen Festplatten bleiben strikt schreibgeschützt (`ro`).
5. **Erst danach installieren:** Der Assistent erkennt vorhandene Originalsoftware, BM2LTS, 378 und eigene Aufnahmen, bietet vorher eine komprimierte Sicherung der vorhandenen Platte auf USB an und schreibt erst nach **doppelter Bestätigung**.

Ausführliche Anleitung: [`docs/INSTALLATION.md`](docs/INSTALLATION.md) · Druckbare Kurzanleitung: [`docs/KURZANLEITUNG.html`](docs/KURZANLEITUNG.html).

---

## Selbst bauen (gewöhnliches Debian 12)

TheoVDR lässt sich vollständig auf einem gewöhnlichen **Debian 12 (bookworm, amd64)** ohne spezielle Build-Infrastruktur bauen:

```bash
./build.sh deps   # Prüft benötigte Debian-12-Pakete
./build.sh all    # Baut theovdr-1.0.6-public.zst, theovdr-1.0.6-usb.img und theovdr-1.0.6-quellen.tar.xz
./build.sh check  # Unit-Tests + Datenschutz-/Lizenzprüfung + Vollbau
```

Alternativ im frischen Debian-12-Container mit [`Dockerfile.build`](Dockerfile.build). Details siehe [`docs/BAUEN.md`](docs/BAUEN.md).

---

## Repository-Aufbau

- `produkt.json` – einzige zentrale Quelle für Softwarename, Unterzeile, Version und Repository-Adresse
- `src/` – vollständiger Quellbaum mit allen Patches (`vdr`, 10 Plugins, `ehd`, `netceiver`, `panel`, `watchdog`, `bootctl`, `migrate`, `avgphone`, `rootfs`, `usb`, `pack`) samt Drittquellen-Prüfsummen in `src/HERKUNFT.sha256`
- `daten/` – Anbieter-Startfrequenzen (`anbieter.json`), Senderreihenfolgen (`reihenfolgen.json`), Logo-Lizenzliste (`logos/index.json`), Versionsliste (`versionen.json`) und Signier-/Prüfwerkzeuge
- `docs/` – Installations-, Bau-, Hardware-, Release- und Kurzanleitung
- `LICENSES/` & `LIZENZEN-UND-QUELLEN.md` – Lizenztexte, Herkunft und Prüfsummen aller Bestandteile
- `tools/pruefe_repo.py` – Datenschutz-, Lizenz- und Prüfsummenprüfung über das gesamte Repository

---

## Vorgänger, Grundlagen und Dank

TheoVDR steht auf den Schultern jahrzehntelanger Arbeit der VDR- und ReelBox-Gemeinschaft:

- **[VDR (Video Disk Recorder)](https://www.tvdr.de/)** – Klaus Schmidinger (Kernprogramm, hier Version 2.8.4)
- **[vdr-plugin-reelbox](https://github.com/pbiering/vdr-plugin-reelbox)** & **[ReelBoxNG](https://github.com/pbiering/ReelBoxNG)** (Peter Bieringer / `pbiering`) – HD-Ausgabe-Plugin, `hdshm3`/`bspshm`-Header sowie Hardware- und Skript-Referenzen
- **[vdr-plugin-mcli](https://github.com/vdr-projects/vdr-plugin-mcli)** & **[libnetceiver](http://www.baycom.de/hardware/netceiver/)** – BayCom / Reel Multimedia / VDR-Community (NetCeiver-Empfang)
- **[tvguide](https://gitlab.com/kamel5/tvguide)** – Louis Braun / kamel5 / VDR-Community (EPG-Programm-Matrix, Basis 1.3.14)
- **[epgsearch](https://github.com/vdr-projects/vdr-plugin-epgsearch)** – Christian Wieninger (Suchtimer und Konfliktprüfung, 2.4.7)
- **[osdteletext](https://github.com/vdr-projects/vdr-plugin-osdteletext)** – Marcel Wiesweg / Peter Bieringer / VDR-Community (Videotext, 2.4.0)
- **[femon](https://github.com/rofafor/vdr-plugin-femon)** – Rolf Ahrenberg (Signal- und Empfangsanzeige, 2.4.0)
- **[streamdev](https://github.com/vdr-projects/vdr-plugin-streamdev)** – Sascha Volkenandt / Frank Schmirler / VDR-Community (Netzwerk-Streaming)
- **[Ursprüngliche Reel-Software (ReelVDR)](https://github.com/suborb/reelvdr)** – Reel Multimedia AG (historische Hardware-, Frontpanel- und Geräte-Referenz für die ReelBox Avantgarde)
- **HD-Karten-Firmware (`linux.bin` / `karte.bin`):** proprietäre Firmware der verbauten Micronas-DeCypher-8100-Hardware, ausdrücklich nicht im Repository enthalten (siehe Hinweis oben und [`LIZENZEN-UND-QUELLEN.md`](LIZENZEN-UND-QUELLEN.md)).

---

## Lizenz

Die Eigenentwicklungen dieses Projekts stehen unter der **GNU General Public License v2.0** (`GPL-2.0-only`, siehe [`LICENSE`](LICENSE)). Alle eingebundenen Drittkomponenten behalten ihre jeweiligen freien Lizenzen (GPL-2.0, LGPL-2.1, OFL-1.1 usw.); vollständige Aufstellung in [`LIZENZEN-UND-QUELLEN.md`](LIZENZEN-UND-QUELLEN.md).

---

## English Summary

**TheoVDR – VDR for the ReelBox Avantgarde II**

TheoVDR is a standalone RAM-booting Linux/VDR 2.8.4 firmware image for the **ReelBox Avantgarde II**, built on standard Debian 12 (bookworm) with full source code, patches, provider frequency data (`daten/`), A/B failsafe updates, a local web app (`:8089/tv`), and a bootable USB installer (`theovdr-1.0.6-usb.img`) writable from Windows, macOS, and Linux.

- **Try safely first:** Boot from USB to try TheoVDR in RAM without touching the internal hard disk. Before installing, the wizard detects existing Original ReelBox software, BM2LTS, 378, and recordings, offers a compressed disk backup to USB, and requires **double confirmation**.
- **HD card firmware (`linux.bin` / `karte.bin`):** Not included in this repository or public releases. The USB installer searches existing ReelBox/BM2LTS/378 partitions (or the USB stick) read-only and verifies the SHA-256 checksum. If unavailable, TheoVDR runs in **network-only mode** (web player, M3U `/tv.m3u`, XMLTV `/epg.xml`, recordings).
- **Tested hardware:** Currently verified on a single ReelBox Avantgarde II (**Kontron KT690/mITX**, PCI `1002:7910`) with eHD card (`1905:8100`) and NetCeiver with 3× DVB-C tuners. Older Kontron 986LCD-M/mITX boards (`8086:27a0`, frontpanel on `ttyS2`) and DVB-S/S2 are supported in code based on upstream `reelvdr` references, but not yet tested on physical hardware. Other setups are detected and reported honestly; anonymized diagnostic reports are available at `/api/diagnose` and in the USB menu.
- **Build from source on Debian 12:** Run `./build.sh deps && ./build.sh all` (or use `Dockerfile.build`).
- **Credits & License:** Built upon VDR, `vdr-plugin-reelbox`, ReelBoxNG (`pbiering`), `vdr-plugin-mcli`, `tvguide`, `epgsearch`, `osdteletext`, `femon`, `streamdev`, and the original ReelBox software. Licensed under GPL-2.0 (see `LICENSE` and `LIZENZEN-UND-QUELLEN.md`).

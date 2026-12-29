# Änderungsprotokoll (CHANGELOG)

Alle wesentlichen Änderungen an **TheoVDR** (VDR für die ReelBox Avantgarde II) werden hier festgehalten.

## [1.0.3] – 2026-12-28

### Neu
- **Erste vollständige Auslieferung als TheoVDR 1.0.3**: USB-Stick-Abbild (`theovdr-1.0.3-usb.img`), öffentliches Systemabbild (`theovdr-1.0.3-public.zst`), vollständiges GPL-/LGPL-Quelltextarchiv (`theovdr-1.0.3-quellen.tar.xz`), `SHA256SUMS` sowie aktualisierte Metadaten (`versionen.json`, `manifest.json`).
- **Bebilderte Schritt-für-Schritt-Installationsanleitung** ([`docs/INSTALLATION.md`](docs/INSTALLATION.md)) mit realen Bildschirmfotos aus QEMU-Prüfläufen und belegter BIOS-Bootmenü-Taste für die Kontron KT690/mITX (`F11` / `Entf` laut Kontron-Handbuch `KTD-00738`).

### Geändert
- Einheitlicher Produktname **TheoVDR 1.0.3** in TV-Oberfläche (`skinavg`, `avgsetup`), Web-App (`avgphone`), USB-Installer und Dokumentation; nahtlose Übernahme vorhandener Einstellungen, Sender, Timer und Handy-Kopplungen beim Upgrade von 1.0.2.
- Datenschutzprüfung (`tools/pruefe_repo.py`) liest optionale private Suchbegriffe über `PRIVATE_BEGRIFFE_DATEI` außerhalb des Repositorys.

## [1.0.2] – 2026-12-28

### Neu
- **Öffentliches Gesamt-Repository** (`torsten-liermann/theovdr`): vollständiger Quellbaum mit Patches, eigenständigem Debian-12-Bauskript (`build.sh`), Anbieterdaten unter `daten/`, Dokumentation, Lizenzen und Fehlervorlage.
- **Bootfähiges USB-Stick-Abbild (`theovdr-1.0.2-usb.img`)**: unter Windows, macOS und Linux schreibbar; startet im BIOS der ReelBox Avantgarde II (Kontron KT690/mITX sowie belegte ältere Kontron 986LCD-M/mITX mit Frontpanel auf `ttyS2`), Anzeige auf Fernseher und VGA, Bedienung per Reel-Fernbedienung oder Tastatur.
- **Sichere Erprobung & Installation**: zuerst Live-Ausprobieren vom USB-Stick ohne jede Änderung an der internen Platte; Erkennung von leerer Platte, Original-ReelBox-Software, BM2LTS, 378 und vorhandenen Aufnahmen; Sicherungsangebot als komprimiertes Abbild auf USB; Installation erst nach doppelter Bestätigung.
- **Lokale HD-Karten-Firmware-Prüfung**: sucht `linux.bin` / `karte.bin` lesend auf vorhandenen Installationen (Original, BM2LTS, 378) oder optional auf dem USB-Stick und prüft die SHA-256-Prüfsumme; ohne Fund verständlicher Hinweis und automatischer Betrieb „Nur Netzwerk“.
- **Hardware-Erkennung & Diagnosebericht**: ehrliche Anzeige von Abweichungen zur geprüften Referenzausstattung; anonymisierter Diagnosebericht (`/api/diagnose` und im USB-Assistenten) ohne IP-/MAC-Adressen, Seriennummern, Aufnahmenamen oder Kennwörter.
- **HD-Karten-Ausgangsschutz (Patch 13)**: einheitlicher Audio-/Video-Ausgangsvertrag mit SPS-Gatter, OSD-Schattenpuffer und `sched_yield` gegen Stillstände der DeCypher-8100-/eHD-Karte.
- **Geringere Leerlauf-CPU-Last**: Sekundentakt-Forks in `net-manager`/`init`/`vdr-run` reduziert, `mcli`-PowerSave, sperrfreie PID-Bitmap und ereignisgesteuerter Filterpuffer, `EPGPauseAfterScan=1`.

### Geändert
- Einheitliche Produktquelle `produkt.json` für Name, Unterzeile, Version und Repository-Adresse; Anbieterdaten unter `daten/` statt getrenntem Daten-Repository.
- Öffentlicher Ed25519-Release-Schlüssel und signierte Updates über GitHub-Releases; fehlende oder noch nicht veröffentlichte Releases werden als „keine Neuigkeiten“ ohne Fehlermeldung behandelt.

## [1.0.1] – 2026-12-28

- Korrekturen nach Gerätetest: JSON-Dezimaltrennzeichen unter `de_DE.UTF-8`, Anzeige aktiver Tuner in Ersteinrichtung Schritt 3, Auto-Neuzeichnung & Mehrsektions-NIT bei DVB-C-Sendersuche, direkte Sendungsinfo auf `Info`/`?` trotz `tvguide`.

## [1.0.0] – 2026-12-28

- Erstes vollständiges Festplatten-System auf Basis von VDR 2.8.4 mit zehn Plugins (`reelbox`, `mcli`, `skinavg`, `tvguide`, `avgweb`, `avgsetup`, `epgsearch`, `osdteletext`, `femon`, `streamdev-server`), A/B-Startplätzen (`vdr_a` / `vdr_b`) mit 15-Minuten-Probebetrieb und automatischem Rückfall, Web-App (`avgphone`), M3U/XMLTV-Streaming und Ersteinrichtung am Fernseher.

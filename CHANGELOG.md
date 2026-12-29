# Änderungsprotokoll (CHANGELOG)

Alle wesentlichen Änderungen an **TheoVDR** (VDR für die ReelBox Avantgarde II) werden hier festgehalten.

## [1.0.4] – 2026-12-29

### Wichtiger Hinweis zum Umstieg von 1.0.3 auf 1.0.4
- **TheoVDR 1.0.3 findet keine Online-Aktualisierungen:** In 1.0.3 enthielt `/etc/nsswitch.conf` nur `hosts: files`, weshalb Namensauflösungen (`raw.githubusercontent.com`) stets scheiterten und der Aktualisierungsdialog irrtümlich „auf dem aktuellen Stand“ anzeigte.
- **Einfacher Umstieg per USB-Stick ohne Datenverlust:** Das neue USB-Abbild (`theovdr-1.0.4-usb.img`) auf einen USB-Stick schreiben, die ReelBox vom USB-Stick starten und im Startmenü **„Bestehende Installation auf 1.0.4 aktualisieren (Daten & Aufnahmen bleiben erhalten)“** wählen und doppelt bestätigen. Alle Aufnahmen (`AVGARCHIV`), Senderlisten, Favoriten, Timer, Einstellungen, NAS-Zugänge, Handy-Kopplungen und die lokale HD-Karten-Firmware (`karte.bin`) bleiben erhalten; der bisherige 1.0.3-Stand bleibt als A/B-Rückfall auf `vdr_b`. Anschließend USB-Stick abziehen und neu starten — ab 1.0.4 funktionieren Online-Prüfung und A/B-Updates wieder direkt im Menü.

### Behoben
- **DNS-Namensauflösung & Zeitabgleich über Namen:** `/etc/nsswitch.conf` um `hosts: files dns` ergänzt; `/dhcp.sh` aktualisiert `/etc/resolv.conf` bei DHCP-Wechseln atomar und speichert optionale DHCP-NTP-Server (`/run/net.ntp`); Happy-Eyeballs-Fallback für Netze ohne IPv6 sowie DNS-basierter SNTP-Zeitabgleich (`avgphone --sntp-sync`). Defekten Debian-12-BusyBox-`wget`-Symlink (Segfault bei `-T` durch NULL-Zeiger in `getopt32`) entfernt; alle HTTPS-Abrufe laufen über Go-TLS mit Zertifikatsprüfung.
- **Ehrliche Aktualisierungsanzeige (TV-Dialog & Web-App):** Der Dialog „Aktualisierung“ am Fernseher und die Status-Seite der Web-App zeigen „auf dem aktuellen Stand“ nur noch nach einem erfolgreich Ed25519-signierten Abruf. Bei Fehlern melden beide klar, dass die Prüfung nicht möglich war, seit wann, die Ursache und konkrete Abhilfeschritte. „Erneut prüfen“ führt jetzt tatsächlich einen neuen Online-Abruf (`--update-check --refresh`) aus und aktualisiert `last-check.json`.
- **Kartenwächter bei verschlüsselten Sendern ohne Entschlüsselung (`reelbox` Patch 14):** Verschlüsselte Video-TS-Pakete (`TsIsScrambled`) werden vor SPS-Filter und `HDCH_STREAM1` verworfen, sodass der Kartenwächter ohne Bilddaten kein „Watchdog Stufe 1“ mehr auslöst; am Fernseher erscheint stattdessen abgestimmt die einmalige Meldung aus `mcli`/VDR.
- **Systemprotokoll im USB-System & Diagnosebericht:** `logread` ist nun im USB- und öffentlichen Systemabbild enthalten; sowohl der USB-Diagnosebericht als auch `/api/diagnose` in der Web-App enthalten einen bereinigten Auszug des Systemprotokolls (`logread`) ohne IP-/MAC-Adressen oder Kennwörter.

### Neu
- **CI-Module / CAM-Bedienung & Status:** `Einstellungen → CAM` öffnet das deutsche NetCeiver-CAM-Menü (`Oberer Schacht` / `Unterer Schacht`, automatische Aktualisierung, Hot-Plug/Unplug, Zurücksetzen auch bei leerem Schacht, sicheres MMI-Reset mit Timeouts), einmalige deutsche Meldung bei verschlüsseltem Sender ohne passendes Modul und CAM-Statuskarte in der Web-App (`/api/status`).
- **Verlustfreies USB-Upgrade (`upgrade-installed`):** Der USB-Assistent erkennt bestehende TheoVDR-Installationen und aktualisiert `vdr_a` unter Erhalt aller Nutzerdaten und mit 1.0.3-Rückfall in `vdr_b`.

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

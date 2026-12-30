# Änderungsprotokoll (CHANGELOG)

Alle wesentlichen Änderungen an **TheoVDR** (VDR für die ReelBox Avantgarde II) werden hier festgehalten.

## [1.0.6] – 2026-12-29

### Neu
- **Automatische HDMI-Auflösung („Automatisch (wie gesendet)“) & EDID-Abgleich (`reelbox` Patch 15+16, `ehd-ctl edid`):** Neue Boxen starten mit „Automatisch (wie gesendet)“ (`720p50`-Sender in `720p50`, `1080i`-Sender in `1080i50`, SD in `720p50` ohne Umschaltpause zu ARD/ZDF HD). `ehd-ctl edid` und `reelbox` lesen die EDID des Fernsehers direkt über den SiI9030/9253-HDMI-Transmitter und bieten nur gemeinsam unterstützte Modi an (bei fehlender EDID mit 15-Sekunden-Bestätigung und Rückfall). Bestehende Installationen behalten ihre feste Einstellung und erhalten einmalig das Angebot zur Umstellung auf „Automatisch“.
- **HEVC/H.265-Erkennung (Streamtyp 36):** HEVC-Sender werden in Senderliste, Kanaleinblendung und Sendersuche mit `HEVC` gekennzeichnet, zeigen beim Einschalten sofort eine verständliche Meldung statt schwarzem Bild (ohne Kartenwächter-Auslösung) und bleiben als Roh-TS-Stream im Heimnetz (`/tv.m3u`, `/dvb/<id>.ts`) nutzbar.
- **Optionaler AVR-Hardwarewächter im Frontpanel (`avgpanel`, standardmäßig AUS):** Implementiert das aus Originalquellen und AVR-Firmware `01.20` belegte Protokoll (`0xa5 0x0a 0x42 0x7a <Sekunden>`, 1–254 s, Entwaffnen über `0xa5 0x0a 0x00 0x00 0x00`). Nur ein gesundes System stellt nach (Aufnahmen über `rec.beat` geschützt); beim geordneten Ausschalten, Neustart, OTA-Update und im USB-Betrieb sicher aus; dauerhafte Neustartschleifen-Sperre nach höchstens 3 Auslösungen pro Stunde. In 1.0.6 standardmäßig ausgeschaltet, aktivierbar nur über `/aufnahme/vdr/avr-waechter.aktiv`.

### Behoben
- **Ein Besitzer der HD-Karte (`hdshmlib_pci.c`, `ehd-ctl` Patch 03, `reelbox` Patch 16, `vdr-run`, `vdr-shutdown`, `avg-dark-wake`, `avgphone`):** Solange VDR läuft, darf ausschließlich VDR die eHD-Karte zurücksetzen, neu laden, umschalten, dunkel-/hellschalten, stoppen oder per PVCI-I2C/EDID abfragen. Externe `ehd-ctl`-Steueraufrufe werden bei laufendem VDR klar verweigert (`rc=12`), BAR1-Nutzungssperren sind referenzgezählt (kein Sperrverlust durch EDID- oder Framebuffer-Zugriffe), PVCI-I2C-Zugriffe sind exklusiv gesperrt, Dunkelbetrieb läuft über `SVDRP PLUG reelbox BLANK 1|0`, der Web-Moduswechsel ruft `ehd-ctl` nur über `vdr-run` strikt nach VDR-Ende auf und ein Reset erfolgt niemals bei gemapptem BAR1.
- **Automatische Auflösung im Alltag (`reelbox` Patch 16):** Vollständige `hdplayer`-Synchronisation (`g_cardOpMutex`, `CARD_RECOVERING` vor `video_mode.changed++`, `osd_flush_count=-1`, `VerifyPlayerReadsData`) beim Wechsel `720p50 ↔ 1080i50` ohne Rennen gegen den Kartenwächter; Timeshift-Pause (`pmStill`) schützt das Standbild vor Auflösungswechseln; Aufnahmewiedergabe nullt alte Bildgrößen in `SetPlayMode`, hält `DrainDevice()` während `CARD_RECOVERING` offen und springt nach dem Wechsel verlustfrei an den Wiedergabestart ohne 8-s-Verzögerung zurück.
- **Schnellstart nach hartem Neustart (`reboot -f`) & Bildparameter-Warnung:** `ehd-ctl boot` prüft beim Anhängen an eine vermeintlich laufende HD-Karte echte Lebenszeichen von `hdctrld` und `hdplayer`, lädt eine hängende Karte sofort neu und liest die EDID vor Freigabe der exklusiven BAR1-Sperre. Vertauschte Standardtabelle (`fs453_defaultval_tab2_HD`/`tab4_HD`) behoben (kein `Picture settings out of range` mehr).
- **USB-Startmenü & Live-Meldung:** Sofortige Startmeldung „TheoVDR startet, bitte warten...“ mit Fortschritt nach `Probing EDD... ok`, durchgehend echte deutsche Umlaute, kein Ersatzkästchen in der Titelzeile, alle Zeilen ≤ 78 Zeichen, „1 Aufnahme“ / „4 Aufnahmen“ statt „Aufnahme(n)“, einfachere Begriffe auf allen Seiten. Im Live-Modus („Ausprobieren“) wird der Bildschirm vorher geleert, die Netzmaske (`/24`) aus `/run/avg.address` entfernt (`http://<IP>:8089/tv`) und erklärt, wie es am Fernseher weitergeht.
- **Zwischenspeicher-Schutz für `raw.githubusercontent.com`:** Trifft ein neues signiertes Manifest kurzzeitig auf eine noch rund 5 Minuten zwischengespeicherte ältere Einzeldatei, bleibt der bisherige geprüfte Stand ohne Fehlermeldung am Fernseher erhalten und die Prüfung wird automatisch wiederholt.
- **Ersteinrichtung Schritt 2 & Dokumentation:** Überholte feste „720p50 (empfohlen)“-Hinweise und der grüne Empfehlungskasten in Schritt 2 wurden entfernt; Vorgabe ist „Automatisch (wie gesendet)“.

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

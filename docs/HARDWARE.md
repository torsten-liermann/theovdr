# Unterstützte Hardware & Diagnosebericht

## Ehrlicher Prüfstand

TheoVDR wurde bislang **ausschließlich auf genau einer realen ReelBox Avantgarde II** im Dauerbetrieb geprüft:

| Merkmal | Geprüfte Referenz-Hardware |
| --- | --- |
| Gerät | ReelBox Avantgarde II |
| Hauptplatine | **Kontron KT690/mITX** (AMD RS690 / SB600, PCI `1002:7910`) |
| Prozessor & RAM | AMD Mobile Sempron 3700+ (1 Kern), 4 GB RAM |
| HD-Ausgabe | **Reel eHD / Micronas DeCypher 8100** (PCI `1905:8100`, HDMI mit EDID-Erkennung: **Automatisch (wie gesendet)**, `1080i50`, `720p50`, `576p50`) |
| Frontpanel & IR | Seriell an `/dev/ttyS1` (Original Reel-Fernbedienung + Fronttasten) |
| Empfang | **NetCeiver** über internes Ethernet (IPv6-Multicast) mit **3× DVB-C-Tuner** |
| Festplatte | Interne SATA-Festplatte (AHCI / MBR + FAT16 `REELBOX` + ext4 `AVGARCHIV`) |

## HDMI-Ausgabe, EDID und Codecs der eHD-Karte

- **Automatische Auflösung als Vorgabe:** „Automatisch (wie gesendet)“ gibt 720p50-Sender (z. B. Das Erste HD, ZDF HD) in `720p50`, 1080i-Sender in `1080i50` und SD-Sender in `720p50` (mit Hardware-Deinterlacer der eHD und ohne zusätzliche Umschaltpause gegenüber 720p50-HD-Sendern) aus. Wer keine Umschaltung möchte, wählt fest `1080i50`, `720p50` oder `576p50`.
- **EDID-Abgleich am HDMI-Ausgang:** `ehd-ctl edid` und das `reelbox`-Plugin lesen die EDID des angeschlossenen Fernsehers direkt über den SiI9030/9253-HDMI-Transmitter der Karte. Angeboten werden nur Modi, die sowohl die unveränderte Kartenfirmware (`karte.bin`) als auch der Fernseher unterstützen. Fehlt eine EDID-Antwort, stehen die Kartenmodi mit 15-Sekunden-Bestätigung und automatischem Rückfall bereit.
- **Kein 1080p50 / 1080p24 über die unveränderte eHD-Firmware:** In der unveränderten `karte.bin` ist `1080p` in `hdctrld` per `#if 0` deaktiviert (`1080p50` und `1080p24` werden am Kartenregister und am SiI9030 als `1080i50` ausgegeben). Daher wird `1080p50` nicht als Scheinmodus angeboten.
- **HEVC / H.265 (Streamtyp 36):** Die DeCypher-8100-Hardware dekodiert MPEG-2 und H.264/AVC, aber kein HEVC/H.265. HEVC-Sender werden in Senderliste, Kanalinfo und Sendersuche mit **HEVC** gekennzeichnet, lösen am Fernseher sofort eine klare Meldung statt schwarzem Bild oder Kartenwächter aus und stehen im Heimnetz als Roh-TS-Stream (`/tv.m3u`, `/dvb/<id>.ts`) für geeignete Wiedergabegeräte bereit.

## Weitere belegte, aber noch ungeprüfte Ausstattungen

- **Ältere Hauptplatine der ReelBox Avantgarde (Kontron 986LCD-M/mITX, Intel 945GM, PCI `8086:27a0`):**
  - Aus den Original-Skripten (`reelvdr`: `dev_frontpanel.sh`, `globals`, `sanitycheck-reel`) ist belegt, dass dieses Board das Frontpanel an **`/dev/ttyS2`** betreibt und Intel-ICH7-Speicher-/Netzwerk-/Watchdog-Treiber (`ata_piix`, `ahci`, `e1000`, `e1000e`, `sky2`, `iTCO_wdt`) nutzt.
  - TheoVDR erkennt `8086:27a0` automatisch, schaltet das Frontpanel auf `/dev/ttyS2` um und bringt alle genannten Kernelmodule mit. **Ein Praxistest auf einer echten 986LCD-M/mITX-Box steht jedoch noch aus.**
- **DVB-S / DVB-S2 / DVB-T im NetCeiver:**
  - Anbieterdaten und Sendersuche für DVB-S/S2 wurden im Labor-Simulator geprüft, nicht an einer realen Satellitenanlage.
- **Betrieb ohne HD-Karte / ohne Firmware („Nur Netzwerk“):**
  - Funktioniert ohne eHD-Karte: Webplayer (`:8089/tv`), M3U (`/tv.m3u`), XMLTV (`/epg.xml`), Timer, Suchtimer und Aufnahmen.
- **Nicht unterstützt:**
  - **ReelBox Avantgarde III / NetClient 2** (Intel CE4100/ICE, PCI `8086:0709`) nutzt eine andere Architektur ohne PCI-eHD-Karte. TheoVDR erkennt sie und meldet die fehlende Unterstützung ausdrücklich.

## Abweichungen melden & Diagnosebericht (ohne persönliche Daten)

TheoVDR erkennt Abweichungen zur geprüften Referenzausstattung automatisch und weist im USB-Startmenü sowie in der Web-App (**Status → Hardware & Diagnose**) ehrlich darauf hin.

Für Fehlerberichte lässt sich jederzeit ein bereinigter **Diagnosebericht** erstellen:
- **In der Web-App:** `http://<Box-IP>:8089/tv` → Reiter **Status** → **Diagnosebericht laden** (oder direkt `GET /api/diagnose`)
- **Im USB-Startmenü:** Punkt **„Hardware, Platteninhalt & Diagnosebericht anzeigen“**

Der Diagnosebericht enthält ausschließlich technische Angaben (TheoVDR-Version, Kernel, Hauptplatinen-PCI-ID, CPU/RAM, HD-Karten- und Firmware-Status, Tuner-Typen, Plugin-Liste, bereinigte Startprotokollzeilen). **IPv4-/IPv6-Adressen, MAC-Adressen, Festplatten-Seriennummern, Aufnahmenamen, NAS-Pfade und Kennwörter werden nicht aufgenommen bzw. automatisch entfernt.**

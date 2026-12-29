# Unterstützte Hardware & Diagnosebericht

## Ehrlicher Prüfstand

TheoVDR wurde bislang **ausschließlich auf genau einer realen ReelBox Avantgarde II** im Dauerbetrieb geprüft:

| Merkmal | Geprüfte Referenz-Hardware |
| --- | --- |
| Gerät | ReelBox Avantgarde II |
| Hauptplatine | **Kontron KT690/mITX** (AMD RS690 / SB600, PCI `1002:7910`) |
| Prozessor & RAM | AMD Mobile Sempron 3700+ (1 Kern), 4 GB RAM |
| HD-Ausgabe | **Reel eHD / Micronas DeCypher 8100** (PCI `1905:8100`, 720p50 HDMI PCM) |
| Frontpanel & IR | Seriell an `/dev/ttyS1` (Original Reel-Fernbedienung + Fronttasten) |
| Empfang | **NetCeiver** über internes Ethernet (IPv6-Multicast) mit **3× DVB-C-Tuner** |
| Festplatte | Interne SATA-Festplatte (AHCI / MBR + FAT16 `REELBOX` + ext4 `AVGARCHIV`) |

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

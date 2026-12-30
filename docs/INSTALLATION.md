# Installation ohne Netzstart (USB-Stick)

Diese Schritt-für-Schritt-Anleitung erklärt, wie Sie **TheoVDR 1.0.6** ohne PXE-Server und ohne Netzwerkstart auf einer **ReelBox Avantgarde II** von einem USB-Stick ausprobieren und sicher auf die interne Festplatte installieren.

> **Hinweis zu den Bildschirmfotos:** Alle Bilder in dieser Anleitung sind unveränderte VGA-Aufnahmen aus echten QEMU-BIOS-Prüfläufen mit `theovdr-1.0.6-usb.img` und einer nachgestellten Original-ReelBox-Platte. Deshalb meldet die Hardware-Prüfung auf den Bildern ehrlich *„Unbekannte Hauptplatine; keine HD-Karte“*; auf einer echten ReelBox Avantgarde II mit KT690/mITX und eHD-Karte werden Hauptplatine und HD-Karte automatisch erkannt.

> **Prüfstand am Gerät (29.12.2026):** Auf einer ReelBox Avantgarde II mit KT690/mITX liefen mit Version 1.0.3 der Start vom USB-Stick über F11, die Erkennung von Hardware, Firmware und vorhandener Installation, Sendersuche, Bild, Ton, Fernbedienung und Weboberfläche. Die Installation wurde dort bis zur ersten Sicherheitsabfrage geprüft und abgebrochen. Sicherung und Installation auf die Festplatte sind bisher nur in QEMU geprüft.

---

## 1. Voraussetzungen & Größenangaben

- **Gerät:** ReelBox Avantgarde II (am Gerät geprüft: **Kontron KT690/mITX**; ältere **Kontron 986LCD-M/mITX** aus Quellen belegt, siehe [`HARDWARE.md`](HARDWARE.md)).
- **Abbild:** `theovdr-1.0.6-usb.img` aus dem Release (samt `SHA256SUMS`).
  - **Größe des USB-Abbilds:** **129,00 MiB** (`135.266.304 Byte` – 1 MiB MBR/Ausrichtung + 128 MiB FAT32-Partition `VDR_USB`).
  - **Mindestgröße des USB-Sticks:** **mindestens 256 MB** (empfohlen: ein gängiger USB-2.0-/USB-3.0-Stick ab **1 GB**).
- **Optional für die Plattensicherung:** Ein zweiter USB-Stick oder eine USB-Festplatte (FAT32 oder ext4) mit genügend freiem Platz für das komprimierte Abbild Ihrer bisherigen Festplatte (große Sicherungen werden auf FAT32 automatisch in 1,9-GiB-Teile gesplittet).
- **Bedienung & Anzeige:** USB- oder PS/2-Tastatur am VGA-Ausgang und/oder die Original-Reel-Fernbedienung (sobald eine geprüfte HD-Karten-Firmware gefunden wurde, erscheinen die Schritte zusätzlich am Fernseher über HDMI).

---

## 2. Prüfsumme prüfen und USB-Stick schreiben

Prüfen Sie vor dem Schreiben die SHA-256-Prüfsumme von `theovdr-1.0.6-usb.img` gegen `SHA256SUMS`:

```bash
sha256sum -c --ignore-missing SHA256SUMS
```

> **Achtung:** Beim Schreiben werden alle vorhandenen Daten auf dem gewählten USB-Stick vollständig überschrieben. Prüfen Sie die Laufwerksauswahl genau.

### Windows
1. **Rufus** (<https://rufus.ie/>) oder **balenaEtcher** (<https://etcher.balena.io/>) starten.
2. `theovdr-1.0.6-usb.img` und den Ziel-USB-Stick auswählen und schreiben (in Rufus als **DD-Abbild**).

### macOS
1. **balenaEtcher** nutzen – oder im Terminal:
   ```bash
   diskutil list
   diskutil unmountDisk /dev/diskN
   sudo dd if=theovdr-1.0.6-usb.img of=/dev/rdiskN bs=4m status=progress
   diskutil eject /dev/diskN
   ```

### Linux
```bash
lsblk -d -o NAME,SIZE,MODEL,TRAN
sudo dd if=theovdr-1.0.6-usb.img of=/dev/sdX bs=4M conv=fsync status=progress
sync
```

*(Optional: Falls auf Ihrer ReelBox keine alte Installation mit `linux.bin` mehr vorhanden ist, können Sie Ihre eigene, lokal gesicherte HD-Karten-Firmware `linux.bin` nach dem Schreiben direkt in das Hauptverzeichnis der FAT32-Partition `VDR_USB` kopieren.)*

---

## 3. Vom USB-Stick starten (BIOS-Bootmenü)

1. Schalten Sie die ReelBox Avantgarde II aus, stecken Sie den vorbereiteten USB-Stick ein und schalten Sie die Box wieder ein.
2. Öffnen Sie während des BIOS-Starts das Boot-Auswahlmenü und wählen Sie den USB-Stick:
   - **Kontron KT690/mITX (Beleg: Kontron KT690/mITX User's Guide, Dokumentfamilie `KTD-00738`, AMI BIOS Core 8.10):**
     - **`F11`** für das einmalige Boot-Auswahlmenü (*„When pressing `<F11>` while booting it is possible manually to select boot device.“*).
     - **`Entf` (`Del`)** für das BIOS-Setup (dort unter *Boot → Boot Device Priority* ggf. USB nach vorn setzen, speichern mit **`F10`**).
     - Auf der geprüften ReelBox öffnet **`F11`** das Bootmenü. Andere ReelBox-BIOS-Stände können abweichen; beachten Sie die Einblendung beim Einschalten.
   - **Ältere Hauptplatine Kontron 986LCD-M/mITX:** Die genaue Bootmenü-Taste ist **offen** (bisher kein Beleg und kein Gerätetest); bitte beim Einschalten auf den BIOS-Hinweis am VGA-Ausgang achten.
3. Nach Auswahl des USB-Sticks erscheint der SYSLINUX-Startbildschirm. Nach 3 Sekunden (oder sofort mit `Enter`) startet der Standardpunkt **`menu`**, bei dem alle internen Festplatten strikt schreibgeschützt (`ro`) bleiben:

![Schritt 1: SYSLINUX-Startbildschirm vom USB-Stick (QEMU)](bilder/01-syslinux-start.png)

---

## 4. USB-Startmenü: Zuerst gefahrlos ausprobieren

Nach wenigen Sekunden erscheint das **USB-Startmenü**. Alle internen Festplatten sind weiterhin strikt schreibgeschützt (`blockdev --setro`). Der Assistent zeigt automatisch an:
- die erkannte Hauptplatine und etwaige Abweichungen zur geprüften Referenz-Hardware,
- den Status der **HD-Karten-Firmware** (`GEFUNDEN & GEPRUEFT` per SHA-256 `5b1fc8899281741f5e3b9e316d13019726dfbd3669403b892f079ceb8e8a48c0`, 6.581.368 Byte – oder Hinweis auf den automatischen Modus **„Nur Netzwerk“**),
- die interne Festplatte samt erkanntem Altsystem (**Leere Platte**, **Original ReelBox-Software / ReelVDR**, **BM2LTS**, **Entwicklungsversion 378** oder bereits installiertes **TheoVDR**) und gefundenen Aufnahmen.

![Schritt 2: USB-Startmenü mit Erkennung von Platte, Aufnahmen und HD-Firmware (QEMU)](bilder/02-usb-startmenue.png)

**Empfehlung:** Wählen Sie zuerst **`[1] Zuerst vom USB-Stick ausprobieren (Festplatte wird NICHT geaendert)`**:
- TheoVDR startet vollständig im Arbeitsspeicher.
- Die interne Festplatte bleibt bitidentisch unverändert.
- Sie können NetCeiver-Empfang, Fernsehbild (bei gefundener Firmware) und Web-App (`http://<Box-IP>:8089/tv`) risikofrei testen.

---

## 5. Bestehendes System vor der Installation sichern

Wenn Sie anschließend im USB-Startmenü **`[2] Auf interne Festplatte installieren (mit Sicherung & Doppelbestaetigung)`** wählen und die Platte nicht leer ist, bietet der Assistent zuerst eine **Vollsicherung auf USB** an.

Alle Partitionen, das erkannte System, die gefundenen Aufnahmenamen und der Fundort der HD-Karten-Firmware werden übersichtlich angezeigt:

![Schritt 3: Angebot zur vollständigen Plattensicherung auf USB (QEMU)](bilder/03-sicherung.png)

- Wählen Sie **`[1] JA: Vorhandene Platte jetzt als Abbild auf USB sichern (empfohlen)`**, um ein gzip-komprimiertes Komplettabbild (`.img.gz`, bei FAT32 automatisch in 1,9-GiB-Teile gesplittet) samt `SHA256SUMS` und Wiederherstellungsbefehl (`INFO.txt`) auf einen angeschlossenen USB-Datenträger zu schreiben.
- Während der Sicherung bleibt die interne Festplatte weiterhin schreibgeschützt.

---

## 6. Doppelte Bestätigung vor jedem Schreibzugriff

Erst nachdem Sie den Sicherungsschritt abgeschlossen (oder ausdrücklich übersprungen) haben, folgen **zwei getrennte Bestätigungen**. Bei beiden ist **`[1] Abbrechen (Platte NICHT aendern)`** sicher vorausgewählt.

### Bestätigung 1 von 2
Zeigt Zielgerät, Modell, Größe, erkanntes System, Aufnahmen, HD-Firmware-Fundort und den Sicherungsstatus im Überblick:

![Schritt 4: Bestätigung 1 von 2 mit vollständigem Platten- und Sicherungsstatus (QEMU)](bilder/04-bestaetigung-1.png)

### Bestätigung 2 von 2 (endgültig)
Letzte Sicherheitsabfrage vor dem Schreiben auf die interne Platte:

![Schritt 5: Bestätigung 2 von 2 vor dem endgültigen Schreibzugriff (QEMU)](bilder/05-bestaetigung-2.png)

- Bei einer **leeren Platte**, **Original ReelBox-Software** oder **BM2LTS** wird die Platte neu eingerichtet (FAT16-Startpartition `REELBOX` + ext4-Archivpartition `AVGARCHIV`).
- Bei einer vorhandenen **Entwicklungsversion 378** (`REELBOX` + `AVGARCHIV`) bleibt die Archivpartition mit allen vorhandenen Aufnahmen bitidentisch erhalten (`upgrade-378`).
- Bei beiden Installationsarten richtet der Assistent automatisch beide A/B-Startplätze (`VDR_A.ZST` und `VDR_B.ZST`), `LINUX`, `BOOT/PAIR.ID` und `extlinux.conf` ein, prüft jede geschriebene Datei per SHA-256 sowie `avg-bootctl verify-cfg` und setzt die Startpartition wieder auf schreibgeschützt.

---

## 7. Abschluss & erster Start von der internen Festplatte

Nach erfolgreicher Installation und Rückleseprüfung erscheint die Abschlussmeldung mit Modus, A/B-Startplätzen und Betriebsart (TV-Ausgabe + Web-App bei lokaler Firmware bzw. „Nur Netzwerk“ ohne Firmware):

![Schritt 6: Abschlussmeldung nach erfolgreicher Installation und Prüfung (QEMU)](bilder/06-installation-erfolgreich.png)

1. Wählen Sie **`[2] ReelBox ausschalten (um USB-Stick sicher abzuziehen)`** (oder `[1]` zum Neustart).
2. Ziehen Sie den USB-Stick ab und starten Sie die ReelBox Avantgarde II.
3. Beim ersten Start von einer neu eingerichteten Festplatte öffnet sich automatisch die 6-Schritt-Ersteinrichtung am Fernseher (siehe [`KURZANLEITUNG.html`](KURZANLEITUNG.html)).

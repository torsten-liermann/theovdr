// SPDX-License-Identifier: GPL-2.0-only
// Interactive USB Live-Try & Safe Installer for ReelBox Avantgarde II.
// Exit codes:
//   0  = normal CLI completion
//   10 = launch Live-Try mode from USB (internal disks stay strictly read-only!)
//   11 = reboot
//   12 = poweroff
package main

import (
	"encoding/json"
	"flag"
	"fmt"
	"os"
	"os/exec"
	"regexp"
	"strings"
)

var (
	reDiagIPv4   = regexp.MustCompile(`\b(?:\d{1,3}\.){3}\d{1,3}\b`)
	reDiagIPv6   = regexp.MustCompile(`(?i)\b(?:[0-9a-f]{0,4}:){2,7}[0-9a-f]{0,4}(?:%[a-z0-9._-]+)?\b`)
	reDiagMAC    = regexp.MustCompile(`(?i)\b(?:[0-9a-f]{2}:){5}[0-9a-f]{2}\b`)
	reDiagSecret = regexp.MustCompile(`(?i)(password|passwort|passwd|secret|token|cookie|pin)\s*[:=]\s*\S+`)
	reDiagEmail  = regexp.MustCompile(`\b[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}\b`)
)

func sanitizeDiagText(in string) string {
	s := reDiagMAC.ReplaceAllString(in, "<MAC-ENTFERNT>")
	s = reDiagIPv4.ReplaceAllString(s, "<IPv4-ENTFERNT>")
	s = reDiagIPv6.ReplaceAllString(s, "<IPv6-ENTFERNT>")
	s = reDiagSecret.ReplaceAllString(s, "$1=<ENTFERNT>")
	s = reDiagEmail.ReplaceAllString(s, "<EMAIL-ENTFERNT>")
	return s
}

func formatAufnahmen(n int) string {
	switch n {
	case 0:
		return "keine Aufnahmen"
	case 1:
		return "1 Aufnahme"
	default:
		return fmt.Sprintf("%d Aufnahmen", n)
	}
}

func buildDiagnosticReport(rep SystemReport) string {
	var b strings.Builder
	fmt.Fprintf(&b, "# Diagnosebericht %s - USB-Assistent (ohne persönliche Angaben)\n", productNameVersion())
	fmt.Fprintf(&b, "# Hinweis: Keine IP-/MAC-Adressen, keine Seriennummern, keine Aufnahmenamen.\n\n")
	fmt.Fprintf(&b, "Software:        %s (%s)\n", productNameVersion(), prodSubtitle)
	fmt.Fprintf(&b, "Repository:      %s\n", productRepoURL())
	fmt.Fprintf(&b, "Hauptplatine:    %s (PCI %s, Status=%s)\n", rep.Hardware.MainboardName, rep.Hardware.MainboardID, rep.Hardware.BoardSupport)
	fmt.Fprintf(&b, "Frontpanel:      %s\n", rep.Hardware.PanelDevice)
	fmt.Fprintf(&b, "CPU / RAM:       %s / %d MiB\n", rep.Hardware.CPUModel, rep.Hardware.RAMMiB)
	fmt.Fprintf(&b, "HD-Karte PCI:    vorhanden=%v\n", rep.Hardware.HDCardPresent)
	if rep.ActiveFirmware != nil {
		fmt.Fprintf(&b, "HD-Firmware:     GEFUNDEN & GEPRÜFT (SHA-256 %s, %d B)\n", rep.ActiveFirmware.SHA256, rep.ActiveFirmware.SizeBytes)
	} else {
		fmt.Fprintf(&b, "HD-Firmware:     NICHT GEFUNDEN -> Modus 'Nur Netzwerk'\n")
	}
	fmt.Fprintf(&b, "Referenzhinweis: %s\n", rep.Hardware.Notice)
	fmt.Fprintf(&b, "PCI-IDs:         %s\n\n", strings.Join(rep.Hardware.PCIIDs, ", "))
	fmt.Fprintf(&b, "## Interne Festplatten (%d)\n", len(rep.InternalDisks))
	for _, d := range rep.InternalDisks {
		fmt.Fprintf(&b, "- %s (%s): OS=%s, Partitionen=%d, %s\n",
			d.Device, formatBytes(d.SizeBytes), d.DetectedOS, len(d.Partitions), formatAufnahmen(d.RecordingCount))
	}
	if bootRaw, err := os.ReadFile("/run/log/boot.log"); err == nil && len(bootRaw) > 0 {
		lines := strings.Split(strings.TrimRight(string(bootRaw), "\n"), "\n")
		if len(lines) > 40 {
			lines = lines[len(lines)-40:]
		}
		fmt.Fprintf(&b, "\n## Auszug USB-Startprotokoll (letzte %d Zeilen)\n%s\n", len(lines), strings.Join(lines, "\n"))
	}
	if sysRaw, err := exec.Command("logread").Output(); err == nil && len(sysRaw) > 0 {
		lines := strings.Split(strings.TrimRight(string(sysRaw), "\n"), "\n")
		if len(lines) > 60 {
			lines = lines[len(lines)-60:]
		}
		fmt.Fprintf(&b, "\n## Auszug Systemprotokoll (logread, letzte %d Zeilen)\n%s\n", len(lines), strings.Join(lines, "\n"))
	}
	return sanitizeDiagText(b.String())
}

func runMenuLoop(mux *InputMux, s Screen) int {
	for {
		renderScreen(s)
		k := mux.NextKey()
		switch k {
		case KeyUp:
			if len(s.Options) > 0 {
				s.Selected = (s.Selected + len(s.Options) - 1) % len(s.Options)
			}
		case KeyDown:
			if len(s.Options) > 0 {
				s.Selected = (s.Selected + 1) % len(s.Options)
			}
		case KeyOk:
			return s.Selected
		case KeyBack, KeyQuit:
			return -1
		case Key1:
			if len(s.Options) >= 1 {
				return 0
			}
		case Key2:
			if len(s.Options) >= 2 {
				return 1
			}
		case Key3:
			if len(s.Options) >= 3 {
				return 2
			}
		case Key4:
			if len(s.Options) >= 4 {
				return 3
			}
		case Key5:
			if len(s.Options) >= 5 {
				return 4
			}
		case Key6:
			if len(s.Options) >= 6 {
				return 5
			}
		}
	}
}

func describeDiskLines(d DiskInspection) []string {
	lines := []string{
		fmt.Sprintf("Platte:        %s (%s, %s)", d.Device, d.Model, formatBytes(d.SizeBytes)),
		fmt.Sprintf("Erkanntes OS:  %s", d.DetectedOSLabel),
	}
	if len(d.Partitions) == 0 {
		lines = append(lines, "Partitionen:   keine (leere Platte)")
	} else {
		for _, p := range d.Partitions {
			lbl := p.Label
			if lbl == "" {
				lbl = "-"
			}
			fs := p.FSType
			if fs == "" {
				fs = "unbekannt"
			}
			lines = append(lines, fmt.Sprintf("  Partition:   %s (%s, %s, Label=%s)", p.Device, formatBytes(p.SizeBytes), fs, lbl))
		}
	}
	if d.RecordingCount > 0 {
		samps := strings.Join(d.RecordingSamples, ", ")
		lines = append(lines, fmt.Sprintf("Aufnahmen:     %s (%s)", formatAufnahmen(d.RecordingCount), samps))
	} else {
		lines = append(lines, "Aufnahmen:     keine erkannt")
	}
	if d.FirmwareFound != nil {
		lines = append(lines, fmt.Sprintf("HD-Firmware:   GEFUNDEN (%s, SHA-256 %s...)", d.FirmwareFound.SourceDesc, d.FirmwareFound.SHA256[:12]))
	} else {
		lines = append(lines, "HD-Firmware:   NICHT GEFUNDEN -> Betrieb im Modus 'Nur Netzwerk'")
	}
	return lines
}

func buildMainMenuScreen(rep SystemReport) Screen {
	fwText := "NICHT GEFUNDEN -> Modus 'Nur Netzwerk' (Streaming, Web-App)"
	if rep.ActiveFirmware != nil {
		fwText = fmt.Sprintf("GEFUNDEN & GEPRÜFT (%s)", rep.ActiveFirmware.SourceDesc)
	}
	diskLine := "Keine interne Festplatte erkannt."
	if len(rep.InternalDisks) > 0 {
		d0 := rep.InternalDisks[0]
		diskLine = fmt.Sprintf("%s (%s): %s, %s",
			d0.Device, formatBytes(d0.SizeBytes), d0.DetectedOSLabel, formatAufnahmen(d0.RecordingCount))
	}
	warn := ""
	if !rep.Hardware.TestedReference {
		warn = rep.Hardware.Notice
	}

	installOpt := "Auf Festplatte installieren (mit Sicherung & zwei Bestätigungen)"
	if len(rep.InternalDisks) > 0 && rep.InternalDisks[0].DetectedOS == "installiert" {
		installOpt = "Bestehende Installation auf " + prodVersion + " aktualisieren (Daten bleiben)"
	}

	return Screen{
		Title:    productNameVersion() + " - USB-Startmenü",
		Subtitle: prodSubtitle,
		Warning:  warn,
		Lines: []string{
			"Hauptplatine: " + rep.Hardware.MainboardName,
			"HD-Firmware:  " + fwText,
			"Festplatte:   " + diskLine,
			"",
			"Empfehlung: Zuerst vom USB-Stick ausprobieren (Platte bleibt unverändert).",
		},
		Options: []string{
			"Vom USB-Stick ausprobieren (Festplatte wird NICHT geändert)",
			installOpt,
			"Hardware, Platteninhalt & Diagnosebericht anzeigen",
			"ReelBox neu starten",
			"ReelBox ausschalten",
		},
	}
}

func runInteractive(usbDir string) int {
	loadProdukt()
	mux := newInputMux()
	defer mux.Close()

	for {
		rep := inspectSystem(usbDir)
		choice := runMenuLoop(mux, buildMainMenuScreen(rep))

		switch choice {
		case 0:
			return 10
		case 1:
			if rc := runInstallWizard(mux, rep, usbDir); rc != 0 {
				return rc
			}
		case 2:
			diag := buildDiagnosticReport(rep)
			runMenuLoop(mux, Screen{
				Title:    productNameVersion() + " - Hardware & Diagnose (ohne persönliche Daten)",
				Subtitle: prodSubtitle,
				Lines:    strings.Split(strings.TrimSpace(diag), "\n"),
				Options:  []string{"Zurück zum Hauptmenü"},
			})
		case 3:
			return 11
		case 4, -1:
			return 12
		}
	}
}

func runInstallWizard(mux *InputMux, rep SystemReport, usbDir string) int {
	if len(rep.InternalDisks) == 0 {
		runMenuLoop(mux, Screen{
			Title:   productNameVersion() + " - Installation nicht möglich",
			Warning: "Keine interne Festplatte erkannt.",
			Lines:   []string{"Bitte Verkabelung prüfen oder zuerst vom USB-Stick ausprobieren."},
			Options: []string{"Zurück zum Hauptmenü"},
		})
		return 0
	}

	// Select target disk if multiple internal disks exist
	target := rep.InternalDisks[0]
	if len(rep.InternalDisks) > 1 {
		var opts []string
		for _, d := range rep.InternalDisks {
			opts = append(opts, fmt.Sprintf("%s (%s, %s, %s)",
				d.Device, formatBytes(d.SizeBytes), d.DetectedOSLabel, formatAufnahmen(d.RecordingCount)))
		}
		opts = append(opts, "Abbrechen (zurück)")
		sel := runMenuLoop(mux, Screen{
			Title:   productNameVersion() + " - Schritt 1: Zielplatte wählen",
			Lines:   []string{"Mehrere interne Festplatten gefunden. Bitte Zielplatte wählen:"},
			Options: opts,
		})
		if sel < 0 || sel >= len(rep.InternalDisks) {
			return 0
		}
		target = rep.InternalDisks[sel]
	}

	// Step 2: Offer backup onto USB before any disk change!
	backupNote := "Keine Sicherung erstellt"
	if target.DetectedOS != "leer" {
		bChoice := runMenuLoop(mux, Screen{
			Title:   productNameVersion() + " - Schritt 2: Vorhandenes System sichern?",
			Warning: "Vor einer Änderung an der Festplatte wird eine Sicherung auf USB empfohlen.",
			Lines:   describeDiskLines(target),
			Options: []string{
				"JA: Vorhandene Platte jetzt als Abbild auf USB sichern (empfohlen)",
				"Ohne Sicherung weiter zur Bestätigung",
				"Abbrechen (Platte bleibt unverändert)",
			},
		})
		if bChoice < 0 || bChoice == 2 {
			return 0
		}
		if bChoice == 0 {
			renderScreen(Screen{
				Title: productNameVersion() + " - Sicherung auf USB läuft...",
				Lines: []string{"Lese " + target.Device + " schreibgeschützt und komprimiere auf USB..."},
			})
			bres, berr := backupDiskToUSB(target, "", func(done, total int64) {
				pct := int64(0)
				if total > 0 {
					pct = (done * 100) / total
				}
				renderScreen(Screen{
					Title: productNameVersion() + " - Sicherung auf USB läuft...",
					Lines: []string{
						fmt.Sprintf("Fortschritt: %d%% (%s / %s)", pct, formatBytes(done), formatBytes(total)),
						"Bitte USB-Stick nicht abziehen.",
					},
				})
			})
			if berr != nil {
				runMenuLoop(mux, Screen{
					Title:   productNameVersion() + " - Sicherung fehlgeschlagen",
					Warning: berr.Error(),
					Lines:   []string{"Die interne Festplatte wurde NICHT verändert. Bitte größeren zweiten USB-Stick anstecken."},
					Options: []string{"Zurück zum Hauptmenü"},
				})
				return 0
			}
			backupNote = fmt.Sprintf("Sicherung erstellt (%s, %s)", bres.TargetDir, formatBytes(bres.WrittenBytes))
		}
	}

	// Determine whether existing AVGARCHIV recordings/settings can be preserved
	preserve378 := target.Has378DualLayout
	actionDesc := "Die Zielplatte wird NEU PARTITIONIERT - alle vorhandenen Daten und Aufnahmen auf dieser Platte werden GELÖSCHT!"
	if preserve378 && target.DetectedOS == "installiert" {
		actionDesc = "Bestehende Installation wird auf " + prodVersion + " aktualisiert. Alle Aufnahmen, Sender, Timer, Einstellungen und Kopplungen bleiben ERHALTEN (bisheriger Stand bleibt als Rückfall erhalten)."
	} else if preserve378 {
		actionDesc = "Bestehendes Archiv (AVGARCHIV) und vorhandene Aufnahmen bleiben ERHALTEN; Startpartition erhält das neue System mit Rückfall."
	}

	// Step 3: Confirmation #1
	lines1 := append(describeDiskLines(target),
		"Sicherung:     "+backupNote,
		"",
		actionDesc,
	)
	c1 := runMenuLoop(mux, Screen{
		Title:   productNameVersion() + " - Bestätigung 1 von 2",
		Warning: "Bitte prüfen Sie Platte, erkanntes System und Aufnahmen genau!",
		Lines:   lines1,
		Options: []string{
			"Abbrechen (Platte NICHT ändern)",
			"Weiter zu Bestätigung 2 von 2 (" + target.Device + ")",
		},
	})
	if c1 != 1 {
		return 0
	}

	// Step 4: Confirmation #2 (final irreversible gate)
	c2 := runMenuLoop(mux, Screen{
		Title:   productNameVersion() + " - Bestätigung 2 von 2 (ENDGÜLTIG)",
		Warning: actionDesc,
		Lines: []string{
			fmt.Sprintf("Zielgerät:     %s (%s, %s)", target.Device, target.Model, formatBytes(target.SizeBytes)),
			fmt.Sprintf("Bisher darauf: %s (%s)", target.DetectedOSLabel, formatAufnahmen(target.RecordingCount)),
			"Sicherung:     " + backupNote,
			"",
			"Erst nach dieser zweiten Bestätigung wird auf die interne Platte geschrieben.",
		},
		Options: []string{
			"Abbrechen (Platte NICHT ändern)",
			"JETZT ENDGÜLTIG INSTALLIEREN auf " + target.Device,
		},
	})
	if c2 != 1 {
		return 0
	}

	var logLines []string
	res, err := performInstall(InstallOptions{
		TargetDisk:      target,
		USBDir:          usbDir,
		Firmware:        rep.ActiveFirmware,
		Preserve378Data: preserve378,
		Confirm1:        true,
		Confirm2:        true,
		LogFn: func(msg string) {
			logLines = append(logLines, msg)
			renderScreen(Screen{
				Title: productNameVersion() + " - Installation läuft...",
				Lines: logLines,
			})
		},
	})
	if err != nil {
		runMenuLoop(mux, Screen{
			Title:   productNameVersion() + " - Installation fehlgeschlagen",
			Warning: err.Error(),
			Lines:   logLines,
			Options: []string{"Zurück zum Hauptmenü"},
		})
		return 0
	}

	modeLine := "TV-Ausgabe + Web-App (HD-Karten-Firmware lokal übernommen und geprüft)"
	if res.NetworkOnly {
		modeLine = "Modus 'Nur Netzwerk' (keine HD-Karten-Firmware gefunden - Web-App & Streaming)"
	}
	endChoice := runMenuLoop(mux, Screen{
		Title: productNameVersion() + " - Installation erfolgreich!",
		Lines: []string{
			fmt.Sprintf("Zielplatte:  %s (Modus: %s)", res.DiskDevice, res.Mode),
			"Startplätze: vdr_a und vdr_b (automatischer Rückfall aktiv)",
			"Betriebsart: " + modeLine,
			"",
			"Bitte jetzt den USB-Stick abziehen und die ReelBox neu starten.",
		},
		Options: []string{
			"ReelBox jetzt neu starten",
			"ReelBox ausschalten (um USB-Stick sicher abzuziehen)",
		},
	})
	if endChoice == 1 {
		return 12
	}
	return 11
}

func main() {
	var (
		usbDir          = flag.String("usb-dir", "/run/usb-ro", "Verzeichnis des eingehaengten USB-Sticks")
		preloadFW       = flag.Bool("preload-firmware", false, "Nur lesend nach verifizierter HD-Firmware suchen und nach /fw/karte.bin kopieren")
		inspectJSON     = flag.Bool("inspect-json", false, "Hardware-, Platten-, OS- und Firmware-Erkennung als JSON ausgeben (strikt ro)")
		diagnose        = flag.Bool("diagnose", false, "Anonymisierten Diagnosebericht ausgeben")
		backupDiskFlag  = flag.String("backup-disk", "", "Nicht-interaktive Sicherung der angegebenen Platte (z. B. /dev/sda)")
		backupDirFlag   = flag.String("backup-dir", "", "Zielverzeichnis fuer --backup-disk")
		installDiskFlag = flag.String("install-disk", "", "Nicht-interaktive Installation auf interne Platte (z. B. /dev/sda)")
		confirm1Flag    = flag.Bool("confirm-1", false, "Bestaetigung 1 fuer --install-disk")
		confirm2Flag    = flag.Bool("confirm-2", false, "Bestaetigung 2 fuer --install-disk")
		preserve378Flag = flag.Bool("preserve-378", true, "Aufnahmen auf vorhandener 378-Platte (AVGARCHIV) erhalten")
		extraAppendFlag = flag.String("extra-append", "", "Zusaetzliche Kernel-Bootparameter fuer Labortests")
	)
	flag.Parse()
	loadProdukt()

	if *preloadFW {
		rep := inspectSystem(*usbDir)
		if rep.ActiveFirmware != nil {
			fmt.Printf("Firmware geladen: %s (sha256=%s)\n", rep.ActiveFirmware.SourceDesc, rep.ActiveFirmware.SHA256)
		} else {
			fmt.Println("Keine verifizierte HD-Karten-Firmware gefunden -> Modus Nur Netzwerk")
		}
		return
	}

	if *inspectJSON {
		rep := inspectSystem(*usbDir)
		enc := json.NewEncoder(os.Stdout)
		enc.SetIndent("", "  ")
		_ = enc.Encode(rep)
		return
	}

	if *diagnose {
		rep := inspectSystem(*usbDir)
		fmt.Print(buildDiagnosticReport(rep))
		return
	}

	if *backupDiskFlag != "" {
		rep := inspectSystem(*usbDir)
		for _, d := range rep.InternalDisks {
			if d.Device == *backupDiskFlag {
				res, err := backupDiskToUSB(d, *backupDirFlag, nil)
				if err != nil {
					fmt.Fprintf(os.Stderr, "FEHLER Sicherung: %v\n", err)
					os.Exit(1)
				}
				enc := json.NewEncoder(os.Stdout)
				enc.SetIndent("", "  ")
				_ = enc.Encode(res)
				return
			}
		}
		fmt.Fprintf(os.Stderr, "FEHLER: Interne Platte %s nicht gefunden\n", *backupDiskFlag)
		os.Exit(2)
	}

	if *installDiskFlag != "" {
		rep := inspectSystem(*usbDir)
		for _, d := range rep.InternalDisks {
			if d.Device == *installDiskFlag {
				res, err := performInstall(InstallOptions{
					TargetDisk:      d,
					USBDir:          *usbDir,
					Firmware:        rep.ActiveFirmware,
					Preserve378Data: *preserve378Flag,
					Confirm1:        *confirm1Flag,
					Confirm2:        *confirm2Flag,
					ExtraAppendArgs: *extraAppendFlag,
					LogFn:           func(s string) { fmt.Println("[install]", s) },
				})
				if err != nil {
					fmt.Fprintf(os.Stderr, "FEHLER Installation: %v\n", err)
					os.Exit(1)
				}
				enc := json.NewEncoder(os.Stdout)
				enc.SetIndent("", "  ")
				_ = enc.Encode(res)
				return
			}
		}
		fmt.Fprintf(os.Stderr, "FEHLER: Interne Platte %s nicht gefunden\n", *installDiskFlag)
		os.Exit(2)
	}

	os.Exit(runInteractive(*usbDir))
}

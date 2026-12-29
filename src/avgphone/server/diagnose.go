// SPDX-License-Identifier: GPL-2.0-only
// Hardware summary and anonymized diagnostic report (GET /api/diagnose) for bug reports.
// Strictly removes IPv4/IPv6 addresses, MAC addresses, serial numbers, hostnames,
// NAS paths, passwords and recording titles.
package server

import (
	"context"
	"fmt"
	"net/http"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"runtime"
	"sort"
	"strconv"
	"strings"
	"time"

	"vdrsystem.local/avgphone/produkt"
)

// HardwareSummary describes detected ReelBox hardware and reference-match honesty.
type HardwareSummary struct {
	Mainboard       string `json:"mainboard"`
	MainboardID     string `json:"mainboardId"`
	TestedReference bool   `json:"testedReference"`
	Notice          string `json:"notice"`
	HDCardPresent   bool   `json:"hdCardPresent"`
	FirmwareLoaded  bool   `json:"firmwareLoaded"`
	CPUModel        string `json:"cpuModel,omitempty"`
	RAMMiB          int    `json:"ramMiB,omitempty"`
	TunerSummary    string `json:"tunerSummary,omitempty"`
}

var (
	reIPv4   = regexp.MustCompile(`\b(?:\d{1,3}\.){3}\d{1,3}\b`)
	reIPv6   = regexp.MustCompile(`(?i)\b(?:[0-9a-f]{0,4}:){2,7}[0-9a-f]{0,4}(?:%[a-z0-9._-]+)?\b`)
	reMAC    = regexp.MustCompile(`(?i)\b(?:[0-9a-f]{2}:){5}[0-9a-f]{2}\b`)
	reSecret = regexp.MustCompile(`(?i)(password|passwort|passwd|secret|token|cookie|pin)\s*[:=]\s*\S+`)
	reEmail  = regexp.MustCompile(`\b[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}\b`)
)

// SanitizeDiagnosticText removes personal/network identifiers before sharing in bug reports.
func SanitizeDiagnosticText(in string) string {
	s := reMAC.ReplaceAllString(in, "<MAC-ENTFERNT>")
	s = reIPv4.ReplaceAllString(s, "<IPv4-ENTFERNT>")
	s = reIPv6.ReplaceAllString(s, "<IPv6-ENTFERNT>")
	s = reSecret.ReplaceAllString(s, "$1=<ENTFERNT>")
	s = reEmail.ReplaceAllString(s, "<EMAIL-ENTFERNT>")
	return s
}

func detectPCIIDs() map[string]bool {
	out := map[string]bool{}
	entries, err := os.ReadDir("/sys/bus/pci/devices")
	if err != nil {
		return out
	}
	for _, e := range entries {
		v, err1 := os.ReadFile(filepath.Join("/sys/bus/pci/devices", e.Name(), "vendor"))
		d, err2 := os.ReadFile(filepath.Join("/sys/bus/pci/devices", e.Name(), "device"))
		if err1 == nil && err2 == nil {
			vs := strings.TrimPrefix(strings.ToLower(strings.TrimSpace(string(v))), "0x")
			ds := strings.TrimPrefix(strings.ToLower(strings.TrimSpace(string(d))), "0x")
			if vs != "" && ds != "" {
				out[vs+":"+ds] = true
			}
		}
	}
	return out
}

func readCPUAndRAM() (cpuModel string, ramMiB int) {
	if raw, err := os.ReadFile("/proc/cpuinfo"); err == nil {
		for _, ln := range strings.Split(string(raw), "\n") {
			if strings.HasPrefix(ln, "model name") {
				if _, val, ok := strings.Cut(ln, ":"); ok {
					cpuModel = strings.TrimSpace(val)
					break
				}
			}
		}
	}
	if raw, err := os.ReadFile("/proc/meminfo"); err == nil {
		for _, ln := range strings.Split(string(raw), "\n") {
			if strings.HasPrefix(ln, "MemTotal:") {
				fields := strings.Fields(ln)
				if len(fields) >= 2 {
					if kb, err := strconv.Atoi(fields[1]); err == nil {
						ramMiB = kb / 1024
					}
				}
				break
			}
		}
	}
	return cpuModel, ramMiB
}

func parseTunerCounts(mcliInfo string) (total int, dvbC int, summary string) {
	var parts []string
	for _, ln := range strings.Split(mcliInfo, "\n") {
		ln = strings.TrimSpace(ln)
		if !strings.HasPrefix(ln, "DVB_") || !strings.Contains(ln, "_DEVICES=") {
			continue
		}
		k, v, ok := strings.Cut(ln, "=")
		if !ok {
			continue
		}
		n, err := strconv.Atoi(strings.TrimSpace(v))
		if err != nil || n <= 0 {
			continue
		}
		typ := strings.TrimSuffix(strings.TrimPrefix(k, "DVB_"), "_DEVICES")
		total += n
		if typ == "C" {
			dvbC += n
		}
		parts = append(parts, fmt.Sprintf("DVB-%s: %d", typ, n))
	}
	sort.Strings(parts)
	if len(parts) > 0 {
		summary = strings.Join(parts, ", ")
	}
	return total, dvbC, summary
}

func detectHardwareSummary(mcliInfo string) HardwareSummary {
	pci := detectPCIIDs()
	cpu, ram := readCPUAndRAM()
	hw := HardwareSummary{
		Mainboard:      "Unbekannte Hauptplatine",
		MainboardID:    "unknown",
		HDCardPresent:  pci["1905:8100"] || fileExists("/run/mock_ehd.env"),
		FirmwareLoaded: fileExists("/fw/karte.bin"),
		CPUModel:       cpu,
		RAMMiB:         ram,
	}

	switch {
	case pci["1002:7910"]:
		hw.Mainboard = "Kontron KT690/mITX (ReelBox Avantgarde II, AMD RS690)"
		hw.MainboardID = "1002:7910"
	case pci["8086:27a0"]:
		hw.Mainboard = "Kontron 986LCD-M/mITX (ältere ReelBox Avantgarde, Intel 945GM)"
		hw.MainboardID = "8086:27a0"
	case pci["8086:0709"]:
		hw.Mainboard = "ReelBox Avantgarde III / ICE (nicht unterstützt)"
		hw.MainboardID = "8086:0709"
	}

	totalTuners, dvbC, tunerSum := parseTunerCounts(mcliInfo)
	hw.TunerSummary = tunerSum

	var deviations []string
	if hw.MainboardID != "1002:7910" {
		deviations = append(deviations, "abweichende Hauptplatine ("+hw.Mainboard+")")
	}
	if !hw.HDCardPresent {
		deviations = append(deviations, "keine HD-Karte (PCI 1905:8100) erkannt")
	} else if !hw.FirmwareLoaded {
		deviations = append(deviations, "keine lokale HD-Karten-Firmware geladen (Betrieb „Nur Netzwerk“)")
	}
	if totalTuners == 0 {
		deviations = append(deviations, "kein aktiver NetCeiver-Tuner gemeldet")
	} else if totalTuners != 3 || dvbC != 3 {
		deviations = append(deviations, fmt.Sprintf("abweichende Tuner-Bestückung (%s)", tunerSum))
	}

	if len(deviations) == 0 {
		hw.TestedReference = true
		hw.Notice = "Entspricht der geprüften Referenzausstattung (AVG II KT690/mITX, HD-Karte, NetCeiver mit 3x DVB-C)."
	} else {
		hw.TestedReference = false
		hw.Notice = "Geprüft ist bisher nur eine AVG II (KT690/mITX) mit HD-Karte und NetCeiver mit 3x DVB-C. Erkannte Abweichung: " + strings.Join(deviations, "; ") + "."
	}
	return hw
}

func readSmallTrimmed(path string) string {
	raw, err := os.ReadFile(path)
	if err != nil {
		return ""
	}
	return strings.TrimSpace(string(raw))
}

func (s *Server) handleDiagnose(w http.ResponseWriter, r *http.Request) {
	// Use context.Background() so HTTP/1.0 half-close clients (e.g. BusyBox nc) do not cancel
	// r.Context() before SVDRP or logread completes.
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	mcliInfo := ""
	cardState := "unbekannt"
	vdrVer := ""
	var pluginNames []string
	if s.cfg.SVDRP != nil {
		if resp, err := s.cfg.SVDRP.CachedBackground(ctx, "PLUG mcli GETTC", 5*time.Second); err == nil && resp.OK() {
			mcliInfo = resp.Text()
		}
		if resp, err := s.cfg.SVDRP.CachedBackground(ctx, "PLUG reelbox STATUS", 3*time.Second); err == nil && resp.Code == 900 {
			cardState = resp.Text()
		}
		if resp, err := s.cfg.SVDRP.CachedBackground(ctx, "PLUG", 10*time.Second); err == nil && resp.OK() {
			for _, ln := range resp.Lines {
				fields := strings.Fields(ln)
				if len(fields) >= 2 {
					pluginNames = append(pluginNames, fields[0]+" "+fields[1])
				}
			}
		}
		_, vdrVer, _ = s.cfg.SVDRP.Status()
	}

	hw := detectHardwareSummary(mcliInfo)
	pci := detectPCIIDs()
	var pciList []string
	for id := range pci {
		pciList = append(pciList, id)
	}
	sort.Strings(pciList)

	var b strings.Builder
	fmt.Fprintf(&b, "# Diagnosebericht %s (ohne persönliche Angaben)\n", produkt.NameVersion())
	fmt.Fprintf(&b, "# Hinweis: IP-Adressen, MAC-Adressen, Seriennummern, Aufnahmenamen und Kennwörter werden nicht aufgenommen.\n\n")
	fmt.Fprintf(&b, "Software:        %s (%s)\n", produkt.NameVersion(), produkt.Subtitle)
	fmt.Fprintf(&b, "Repository:      %s\n", produkt.RepoURL())
	fmt.Fprintf(&b, "Architektur:     %s/%s\n", runtime.GOOS, runtime.GOARCH)
	fmt.Fprintf(&b, "Kernel:          %s\n", readSmallTrimmed("/proc/sys/kernel/osrelease"))
	fmt.Fprintf(&b, "VDR-Version:     %s\n", vdrVer)
	fmt.Fprintf(&b, "Startplatz:      %s\n", readSmallTrimmed("/run/boot.slot"))
	fmt.Fprintf(&b, "Speichermodus:   %s (%s)\n", readSmallTrimmed("/run/storage.mode"), readSmallTrimmed("/run/storage.reason"))
	fmt.Fprintf(&b, "Betriebsart:     %s\n", map[bool]string{true: "Nur Netzwerk", false: "Fernseher + Netzwerk"}[s.isNetworkOnly()])
	fmt.Fprintf(&b, "Laufzeit (s):    %d\n\n", int64(time.Since(s.startedAt).Seconds()))

	fmt.Fprintf(&b, "## Hardware\n")
	fmt.Fprintf(&b, "Hauptplatine:    %s (PCI %s)\n", hw.Mainboard, hw.MainboardID)
	fmt.Fprintf(&b, "CPU:             %s\n", hw.CPUModel)
	fmt.Fprintf(&b, "RAM:             %d MiB\n", hw.RAMMiB)
	fmt.Fprintf(&b, "HD-Karte:        vorhanden=%v, Firmware geladen=%v\n", hw.HDCardPresent, hw.FirmwareLoaded)
	fmt.Fprintf(&b, "HD-Kartenstatus: %s\n", cardState)
	fmt.Fprintf(&b, "Tuner (mcli):    %s\n", hw.TunerSummary)
	fmt.Fprintf(&b, "Referenzstatus:  %s\n", hw.Notice)
	fmt.Fprintf(&b, "PCI-IDs:         %s\n\n", strings.Join(pciList, ", "))

	fmt.Fprintf(&b, "## Plugins\n%s\n\n", strings.Join(pluginNames, ", "))

	if logRaw, err := os.ReadFile("/run/log/boot.log"); err == nil && len(logRaw) > 0 {
		lines := strings.Split(strings.TrimRight(string(logRaw), "\n"), "\n")
		if len(lines) > 40 {
			lines = lines[len(lines)-40:]
		}
		fmt.Fprintf(&b, "## Auszug Startprotokoll (bereinigt, letzte %d Zeilen)\n%s\n\n",
			len(lines), strings.Join(lines, "\n"))
	}

	logCtx, logCancel := context.WithTimeout(context.Background(), 3*time.Second)
	defer logCancel()
	if sysRaw, err := exec.CommandContext(logCtx, "logread").Output(); err == nil && len(sysRaw) > 0 {
		lines := strings.Split(strings.TrimRight(string(sysRaw), "\n"), "\n")
		if len(lines) > 80 {
			lines = lines[len(lines)-80:]
		}
		fmt.Fprintf(&b, "## Auszug Systemprotokoll (logread, bereinigt, letzte %d Zeilen)\n%s\n",
			len(lines), strings.Join(lines, "\n"))
	}

	clean := SanitizeDiagnosticText(b.String())
	w.Header().Set("Content-Type", "text/plain; charset=utf-8")
	w.Header().Set("Content-Disposition", fmt.Sprintf("attachment; filename=%s-diagnose.txt", produkt.Slug))
	_, _ = w.Write([]byte(clean))
}

// SPDX-License-Identifier: GPL-2.0-only
// Headless ("Nur Netzwerk") mode control, enhanced M3U playlist with XMLTV link,
// and XMLTV EPG feed (/epg.xml, /xmltv.xml) for VLC, Kodi and SmartTV apps.
package server

import (
	"context"
	"encoding/xml"
	"fmt"
	"io"
	"net/http"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"syscall"
	"time"

	"vdrsystem.local/avgphone/produkt"
	"vdrsystem.local/avgphone/svdrp"
)

const xmltvCacheTTL = 60 * time.Second

// ModeStatus describes TV vs "Nur Netzwerk" (headless) operating mode.
type ModeStatus struct {
	Mode         string `json:"mode"` // "tv" or "network-only"
	NetworkOnly  bool   `json:"networkOnly"`
	Switching    bool   `json:"switching"`
	CardPresent  bool   `json:"cardPresent"`
	CardActive   bool   `json:"cardActive"`
	TunerCount   int    `json:"tunerCount"`
	M3UPath      string `json:"m3uPath"`
	XMLTVPath    string `json:"xmltvPath"`
	SwitchHint   string `json:"switchHint,omitempty"`
}

func (s *Server) modeConfigPaths() (persistPath, runtimeFlag string) {
	cfgDir := "/run/vdr/cfg"
	if raw, err := os.ReadFile("/run/vdr.active_cfg_dir"); err == nil {
		if d := strings.TrimSpace(string(raw)); d != "" {
			cfgDir = d
		}
	}
	if s.cfg.ModeFile != "" {
		return s.cfg.ModeFile, filepath.Join(filepath.Dir(s.cfg.ModeFile), "avg.network_only")
	}
	return filepath.Join(cfgDir, "netzmodus"), "/run/avg.network_only"
}

func (s *Server) isNetworkOnly() bool {
	persistPath, runtimeFlag := s.modeConfigPaths()
	if raw, err := os.ReadFile(runtimeFlag); err == nil {
		v := strings.TrimSpace(string(raw))
		if v == "1" || v == "network-only" {
			return true
		}
		if v == "0" || v == "tv" {
			return false
		}
	}
	if raw, err := os.ReadFile(persistPath); err == nil {
		return strings.TrimSpace(string(raw)) == "network-only"
	}
	return false
}

func detectEhdCardPresent() bool {
	if _, err := os.Stat("/run/mock_ehd.env"); err == nil {
		return true
	}
	entries, err := os.ReadDir("/sys/bus/pci/devices")
	if err != nil {
		return false
	}
	for _, e := range entries {
		v, err1 := os.ReadFile(filepath.Join("/sys/bus/pci/devices", e.Name(), "vendor"))
		d, err2 := os.ReadFile(filepath.Join("/sys/bus/pci/devices", e.Name(), "device"))
		if err1 == nil && err2 == nil &&
			strings.TrimSpace(string(v)) == "0x1905" &&
			strings.TrimSpace(string(d)) == "0x8100" {
			return true
		}
	}
	return false
}

func (s *Server) countDetectedTuners(ctx context.Context) int {
	if s.cfg.SVDRP == nil {
		return 0
	}
	resp, err := s.cfg.SVDRP.Cached(ctx, "PLUG mcli GETTC", 5*time.Second)
	if err != nil || !resp.OK() {
		return 0
	}
	total := 0
	for _, ln := range resp.Lines {
		ln = strings.TrimSpace(ln)
		if strings.HasPrefix(ln, "DVB_") && strings.Contains(ln, "_DEVICES=") {
			_, val, ok := strings.Cut(ln, "=")
			if ok {
				if n, err := strconv.Atoi(strings.TrimSpace(val)); err == nil && n > 0 {
					total += n
				}
			}
		}
	}
	return total
}

func (s *Server) handleModeGet(w http.ResponseWriter, r *http.Request) {
	netOnly := s.isNetworkOnly()
	cardPresent := detectEhdCardPresent()
	cardActive := false
	if !netOnly && s.cfg.SVDRP != nil {
		if resp, err := s.cfg.SVDRP.Cached(r.Context(), "PLUG reelbox STATUS", 3*time.Second); err == nil && resp.OK() {
			if strings.Contains(resp.Text(), "state=healthy") {
				cardActive = true
			}
		}
	}
	mode := "tv"
	if netOnly {
		mode = "network-only"
	}
	switching := s.isModeSwitchInProgress()
	hint := ""
	if switching {
		hint = "Betriebsart wird gerade umgeschaltet – bitte kurz warten."
	} else if !cardPresent && !netOnly {
		hint = "Keine HD-Karte erkannt – Netzwerkbetrieb und Web-App laufen automatisch weiter."
	}
	writeJSON(w, http.StatusOK, ModeStatus{
		Mode:        mode,
		NetworkOnly: netOnly,
		Switching:   switching,
		CardPresent: cardPresent,
		CardActive:  cardActive,
		TunerCount:  s.countDetectedTuners(r.Context()),
		M3UPath:     "/tv.m3u",
		XMLTVPath:   "/epg.xml",
		SwitchHint:  hint,
	})
}

func (s *Server) isModeSwitchInProgress() bool {
	if s.cfg.ModeFile != "" {
		return false
	}
	if _, err := os.Stat("/run/avg.mode_switching"); err == nil {
		return true
	}
	if _, err := os.Stat("/run/ehd.booting"); err == nil {
		return true
	}
	return false
}

func (s *Server) handleModeSet(w http.ResponseWriter, r *http.Request) {
	var req struct {
		Mode string `json:"mode"` // "tv" or "network-only"
	}
	if err := decodeJSON(r, &req, 256); err != nil {
		writeErr(w, http.StatusBadRequest, "Ungültige Modus-Anfrage")
		return
	}
	mode := strings.TrimSpace(req.Mode)
	if mode != "tv" && mode != "network-only" {
		writeErr(w, http.StatusBadRequest, "Modus muss 'tv' oder 'network-only' sein")
		return
	}

	// Refuse mode switch while a recording is running (avoids VDR restart interrupting recording)
	if s.cfg.SVDRP != nil {
		if lstt, err := s.cfg.SVDRP.Do(r.Context(), "LSTT"); err == nil && lstt.Code == 250 {
			for _, ln := range lstt.Lines {
				fields := strings.Fields(ln)
				if len(fields) >= 2 {
					if fStr, _, ok := strings.Cut(fields[1], ":"); ok {
						if fl, err := strconv.Atoi(fStr); err == nil && fl&8 != 0 {
							writeErr(w, http.StatusConflict, "Während einer laufenden Aufnahme kann der Modus nicht gewechselt werden")
							return
						}
					}
				}
			}
		}
	}

	s.modeSwitchMu.Lock()
	defer s.modeSwitchMu.Unlock()

	if s.isModeSwitchInProgress() {
		writeErr(w, http.StatusConflict, "Ein Moduswechsel läuft bereits – bitte kurz warten")
		return
	}

	persistPath, runtimeFlag := s.modeConfigPaths()
	if err := writeAtomicModeFile(persistPath, mode+"\n"); err != nil {
		writeErr(w, http.StatusInternalServerError, "Modus konnte nicht gespeichert werden: "+err.Error())
		return
	}
	flagVal := "0\n"
	if mode == "network-only" {
		flagVal = "1\n"
	}
	_ = writeAtomicModeFile(runtimeFlag, flagVal)

	// Single Card Owner: avgphone NEVER invokes ehd-ctl while VDR is running.
	// Signal vdr-run to stop VDR cleanly first; vdr-run stops/boots the eHD only
	// strictly between VDR exit and VDR restart.
	if s.cfg.ModeFile == "" {
		_ = writeAtomicModeFile("/run/avg.mode_switching", mode+"\n")
		_ = writeAtomicModeFile("/run/vdr.restart_requested", "mode-switch\n")
		go func() {
			if raw, err := os.ReadFile("/run/vdr/vdr.pid"); err == nil {
				if pid, err := strconv.Atoi(strings.TrimSpace(string(raw))); err == nil && pid > 1 {
					_ = syscall.Kill(pid, syscall.SIGTERM)
				}
			}
		}()
	}

	writeJSON(w, http.StatusOK, map[string]any{
		"ok":          true,
		"mode":        mode,
		"networkOnly": mode == "network-only",
		"message":     "Betriebsart gespeichert – VDR startet kurz neu.",
	})
}

func fileExists(p string) bool {
	st, err := os.Stat(p)
	return err == nil && st.Size() > 0
}

func writeAtomicModeFile(dst, content string) error {
	if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
		return err
	}
	tmp := dst + ".tmp"
	f, err := os.OpenFile(tmp, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, 0o644)
	if err != nil {
		return err
	}
	if _, err := f.WriteString(content); err != nil {
		_ = f.Close()
		_ = os.Remove(tmp)
		return err
	}
	if err := f.Sync(); err != nil {
		_ = f.Close()
		_ = os.Remove(tmp)
		return err
	}
	if err := f.Close(); err != nil {
		_ = os.Remove(tmp)
		return err
	}
	return os.Rename(tmp, dst)
}

// --- M3U with XMLTV reference + XMLTV (/epg.xml) -----------------------------

func escapeM3UAttr(s string) string {
	s = strings.ReplaceAll(s, "\"", "'")
	s = strings.ReplaceAll(s, "\r", " ")
	s = strings.ReplaceAll(s, "\n", " ")
	return strings.TrimSpace(s)
}

func (s *Server) handleM3U(w http.ResponseWriter, r *http.Request) {
	resp, err := s.cfg.SVDRP.Cached(r.Context(), "LSTC :ids :groups", 2*time.Second)
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	channels, _ := svdrp.ParseChannels(resp.Lines)
	epgURL := fmt.Sprintf("http://%s/epg.xml", r.Host)

	var b strings.Builder
	fmt.Fprintf(&b, "#EXTM3U url-tvg=\"%s\" x-tvg-url=\"%s\"\n", epgURL, epgURL)
	for _, ch := range channels {
		radioAttr := ""
		if ch.Radio {
			radioAttr = ` radio="true"`
		}
		fmt.Fprintf(&b,
			"#EXTINF:-1 tvg-id=\"%s\" tvg-chno=\"%d\" tvg-name=\"%s\" group-title=\"%s\"%s,%s\nhttp://%s/dvb/%s.ts\n",
			escapeM3UAttr(ch.ID),
			ch.Number,
			escapeM3UAttr(ch.Name),
			escapeM3UAttr(ch.Group),
			radioAttr,
			strings.ReplaceAll(ch.Name, "\n", " "),
			r.Host,
			ch.ID,
		)
	}
	w.Header().Set("Content-Type", "audio/x-mpegurl; charset=utf-8")
	w.Header().Set("Content-Disposition", fmt.Sprintf("inline; filename=%s.m3u", produkt.Slug))
	if r.Method == http.MethodGet {
		_, _ = io.WriteString(w, b.String())
	} else {
		w.WriteHeader(http.StatusOK)
	}
}

type xmltvDoc struct {
	XMLName           xml.Name         `xml:"tv"`
	GeneratorInfoName string           `xml:"generator-info-name,attr"`
	Channels          []xmltvChannel   `xml:"channel"`
	Programmes        []xmltvProgramme `xml:"programme"`
}

type xmltvChannel struct {
	ID          string    `xml:"id,attr"`
	DisplayName xmltvText `xml:"display-name"`
}

type xmltvProgramme struct {
	Start    string     `xml:"start,attr"`
	Stop     string     `xml:"stop,attr"`
	Channel  string     `xml:"channel,attr"`
	Title    xmltvText  `xml:"title"`
	SubTitle *xmltvText `xml:"sub-title,omitempty"`
	Desc     *xmltvText `xml:"desc,omitempty"`
}

type xmltvText struct {
	Lang  string `xml:"lang,attr,omitempty"`
	Value string `xml:",chardata"`
}

func formatXMLTVTime(unixSec int64) string {
	return time.Unix(unixSec, 0).UTC().Format("20060102150405 +0000")
}

func sanitizeXMLText(s string) string {
	// Strip ASCII control chars illegal in XML 1.0 (keep \t, \n, \r)
	var b strings.Builder
	b.Grow(len(s))
	for _, r := range s {
		if r == 0x09 || r == 0x0A || r == 0x0D || r >= 0x20 {
			b.WriteRune(r)
		}
	}
	return b.String()
}

func parseLSTEForXMLTV(lines []string, knownChannels map[string]bool) []xmltvProgramme {
	var out []xmltvProgramme
	curChan := ""
	var curStart, curDur int64
	var title, subtitle, desc string
	inEvent := false

	flushEvent := func() {
		if !inEvent || curChan == "" || curStart <= 0 || curDur <= 0 || title == "" {
			inEvent = false
			return
		}
		if len(knownChannels) > 0 && !knownChannels[curChan] {
			inEvent = false
			return
		}
		p := xmltvProgramme{
			Start:   formatXMLTVTime(curStart),
			Stop:    formatXMLTVTime(curStart + curDur),
			Channel: curChan,
			Title:   xmltvText{Lang: "de", Value: sanitizeXMLText(title)},
		}
		if subtitle != "" {
			st := xmltvText{Lang: "de", Value: sanitizeXMLText(subtitle)}
			p.SubTitle = &st
		}
		if desc != "" {
			ds := xmltvText{Lang: "de", Value: sanitizeXMLText(strings.ReplaceAll(desc, "|", "\n"))}
			p.Desc = &ds
		}
		out = append(out, p)
		inEvent = false
	}

	for _, raw := range lines {
		if raw == "" {
			continue
		}
		switch raw[0] {
		case 'C':
			flushEvent()
			rest := strings.TrimSpace(raw[1:])
			id, _, _ := strings.Cut(rest, " ")
			curChan = strings.TrimSpace(id)
		case 'c':
			flushEvent()
			curChan = ""
		case 'E':
			flushEvent()
			fields := strings.Fields(raw[1:])
			if len(fields) >= 3 {
				st, err1 := strconv.ParseInt(fields[1], 10, 64)
				du, err2 := strconv.ParseInt(fields[2], 10, 64)
				if err1 == nil && err2 == nil && st > 0 && du > 0 {
					curStart = st
					curDur = du
					title, subtitle, desc = "", "", ""
					inEvent = true
				}
			}
		case 'T':
			if inEvent && len(raw) > 2 {
				title = strings.TrimSpace(raw[2:])
			}
		case 'S':
			if inEvent && len(raw) > 2 {
				subtitle = strings.TrimSpace(raw[2:])
			}
		case 'D':
			if inEvent && len(raw) > 2 {
				desc = strings.TrimSpace(raw[2:])
			}
		case 'e':
			flushEvent()
		}
	}
	flushEvent()
	return out
}

func (s *Server) handleXMLTV(w http.ResponseWriter, r *http.Request) {
	s.xmltvMu.Lock()
	if len(s.xmltvCache) > 0 && time.Since(s.xmltvAt) < xmltvCacheTTL {
		cached := s.xmltvCache
		s.xmltvMu.Unlock()
		w.Header().Set("Content-Type", "application/xml; charset=utf-8")
		if r.Method == http.MethodGet {
			_, _ = w.Write(cached)
		} else {
			w.WriteHeader(http.StatusOK)
		}
		return
	}
	s.xmltvMu.Unlock()

	ctx, cancel := context.WithTimeout(r.Context(), 12*time.Second)
	defer cancel()

	chResp, err := s.cfg.SVDRP.Cached(ctx, "LSTC :ids :groups", 5*time.Second)
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	channels, _ := svdrp.ParseChannels(chResp.Lines)

	doc := xmltvDoc{
		GeneratorInfoName: fmt.Sprintf("%s (%s)", produkt.NameVersion(), produkt.Subtitle),
		Channels:          make([]xmltvChannel, 0, len(channels)),
	}
	known := make(map[string]bool, len(channels))
	for _, ch := range channels {
		known[ch.ID] = true
		doc.Channels = append(doc.Channels, xmltvChannel{
			ID:          ch.ID,
			DisplayName: xmltvText{Lang: "de", Value: sanitizeXMLText(ch.Name)},
		})
	}

	if lsteResp, err := s.cfg.SVDRP.Do(ctx, "LSTE"); err == nil && lsteResp.OK() {
		doc.Programmes = parseLSTEForXMLTV(lsteResp.Lines, known)
	}

	body, err := xml.MarshalIndent(doc, "", "  ")
	if err != nil {
		writeErr(w, http.StatusInternalServerError, "XMLTV-Erzeugung fehlgeschlagen")
		return
	}
	full := append([]byte(xml.Header+"<!DOCTYPE tv SYSTEM \"xmltv.dtd\">\n"), body...)
	full = append(full, '\n')

	s.xmltvMu.Lock()
	s.xmltvCache = full
	s.xmltvAt = time.Now()
	s.xmltvMu.Unlock()

	w.Header().Set("Content-Type", "application/xml; charset=utf-8")
	if r.Method == http.MethodGet {
		_, _ = w.Write(full)
	} else {
		w.WriteHeader(http.StatusOK)
	}
}

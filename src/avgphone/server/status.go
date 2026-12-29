// SPDX-License-Identifier: GPL-2.0-only
package server

import (
	"context"
	"encoding/json"
	"fmt"
	"net/http"
	"strconv"
	"strings"
	"time"

	"vdrsystem.local/avgphone/media"
	"vdrsystem.local/avgphone/nas"
	"vdrsystem.local/avgphone/produkt"
	"vdrsystem.local/avgphone/svdrp"
)

type camSlotStatus struct {
	Slot       int    `json:"slot"`
	Label      string `json:"label"`
	Status     string `json:"status"`
	StatusText string `json:"statusText"`
	Module     string `json:"module"`
	UseSids    int    `json:"useSids"`
	MaxSids    int    `json:"maxSids"`
}

type mcliCamsReply struct {
	Netceivers int             `json:"netceivers"`
	Slots      []camSlotStatus `json:"slots"`
}

type tunerStatus struct {
	Device   int    `json:"device"`
	Name     string `json:"name"`
	Primary  bool   `json:"primary"`
	Decoder  bool   `json:"decoder"`
	Status   string `json:"status,omitempty"`
	Strength string `json:"strength,omitempty"`
	Quality  string `json:"quality,omitempty"`
	Signal   string `json:"signal,omitempty"`
	CNR      string `json:"cnr,omitempty"`
}

func (s *Server) handleStatus(w http.ResponseWriter, r *http.Request, clientIP string) {
	// Use a short bounded context independent of TCP half-close (HTTP/1.0 nc
	// closes its write side immediately after sending the request, which makes
	// Go's net/http cancel r.Context() before SVDRP responds).
	ctx, cancel := context.WithTimeout(context.Background(), 4*time.Second)
	defer cancel()
	// Always perform a quick PING (cached 1s, background priority) to verify VDR reachability.
	pingResp, pingErr := s.cfg.SVDRP.CachedBackground(ctx, "PING", 1*time.Second)
	connected, vdrVer, lastErr := s.cfg.SVDRP.Status()
	vdrOnline := pingErr == nil && pingResp.OK()
	if !vdrOnline {
		connected = false
		if pingErr != nil {
			lastErr = pingErr.Error()
		}
	}

	var plugins []svdrp.PluginInfo
	var tuners []tunerStatus
	cams := []camSlotStatus{}
	var disk *svdrp.DiskStat
	cardStatus := map[string]string{"state": "unbekannt"}
	mcliInfo := ""
	activeRecordings := []TimerView{}
	scheduledCount := 0
	recordingCount := 0
	var recordingSeq uint64
	currentChannel := ""

	if vdrOnline {
		if resp, err := s.cfg.SVDRP.CachedBackground(ctx, "PLUG", 10*time.Second); err == nil && resp.OK() {
			plugins = svdrp.ParsePlugins(resp.Lines)
		}
		if resp, err := s.cfg.SVDRP.CachedBackground(ctx, "CHAN", 1*time.Second); err == nil && resp.OK() {
			currentChannel = resp.Text()
		}
		if resp, err := s.cfg.SVDRP.CachedBackground(ctx, "STAT DISK", 5*time.Second); err == nil && resp.OK() {
			if ds, perr := svdrp.ParseDiskStat(resp.Text()); perr == nil {
				disk = &ds
			}
		}
		if resp, err := s.avgwebCachedBackground(ctx, "LTIM", nil, 2*time.Second); err == nil && resp.Code == 900 {
			for _, line := range resp.Lines {
				var t TimerView
				if json.Unmarshal([]byte(line), &t) == nil && t.ID > 0 {
					if t.Recording {
						activeRecordings = append(activeRecordings, t)
					} else if t.Active {
						scheduledCount++
					}
				}
			}
		}
		if seq, cnt, ok := s.fetchRecordingSeq(ctx); ok {
			recordingSeq = seq
			recordingCount = cnt
		}
		// eHD card status via reelbox plugin
		if resp, err := s.cfg.SVDRP.CachedBackground(ctx, "PLUG reelbox STATUS", 2*time.Second); err == nil && resp.Code == 900 {
			cardStatus = parseKeyValues(resp.Text())
		}
		// NetCeiver tuner counts via mcli plugin (mcli GETTC returns SVDRP 215, not 900)
		if resp, err := s.cfg.SVDRP.CachedBackground(ctx, "PLUG mcli GETTC", 5*time.Second); err == nil && resp.OK() {
			mcliInfo = resp.Text()
		}
		// NetCeiver CI/CAM slot status via mcli plugin
		if resp, err := s.cfg.SVDRP.CachedBackground(ctx, "PLUG mcli CAMS", 2*time.Second); err == nil && (resp.Code == 900 || resp.OK()) {
			var cr mcliCamsReply
			if json.Unmarshal([]byte(strings.TrimSpace(resp.Text())), &cr) == nil && cr.Slots != nil {
				cams = cr.Slots
			}
		}
		// Devices & per-tuner reception via LSTD + femon
		if resp, err := s.cfg.SVDRP.CachedBackground(ctx, "LSTD", 5*time.Second); err == nil && resp.OK() {
			for _, dev := range svdrp.ParseDevices(resp.Lines) {
				ts := tunerStatus{
					Device:  dev.Number,
					Name:    dev.Name,
					Primary: dev.Primary,
					Decoder: dev.HasDecoder,
				}
				if !dev.HasDecoder {
					idx := strconv.Itoa(dev.Number - 1)
					if fr, err := s.cfg.SVDRP.CachedBackground(ctx, fmt.Sprintf("PLUG femon STAT %s", idx), 2*time.Second); err == nil && fr.Code == 900 {
						ts.Status = fr.Text()
					}
					if fr, err := s.cfg.SVDRP.CachedBackground(ctx, fmt.Sprintf("PLUG femon STRG %s", idx), 2*time.Second); err == nil && fr.Code == 900 && !strings.HasPrefix(fr.Text(), "-1 ") {
						ts.Strength = fr.Text()
					}
					if fr, err := s.cfg.SVDRP.CachedBackground(ctx, fmt.Sprintf("PLUG femon QUAL %s", idx), 2*time.Second); err == nil && fr.Code == 900 && !strings.HasPrefix(fr.Text(), "-1 ") {
						ts.Quality = fr.Text()
					}
					if fr, err := s.cfg.SVDRP.CachedBackground(ctx, fmt.Sprintf("PLUG femon SGNL %s", idx), 2*time.Second); err == nil && fr.Code == 900 {
						ts.Signal = fr.Text()
					}
					if fr, err := s.cfg.SVDRP.CachedBackground(ctx, fmt.Sprintf("PLUG femon CNRA %s", idx), 2*time.Second); err == nil && fr.Code == 900 {
						ts.CNR = fr.Text()
					}
					// Skip unallocated empty mcli placeholder devices (no name, no lock/strength/quality)
					if ts.Name == "" && ts.Status == "" && ts.Strength == "" && ts.Quality == "" {
						continue
					}
				} else {
					ts.Status = "Ausgabekarte (kein DVB-Tuner)"
				}
				tuners = append(tuners, ts)
			}
		}
	}

	var nasStat nas.Status
	if s.cfg.NAS != nil {
		nasStat = s.cfg.NAS.Status()
	} else {
		nasStat = nas.Status{Mode: "local", Phase: "idle"}
	}

	writeJSON(w, http.StatusOK, map[string]any{
		"ready":          vdrOnline,
		"vdrOnline":      vdrOnline,
		"vdrConnected":   connected,
		"vdrVersion":     vdrVer,
		"vdrError":       lastErr,
		"appVersion":     s.cfg.Version,
		"product": map[string]string{
			"name":        produkt.Name,
			"version":     produkt.Version,
			"nameVersion": produkt.NameVersion(),
			"subtitle":    produkt.Subtitle,
			"repoUrl":     produkt.RepoURL(),
		},
		"hardware":       detectHardwareSummary(mcliInfo),
		"uptimeSeconds":  int64(time.Since(s.startedAt).Seconds()),
		"currentChannel": currentChannel,
		"paired":         s.cfg.Auth.IsPaired(r, clientIP),
		"pairedSessions": s.cfg.Auth.SessionCount(),
		"viewers": map[string]any{
			"active":   s.cfg.Media.ActiveCount(),
			"max":      media.MaxViewers,
			"sessions": s.cfg.Media.ActiveSessions(),
		},
		"card":       cardStatus,
		"mcli":       mcliInfo,
		"cams":       cams,
		"tuners":     tuners,
		"disk":       disk,
		"nas":        nasStat,
		"plugins":    plugins,
		"recordings": map[string]any{
			"count":          recordingCount,
			"seq":            recordingSeq,
			"activeTimers":   activeRecordings,
			"scheduledCount": scheduledCount,
		},
	})
}

func parseKeyValues(line string) map[string]string {
	out := map[string]string{}
	for _, tok := range strings.Fields(line) {
		k, v, ok := strings.Cut(tok, "=")
		if ok {
			out[k] = v
		}
	}
	if len(out) == 0 && strings.TrimSpace(line) != "" {
		out["raw"] = strings.TrimSpace(line)
	}
	return out
}

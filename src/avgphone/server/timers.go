// SPDX-License-Identifier: GPL-2.0-only
package server

import (
	"encoding/json"
	"net/http"
	"strings"
	"time"

	"vdrsystem.local/avgphone/svdrp"
)

// TimerEventRef holds the EPG event assigned to a timer by VDR.
type TimerEventRef struct {
	EventID uint32 `json:"eventId"`
	Title   string `json:"title"`
	Start   int64  `json:"start"`
	End     int64  `json:"end"`
}

// TimerView mirrors the JSON line returned by `PLUG avgweb LTIM`.
// ID + Check (full VDR timer line) are required for every modification/deletion.
type TimerView struct {
	ID          int            `json:"id"`
	Check       string         `json:"check"`
	Flags       int            `json:"flags"`
	Active      bool           `json:"active"`
	Instant     bool           `json:"instant"`
	VPS         bool           `json:"vps"`
	Recording   bool           `json:"recording"`
	Pattern     bool           `json:"pattern,omitempty"`
	Spawned     bool           `json:"spawned,omitempty"`
	Single      bool           `json:"single,omitempty"`
	ChannelID   string         `json:"channelId"`
	ChannelName string         `json:"channelName,omitempty"`
	Day         string         `json:"day"`
	Start       string         `json:"start"`
	Stop        string         `json:"stop"`
	StartUnix   int64          `json:"startUnix,omitempty"`
	EndUnix     int64          `json:"endUnix,omitempty"`
	Priority    int            `json:"priority"`
	Lifetime    int            `json:"lifetime"`
	File        string         `json:"file"`
	Aux         string         `json:"aux,omitempty"`
	Event       *TimerEventRef `json:"event,omitempty"`
}

func (s *Server) nasOutageState() (fallbackActive, detachPending bool) {
	if s.cfg.NAS == nil {
		return false, false
	}
	st := s.cfg.NAS.Status()
	return st.FallbackActive, st.DetachPending || st.Phase == "detach_pending" || st.Phase == "unmount_failed"
}

func stripNASPrefix(val string) (string, bool) {
	v := strings.TrimSpace(val)
	if strings.EqualFold(v, "NAS") {
		return "", true
	}
	if len(v) > 4 && strings.EqualFold(v[:4], "NAS~") {
		return strings.TrimLeft(v[4:], "~"), true
	}
	return v, false
}

func (s *Server) invalidateTimersAndEPG() {
	s.cfg.SVDRP.InvalidatePrefix("PLUG avgweb LTIM", "PLUG avgweb EPG")
}

func (s *Server) handleTimersList(w http.ResponseWriter, r *http.Request) {
	resp, err := s.avgwebCached(r.Context(), "LTIM", nil, 2*time.Second)
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	if resp.Code == 901 {
		writeJSON(w, http.StatusOK, map[string]any{"timers": []TimerView{}})
		return
	}
	if resp.Code != 900 {
		writeAvgwebError(w, resp)
		return
	}
	out := make([]TimerView, 0, len(resp.Lines))
	for _, line := range resp.Lines {
		line = strings.TrimSpace(line)
		if line == "" {
			continue
		}
		var tv TimerView
		if err := json.Unmarshal([]byte(line), &tv); err != nil || tv.ID <= 0 {
			continue
		}
		out = append(out, tv)
	}
	writeJSON(w, http.StatusOK, map[string]any{"timers": out})
}

func (s *Server) handleTimerCreate(w http.ResponseWriter, r *http.Request) {
	var req struct {
		// Event-based creation via VDR's native cTimer(const cEvent *) constructor
		ChannelID string `json:"channelId"`
		EventID   uint32 `json:"eventId"`
		Start     string `json:"start"` // HHMM for manual timers
		EventAt   int64  `json:"eventStart"`
		// Manual timer fields
		Day         string `json:"day"`  // YYYY-MM-DD or MTWTFSS
		Stop        string `json:"stop"` // HHMM
		Title       string `json:"title"`
		Folder      string `json:"folder"`
		Active      *bool  `json:"active"`
		VPS         bool   `json:"vps"`
		Priority    int    `json:"priority"`
		Lifetime    int    `json:"lifetime"`
		StartUnix   int64  `json:"startUnix"`
		EndUnix     int64  `json:"endUnix"`
		MarginStart int    `json:"marginStart"`
		MarginStop  int    `json:"marginStop"`
	}
	if err := decodeJSON(r, &req, 2048); err != nil {
		writeErr(w, http.StatusBadRequest, "Ungültige Timer-Daten")
		return
	}
	chID := strings.TrimSpace(req.ChannelID)
	if chID == "" {
		writeErr(w, http.StatusBadRequest, "Senderkennung fehlt")
		return
	}

	fallbackActive, detachPending := s.nasOutageState()
	folder := strings.TrimSpace(req.Folder)
	redirected := false
	if fallbackActive || detachPending {
		if f, changed := stripNASPrefix(folder); changed {
			folder = f
			redirected = true
		}
	}

	// Event-based timer: let VDR's own cTimer(const cEvent *) apply Setup margins & VPS!
	if req.EventID > 0 {
		evStart := req.EventAt
		if evStart <= 0 {
			evStart = req.StartUnix
		}
		resp, err := s.avgwebDo(r.Context(), "NEWT_EV", map[string]any{
			"channelId": chID,
			"eventId":   req.EventID,
			"start":     evStart,
			"folder":    folder,
		})
		if err != nil {
			s.writeVDRFault(w, err)
			return
		}
		s.invalidateTimersAndEPG()
		if resp.Code != 900 {
			writeAvgwebError(w, resp)
			return
		}
		writeTimerCreated(w, resp.Text(), redirected)
		return
	}

	// Manual timer (always using Europe/Berlin for Unix timestamps)
	if req.StartUnix > 0 && req.EndUnix > req.StartUnix {
		ms := req.MarginStart
		if ms < 0 {
			ms = 0
		}
		me := req.MarginStop
		if me < 0 {
			me = 0
		}
		st := svdrp.GermanUnix(req.StartUnix - int64(ms)*60)
		en := svdrp.GermanUnix(req.EndUnix + int64(me)*60)
		req.Day = st.Format("2006-01-02")
		req.Start = st.Format("1504")
		req.Stop = en.Format("1504")
	}
	if req.Day == "" || len(req.Start) != 4 || len(req.Stop) != 4 {
		writeErr(w, http.StatusBadRequest, "Tag, Start und Ende erforderlich (YYYY-MM-DD, HHMM)")
		return
	}
	active := true
	if req.Active != nil {
		active = *req.Active
	}
	title := strings.TrimSpace(req.Title)
	if fallbackActive || detachPending {
		if t, changed := stripNASPrefix(title); changed {
			title = t
			redirected = true
		}
	}
	file := title
	if folder != "" {
		file = folder + "~" + file
	}
	spec := svdrp.FormatTimer(svdrp.Timer{
		Active:    active,
		VPS:       req.VPS,
		ChannelID: chID,
		Day:       strings.TrimSpace(req.Day),
		Start:     req.Start,
		Stop:      req.Stop,
		Priority:  req.Priority,
		Lifetime:  req.Lifetime,
		File:      file,
	})
	resp, err := s.avgwebDo(r.Context(), "NEWT", map[string]any{"spec": spec})
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	s.invalidateTimersAndEPG()
	if resp.Code != 900 {
		writeAvgwebError(w, resp)
		return
	}
	writeTimerCreated(w, resp.Text(), redirected)
}

func writeTimerCreated(w http.ResponseWriter, rawJSON string, redirected bool) {
	var out map[string]any
	if err := json.Unmarshal([]byte(rawJSON), &out); err != nil {
		writeJSON(w, http.StatusCreated, map[string]any{"raw": rawJSON})
		return
	}
	if redirected {
		out["storageNotice"] = "NAS ausgefallen – Aufnahme wird auf der internen Platte gespeichert"
	}
	writeJSON(w, http.StatusCreated, out)
}

func (s *Server) handleTimerInstant(w http.ResponseWriter, r *http.Request) {
	var req struct {
		ChannelID string `json:"channelId"`
		Title     string `json:"title"`
		Minutes   int    `json:"minutes"`
	}
	if err := decodeJSON(r, &req, 1024); err != nil || strings.TrimSpace(req.ChannelID) == "" {
		writeErr(w, http.StatusBadRequest, "Senderkennung fehlt")
		return
	}
	if req.Minutes <= 0 || req.Minutes > 480 {
		req.Minutes = 120
	}
	now := svdrp.GermanNow()
	end := now.Add(time.Duration(req.Minutes) * time.Minute)
	title := strings.TrimSpace(req.Title)
	if fb, dp := s.nasOutageState(); fb || dp {
		title, _ = stripNASPrefix(title)
	}
	if title == "" {
		title = "Sofortaufnahme"
	}
	spec := svdrp.FormatTimer(svdrp.Timer{
		Active:    true,
		Instant:   true,
		ChannelID: strings.TrimSpace(req.ChannelID),
		Day:       now.Format("2006-01-02"),
		Start:     now.Format("1504"),
		Stop:      end.Format("1504"),
		Priority:  50,
		Lifetime:  99,
		File:      title,
	})
	resp, err := s.avgwebDo(r.Context(), "NEWT", map[string]any{"spec": spec})
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	s.invalidateTimersAndEPG()
	if resp.Code != 900 {
		writeAvgwebError(w, resp)
		return
	}
	writeTimerCreated(w, resp.Text(), false)
}

func (s *Server) handleTimerUpdate(w http.ResponseWriter, r *http.Request) {
	var req struct {
		ID               int    `json:"id"`
		Check            string `json:"check"`
		ConfirmRecording bool   `json:"confirmRecording"`
		Toggle           string `json:"toggle"` // "on" | "off"
		ChannelID        string `json:"channelId"`
		Day              string `json:"day"`
		Start            string `json:"start"`
		Stop             string `json:"stop"`
		Title            string `json:"title"`
		Active           *bool  `json:"active"`
		VPS              bool   `json:"vps"`
		Priority         int    `json:"priority"`
		Lifetime         int    `json:"lifetime"`
	}
	if err := decodeJSON(r, &req, 2048); err != nil {
		writeErr(w, http.StatusBadRequest, "Ungültige Timer-Daten")
		return
	}
	if req.ID <= 0 || strings.TrimSpace(req.Check) == "" {
		writeErr(w, http.StatusBadRequest, "Timer-ID und Prüfwert (vollständige Timerzeile) erforderlich")
		return
	}
	payload := map[string]any{
		"id":             req.ID,
		"check":          strings.TrimSpace(req.Check),
		"forceRecording": req.ConfirmRecording,
	}
	if strings.EqualFold(req.Toggle, "on") || strings.EqualFold(req.Toggle, "off") {
		payload["toggle"] = strings.ToLower(req.Toggle)
	} else {
		if req.ChannelID == "" || req.Day == "" || len(req.Start) != 4 || len(req.Stop) != 4 {
			writeErr(w, http.StatusBadRequest, "Vollständige Timer-Angaben erforderlich")
			return
		}
		active := true
		if req.Active != nil {
			active = *req.Active
		}
		payload["spec"] = svdrp.FormatTimer(svdrp.Timer{
			Active:    active,
			VPS:       req.VPS,
			ChannelID: strings.TrimSpace(req.ChannelID),
			Day:       strings.TrimSpace(req.Day),
			Start:     req.Start,
			Stop:      req.Stop,
			Priority:  req.Priority,
			Lifetime:  req.Lifetime,
			File:      req.Title,
		})
	}
	resp, err := s.avgwebDo(r.Context(), "MODT", payload)
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	s.invalidateTimersAndEPG()
	if resp.Code != 900 {
		writeAvgwebError(w, resp)
		return
	}
	var out map[string]any
	_ = json.Unmarshal([]byte(resp.Text()), &out)
	writeJSON(w, http.StatusOK, out)
}

func (s *Server) handleTimerDelete(w http.ResponseWriter, r *http.Request) {
	var req struct {
		ID               int    `json:"id"`
		Check            string `json:"check"`
		ConfirmRecording bool   `json:"confirmRecording"`
	}
	if err := decodeJSON(r, &req, 2048); err != nil || req.ID <= 0 || strings.TrimSpace(req.Check) == "" {
		writeErr(w, http.StatusBadRequest, "Timer-ID und Prüfwert (vollständige Timerzeile) erforderlich")
		return
	}
	resp, err := s.avgwebDo(r.Context(), "DELT", map[string]any{
		"id":             req.ID,
		"check":          strings.TrimSpace(req.Check),
		"forceRecording": req.ConfirmRecording,
	})
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	s.invalidateTimersAndEPG()
	if resp.Code != 900 {
		writeAvgwebError(w, resp)
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{"deleted": req.ID})
}

// SPDX-License-Identifier: GPL-2.0-only
package server

import (
	"fmt"
	"net/http"
	"regexp"
	"strconv"
	"strings"
	"time"

	"vdrsystem.local/avgphone/svdrp"
)

var newSearchIDRe = regexp.MustCompile(`with new ID ([0-9]+)`)

type searchTimerView struct {
	svdrp.SearchTimer
	Identity SearchTimerIdentity `json:"identity"`
}

func (s *Server) handleSearchTimersList(w http.ResponseWriter, r *http.Request) {
	resp, err := s.cfg.SVDRP.Cached(r.Context(), "PLUG epgsearch LSTS", 2*time.Second)
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	var list []svdrp.SearchTimer
	if resp.Code == 900 {
		list = svdrp.ParseSearchTimers(resp.Lines)
	}
	views := make([]searchTimerView, 0, len(list))
	for _, st := range list {
		views = append(views, searchTimerView{
			SearchTimer: st,
			Identity:    SearchTimerIdentity{Query: st.Query, Directory: st.Directory},
		})
	}
	writeJSON(w, http.StatusOK, map[string]any{"searchTimers": views})
}

func (s *Server) handleSearchTimerCreate(w http.ResponseWriter, r *http.Request) {
	var st svdrp.SearchTimer
	if err := decodeJSON(r, &st, 4096); err != nil {
		writeErr(w, http.StatusBadRequest, "Ungültige Suchtimer-Daten")
		return
	}
	if strings.TrimSpace(st.Query) == "" {
		writeErr(w, http.StatusBadRequest, "Suchbegriff fehlt")
		return
	}
	if !st.UseTitle && !st.UseSubtitle && !st.UseDesc {
		st.UseTitle = true
		st.UseSubtitle = true
	}
	if st.MarginStart == 0 && st.MarginStop == 0 {
		st.MarginStart = 2
		st.MarginStop = 10
	}
	spec := svdrp.FormatSearchTimer(st)
	resp, err := s.cfg.SVDRP.Do(r.Context(), "PLUG epgsearch NEWS "+spec)
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	s.cfg.SVDRP.InvalidatePrefix("PLUG epgsearch", "LSTT")
	if resp.Code != 900 {
		writeErr(w, http.StatusBadRequest, resp.Text())
		return
	}
	_, _ = s.cfg.SVDRP.Do(r.Context(), "PLUG epgsearch UPDS")

	newID := -1
	if m := newSearchIDRe.FindStringSubmatch(resp.Text()); len(m) == 2 {
		newID, _ = strconv.Atoi(m[1])
	}
	st.ID = newID
	writeJSON(w, http.StatusCreated, map[string]any{
		"id":          newID,
		"searchTimer": searchTimerView{SearchTimer: st, Identity: SearchTimerIdentity{Query: st.Query, Directory: st.Directory}},
		"message":     resp.Text(),
	})
}

func (s *Server) handleSearchTimerUpdate(w http.ResponseWriter, r *http.Request) {
	idStr := strings.TrimPrefix(r.URL.Path, "/api/searchtimers/")
	idHint, _ := strconv.Atoi(idStr)
	var req struct {
		Identity *SearchTimerIdentity `json:"identity"`
		Toggle   string               `json:"toggle"` // "on" | "off"
		svdrp.SearchTimer
	}
	if err := decodeJSON(r, &req, 4096); err != nil {
		writeErr(w, http.StatusBadRequest, "Ungültige Suchtimer-Daten")
		return
	}
	live, code, err := s.resolveSearchTimer(r.Context(), idHint, req.Identity)
	if err != nil {
		s.writeResolveErr(w, code, err)
		return
	}
	var resp svdrp.Response
	if strings.EqualFold(req.Toggle, "on") || strings.EqualFold(req.Toggle, "off") {
		wantActive := strings.EqualFold(req.Toggle, "on")
		if live.Active == wantActive {
			msg := "Suchtimer ist bereits pausiert – Anzeige wird aktualisiert, keine Aktion ausgeführt."
			if wantActive {
				msg = "Suchtimer ist bereits aktiv – Anzeige wird aktualisiert, keine Aktion ausgeführt."
			}
			writeJSON(w, http.StatusConflict, map[string]any{
				"code":  "state_changed",
				"error": msg,
			})
			return
		}
		resp, err = s.cfg.SVDRP.Do(r.Context(), fmt.Sprintf("PLUG epgsearch MODS %d %s", live.ID, strings.ToUpper(req.Toggle)))
	} else {
		if strings.TrimSpace(req.Query) == "" {
			writeErr(w, http.StatusBadRequest, "Suchbegriff fehlt")
			return
		}
		req.RawFields = live.RawFields
		req.ID = live.ID
		spec := svdrp.FormatSearchTimer(req.SearchTimer)
		resp, err = s.cfg.SVDRP.Do(r.Context(), "PLUG epgsearch EDIS "+spec)
	}
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	s.cfg.SVDRP.InvalidatePrefix("PLUG epgsearch", "LSTT")
	if resp.Code != 900 {
		writeErr(w, http.StatusBadRequest, resp.Text())
		return
	}
	_, _ = s.cfg.SVDRP.Do(r.Context(), "PLUG epgsearch UPDS")
	writeJSON(w, http.StatusOK, map[string]any{"id": live.ID, "message": resp.Text()})
}

func (s *Server) handleSearchTimerDelete(w http.ResponseWriter, r *http.Request) {
	idStr := strings.TrimPrefix(r.URL.Path, "/api/searchtimers/")
	idHint, _ := strconv.Atoi(idStr)
	var req struct {
		Identity *SearchTimerIdentity `json:"identity"`
	}
	if err := decodeJSON(r, &req, 1024); err != nil {
		writeErr(w, http.StatusBadRequest, "Suchtimer-Merkmal fehlt")
		return
	}
	live, code, err := s.resolveSearchTimer(r.Context(), idHint, req.Identity)
	if err != nil {
		s.writeResolveErr(w, code, err)
		return
	}
	cmd := fmt.Sprintf("PLUG epgsearch DELS %d", live.ID)
	if r.URL.Query().Get("timers") == "1" {
		cmd += " DELT"
	}
	resp, err := s.cfg.SVDRP.Do(r.Context(), cmd)
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	s.cfg.SVDRP.InvalidatePrefix("PLUG epgsearch", "LSTT")
	if resp.Code != 900 {
		writeErr(w, http.StatusNotFound, resp.Text())
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{"deleted": live.ID})
}

func (s *Server) handleSearchTimerPreviewByID(w http.ResponseWriter, r *http.Request) {
	trimmed := strings.TrimSuffix(strings.TrimPrefix(r.URL.Path, "/api/searchtimers/"), "/preview")
	id, err := strconv.Atoi(trimmed)
	if err != nil || id < 0 {
		writeErr(w, http.StatusBadRequest, "Ungültige Suchtimer-ID")
		return
	}
	resp, err := s.cfg.SVDRP.Do(r.Context(), fmt.Sprintf("PLUG epgsearch QRYS %d", id))
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	matches := []svdrp.SearchMatch{}
	if resp.Code == 900 {
		matches = svdrp.ParseSearchMatches(resp.Lines)
	}
	writeJSON(w, http.StatusOK, map[string]any{"matches": matches})
}

func (s *Server) handleSearchTimerPreviewAdhoc(w http.ResponseWriter, r *http.Request) {
	var st svdrp.SearchTimer
	if err := decodeJSON(r, &st, 4096); err != nil || strings.TrimSpace(st.Query) == "" {
		writeErr(w, http.StatusBadRequest, "Suchbegriff fehlt")
		return
	}
	if !st.UseTitle && !st.UseSubtitle && !st.UseDesc {
		st.UseTitle = true
		st.UseSubtitle = true
	}
	spec := svdrp.FormatSearchTimer(st)
	resp, err := s.cfg.SVDRP.Do(r.Context(), "PLUG epgsearch QRYS "+spec)
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	matches := []svdrp.SearchMatch{}
	if resp.Code == 900 {
		matches = svdrp.ParseSearchMatches(resp.Lines)
	}
	writeJSON(w, http.StatusOK, map[string]any{"matches": matches})
}

// SPDX-License-Identifier: GPL-2.0-only
package server

import (
	"fmt"
	"net/http"
	"strconv"
	"strings"
	"time"

	"vdrsystem.local/avgphone/svdrp"
)

type channelView struct {
	svdrp.Channel
	Identity ChannelIdentity `json:"identity"`
}

func (s *Server) handleChannelsList(w http.ResponseWriter, r *http.Request) {
	resp, err := s.cfg.SVDRP.Cached(r.Context(), "LSTC :ids :groups", 2*time.Second)
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	var channels []svdrp.Channel
	var groups []string
	if resp.OK() {
		channels, groups = svdrp.ParseChannels(resp.Lines)
	}
	currentNum := 0
	currentName := ""
	if curResp, err := s.cfg.SVDRP.Cached(r.Context(), "CHAN", 1*time.Second); err == nil && curResp.OK() && len(curResp.Lines) > 0 {
		numStr, name, _ := strings.Cut(strings.TrimSpace(curResp.Lines[0]), " ")
		currentNum, _ = strconv.Atoi(numStr)
		currentName = strings.TrimSpace(name)
	}
	views := make([]channelView, 0, len(channels))
	for _, ch := range channels {
		views = append(views, channelView{
			Channel:  ch,
			Identity: ChannelIdentity{ChannelID: ch.ID, Name: ch.Name},
		})
	}
	writeJSON(w, http.StatusOK, map[string]any{
		"channels":       views,
		"groups":         groups,
		"currentNumber":  currentNum,
		"currentChannel": currentName,
	})
}

func (s *Server) handleChannelTune(w http.ResponseWriter, r *http.Request) {
	var req struct {
		Channel  string           `json:"channel"`
		Identity *ChannelIdentity `json:"identity"`
	}
	if err := decodeJSON(r, &req, 512); err != nil {
		writeErr(w, http.StatusBadRequest, "Sender fehlt")
		return
	}
	ch := strings.TrimSpace(req.Channel)
	if req.Identity != nil {
		live, _, code, err := s.resolveChannel(r.Context(), req.Identity)
		if err != nil {
			s.writeResolveErr(w, code, err)
			return
		}
		ch = live.ID
	}
	if ch == "" || strings.ContainsAny(ch, "\r\n") {
		writeErr(w, http.StatusBadRequest, "Ungültiger Sender")
		return
	}
	resp, err := s.cfg.SVDRP.DoPriority(r.Context(), "CHAN "+ch)
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	s.cfg.SVDRP.InvalidatePrefix("CHAN")
	if !resp.OK() {
		writeErr(w, http.StatusBadRequest, resp.Text())
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{"channel": resp.Text()})
}

func (s *Server) handleChannelMove(w http.ResponseWriter, r *http.Request) {
	var req struct {
		Identity *ChannelIdentity `json:"identity"`
		To       int              `json:"to"`
	}
	if err := decodeJSON(r, &req, 512); err != nil || req.To <= 0 {
		writeErr(w, http.StatusBadRequest, "Sender-Merkmal und Zielnummer erforderlich")
		return
	}
	live, _, code, err := s.resolveChannel(r.Context(), req.Identity)
	if err != nil {
		s.writeResolveErr(w, code, err)
		return
	}
	resp, err := s.cfg.SVDRP.Do(r.Context(), fmt.Sprintf("MOVC %d %d", live.Number, req.To))
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	s.cfg.SVDRP.InvalidatePrefix("LSTC", "CHAN")
	if !resp.OK() {
		writeErr(w, http.StatusBadRequest, resp.Text())
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{"message": resp.Text()})
}

// handleChannelFavorite moves a channel into or out of VDR's `:Favoriten` group
// using VDR's native MOVC command after freshly resolving ChannelIdentity.
func (s *Server) handleChannelFavorite(w http.ResponseWriter, r *http.Request) {
	var req struct {
		Identity *ChannelIdentity `json:"identity"`
		Favorite bool             `json:"favorite"`
	}
	if err := decodeJSON(r, &req, 512); err != nil {
		writeErr(w, http.StatusBadRequest, "Sender-Merkmal fehlt")
		return
	}
	target, channels, code, err := s.resolveChannel(r.Context(), req.Identity)
	if err != nil {
		s.writeResolveErr(w, code, err)
		return
	}
	if target.Favorite == req.Favorite {
		msg := "Sender ist bereits kein Favorit – Anzeige wird aktualisiert, keine Aktion ausgeführt."
		if req.Favorite {
			msg = "Sender ist bereits ein Favorit – Anzeige wird aktualisiert, keine Aktion ausgeführt."
		}
		writeJSON(w, http.StatusConflict, map[string]any{
			"code":  "state_changed",
			"error": msg,
		})
		return
	}
	firstNonFav := 0
	for i := range channels {
		if !channels[i].Favorite && firstNonFav == 0 {
			firstNonFav = channels[i].Number
		}
	}
	dest := 1
	if !req.Favorite {
		if firstNonFav == 0 {
			writeErr(w, http.StatusConflict, "Keine weitere Gruppe vorhanden")
			return
		}
		dest = firstNonFav
	}
	mvResp, err := s.cfg.SVDRP.Do(r.Context(), fmt.Sprintf("MOVC %d %d", target.Number, dest))
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	s.cfg.SVDRP.InvalidatePrefix("LSTC", "CHAN")
	if !mvResp.OK() {
		writeErr(w, http.StatusBadRequest, mvResp.Text())
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{"message": mvResp.Text()})
}

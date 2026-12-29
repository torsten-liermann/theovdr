// SPDX-License-Identifier: GPL-2.0-only
package server

import (
	"context"
	"errors"
	"fmt"
	"net/http"
	"strings"

	"vdrsystem.local/avgphone/svdrp"
)

// ChannelIdentity uniquely identifies a VDR channel independent of its slot number.
type ChannelIdentity struct {
	ChannelID string `json:"channelId"`
	Name      string `json:"name"`
}

func (id ChannelIdentity) valid() bool {
	return strings.TrimSpace(id.ChannelID) != "" && strings.TrimSpace(id.Name) != ""
}

// SearchTimerIdentity identifies an epgsearch rule independent of its numeric ID.
type SearchTimerIdentity struct {
	Query     string `json:"query"`
	Directory string `json:"directory"`
}

func (id SearchTimerIdentity) valid() bool {
	return strings.TrimSpace(id.Query) != ""
}

// resolveChannel queries VDR freshly (uncached LSTC :ids :groups) immediately
// before a channel mutation, compares ChannelID and Name, and returns the live channel.
func (s *Server) resolveChannel(ctx context.Context, ident *ChannelIdentity) (svdrp.Channel, []svdrp.Channel, int, error) {
	if ident == nil || !ident.valid() {
		return svdrp.Channel{}, nil, http.StatusBadRequest, errors.New("Sender-Merkmal fehlt (Kanal-ID und Sendername erforderlich)")
	}
	resp, err := s.cfg.SVDRP.Do(ctx, "LSTC :ids :groups")
	if err != nil {
		return svdrp.Channel{}, nil, http.StatusServiceUnavailable, err
	}
	if !resp.OK() {
		return svdrp.Channel{}, nil, http.StatusConflict, errors.New("Senderliste in VDR nicht verfügbar")
	}
	channels, _ := svdrp.ParseChannels(resp.Lines)
	var matched []svdrp.Channel
	for _, ch := range channels {
		if ch.ID == strings.TrimSpace(ident.ChannelID) && ch.Name == strings.TrimSpace(ident.Name) {
			matched = append(matched, ch)
		}
	}
	if len(matched) == 0 {
		return svdrp.Channel{}, channels, http.StatusConflict, errors.New("Sender stimmt nicht mehr mit VDR überein – bitte Senderliste aktualisieren")
	}
	if len(matched) > 1 {
		return svdrp.Channel{}, channels, http.StatusConflict, errors.New("Mehrere Sender passen auf dieses Merkmal – Aktion abgebrochen")
	}
	return matched[0], channels, http.StatusOK, nil
}

// resolveSearchTimer queries epgsearch freshly (uncached PLUG epgsearch LSTS)
// immediately before modifying or deleting a search timer.
func (s *Server) resolveSearchTimer(ctx context.Context, idHint int, ident *SearchTimerIdentity) (svdrp.SearchTimer, int, error) {
	if ident == nil || !ident.valid() {
		return svdrp.SearchTimer{}, http.StatusBadRequest, errors.New("Suchtimer-Merkmal fehlt (Suchbegriff erforderlich)")
	}
	resp, err := s.cfg.SVDRP.Do(ctx, "PLUG epgsearch LSTS")
	if err != nil {
		return svdrp.SearchTimer{}, http.StatusServiceUnavailable, err
	}
	if resp.Code != 900 {
		return svdrp.SearchTimer{}, http.StatusConflict, errors.New("Suchtimer existiert in epgsearch nicht mehr – bitte Ansicht aktualisieren")
	}
	list := svdrp.ParseSearchTimers(resp.Lines)
	var matched []svdrp.SearchTimer
	for _, st := range list {
		if strings.TrimSpace(st.Query) == strings.TrimSpace(ident.Query) &&
			strings.TrimSpace(st.Directory) == strings.TrimSpace(ident.Directory) {
			matched = append(matched, st)
		}
	}
	if len(matched) == 0 {
		return svdrp.SearchTimer{}, http.StatusConflict, errors.New("Suchtimer stimmt nicht mehr mit epgsearch überein – bitte Ansicht aktualisieren")
	}
	if len(matched) > 1 {
		if idHint >= 0 {
			for _, st := range matched {
				if st.ID == idHint {
					return st, http.StatusOK, nil
				}
			}
		}
		return svdrp.SearchTimer{}, http.StatusConflict, fmt.Errorf("Mehrere Suchtimer passen auf %q – Aktion abgebrochen", ident.Query)
	}
	return matched[0], http.StatusOK, nil
}

func (s *Server) writeResolveErr(w http.ResponseWriter, code int, err error) {
	if errors.Is(err, svdrp.ErrUnavailable) {
		s.writeVDRFault(w, err)
		return
	}
	if code == http.StatusConflict {
		writeJSON(w, code, map[string]any{"code": "state_changed", "error": err.Error()})
		return
	}
	writeErr(w, code, err.Error())
}

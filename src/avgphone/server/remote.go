// SPDX-License-Identifier: GPL-2.0-only
package server

import (
	"net/http"
	"strings"
)

// allowedVDRKeys restricts HITK to known VDR remote keys (never arbitrary input).
var allowedVDRKeys = map[string]string{
	"Up":          "Up",
	"Down":        "Down",
	"Left":        "Left",
	"Right":       "Right",
	"Ok":          "Ok",
	"Back":        "Back",
	"Menu":        "Menu",
	"Red":         "Red",
	"Green":       "Green",
	"Yellow":      "Yellow",
	"Blue":        "Blue",
	"0":           "0",
	"1":           "1",
	"2":           "2",
	"3":           "3",
	"4":           "4",
	"5":           "5",
	"6":           "6",
	"7":           "7",
	"8":           "8",
	"9":           "9",
	"Info":        "Info",
	"PlayPause":   "Play/Pause",
	"Play":        "Play",
	"Pause":       "Pause",
	"Stop":        "Stop",
	"Record":      "Record",
	"FastFwd":     "FastFwd",
	"FastRew":     "FastRew",
	"Next":        "Next",
	"Prev":        "Prev",
	"Power":       "Power",
	"Channel+":    "Channel+",
	"Channel-":    "Channel-",
	"PrevChannel": "PrevChannel",
	"Volume+":     "Volume+",
	"Volume-":     "Volume-",
	"Mute":        "Mute",
	"Audio":       "Audio",
	"Subtitles":   "Subtitles",
	"Schedule":    "Schedule",
	"Channels":    "Channels",
	"Timers":      "Timers",
	"Recordings":  "Recordings",
	"Setup":       "Setup",
	"Commands":    "Commands",
	"User0":       "User0",
	"User1":       "User1",
	"User2":       "User2",
	"User3":       "User3",
	"User4":       "User4",
	"User5":       "User5",
	"User6":       "User6",
	"User7":       "User7",
	"User8":       "User8",
	"User9":       "User9",
}

func (s *Server) handleKey(w http.ResponseWriter, r *http.Request) {
	var req struct {
		Key string `json:"key"`
	}
	if err := decodeJSON(r, &req, 128); err != nil {
		writeErr(w, http.StatusBadRequest, "Taste fehlt")
		return
	}
	vdrKey, ok := allowedVDRKeys[strings.TrimSpace(req.Key)]
	if !ok {
		writeErr(w, http.StatusBadRequest, "Unbekannte Taste")
		return
	}
	resp, err := s.cfg.SVDRP.DoPriority(r.Context(), "HITK "+vdrKey)
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	if !resp.OK() {
		writeErr(w, http.StatusConflict, resp.Text())
		return
	}
	if vdrKey == "Channel+" || vdrKey == "Channel-" || vdrKey == "PrevChannel" {
		s.cfg.SVDRP.InvalidatePrefix("CHAN")
	}
	writeJSON(w, http.StatusOK, map[string]any{"key": vdrKey, "message": resp.Text()})
}

func (s *Server) handleVolume(w http.ResponseWriter, r *http.Request) {
	var req struct {
		Value string `json:"value"` // "+", "-", "mute", or "0".."255"
	}
	if err := decodeJSON(r, &req, 128); err != nil {
		writeErr(w, http.StatusBadRequest, "Ungültiger Lautstärkewert")
		return
	}
	val := strings.TrimSpace(req.Value)
	if val != "+" && val != "-" && !strings.EqualFold(val, "mute") {
		if len(val) == 0 || len(val) > 3 {
			writeErr(w, http.StatusBadRequest, "Ungültiger Lautstärkewert")
			return
		}
		for _, ch := range val {
			if ch < '0' || ch > '9' {
				writeErr(w, http.StatusBadRequest, "Ungültiger Lautstärkewert")
				return
			}
		}
	}
	resp, err := s.cfg.SVDRP.DoPriority(r.Context(), "VOLU "+val)
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	if !resp.OK() {
		writeErr(w, http.StatusConflict, resp.Text())
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{"volume": resp.Text()})
}

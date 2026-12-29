// SPDX-License-Identifier: GPL-2.0-only
package server

import (
	"context"
	"encoding/json"
	"fmt"
	"net/http"
	"strings"
	"time"

	"vdrsystem.local/avgphone/svdrp"
)

// RecordingDetail mirrors the JSON line returned by `PLUG avgweb LREC`
// enriched with storage-separated bounded disk metadata (resume, marks, size).
// FileName is the sole authoritative recording identity.
type RecordingDetail struct {
	FileName        string          `json:"fileName"`
	ID              int             `json:"id"`
	RawTitle        string          `json:"rawTitle"`
	Title           string          `json:"title"`
	Folder          string          `json:"folder,omitempty"`
	ChannelID       string          `json:"channelId,omitempty"`
	ChannelName     string          `json:"channelName,omitempty"`
	Subtitle        string          `json:"subtitle,omitempty"`
	Description     string          `json:"description,omitempty"`
	Start           int64           `json:"start"`
	StartTime       string          `json:"startTime"`
	Date            string          `json:"date"`
	Time            string          `json:"time"`
	Duration        string          `json:"duration,omitempty"`
	DurationSeconds float64         `json:"durationSeconds"`
	SizeBytes       int64           `json:"sizeBytes,omitempty"`
	SizeMB          int             `json:"sizeMB,omitempty"`
	FPS             float64         `json:"fps"`
	IsPes           bool            `json:"isPes,omitempty"`
	New             bool            `json:"isNew"`
	IsEdited        bool            `json:"isEdited,omitempty"`
	HasVideo        bool            `json:"hasVideo"`
	InUse           int             `json:"inUse"`
	InUseReason     string          `json:"inUseReason,omitempty"`
	ResumeFrame     int             `json:"resumeFrame"`
	ResumeSeconds   float64         `json:"resumeSeconds"`
	Marks           []svdrp.CutMark `json:"marks"`
	EditedExists    bool            `json:"editedExists"`
	EditedFileName  string          `json:"editedFileName,omitempty"`
	OnNAS           bool            `json:"onNas,omitempty"`
	MetaTimeout     bool            `json:"metaTimeout,omitempty"`
	Dev             uint64          `json:"dev,omitempty"`
	Ino             uint64          `json:"ino,omitempty"`
}

func (s *Server) fetchRecordingSeq(ctx context.Context) (recSeq uint64, recCount int, ok bool) {
	resp, err := s.avgwebCachedBackground(ctx, "RSEQ", nil, 1*time.Second)
	if err != nil || resp.Code != 900 {
		return 0, 0, false
	}
	var rs struct {
		RecSeq   uint64 `json:"recSeq"`
		RecCount int    `json:"recCount"`
	}
	if err := json.Unmarshal([]byte(resp.Text()), &rs); err != nil || rs.RecSeq == 0 {
		return 0, 0, false
	}
	return rs.RecSeq, rs.RecCount, true
}

func (s *Server) invalidateRecordingsCache() {
	s.cfg.SVDRP.InvalidatePrefix("PLUG avgweb LREC", "PLUG avgweb RSEQ")
	s.recMu.Lock()
	s.recCacheValid = false
	s.recMu.Unlock()
}

func cloneRecordings(in []RecordingDetail) []RecordingDetail {
	out := make([]RecordingDetail, len(in))
	for i := range in {
		out[i] = in[i]
		if in[i].Marks != nil {
			out[i].Marks = append([]svdrp.CutMark(nil), in[i].Marks...)
		}
	}
	return out
}

func formatRecDisplay(rec *RecordingDetail) {
	if rec.Marks == nil {
		rec.Marks = []svdrp.CutMark{}
	}
	if rec.Start > 0 {
		t := svdrp.GermanUnix(rec.Start)
		rec.StartTime = t.Format("2006-01-02 15:04")
		rec.Date = t.Format("02.01.06")
		rec.Time = t.Format("15:04")
	}
	if rec.DurationSeconds > 0 {
		totalMin := int(rec.DurationSeconds+30) / 60
		rec.Duration = fmt.Sprintf("%d:%02d", totalMin/60, totalMin%60)
	}
}

func (s *Server) handleRecordingsList(w http.ResponseWriter, r *http.Request) {
	ctx := r.Context()
	recSeq, _, rseqOK := s.fetchRecordingSeq(ctx)
	ep := s.cfg.SVDRP.RecEpoch()

	if rseqOK {
		s.recMu.Lock()
		if s.recCacheValid && s.recCacheSeq == recSeq && s.recCacheEpoch == ep {
			// If an earlier NAS metadata read timed out, re-check after 2s so recovery is shown.
			if !s.recCacheTimeout || time.Since(s.recCacheAt) < 2*time.Second {
				cached := cloneRecordings(s.recCacheList)
				s.recMu.Unlock()
				writeJSON(w, http.StatusOK, map[string]any{"recordings": cached, "seq": recSeq})
				return
			}
		}
		s.recMu.Unlock()
	}

	var resp svdrp.Response
	var err error
	if rseqOK {
		resp, err = s.avgwebDo(ctx, "LREC", nil)
	} else {
		resp, err = s.avgwebCached(ctx, "LREC", nil, 2*time.Second)
	}
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	if resp.Code == 901 {
		if rseqOK {
			s.recMu.Lock()
			s.recCacheValid = true
			s.recCacheSeq = recSeq
			s.recCacheEpoch = ep
			s.recCacheList = []RecordingDetail{}
			s.recCacheTimeout = false
			s.recCacheAt = time.Now()
			s.recMu.Unlock()
		}
		writeJSON(w, http.StatusOK, map[string]any{"recordings": []RecordingDetail{}, "seq": recSeq})
		return
	}
	if resp.Code != 900 {
		writeAvgwebError(w, resp)
		return
	}
	out := make([]RecordingDetail, 0, len(resp.Lines))
	for _, line := range resp.Lines {
		line = strings.TrimSpace(line)
		if line == "" {
			continue
		}
		var rec RecordingDetail
		if err := json.Unmarshal([]byte(line), &rec); err != nil || rec.FileName == "" {
			continue
		}
		out = append(out, rec)
	}

	hadTimeout := s.enrichRecordingsMetadata(out)
	for i := range out {
		formatRecDisplay(&out[i])
	}

	if rseqOK {
		s.recMu.Lock()
		s.recCacheValid = true
		s.recCacheSeq = recSeq
		s.recCacheEpoch = ep
		s.recCacheList = cloneRecordings(out)
		s.recCacheTimeout = hadTimeout
		s.recCacheAt = time.Now()
		s.recMu.Unlock()
	}

	writeJSON(w, http.StatusOK, map[string]any{"recordings": out, "seq": recSeq})
}

func (s *Server) handleRecordingRename(w http.ResponseWriter, r *http.Request) {
	var req struct {
		FileName string `json:"fileName"`
		Name     string `json:"name"`
	}
	if err := decodeJSON(r, &req, 2048); err != nil {
		writeErr(w, http.StatusBadRequest, "Vollständiger Dateiname und neuer Name erforderlich")
		return
	}
	fn := strings.TrimSpace(req.FileName)
	name := strings.TrimSpace(req.Name)
	if fn == "" || name == "" || len(name) > 200 || strings.ContainsAny(name, "\r\n") || strings.Contains(name, "..") {
		writeErr(w, http.StatusBadRequest, "Ungültiger Dateiname oder neuer Name")
		return
	}
	resp, err := s.avgwebDo(r.Context(), "MOVR", map[string]any{
		"fileName": fn,
		"newName":  name,
	})
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	s.invalidateRecordingsCache()
	if resp.Code != 900 {
		writeAvgwebError(w, resp)
		return
	}
	var out map[string]any
	_ = json.Unmarshal([]byte(resp.Text()), &out)
	writeJSON(w, http.StatusOK, out)
}

func (s *Server) handleRecordingDelete(w http.ResponseWriter, r *http.Request) {
	var req struct {
		FileName string `json:"fileName"`
	}
	if err := decodeJSON(r, &req, 2048); err != nil || strings.TrimSpace(req.FileName) == "" {
		writeErr(w, http.StatusBadRequest, "Vollständiger Dateiname erforderlich")
		return
	}
	resp, err := s.avgwebDo(r.Context(), "DELR", map[string]any{
		"fileName": strings.TrimSpace(req.FileName),
	})
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	s.invalidateRecordingsCache()
	if resp.Code != 900 {
		writeAvgwebError(w, resp)
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{"deleted": true, "fileName": strings.TrimSpace(req.FileName)})
}

func (s *Server) handleRecordingMarks(w http.ResponseWriter, r *http.Request) {
	var req struct {
		FileName string          `json:"fileName"`
		Marks    []svdrp.CutMark `json:"marks"`
	}
	if err := decodeJSON(r, &req, 16384); err != nil || strings.TrimSpace(req.FileName) == "" {
		writeErr(w, http.StatusBadRequest, "Dateiname und Schnittmarken erforderlich")
		return
	}
	marks := req.Marks
	if marks == nil {
		marks = []svdrp.CutMark{}
	}
	resp, err := s.avgwebDo(r.Context(), "MARKSR", map[string]any{
		"fileName": strings.TrimSpace(req.FileName),
		"marks":    marks,
	})
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	s.invalidateRecordingsCache()
	if resp.Code != 900 {
		writeAvgwebError(w, resp)
		return
	}
	var out map[string]any
	_ = json.Unmarshal([]byte(resp.Text()), &out)
	writeJSON(w, http.StatusOK, out)
}

func (s *Server) handleRecordingCut(w http.ResponseWriter, r *http.Request) {
	var req struct {
		FileName         string `json:"fileName"`
		ConfirmOverwrite bool   `json:"confirmOverwrite"`
		EditedFileName   string `json:"editedFileName"`
	}
	if err := decodeJSON(r, &req, 2048); err != nil || strings.TrimSpace(req.FileName) == "" {
		writeErr(w, http.StatusBadRequest, "Vollständiger Dateiname erforderlich")
		return
	}
	payload := map[string]any{
		"fileName":  strings.TrimSpace(req.FileName),
		"overwrite": req.ConfirmOverwrite,
	}
	if ef := strings.TrimSpace(req.EditedFileName); ef != "" {
		payload["editedFileName"] = ef
	}
	resp, err := s.avgwebDo(r.Context(), "CUTR", payload)
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	s.invalidateRecordingsCache()
	if resp.Code != 900 {
		writeAvgwebError(w, resp)
		return
	}
	var out map[string]any
	_ = json.Unmarshal([]byte(resp.Text()), &out)
	writeJSON(w, http.StatusAccepted, out)
}

func (s *Server) handleRecordingPlayTV(w http.ResponseWriter, r *http.Request) {
	var req struct {
		FileName string `json:"fileName"`
		StartSec *int   `json:"startSec"`
	}
	if err := decodeJSON(r, &req, 2048); err != nil || strings.TrimSpace(req.FileName) == "" {
		writeErr(w, http.StatusBadRequest, "Vollständiger Dateiname erforderlich")
		return
	}
	payload := map[string]any{
		"fileName": strings.TrimSpace(req.FileName),
		"target":   "tv",
	}
	if req.StartSec != nil && *req.StartSec >= 0 {
		payload["startSec"] = *req.StartSec
	}
	resp, err := s.avgwebDo(r.Context(), "PLAYR", payload)
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	if resp.Code != 900 {
		writeAvgwebError(w, resp)
		return
	}
	var out map[string]any
	_ = json.Unmarshal([]byte(resp.Text()), &out)
	writeJSON(w, http.StatusOK, out)
}

func (s *Server) handleRecordingResume(w http.ResponseWriter, r *http.Request) {
	var req struct {
		FileName string  `json:"fileName"`
		Seconds  float64 `json:"seconds"`
	}
	if err := decodeJSON(r, &req, 2048); err != nil || strings.TrimSpace(req.FileName) == "" || req.Seconds < 0 {
		writeErr(w, http.StatusBadRequest, "Vollständiger Dateiname und Position erforderlich")
		return
	}
	resp, err := s.avgwebDo(r.Context(), "RESUMER", map[string]any{
		"fileName": strings.TrimSpace(req.FileName),
		"seconds":  req.Seconds,
	})
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	s.invalidateRecordingsCache()
	if resp.Code != 900 {
		writeAvgwebError(w, resp)
		return
	}
	var out map[string]any
	_ = json.Unmarshal([]byte(resp.Text()), &out)
	writeJSON(w, http.StatusOK, out)
}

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

	"vdrsystem.local/avgphone/svdrp"
)

type avgwebErrPayload struct {
	OK              bool   `json:"ok"`
	Code            string `json:"code"`
	Error           string `json:"error"`
	RequiresConfirm bool   `json:"requiresConfirm,omitempty"`
	InUse           int    `json:"inUse,omitempty"`
	Reason          string `json:"reason,omitempty"`
	EditedFileName  string `json:"editedFileName,omitempty"`
	Pending         bool   `json:"pending,omitempty"`
	JobID           uint64 `json:"jobId,omitempty"`
}

func (s *Server) avgwebLine(cmd string, payload any) (string, error) {
	if payload == nil {
		return "PLUG avgweb " + cmd, nil
	}
	raw, err := json.Marshal(payload)
	if err != nil {
		return "", err
	}
	if strings.ContainsAny(string(raw), "\r\n") {
		return "", fmt.Errorf("ungültige Steuerzeichen in Anfrage")
	}
	return "PLUG avgweb " + cmd + " " + string(raw), nil
}

func (s *Server) avgwebDo(ctx context.Context, cmd string, payload any) (svdrp.Response, error) {
	line, err := s.avgwebLine(cmd, payload)
	if err != nil {
		return svdrp.Response{}, err
	}
	return s.cfg.SVDRP.Do(ctx, line)
}

func (s *Server) avgwebBackground(ctx context.Context, cmd string, payload any) (svdrp.Response, error) {
	line, err := s.avgwebLine(cmd, payload)
	if err != nil {
		return svdrp.Response{}, err
	}
	return s.cfg.SVDRP.DoBackground(ctx, line)
}

func (s *Server) avgwebCached(ctx context.Context, cmd string, payload any, ttl time.Duration) (svdrp.Response, error) {
	line, err := s.avgwebLine(cmd, payload)
	if err != nil {
		return svdrp.Response{}, err
	}
	return s.cfg.SVDRP.Cached(ctx, line, ttl)
}

func (s *Server) avgwebCachedBackground(ctx context.Context, cmd string, payload any, ttl time.Duration) (svdrp.Response, error) {
	line, err := s.avgwebLine(cmd, payload)
	if err != nil {
		return svdrp.Response{}, err
	}
	return s.cfg.SVDRP.CachedBackground(ctx, line, ttl)
}

func avgwebErrorHTTPStatus(respCode int, ep avgwebErrPayload) int {
	if ep.Code == "job_pending" && ep.JobID > 0 {
		return http.StatusAccepted
	}
	if respCode == 501 {
		return http.StatusBadRequest
	}
	if ep.Code == "lock_failed" || ep.Code == "main_thread_timeout" || ep.Code == "stopping" {
		return http.StatusServiceUnavailable
	}
	return http.StatusConflict
}

func avgwebErrorMap(ep avgwebErrPayload) map[string]any {
	out := map[string]any{
		"error": ep.Error,
		"code":  ep.Code,
	}
	if ep.RequiresConfirm {
		out["requiresConfirm"] = true
	}
	if ep.InUse != 0 {
		out["inUse"] = ep.InUse
	}
	if ep.Reason != "" {
		out["reason"] = ep.Reason
	}
	if ep.EditedFileName != "" {
		out["editedFileName"] = ep.EditedFileName
	}
	if ep.Pending {
		out["pending"] = true
	}
	if ep.JobID != 0 {
		out["jobId"] = ep.JobID
	}
	return out
}

func writeAvgwebError(w http.ResponseWriter, resp svdrp.Response) {
	var ep avgwebErrPayload
	if err := json.Unmarshal([]byte(strings.TrimSpace(resp.Text())), &ep); err == nil && ep.Error != "" {
		writeJSON(w, avgwebErrorHTTPStatus(resp.Code, ep), avgwebErrorMap(ep))
		return
	}
	httpCode := http.StatusConflict
	if resp.Code == 501 {
		httpCode = http.StatusBadRequest
	} else if resp.Code == 500 || resp.Code == 550 && strings.Contains(resp.Text(), "not found") {
		httpCode = http.StatusServiceUnavailable
	}
	writeErr(w, httpCode, resp.Text())
}

// handleJobStatus polls a MainThreadHook job that outlived the initial 2s wait
// so the web app displays the genuine VDR outcome instead of leaving an error.
func (s *Server) handleJobStatus(w http.ResponseWriter, r *http.Request) {
	idStr := strings.TrimPrefix(r.URL.Path, "/api/jobs/")
	jobID, err := strconv.ParseUint(strings.TrimSpace(idStr), 10, 64)
	if err != nil || jobID == 0 {
		writeErr(w, http.StatusBadRequest, "Ungültige Auftrags-ID")
		return
	}
	resp, err := s.avgwebDo(r.Context(), "JOB", map[string]any{"jobId": jobID})
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	if resp.Code != 900 {
		writeAvgwebError(w, resp)
		return
	}
	var jr struct {
		OK        bool            `json:"ok"`
		JobID     uint64          `json:"jobId"`
		Status    string          `json:"status"`
		ReplyCode int             `json:"replyCode"`
		Reply     json.RawMessage `json:"reply"`
	}
	if err := json.Unmarshal([]byte(resp.Text()), &jr); err != nil {
		writeErr(w, http.StatusBadGateway, "Ungültige Auftragsantwort von VDR")
		return
	}
	if jr.Status == "running" {
		writeJSON(w, http.StatusOK, map[string]any{
			"status": "running",
			"jobId":  jr.JobID,
		})
		return
	}

	// Job finished (or canceled): invalidate cached lists so the UI refresh sees live VDR state.
	s.cfg.SVDRP.InvalidatePrefix("PLUG avgweb LTIM", "PLUG avgweb EPG", "PLUG avgweb LREC", "PLUG avgweb RSEQ")

	if jr.Status == "done" && jr.ReplyCode == 900 {
		var result any
		if len(jr.Reply) > 0 {
			_ = json.Unmarshal(jr.Reply, &result)
		}
		if result == nil {
			result = map[string]any{"ok": true}
		}
		writeJSON(w, http.StatusOK, map[string]any{
			"status":     "done",
			"jobId":      jr.JobID,
			"ok":         true,
			"httpStatus": http.StatusOK,
			"result":     result,
		})
		return
	}

	var ep avgwebErrPayload
	_ = json.Unmarshal(jr.Reply, &ep)
	if ep.Error == "" {
		ep.Error = "Aktion in VDR fehlgeschlagen"
		ep.Code = "vdr_error"
	}
	writeJSON(w, http.StatusOK, map[string]any{
		"status":     "done",
		"jobId":      jr.JobID,
		"ok":         false,
		"httpStatus": avgwebErrorHTTPStatus(jr.ReplyCode, ep),
		"result":     avgwebErrorMap(ep),
	})
}

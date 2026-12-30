// SPDX-License-Identifier: GPL-2.0-only
// Package server exposes the ReelBox AVG II VDR web application and JSON API.
package server

import (
	"context"
	"embed"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"time"

	"vdrsystem.local/avgphone/auth"
	"vdrsystem.local/avgphone/daten"
	"vdrsystem.local/avgphone/media"
	"vdrsystem.local/avgphone/nas"
	"vdrsystem.local/avgphone/produkt"
	"vdrsystem.local/avgphone/svdrp"
	"vdrsystem.local/avgphone/updater"
)

//go:embed web/*
var webAssets embed.FS

// Version identifies this avgphone build on the status page.
const Version = "vdrweb-1.0"

// Config configures the HTTP server.
type Config struct {
	Host             string        // Expected Host header or empty to allow any private/loopback host
	AllowAnyHost     bool          // Lab/test convenience (still rejects cross-site CSRF)
	FontDir          string        // Directory containing Lato-Regular.ttf and Lato-Heavy.ttf
	VideoDir         string        // VDR video directory for direct reading of .rec/{info,resume,marks,index}
	NASDir           string        // NAS mount directory under VideoDir (default <VideoDir>/NAS)
	ModeFile         string        // Optional path override for netzmodus ("tv" | "network-only")
	LocalMetaTimeout time.Duration // Bounded timeout for internal-disk recording metadata reads
	NASMetaTimeout   time.Duration // Bounded timeout for NAS recording metadata reads (separated from local)
	Version          string
	SVDRP            *svdrp.Client
	Auth             *auth.Manager
	Media            *media.Manager
	NAS              *nas.Client
	Daten            *daten.Manager
	Updater          *updater.Manager
	StartedAt        time.Time
}

// Server serves the web player, remote control, EPG matrix, recordings, NAS, and status.
type Server struct {
	cfg              Config
	startedAt        time.Time
	epg              *epgStore
	nasDir           string
	localMetaTimeout time.Duration
	nasMetaTimeout   time.Duration
	localMetaGate    chan struct{}
	nasMetaGate      chan struct{}
	recMu            sync.Mutex
	recCacheValid    bool
	recCacheSeq      uint64
	recCacheEpoch    uint64
	recCacheList     []RecordingDetail
	recCacheTimeout  bool
	recCacheAt       time.Time
	tvMsgMu          sync.Mutex
	lastTVMsg        time.Time
	xmltvMu          sync.Mutex
	xmltvCache       []byte
	xmltvAt          time.Time
	modeSwitchMu     sync.Mutex
}

// New creates a new HTTP Server.
func New(cfg Config) *Server {
	if cfg.FontDir == "" {
		cfg.FontDir = "/usr/share/fonts"
	}
	if cfg.VideoDir == "" {
		cfg.VideoDir = "/run/vdr/video"
	}
	if cfg.NASDir == "" {
		cfg.NASDir = filepath.Join(cfg.VideoDir, "NAS")
	}
	if cfg.LocalMetaTimeout <= 0 {
		cfg.LocalMetaTimeout = defaultLocalMetaTimeout
	}
	if cfg.NASMetaTimeout <= 0 {
		cfg.NASMetaTimeout = defaultNASMetaTimeout
	}
	if cfg.Version == "" {
		cfg.Version = Version
	}
	if cfg.StartedAt.IsZero() {
		cfg.StartedAt = time.Now()
	}
	return &Server{
		cfg:              cfg,
		startedAt:        cfg.StartedAt,
		epg:              newEPGStore(),
		nasDir:           filepath.Clean(cfg.NASDir),
		localMetaTimeout: cfg.LocalMetaTimeout,
		nasMetaTimeout:   cfg.NASMetaTimeout,
		localMetaGate:    make(chan struct{}, localMetaConcurrency),
		nasMetaGate:      make(chan struct{}, nasMetaConcurrency),
	}
}

// ServeHTTP dispatches all HTTP requests with strict security headers and
// pairing enforcement on all state-changing endpoints.
func (s *Server) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Cache-Control", "no-store")
	w.Header().Set("Content-Security-Policy",
		"default-src 'none'; script-src 'self'; style-src 'self'; connect-src 'self'; media-src 'self' blob:; font-src 'self'; img-src 'self' data:; frame-ancestors 'none'; base-uri 'none'; form-action 'none'")
	w.Header().Set("Referrer-Policy", "no-referrer")
	w.Header().Set("X-Content-Type-Options", "nosniff")

	clientIP := remoteIP(r.RemoteAddr)
	if !s.allowClientIP(clientIP) {
		writeErr(w, http.StatusForbidden, "Zugriff nur im Heimnetz erlaubt")
		return
	}
	if !s.cfg.AllowAnyHost && s.cfg.Host != "" && r.Host != s.cfg.Host {
		writeErr(w, http.StatusForbidden, "Ungültiger Host")
		return
	}

	p := r.URL.Path

	// Static web UI and fonts
	switch p {
	case "/", "/index.html":
		s.serveEmbedded(w, "web/index.html", "text/html; charset=utf-8")
		return
	case "/tv", "/tv/", "/status":
		s.serveEmbedded(w, "web/tv.html", "text/html; charset=utf-8")
		return
	case "/theme.css":
		s.serveEmbedded(w, "web/theme.css", "text/css; charset=utf-8")
		return
	case "/style.css":
		s.serveEmbedded(w, "web/style.css", "text/css; charset=utf-8")
		return
	case "/tv.js":
		s.serveEmbedded(w, "web/tv.js", "application/javascript; charset=utf-8")
		return
	case "/remote.js":
		s.serveEmbedded(w, "web/remote.js", "application/javascript; charset=utf-8")
		return
	case "/fonts/Lato-Regular.ttf", "/Regular.ttf":
		s.serveFont(w, "Lato-Regular.ttf")
		return
	case "/fonts/Lato-Heavy.ttf", "/Heavy.ttf":
		s.serveFont(w, "Lato-Heavy.ttf")
		return
	case "/fonts/DejaVuSansMono-Bold.ttf":
		s.serveFont(w, "DejaVuSansMono-Bold.ttf")
		return
	}

	// Read-only IPTV M3U + XMLTV EPG + TS relay (for VLC, Kodi and SmartTV apps via streamdev)
	if p == "/tv.m3u" && (r.Method == http.MethodGet || r.Method == http.MethodHead) {
		s.handleM3U(w, r)
		return
	}
	if (p == "/epg.xml" || p == "/xmltv.xml") && (r.Method == http.MethodGet || r.Method == http.MethodHead) {
		s.handleXMLTV(w, r)
		return
	}
	if strings.HasPrefix(p, "/dvb/") && strings.HasSuffix(p, ".ts") && (r.Method == http.MethodGet || r.Method == http.MethodHead) {
		chID := strings.TrimSuffix(strings.TrimPrefix(p, "/dvb/"), ".ts")
		s.cfg.Media.ProxyTS(w, r, chID)
		return
	}

	// HLS segments (no pairing required to watch live TV / radio / recordings)
	if strings.HasPrefix(p, "/api/media/") && (r.Method == http.MethodGet || r.Method == http.MethodHead) {
		rest := strings.TrimPrefix(p, "/api/media/")
		id, file, ok := strings.Cut(rest, "/")
		if !ok || id == "" || file == "" {
			writeErr(w, http.StatusNotFound, "Stream nicht gefunden")
			return
		}
		s.cfg.Media.ServeAsset(w, r, id, file)
		return
	}

	// Compatibility status alias
	if p == "/tv/status" && r.Method == http.MethodGet {
		s.handleStatus(w, r, clientIP)
		return
	}

	// Pairing endpoints
	switch p {
	case "/api/pair/status":
		if r.Method != http.MethodGet {
			writeErr(w, http.StatusMethodNotAllowed, "Methode nicht erlaubt")
			return
		}
		writeJSON(w, http.StatusOK, map[string]any{
			"paired":   s.cfg.Auth.IsPaired(r, clientIP),
			"sessions": s.cfg.Auth.SessionCount(),
		})
		return
	case "/api/pair":
		if r.Method != http.MethodPost {
			writeErr(w, http.StatusMethodNotAllowed, "Methode nicht erlaubt")
			return
		}
		if !auth.CheckCSRF(r, r.Host) {
			writeErr(w, http.StatusForbidden, "Ungültige Herkunft")
			return
		}
		s.handlePair(w, r, clientIP)
		return
	case "/api/unpair":
		if r.Method != http.MethodPost {
			writeErr(w, http.StatusMethodNotAllowed, "Methode nicht erlaubt")
			return
		}
		if !auth.CheckCSRF(r, r.Host) {
			writeErr(w, http.StatusForbidden, "Ungültige Herkunft")
			return
		}
		s.cfg.Auth.Unpair(r)
		auth.ClearCookie(w)
		writeJSON(w, http.StatusOK, map[string]any{"paired": false})
		return
	case "/api/pair/show-tv":
		if r.Method != http.MethodPost {
			writeErr(w, http.StatusMethodNotAllowed, "Methode nicht erlaubt")
			return
		}
		if !auth.CheckCSRF(r, r.Host) {
			writeErr(w, http.StatusForbidden, "Ungültige Herkunft")
			return
		}
		s.handleShowPairingOnTV(w, r)
		return
	case "/api/pair/qr.svg":
		if r.Method != http.MethodGet {
			writeErr(w, http.StatusMethodNotAllowed, "Methode nicht erlaubt")
			return
		}
		// Never expose QR secret to unpaired remote LAN browsers!
		if !s.cfg.Auth.IsPaired(r, clientIP) && clientIP != "127.0.0.1" && clientIP != "::1" {
			writeErr(w, http.StatusUnauthorized, "Kopplung erforderlich")
			return
		}
		svg, err := auth.RenderQRSVG(s.cfg.Auth.QRPayload(r.Host))
		if err != nil {
			writeErr(w, http.StatusInternalServerError, err.Error())
			return
		}
		w.Header().Set("Content-Type", "image/svg+xml; charset=utf-8")
		_, _ = io.WriteString(w, svg)
		return
	}

	// Watch control (viewing allowed without pairing, CSRF header still required on POST/DELETE)
	if p == "/api/watch" && r.Method == http.MethodPost {
		if !auth.CheckCSRF(r, r.Host) {
			writeErr(w, http.StatusForbidden, "Ungültige Herkunft")
			return
		}
		s.handleWatchStart(w, r)
		return
	}
	if strings.HasPrefix(p, "/api/watch/") && strings.HasSuffix(p, "/ping") && r.Method == http.MethodPost {
		if !auth.CheckCSRF(r, r.Host) {
			writeErr(w, http.StatusForbidden, "Ungültige Herkunft")
			return
		}
		id := strings.TrimSuffix(strings.TrimPrefix(p, "/api/watch/"), "/ping")
		if id == "" || strings.Contains(id, "/") {
			writeErr(w, http.StatusBadRequest, "Ungültige Stream-ID")
			return
		}
		if !s.cfg.Media.Ping(id) {
			writeErr(w, http.StatusGone, "Stream beendet")
			return
		}
		writeJSON(w, http.StatusOK, map[string]any{"ok": true})
		return
	}
	if strings.HasPrefix(p, "/api/watch/") && strings.HasSuffix(p, "/seek") && r.Method == http.MethodPost {
		if !auth.CheckCSRF(r, r.Host) {
			writeErr(w, http.StatusForbidden, "Ungültige Herkunft")
			return
		}
		s.handleWatchSeek(w, r)
		return
	}
	if strings.HasPrefix(p, "/api/watch/") && (r.Method == http.MethodDelete || r.Method == http.MethodPost) {
		if !auth.CheckCSRF(r, r.Host) {
			writeErr(w, http.StatusForbidden, "Ungültige Herkunft")
			return
		}
		id := strings.TrimPrefix(p, "/api/watch/")
		s.cfg.Media.Stop(id)
		writeJSON(w, http.StatusOK, map[string]any{"stopped": true})
		return
	}

	// Read-only GET APIs (allowed without pairing)
	if r.Method == http.MethodGet {
		switch {
		case p == "/api/status":
			s.handleStatus(w, r, clientIP)
			return
		case p == "/api/channels":
			s.handleChannelsList(w, r)
			return
		case p == "/api/epg":
			s.handleEPG(w, r)
			return
		case p == "/api/epg/event":
			s.handleEPGEventDetail(w, r)
			return
		case p == "/api/epg/timer":
			s.handleEPGEventTimer(w, r)
			return
		case p == "/api/timers":
			s.handleTimersList(w, r)
			return
		case p == "/api/searchtimers":
			s.handleSearchTimersList(w, r)
			return
		case strings.HasPrefix(p, "/api/searchtimers/") && strings.HasSuffix(p, "/preview"):
			s.handleSearchTimerPreviewByID(w, r)
			return
		case p == "/api/recordings":
			s.handleRecordingsList(w, r)
			return
		case strings.HasPrefix(p, "/api/jobs/"):
			s.handleJobStatus(w, r)
			return
		case p == "/api/nas":
			if s.cfg.NAS == nil {
				writeJSON(w, http.StatusOK, nas.Status{Mode: "local", Phase: "unavailable"})
				return
			}
			writeJSON(w, http.StatusOK, s.cfg.NAS.Status())
			return
		case p == "/api/daten":
			if s.cfg.Daten == nil {
				writeJSON(w, http.StatusOK, daten.Status{LastResult: "nicht_verfuegbar"})
				return
			}
			writeJSON(w, http.StatusOK, s.cfg.Daten.Status())
			return
		case p == "/api/update":
			if s.cfg.Updater == nil {
				writeJSON(w, http.StatusOK, updater.UpdateInfo{CurrentVersion: produkt.Version, TVConfirmOnly: true, BlockedReason: "Update-Pruefung nicht aktiv"})
				return
			}
			uCtx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
			defer cancel()
			writeJSON(w, http.StatusOK, s.cfg.Updater.Check(uCtx))
			return
		case p == "/api/mode":
			s.handleModeGet(w, r)
			return
		case p == "/api/diagnose":
			s.handleDiagnose(w, r)
			return
		default:
			writeErr(w, http.StatusNotFound, "Unbekannter Pfad")
			return
		}
	}

	// All remaining endpoints mutate VDR, TV, or system state -> require CSRF + Pairing!
	if !auth.CheckCSRF(r, r.Host) {
		writeErr(w, http.StatusForbidden, "Ungültige Herkunft")
		return
	}
	if !s.cfg.Auth.IsPaired(r, clientIP) {
		writeErr(w, http.StatusUnauthorized, "Kopplung erforderlich, um Änderungen vorzunehmen")
		return
	}

	switch {
	case p == "/api/key" && r.Method == http.MethodPost:
		s.handleKey(w, r)
	case p == "/api/volume" && r.Method == http.MethodPost:
		s.handleVolume(w, r)
	case p == "/api/channel/tune" && r.Method == http.MethodPost:
		s.handleChannelTune(w, r)
	case p == "/api/channels/favorite" && r.Method == http.MethodPost:
		s.handleChannelFavorite(w, r)
	case p == "/api/channels/move" && r.Method == http.MethodPost:
		s.handleChannelMove(w, r)
	case p == "/api/timers" && r.Method == http.MethodPost:
		s.handleTimerCreate(w, r)
	case p == "/api/timers/instant" && r.Method == http.MethodPost:
		s.handleTimerInstant(w, r)
	case (p == "/api/timers" || strings.HasPrefix(p, "/api/timers/")) && r.Method == http.MethodPut:
		s.handleTimerUpdate(w, r)
	case (p == "/api/timers" || strings.HasPrefix(p, "/api/timers/")) && r.Method == http.MethodDelete:
		s.handleTimerDelete(w, r)
	case p == "/api/searchtimers" && r.Method == http.MethodPost:
		s.handleSearchTimerCreate(w, r)
	case p == "/api/searchtimers/preview" && r.Method == http.MethodPost:
		s.handleSearchTimerPreviewAdhoc(w, r)
	case strings.HasPrefix(p, "/api/searchtimers/") && r.Method == http.MethodPut:
		s.handleSearchTimerUpdate(w, r)
	case strings.HasPrefix(p, "/api/searchtimers/") && r.Method == http.MethodDelete:
		s.handleSearchTimerDelete(w, r)
	case (p == "/api/recordings/rename" || (strings.HasPrefix(p, "/api/recordings/") && strings.HasSuffix(p, "/rename"))) && r.Method == http.MethodPost:
		s.handleRecordingRename(w, r)
	case (p == "/api/recordings/marks" || (strings.HasPrefix(p, "/api/recordings/") && strings.HasSuffix(p, "/marks"))) && r.Method == http.MethodPut:
		s.handleRecordingMarks(w, r)
	case (p == "/api/recordings/cut" || (strings.HasPrefix(p, "/api/recordings/") && strings.HasSuffix(p, "/cut"))) && r.Method == http.MethodPost:
		s.handleRecordingCut(w, r)
	case (p == "/api/recordings/play" || (strings.HasPrefix(p, "/api/recordings/") && strings.HasSuffix(p, "/play"))) && r.Method == http.MethodPost:
		s.handleRecordingPlayTV(w, r)
	case (p == "/api/recordings/resume" || (strings.HasPrefix(p, "/api/recordings/") && strings.HasSuffix(p, "/resume"))) && r.Method == http.MethodPut:
		s.handleRecordingResume(w, r)
	case (p == "/api/recordings" || strings.HasPrefix(p, "/api/recordings/")) && r.Method == http.MethodDelete:
		s.handleRecordingDelete(w, r)
	case p == "/api/nas" && r.Method == http.MethodPost:
		s.handleNAS(w, r)
	case p == "/api/daten/sync" && r.Method == http.MethodPost:
		if s.cfg.Daten == nil {
			writeErr(w, http.StatusServiceUnavailable, "Datendienst nicht aktiv")
			return
		}
		syncCtx, cancel := context.WithTimeout(context.Background(), 25*time.Second)
		defer cancel()
		st, err := s.cfg.Daten.Sync(syncCtx, true)
		if err != nil {
			writeJSON(w, http.StatusOK, map[string]any{"ok": false, "error": err.Error(), "status": st})
			return
		}
		writeJSON(w, http.StatusOK, map[string]any{"ok": true, "status": st})
	case p == "/api/mode" && r.Method == http.MethodPost:
		s.handleModeSet(w, r)
	default:
		writeErr(w, http.StatusNotFound, "Unbekannter Pfad")
	}
}

func (s *Server) serveEmbedded(w http.ResponseWriter, name, ct string) {
	data, err := webAssets.ReadFile(name)
	if err != nil {
		writeErr(w, http.StatusNotFound, "Datei nicht gefunden")
		return
	}
	if strings.HasPrefix(ct, "text/html") {
		txt := string(data)
		rep := strings.NewReplacer(
			"{{BRAND_NAME}}", produkt.Name,
			"{{BRAND_VERSION}}", produkt.Version,
			"{{BRAND_NAME_VERSION}}", produkt.NameVersion(),
			"{{BRAND_SUBTITLE}}", produkt.Subtitle,
		)
		data = []byte(rep.Replace(txt))
	}
	w.Header().Set("Content-Type", ct)
	_, _ = w.Write(data)
}

func (s *Server) serveFont(w http.ResponseWriter, file string) {
	data, err := os.ReadFile(filepath.Join(s.cfg.FontDir, file))
	if err != nil {
		writeErr(w, http.StatusNotFound, "Schrift nicht gefunden")
		return
	}
	w.Header().Set("Content-Type", "font/ttf")
	w.Header().Set("Cache-Control", "private, max-age=86400")
	_, _ = w.Write(data)
}

func (s *Server) handlePair(w http.ResponseWriter, r *http.Request, clientIP string) {
	var body struct {
		Secret string `json:"secret"`
	}
	if err := decodeJSON(r, &body, 256); err != nil {
		writeErr(w, http.StatusBadRequest, "Ungültige Kopplungsanfrage")
		return
	}
	tok, code, err := s.cfg.Auth.Pair(clientIP, body.Secret)
	if err != nil {
		writeErr(w, code, err.Error())
		return
	}
	auth.SetCookie(w, tok)
	writeJSON(w, http.StatusOK, map[string]any{
		"paired":   true,
		"sessions": s.cfg.Auth.SessionCount(),
	})
}

func (s *Server) handleShowPairingOnTV(w http.ResponseWriter, r *http.Request) {
	s.tvMsgMu.Lock()
	if time.Since(s.lastTVMsg) < 5*time.Second {
		s.tvMsgMu.Unlock()
		writeErr(w, http.StatusTooManyRequests, "Bitte kurz warten")
		return
	}
	s.lastTVMsg = time.Now()
	s.tvMsgMu.Unlock()

	msg := fmt.Sprintf("MESG Handy-Kopplungscode: %s", s.cfg.Auth.PIN())
	if _, err := s.cfg.SVDRP.Do(r.Context(), msg); err != nil {
		s.writeVDRFault(w, err)
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{"shown": true})
}

func (s *Server) handleWatchStart(w http.ResponseWriter, r *http.Request) {
	var req struct {
		Kind      string `json:"kind"`
		ChannelID string `json:"channelId"`
		FileName  string `json:"fileName"`
		StartSec  int    `json:"startSec"`
		Radio     bool   `json:"radio"`
		ReplaceID string `json:"replaceId"`
	}
	if err := decodeJSON(r, &req, 2048); err != nil {
		writeErr(w, http.StatusBadRequest, "Ungültige Abspielanfrage")
		return
	}
	var sess media.SessionInfo
	var err error
	switch req.Kind {
	case "tv", "radio", "":
		sess, err = s.cfg.Media.StartLive(req.ChannelID, req.Kind == "radio" || req.Radio, req.ReplaceID)
	case "recording":
		fn := strings.TrimSpace(req.FileName)
		if fn == "" {
			writeErr(w, http.StatusBadRequest, "Vollständiger Aufnahmedateiname erforderlich")
			return
		}
		resp, rerr := s.avgwebDo(r.Context(), "PLAYR", map[string]any{
			"fileName": fn,
			"target":   "stream",
		})
		if rerr != nil {
			s.writeVDRFault(w, rerr)
			return
		}
		if resp.Code != 900 {
			writeAvgwebError(w, resp)
			return
		}
		var meta struct {
			FileName string `json:"fileName"`
			ID       int    `json:"id"`
			Dev      uint64 `json:"dev"`
			Ino      uint64 `json:"ino"`
			HasVideo bool   `json:"hasVideo"`
		}
		if jerr := json.Unmarshal([]byte(resp.Text()), &meta); jerr != nil {
			writeErr(w, http.StatusBadGateway, "Ungültige Aufnahmeantwort von VDR")
			return
		}
		if (meta.Dev == 0 || meta.Ino == 0) && meta.FileName != "" {
			if dev, ino, ok := s.statRecordingDevIno(meta.FileName); ok {
				meta.Dev, meta.Ino = dev, ino
			}
		}
		if meta.Dev > 0 && meta.Ino > 0 {
			sess, err = s.cfg.Media.StartRecordingByKey(fmt.Sprintf("%d:%d", meta.Dev, meta.Ino), req.StartSec, req.Radio || !meta.HasVideo, req.ReplaceID)
		} else {
			sess, err = s.cfg.Media.StartRecording(meta.ID, req.StartSec, req.Radio || !meta.HasVideo, req.ReplaceID)
		}
	default:
		writeErr(w, http.StatusBadRequest, "Unbekannter Medientyp")
		return
	}
	if err != nil {
		code := http.StatusServiceUnavailable
		if errors.Is(err, media.ErrFull) {
			code = http.StatusTooManyRequests
		} else if errors.Is(err, media.ErrBadSource) {
			code = http.StatusBadRequest
		}
		writeErr(w, code, err.Error())
		return
	}
	writeJSON(w, http.StatusOK, sess)
}

func (s *Server) handleWatchSeek(w http.ResponseWriter, r *http.Request) {
	id := strings.TrimSuffix(strings.TrimPrefix(r.URL.Path, "/api/watch/"), "/seek")
	if id == "" || strings.Contains(id, "/") {
		writeErr(w, http.StatusBadRequest, "Ungültige Stream-ID")
		return
	}
	var req struct {
		StartSec int `json:"startSec"`
	}
	if err := decodeJSON(r, &req, 256); err != nil || req.StartSec < 0 {
		writeErr(w, http.StatusBadRequest, "Ungültige Sprungposition")
		return
	}
	sess, err := s.cfg.Media.SeekRecording(id, req.StartSec)
	if err != nil {
		code := http.StatusServiceUnavailable
		if errors.Is(err, media.ErrNotFound) {
			code = http.StatusNotFound
		} else if errors.Is(err, media.ErrFull) {
			code = http.StatusTooManyRequests
		}
		writeErr(w, code, err.Error())
		return
	}
	writeJSON(w, http.StatusOK, sess)
}

func (s *Server) handleNAS(w http.ResponseWriter, r *http.Request) {
	if s.cfg.NAS == nil {
		writeErr(w, http.StatusServiceUnavailable, "NAS-Dienst nicht aktiv")
		return
	}
	var req nas.Request
	if err := decodeJSON(r, &req, 1024); err != nil {
		writeErr(w, http.StatusBadRequest, "Ungültige NAS-Anfrage")
		return
	}
	st, code, err := s.cfg.NAS.Handle(req)
	if err != nil {
		writeJSON(w, code, map[string]any{"error": err.Error(), "status": st})
		return
	}
	writeJSON(w, code, st)
}

func (s *Server) allowClientIP(ipStr string) bool {
	ip := net.ParseIP(ipStr)
	if ip == nil {
		return false
	}
	return ip.IsLoopback() || ip.IsPrivate()
}

func (s *Server) writeVDRFault(w http.ResponseWriter, err error) {
	if errors.Is(err, svdrp.ErrUnavailable) {
		writeErr(w, http.StatusServiceUnavailable, "VDR ist derzeit nicht erreichbar")
		return
	}
	writeErr(w, http.StatusBadGateway, err.Error())
}

func remoteIP(addr string) string {
	host, _, err := net.SplitHostPort(addr)
	if err != nil {
		return addr
	}
	return host
}

func decodeJSON(r *http.Request, dst any, maxBytes int64) error {
	dec := json.NewDecoder(io.LimitReader(r.Body, maxBytes+1))
	dec.DisallowUnknownFields()
	if err := dec.Decode(dst); err != nil {
		return err
	}
	if dec.Decode(&struct{}{}) != io.EOF {
		return errors.New("überzählige Daten")
	}
	return nil
}

func writeJSON(w http.ResponseWriter, code int, v any) {
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	w.WriteHeader(code)
	_ = json.NewEncoder(w).Encode(v)
}

func writeErr(w http.ResponseWriter, code int, msg string) {
	writeJSON(w, code, map[string]string{"error": msg})
}

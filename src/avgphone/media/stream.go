// SPDX-License-Identifier: GPL-2.0-only
// Package media manages up to 6 concurrent viewers streaming live TV, radio,
// and VDR recordings from streamdev-server (:3000) into browser-playable fMP4-HLS
// or direct MPEG-TS relay.
//
// Recording playback uses playback-following backpressure (pacedFeed) and
// explicit segment retention: FFmpeg never outruns the viewer or deletes
// unread segments, temp RAM usage is strictly capped, seeking restarts cleanly
// at any second offset, and the FFmpeg process always terminates with the viewer.
package media

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/http/httptrace"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"
)

const (
	MaxViewers             = 6
	IdleTimeout            = 45 * time.Second // <= 1 min; browser sends heartbeat every 15s (even while paused)
	DefaultRecAheadSegs    = 6
	DefaultRecKeepBehind   = 4
	DefaultRecMaxRAMBytes  = 16 << 20 // 16 MiB hard cap per recording session
	DefaultPauseCloseDelay = 5 * time.Second
)

var (
	ErrFull        = errors.New("alle 6 Zuschauerplätze sind belegt")
	ErrNotFound    = errors.New("Stream nicht gefunden")
	ErrBadSource   = errors.New("ungültige Quelle")
	ErrUnavailable = errors.New("Streamdev nicht erreichbar")
)

var (
	validChannelID = regexp.MustCompile(`^[A-Z][0-9A-Za-z.]*-[0-9]+-[0-9]+-[0-9]+(?:-[0-9]+)?$`)
	validRecKey    = regexp.MustCompile(`^([0-9]+|[0-9]+:[0-9]+)$`)
	validAssetFile = regexp.MustCompile(`^(stream\.m3u8|init\.mp4|part[0-9]{1,7}\.m4s)$`)
)

// Kind identifies what a viewer slot is streaming.
type Kind string

const (
	KindTV        Kind = "tv"
	KindRadio     Kind = "radio"
	KindRecording Kind = "recording"
	KindLinearTS  Kind = "ts"
)

// SessionInfo describes an active viewer session.
type SessionInfo struct {
	ID         string `json:"id"`
	Kind       Kind   `json:"kind"`
	Target     string `json:"target"`
	StartPos   int    `json:"startPos,omitempty"`
	Playlist   string `json:"playlist,omitempty"`
	Radio      bool   `json:"radio,omitempty"`
	StartedAt  int64  `json:"startedAt"`
	LastActive int64  `json:"lastActive"`
}

type slot struct {
	id            string
	kind          Kind
	target        string
	recKey        string
	startPos      int
	radio         bool
	dir           string
	startedAt     time.Time
	lastActive    time.Time
	cancel        context.CancelFunc
	done          chan struct{}
	wakeCh        chan struct{}
	highestServed atomic.Int64
	ffmpegDone    atomic.Bool
	errMsg        string
}

func (s *slot) wake() {
	if s.wakeCh == nil {
		return
	}
	select {
	case s.wakeCh <- struct{}{}:
	default:
	}
}

// Config configures the media stream manager.
type Config struct {
	StreamdevAddr    string        // e.g. "127.0.0.1:3000"
	WorkDir          string        // temp dir for HLS segments (tmpfs)
	FFmpegPath       string        // e.g. "/usr/bin/reel-media" or "ffmpeg"
	MaxViewers       int           // default 6
	IdleTimeout      time.Duration // default 45s (<= 60s)
	RecAheadSegs     int           // max segments FFmpeg stays ahead of viewer (default 6)
	RecKeepBehind    int           // served segments kept behind viewer (default 4)
	RecMaxRAM        int64         // max bytes in session temp dir (default 16 MiB)
	StreamPauseClose time.Duration // close idle streamdev recording TCP socket during long pause (default 5s, < streamdev 12s write timeout)
}

// Manager coordinates up to 6 concurrent streamdev viewer sessions.
type Manager struct {
	cfg    Config
	mu     sync.Mutex
	slots  map[string]*slot
	closed bool
	stopCh chan struct{}
	wg     sync.WaitGroup
}

// NewManager creates a new media manager and starts its idle reaper.
func NewManager(cfg Config) *Manager {
	if cfg.StreamdevAddr == "" {
		cfg.StreamdevAddr = "127.0.0.1:3000"
	}
	if cfg.WorkDir == "" {
		cfg.WorkDir = os.TempDir()
	}
	if cfg.FFmpegPath == "" {
		if _, err := os.Stat("/usr/bin/reel-media"); err == nil {
			cfg.FFmpegPath = "/usr/bin/reel-media"
		} else if p, err := exec.LookPath("ffmpeg"); err == nil {
			cfg.FFmpegPath = p
		}
	}
	if cfg.MaxViewers <= 0 {
		cfg.MaxViewers = MaxViewers
	}
	if cfg.IdleTimeout <= 0 {
		cfg.IdleTimeout = IdleTimeout
	}
	if cfg.RecAheadSegs <= 0 {
		cfg.RecAheadSegs = DefaultRecAheadSegs
	}
	if cfg.RecKeepBehind <= 0 {
		cfg.RecKeepBehind = DefaultRecKeepBehind
	}
	if cfg.RecMaxRAM <= 0 {
		cfg.RecMaxRAM = DefaultRecMaxRAMBytes
	}
	if cfg.StreamPauseClose <= 0 {
		cfg.StreamPauseClose = DefaultPauseCloseDelay
	}
	m := &Manager{
		cfg:    cfg,
		slots:  make(map[string]*slot),
		stopCh: make(chan struct{}),
	}
	m.wg.Add(1)
	go m.reaper()
	return m
}

// Close stops all active viewer sessions and waits for full process & file cleanup.
func (m *Manager) Close() {
	m.mu.Lock()
	if m.closed {
		m.mu.Unlock()
		return
	}
	m.closed = true
	close(m.stopCh)
	var cancels []context.CancelFunc
	var dones []chan struct{}
	for _, s := range m.slots {
		cancels = append(cancels, s.cancel)
		dones = append(dones, s.done)
	}
	for k := range m.slots {
		delete(m.slots, k)
	}
	m.mu.Unlock()

	for _, c := range cancels {
		c()
	}
	for _, d := range dones {
		<-d
	}
	m.wg.Wait()
}

// ActiveCount returns the current number of active viewer slots.
func (m *Manager) ActiveCount() int {
	m.mu.Lock()
	defer m.mu.Unlock()
	return len(m.slots)
}

// ActiveSessions returns a snapshot of all active viewer sessions.
func (m *Manager) ActiveSessions() []SessionInfo {
	m.mu.Lock()
	defer m.mu.Unlock()
	out := make([]SessionInfo, 0, len(m.slots))
	for _, s := range m.slots {
		out = append(out, SessionInfo{
			ID:         s.id,
			Kind:       s.kind,
			Target:     s.target,
			StartPos:   s.startPos,
			Radio:      s.radio,
			StartedAt:  s.startedAt.Unix(),
			LastActive: s.lastActive.Unix(),
		})
	}
	return out
}

// StartLive opens a live TV or radio HLS session from streamdev-server.
func (m *Manager) StartLive(channelID string, radio bool, replaceID string) (SessionInfo, error) {
	if !validChannelID.MatchString(channelID) {
		return SessionInfo{}, ErrBadSource
	}
	kind := KindTV
	if radio {
		kind = KindRadio
	}
	srcURL := fmt.Sprintf("http://%s/TS/%s", m.cfg.StreamdevAddr, channelID)
	return m.startHLS(kind, channelID, "", srcURL, 0, radio, replaceID)
}

// StartRecording opens a recording HLS session from streamdev-server by numeric ID.
func (m *Manager) StartRecording(recID int, startSec int, radio bool, replaceID string) (SessionInfo, error) {
	if recID <= 0 {
		return SessionInfo{}, ErrBadSource
	}
	return m.StartRecordingByKey(strconv.Itoa(recID), startSec, radio, replaceID)
}

// StartRecordingByKey opens a recording HLS session using streamdev's numeric
// index or immutable `dev:ino` key, seeking to `startSec` via `?pos=time.<sec>`.
func (m *Manager) StartRecordingByKey(recKey string, startSec int, radio bool, replaceID string) (SessionInfo, error) {
	if !validRecKey.MatchString(recKey) {
		return SessionInfo{}, ErrBadSource
	}
	if startSec < 0 {
		startSec = 0
	}
	srcURL := fmt.Sprintf("http://%s/TS/%s.rec", m.cfg.StreamdevAddr, recKey)
	if startSec > 0 {
		srcURL += fmt.Sprintf("?pos=time.%d", startSec)
	}
	return m.startHLS(KindRecording, "rec:"+recKey, recKey, srcURL, startSec, radio, replaceID)
}

// SeekRecording restarts an active recording session at an arbitrary second
// offset, terminating the previous FFmpeg process and releasing its RAM cleanly.
func (m *Manager) SeekRecording(sessionID string, startSec int) (SessionInfo, error) {
	m.mu.Lock()
	s, ok := m.slots[sessionID]
	if !ok || s.kind != KindRecording {
		m.mu.Unlock()
		return SessionInfo{}, ErrNotFound
	}
	recKey := s.recKey
	radio := s.radio
	m.mu.Unlock()
	return m.StartRecordingByKey(recKey, startSec, radio, sessionID)
}

func (m *Manager) startHLS(kind Kind, target, recKey, srcURL string, startPos int, radio bool, replaceID string) (SessionInfo, error) {
	if m.cfg.FFmpegPath == "" {
		return SessionInfo{}, errors.New("kein Medien-Umsetzer (reel-media/ffmpeg) verfügbar")
	}
	if replaceID != "" {
		m.Stop(replaceID)
	}

	m.mu.Lock()
	if m.closed {
		m.mu.Unlock()
		return SessionInfo{}, ErrUnavailable
	}
	if len(m.slots) >= m.cfg.MaxViewers {
		m.evictIdleLocked(time.Now())
		if len(m.slots) >= m.cfg.MaxViewers {
			m.mu.Unlock()
			return SessionInfo{}, ErrFull
		}
	}
	id := randomID()
	dir, err := os.MkdirTemp(m.cfg.WorkDir, "avgstream-*")
	if err != nil {
		m.mu.Unlock()
		return SessionInfo{}, err
	}
	ctx, cancel := context.WithCancel(context.Background())
	now := time.Now()
	s := &slot{
		id:         id,
		kind:       kind,
		target:     target,
		recKey:     recKey,
		startPos:   startPos,
		radio:      radio,
		dir:        dir,
		startedAt:  now,
		lastActive: now,
		cancel:     cancel,
		done:       make(chan struct{}),
		wakeCh:     make(chan struct{}, 1),
	}
	s.highestServed.Store(-1)
	m.slots[id] = s
	m.mu.Unlock()

	go m.runHLS(ctx, s, srcURL)

	return SessionInfo{
		ID:         id,
		Kind:       kind,
		Target:     target,
		StartPos:   startPos,
		Playlist:   fmt.Sprintf("/api/media/%s/stream.m3u8", id),
		Radio:      radio,
		StartedAt:  now.Unix(),
		LastActive: now.Unix(),
	}, nil
}

// Ping records an explicit browser heartbeat for an active viewer session,
// keeping paused playback alive indefinitely without relying on segment fetches.
func (m *Manager) Ping(id string) bool {
	m.mu.Lock()
	defer m.mu.Unlock()
	s, ok := m.slots[id]
	if !ok {
		return false
	}
	s.lastActive = time.Now()
	return true
}

// Stop terminates a single viewer session by ID and waits until its FFmpeg
// process is reaped and temp directory is removed.
func (m *Manager) Stop(id string) bool {
	m.mu.Lock()
	s, ok := m.slots[id]
	if ok {
		delete(m.slots, id)
	}
	m.mu.Unlock()
	if !ok {
		return false
	}
	s.cancel()
	<-s.done
	return true
}

// ServeAsset serves `stream.m3u8`, `init.mp4`, or `partN.m4s` for a session.
func (m *Manager) ServeAsset(w http.ResponseWriter, r *http.Request, id, file string) {
	if !validAssetFile.MatchString(file) {
		http.Error(w, "Not Found", http.StatusNotFound)
		return
	}
	m.mu.Lock()
	s, ok := m.slots[id]
	if !ok {
		m.mu.Unlock()
		http.Error(w, "Gone", http.StatusGone)
		return
	}
	s.lastActive = time.Now()
	dir := s.dir
	kind := s.kind
	m.mu.Unlock()

	full := filepath.Join(dir, file)
	if file == "stream.m3u8" {
		deadline := time.Now().Add(8 * time.Second)
		for time.Now().Before(deadline) {
			if _, err := os.Stat(full); err == nil {
				break
			}
			select {
			case <-s.done:
				http.Error(w, "Stream beendet", http.StatusServiceUnavailable)
				return
			case <-r.Context().Done():
				return
			case <-time.After(80 * time.Millisecond):
			}
		}
		if kind == KindRecording {
			s.wake()
			m.serveFilteredRecordingPlaylist(w, dir, full)
			return
		}
	}

	if kind == KindRecording && strings.HasPrefix(file, "part") && strings.HasSuffix(file, ".m4s") {
		if n, ok := parseSegNum(file); ok {
			for {
				cur := s.highestServed.Load()
				if int64(n) <= cur || s.highestServed.CompareAndSwap(cur, int64(n)) {
					break
				}
			}
		}
	}

	f, err := os.Open(full)
	if err != nil {
		http.Error(w, "Not Found", http.StatusNotFound)
		return
	}
	defer f.Close()
	st, err := f.Stat()
	if err != nil || !st.Mode().IsRegular() || st.Size() > 24<<20 {
		http.Error(w, "Unavailable", http.StatusServiceUnavailable)
		return
	}

	ct := map[string]string{
		".m3u8": "application/vnd.apple.mpegurl",
		".mp4":  "video/mp4",
		".m4s":  "video/iso.segment",
	}[filepath.Ext(file)]
	w.Header().Set("Content-Type", ct)
	w.Header().Set("Cache-Control", "no-store")
	http.ServeContent(w, r, file, time.Time{}, f)

	// After serving a recording segment, prune only safely consumed older segments
	// (leaving RecKeepBehind intact) and wake the paced feeder so FFmpeg tracks playback.
	if kind == KindRecording && strings.HasPrefix(file, "part") && strings.HasSuffix(file, ".m4s") {
		m.pruneConsumedSegments(s)
		s.wake()
	}
}

// serveFilteredRecordingPlaylist serves FFmpeg's recording playlist filtered to
// only still-present segments (updating EXT-X-MEDIA-SEQUENCE accordingly), so
// players never see references to already-consumed & pruned segments.
func (m *Manager) serveFilteredRecordingPlaylist(w http.ResponseWriter, dir, playlistPath string) {
	raw, err := os.ReadFile(playlistPath)
	if err != nil {
		http.Error(w, "Not Found", http.StatusNotFound)
		return
	}
	entries, _ := os.ReadDir(dir)
	present := make(map[string]bool, len(entries))
	for _, e := range entries {
		if strings.HasSuffix(e.Name(), ".m4s") {
			present[e.Name()] = true
		}
	}

	lines := strings.Split(strings.ReplaceAll(string(raw), "\r\n", "\n"), "\n")
	var header []string
	type segBlock struct {
		num   int
		lines []string
	}
	var segs []segBlock
	var pending []string
	hasEndlist := false

	for _, line := range lines {
		trim := strings.TrimSpace(line)
		if trim == "" {
			continue
		}
		if trim == "#EXT-X-ENDLIST" {
			hasEndlist = true
			continue
		}
		if strings.HasPrefix(trim, "#EXTINF:") {
			pending = append(pending, trim)
			continue
		}
		if strings.HasSuffix(trim, ".m4s") {
			if present[trim] {
				n, _ := parseSegNum(trim)
				blk := append(append([]string(nil), pending...), trim)
				segs = append(segs, segBlock{num: n, lines: blk})
			}
			pending = nil
			continue
		}
		if len(segs) == 0 && len(pending) == 0 {
			header = append(header, trim)
		}
	}

	firstSeq := 0
	if len(segs) > 0 {
		firstSeq = segs[0].num
	}
	var out strings.Builder
	wroteSeq := false
	for _, h := range header {
		if strings.HasPrefix(h, "#EXT-X-MEDIA-SEQUENCE:") {
			fmt.Fprintf(&out, "#EXT-X-MEDIA-SEQUENCE:%d\n", firstSeq)
			wroteSeq = true
			continue
		}
		out.WriteString(h)
		out.WriteByte('\n')
	}
	if !wroteSeq {
		fmt.Fprintf(&out, "#EXT-X-MEDIA-SEQUENCE:%d\n", firstSeq)
	}
	for _, sb := range segs {
		for _, l := range sb.lines {
			out.WriteString(l)
			out.WriteByte('\n')
		}
	}
	if hasEndlist {
		out.WriteString("#EXT-X-ENDLIST\n")
	}

	w.Header().Set("Content-Type", "application/vnd.apple.mpegurl")
	w.Header().Set("Cache-Control", "no-store")
	_, _ = io.WriteString(w, out.String())
}

func (m *Manager) pruneConsumedSegments(s *slot) {
	served := s.highestServed.Load()
	cutoff := int(served) - m.cfg.RecKeepBehind
	if cutoff <= 0 {
		return
	}
	entries, err := os.ReadDir(s.dir)
	if err != nil {
		return
	}
	for _, e := range entries {
		if n, ok := parseSegNum(e.Name()); ok && n < cutoff {
			_ = os.Remove(filepath.Join(s.dir, e.Name()))
		}
	}
}

func parseSegNum(name string) (int, bool) {
	if !strings.HasPrefix(name, "part") || !strings.HasSuffix(name, ".m4s") {
		return 0, false
	}
	n, err := strconv.Atoi(name[4 : len(name)-4])
	return n, err == nil && n >= 0
}

func inspectSessionDir(dir string) (highestSeg int, totalBytes int64) {
	highestSeg = -1
	entries, err := os.ReadDir(dir)
	if err != nil {
		return -1, 0
	}
	for _, e := range entries {
		if fi, err := e.Info(); err == nil {
			totalBytes += fi.Size()
		}
		if n, ok := parseSegNum(e.Name()); ok && n > highestSeg {
			highestSeg = n
		}
	}
	return highestSeg, totalBytes
}

// pacedFeed gates MPEG-TS reads to FFmpeg during recording playback so
// transmuxing closely follows the viewer's playback progress and tmpfs/RAM
// consumption remains strictly bounded. During long pauses it closes the
// upstream streamdev TCP connection before streamdev's 12 s write timeout and
// transparently resumes at the exact byte offset via HTTP Range.
type pacedFeed struct {
	ctx             context.Context
	src             *resumableRecordingFeed
	slot            *slot
	aheadMax        int
	maxRAM          int64
	pauseCloseDelay time.Duration
}

func (p *pacedFeed) Read(buf []byte) (int, error) {
	var waitStart time.Time
	for {
		if err := p.ctx.Err(); err != nil {
			return 0, err
		}
		highestProduced, totalBytes := inspectSessionDir(p.slot.dir)
		served := int(p.slot.highestServed.Load())
		base := served
		if base < 0 {
			base = 0
		}
		ahead := highestProduced - base
		needWait := false
		if highestProduced >= 0 {
			if ahead >= p.aheadMax {
				needWait = true
			} else if totalBytes >= p.maxRAM && ahead >= 2 {
				needWait = true
			}
		}
		if !needWait {
			return p.src.Read(buf)
		}
		if waitStart.IsZero() {
			waitStart = time.Now()
		} else if p.pauseCloseDelay > 0 && time.Since(waitStart) >= p.pauseCloseDelay {
			// Release upstream streamdev TCP connection during long pause so streamdev's
			// 12 s writer timeout never terminates the recording prematurely.
			p.src.Pause()
		}
		select {
		case <-p.ctx.Done():
			return 0, p.ctx.Err()
		case <-p.slot.wakeCh:
		case <-time.After(150 * time.Millisecond):
		}
	}
}

// ProxyTS relays a raw MPEG-TS stream from streamdev-server while respecting the
// 6-viewer limit (used for `/dvb/<channelID>.ts` IPTV clients and download/probe).
func (m *Manager) ProxyTS(w http.ResponseWriter, r *http.Request, channelID string) {
	if !validChannelID.MatchString(channelID) {
		http.Error(w, "Ungültiger Sender", http.StatusBadRequest)
		return
	}
	m.mu.Lock()
	if m.closed {
		m.mu.Unlock()
		http.Error(w, "Service Unavailable", http.StatusServiceUnavailable)
		return
	}
	if len(m.slots) >= m.cfg.MaxViewers {
		m.evictIdleLocked(time.Now())
		if len(m.slots) >= m.cfg.MaxViewers {
			m.mu.Unlock()
			http.Error(w, ErrFull.Error(), http.StatusTooManyRequests)
			return
		}
	}
	id := randomID()
	ctx, cancel := context.WithCancel(r.Context())
	now := time.Now()
	s := &slot{
		id:         id,
		kind:       KindLinearTS,
		target:     channelID,
		startedAt:  now,
		lastActive: now,
		cancel:     cancel,
		done:       make(chan struct{}),
	}
	m.slots[id] = s
	m.mu.Unlock()

	defer func() {
		cancel()
		close(s.done)
		m.mu.Lock()
		delete(m.slots, id)
		m.mu.Unlock()
	}()

	srcURL := fmt.Sprintf("http://%s/TS/%s", m.cfg.StreamdevAddr, channelID)
	feed, err := openStreamdev(ctx, srcURL, 6*time.Second)
	if err != nil {
		http.Error(w, ErrUnavailable.Error(), http.StatusServiceUnavailable)
		return
	}
	defer feed.Close()

	w.Header().Set("Content-Type", "video/mp2t")
	w.Header().Set("Cache-Control", "no-store")
	w.Header().Set("Accept-Ranges", "none")
	if r.Method == http.MethodHead {
		w.WriteHeader(http.StatusOK)
		return
	}
	buf := make([]byte, 188*64)
	for {
		n, err := feed.Read(buf)
		if n > 0 {
			m.mu.Lock()
			s.lastActive = time.Now()
			m.mu.Unlock()
			if _, werr := w.Write(buf[:n]); werr != nil {
				return
			}
		}
		if err != nil {
			return
		}
	}
}

func (m *Manager) runHLS(ctx context.Context, s *slot, srcURL string) {
	defer func() {
		_ = os.RemoveAll(s.dir)
		close(s.done)
		m.mu.Lock()
		delete(m.slots, s.id)
		m.mu.Unlock()
	}()

	isRec := s.kind == KindRecording
	var liveFeed *streamdevFeed
	var recFeed *resumableRecordingFeed
	if isRec {
		var err error
		recFeed, err = openResumableRecordingFeed(ctx, srcURL, 6*time.Second)
		if err != nil {
			m.mu.Lock()
			s.errMsg = err.Error()
			m.mu.Unlock()
			return
		}
		defer recFeed.Close()
	} else {
		var err error
		liveFeed, err = openStreamdev(ctx, srcURL, 6*time.Second)
		if err != nil {
			m.mu.Lock()
			s.errMsg = err.Error()
			m.mu.Unlock()
			return
		}
		defer liveFeed.Close()
	}
	var args []string
	if s.radio {
		args = []string{
			"-nostdin", "-hide_banner", "-v", "error",
			"-fflags", "+discardcorrupt+genpts",
			"-protocol_whitelist", "pipe", "-threads", "1",
			"-f", "mpegts", "-i", "pipe:0",
			"-vn", "-map", "0:a:0",
			"-c:a", "aac", "-ac", "2", "-ar", "48000", "-b:a", "160k",
			"-avoid_negative_ts", "make_zero",
			"-f", "hls", "-hls_time", "2",
			"-hls_segment_type", "fmp4",
			"-hls_fmp4_init_filename", "init.mp4",
			"-hls_segment_filename", "part%d.m4s",
		}
	} else {
		segTime := "1"
		if isRec {
			segTime = "2"
		}
		args = []string{
			"-nostdin", "-hide_banner", "-v", "error",
			"-fflags", "+discardcorrupt+genpts",
			"-protocol_whitelist", "pipe", "-threads", "1",
			"-probesize", "750000", "-analyzeduration", "1200000",
			"-f", "mpegts", "-i", "pipe:0",
			"-map", "0:v:0", "-map", "0:a:0?",
			"-filter_threads", "1",
			"-c:v", "copy", "-tag:v", "avc1",
			"-c:a", "aac", "-ac", "2", "-ar", "48000", "-b:a", "144k",
			"-max_interleave_delta", "500000", "-avoid_negative_ts", "make_zero",
			"-f", "hls", "-hls_time", segTime,
			"-hls_segment_type", "fmp4",
			"-hls_fmp4_init_filename", "init.mp4",
			"-hls_segment_filename", "part%d.m4s",
		}
	}

	if isRec {
		// Recordings keep all segments until ServeAsset explicitly prunes already-served ones!
		args = append(args,
			"-hls_list_size", "0",
			"-hls_playlist_type", "event",
			"-hls_flags", "independent_segments+temp_file",
			"stream.m3u8",
		)
	} else {
		args = append(args,
			"-hls_list_size", "6",
			"-hls_delete_threshold", "3",
			"-hls_flags", "delete_segments+independent_segments+temp_file",
			"stream.m3u8",
		)
	}

	cmd := exec.Command(m.cfg.FFmpegPath, args...)
	cmd.Dir = s.dir
	cmd.Env = []string{"LC_ALL=C"}
	cmd.SysProcAttr = &syscall.SysProcAttr{Setpgid: true}

	if isRec {
		// Connect via explicit pipe so cancelling ctx immediately unblocks pacedFeed & EOFs FFmpeg.
		pr, pw, perr := os.Pipe()
		if perr != nil {
			m.mu.Lock()
			s.errMsg = perr.Error()
			m.mu.Unlock()
			return
		}
		cmd.Stdin = pr
		if err := cmd.Start(); err != nil {
			pr.Close()
			pw.Close()
			m.mu.Lock()
			s.errMsg = err.Error()
			m.mu.Unlock()
			return
		}
		pr.Close() // child owns read end

		feederDone := make(chan struct{})
		go func() {
			defer close(feederDone)
			defer pw.Close()
			pf := &pacedFeed{
				ctx:             ctx,
				src:             recFeed,
				slot:            s,
				aheadMax:        m.cfg.RecAheadSegs,
				maxRAM:          m.cfg.RecMaxRAM,
				pauseCloseDelay: m.cfg.StreamPauseClose,
			}
			buf := make([]byte, 32*1024)
			for {
				n, rerr := pf.Read(buf)
				if n > 0 {
					if _, werr := pw.Write(buf[:n]); werr != nil {
						return
					}
				}
				if rerr != nil {
					return
				}
			}
		}()

		waitDone := make(chan struct{})
		go func() {
			defer close(waitDone)
			_ = cmd.Wait()
		}()

		select {
		case <-ctx.Done():
			recFeed.Close()
			if cmd.Process != nil {
				_ = syscall.Kill(-cmd.Process.Pid, syscall.SIGKILL)
			}
			<-waitDone
			<-feederDone
			return
		case <-waitDone:
			// FFmpeg finished transmuxing the recording naturally (EOF).
			// Close streamdev feed & wait for feeder goroutine; keep segments alive
			// until the viewer finishes watching, stops, or hits IdleTimeout!
			recFeed.Close()
			<-feederDone
			s.ffmpegDone.Store(true)
			<-ctx.Done()
			return
		}
	}

	// Live TV / Radio path: streamdev paces at broadcast speed.
	cmd.Stdin = liveFeed
	if err := cmd.Start(); err != nil {
		m.mu.Lock()
		s.errMsg = err.Error()
		m.mu.Unlock()
		return
	}
	waitDone := make(chan struct{})
	go func() {
		defer close(waitDone)
		_ = cmd.Wait()
	}()
	select {
	case <-ctx.Done():
		_ = liveFeed.Close()
		if cmd.Process != nil {
			_ = syscall.Kill(-cmd.Process.Pid, syscall.SIGKILL)
		}
		<-waitDone
	case <-waitDone:
	}
}

func (m *Manager) reaper() {
	defer m.wg.Done()
	tick := time.NewTicker(2 * time.Second)
	defer tick.Stop()
	for {
		select {
		case <-m.stopCh:
			return
		case now := <-tick.C:
			m.mu.Lock()
			m.evictIdleLocked(now)
			m.mu.Unlock()
		}
	}
}

func (m *Manager) evictIdleLocked(now time.Time) {
	for _, s := range m.slots {
		if now.Sub(s.lastActive) > m.cfg.IdleTimeout {
			s.cancel()
		}
	}
}

// streamdevFeed wraps an HTTP response from streamdev-server and drains it
// cleanly via TCP CloseWrite on shutdown so VDR releases the tuner promptly.
type streamdevFeed struct {
	body  io.ReadCloser
	conn  *net.TCPConn
	once  sync.Once
	grace time.Duration
}

func openStreamdev(ctx context.Context, rawURL string, timeout time.Duration) (*streamdevFeed, error) {
	var tc *net.TCPConn
	trace := &httptrace.ClientTrace{
		GotConn: func(info httptrace.GotConnInfo) {
			tc, _ = info.Conn.(*net.TCPConn)
		},
	}
	req, err := http.NewRequestWithContext(httptrace.WithClientTrace(ctx, trace), http.MethodGet, rawURL, nil)
	if err != nil {
		return nil, err
	}
	transport := &http.Transport{
		DisableKeepAlives:     true,
		ResponseHeaderTimeout: timeout,
		DialContext: (&net.Dialer{
			Timeout: timeout,
		}).DialContext,
	}
	resp, err := transport.RoundTrip(req)
	if err != nil {
		return nil, err
	}
	if resp.StatusCode != http.StatusOK && resp.StatusCode != http.StatusPartialContent {
		resp.Body.Close()
		return nil, fmt.Errorf("streamdev HTTP %d", resp.StatusCode)
	}
	return &streamdevFeed{body: resp.Body, conn: tc, grace: 800 * time.Millisecond}, nil
}

func (f *streamdevFeed) Read(p []byte) (int, error) {
	return f.body.Read(p)
}

func (f *streamdevFeed) Close() error {
	f.once.Do(func() {
		if f.conn != nil {
			_ = f.conn.SetDeadline(time.Now().Add(f.grace))
			_ = f.conn.CloseWrite()
			_, _ = io.Copy(io.Discard, io.LimitReader(f.body, 2<<20))
			_ = f.conn.Close()
		}
		_ = f.body.Close()
	})
	return nil
}

// resumableRecordingFeed reads a recording from streamdev-server while allowing
// arbitrarily long pauses: during a pause it closes the upstream TCP socket and
// transparently resumes at the exact byte offset via HTTP Range when needed.
type resumableRecordingFeed struct {
	ctx     context.Context
	srcURL  string
	timeout time.Duration

	mu         sync.Mutex
	cur        *streamdevFeed
	offset     int64
	totalBytes int64 // -1 if unknown
	eof        bool
	closed     bool
}

func openResumableRecordingFeed(ctx context.Context, srcURL string, timeout time.Duration) (*resumableRecordingFeed, error) {
	rf := &resumableRecordingFeed{
		ctx:        ctx,
		srcURL:     srcURL,
		timeout:    timeout,
		totalBytes: -1,
	}
	if err := rf.reopenLocked(); err != nil {
		return nil, err
	}
	return rf, nil
}

func (rf *resumableRecordingFeed) reopenLocked() error {
	if rf.closed {
		return io.EOF
	}
	if rf.totalBytes >= 0 && rf.offset >= rf.totalBytes {
		rf.eof = true
		return io.EOF
	}
	var tc *net.TCPConn
	trace := &httptrace.ClientTrace{
		GotConn: func(info httptrace.GotConnInfo) {
			tc, _ = info.Conn.(*net.TCPConn)
		},
	}
	req, err := http.NewRequestWithContext(httptrace.WithClientTrace(rf.ctx, trace), http.MethodGet, rf.srcURL, nil)
	if err != nil {
		return err
	}
	if rf.offset > 0 {
		req.Header.Set("Range", fmt.Sprintf("bytes=%d-", rf.offset))
	}
	transport := &http.Transport{
		DisableKeepAlives:     true,
		ResponseHeaderTimeout: rf.timeout,
		DialContext: (&net.Dialer{
			Timeout: rf.timeout,
		}).DialContext,
	}
	resp, err := transport.RoundTrip(req)
	if err != nil {
		return err
	}
	if resp.StatusCode == http.StatusRequestedRangeNotSatisfiable {
		resp.Body.Close()
		rf.eof = true
		return io.EOF
	}
	if resp.StatusCode != http.StatusOK && resp.StatusCode != http.StatusPartialContent {
		resp.Body.Close()
		return fmt.Errorf("streamdev HTTP %d", resp.StatusCode)
	}
	if cr := resp.Header.Get("Content-Range"); cr != "" {
		if _, after, ok := strings.Cut(cr, "/"); ok {
			if tot, err := strconv.ParseInt(strings.TrimSpace(after), 10, 64); err == nil && tot >= 0 {
				rf.totalBytes = tot
			}
		}
	} else if resp.StatusCode == http.StatusOK && resp.ContentLength > 0 && rf.totalBytes < 0 {
		rf.totalBytes = resp.ContentLength
	}
	feed := &streamdevFeed{body: resp.Body, conn: tc, grace: 400 * time.Millisecond}
	if rf.offset > 0 && resp.StatusCode == http.StatusOK {
		// Server ignored Range header (e.g. simple test stub) -> skip to exact byte offset.
		if _, err := io.CopyN(io.Discard, feed, rf.offset); err != nil {
			feed.Close()
			if errors.Is(err, io.EOF) {
				rf.eof = true
				return io.EOF
			}
			return err
		}
	}
	rf.cur = feed
	return nil
}

func (rf *resumableRecordingFeed) Pause() {
	rf.mu.Lock()
	cur := rf.cur
	rf.cur = nil
	rf.mu.Unlock()
	if cur != nil {
		_ = cur.Close()
	}
}

func (rf *resumableRecordingFeed) Close() {
	rf.mu.Lock()
	rf.closed = true
	cur := rf.cur
	rf.cur = nil
	rf.mu.Unlock()
	if cur != nil {
		_ = cur.Close()
	}
}

func (rf *resumableRecordingFeed) Read(p []byte) (int, error) {
	for attempt := 0; attempt < 2; attempt++ {
		rf.mu.Lock()
		if rf.closed || rf.eof {
			rf.mu.Unlock()
			return 0, io.EOF
		}
		if rf.cur == nil {
			if err := rf.reopenLocked(); err != nil {
				rf.mu.Unlock()
				return 0, err
			}
		}
		cur := rf.cur
		rf.mu.Unlock()

		n, err := cur.Read(p)
		if n > 0 {
			rf.mu.Lock()
			rf.offset += int64(n)
			rf.mu.Unlock()
			return n, nil
		}
		if err != nil {
			if rf.ctx.Err() != nil {
				return 0, rf.ctx.Err()
			}
			rf.mu.Lock()
			if rf.cur == cur {
				rf.cur = nil
			}
			_ = cur.Close()
			premature := rf.totalBytes >= 0 && rf.offset < rf.totalBytes
			if !premature && errors.Is(err, io.EOF) {
				rf.eof = true
				rf.mu.Unlock()
				return 0, io.EOF
			}
			rf.mu.Unlock()
			if attempt == 0 && (premature || !errors.Is(err, io.EOF)) {
				continue
			}
			return 0, err
		}
	}
	return 0, io.EOF
}

func randomID() string {
	var b [12]byte
	_, _ = rand.Read(b[:])
	return hex.EncodeToString(b[:])
}

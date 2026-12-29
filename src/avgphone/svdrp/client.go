// SPDX-License-Identifier: GPL-2.0-only
// Package svdrp provides a single-connection, 3-tier priority-queued, cached
// SVDRP client for VDR 2.8.4. Remote key commands (HITK/VOLU/CHAN) always jump
// ahead of regular queries and background EPG chunks so the web UI never stalls
// TV operation.
package svdrp

import (
	"bufio"
	"context"
	"errors"
	"fmt"
	"io"
	"net"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"
)

// ErrUnavailable indicates that VDR could not be reached or disconnected.
var ErrUnavailable = errors.New("VDR nicht erreichbar")

// Response holds a parsed SVDRP reply (status code + payload lines).
type Response struct {
	Code  int
	Lines []string
}

// Text returns the joined lines of the response.
func (r Response) Text() string {
	return strings.Join(r.Lines, "\n")
}

// OK reports whether the SVDRP status code indicates success (2xx or 900).
func (r Response) OK() bool {
	return (r.Code >= 200 && r.Code < 300) || r.Code == 900
}

type priorityLevel int

const (
	prioBackground priorityLevel = iota
	prioNormal
	prioHigh
)

type request struct {
	ctx      context.Context
	cmd      string
	timeout  time.Duration
	prio     priorityLevel
	cacheTTL time.Duration
	reply    chan result
}

type result struct {
	resp Response
	err  error
}

type cacheEntry struct {
	resp    Response
	expires time.Time
}

// Config configures the SVDRP client.
type Config struct {
	Addr           string
	DialTimeout    time.Duration
	CommandTimeout time.Duration
	IdleTimeout    time.Duration
	CacheTTL       time.Duration
	QueueLimit     int
}

// Client manages one persistent SVDRP connection with a 3-tier prioritized
// queue (high: HITK/VOLU/CHAN, normal: CRUD/status, background: EPG chunks),
// deadlines, automatic reconnect, and a short read cache.
type Client struct {
	cfg Config

	highCh chan request
	normCh chan request
	bgCh   chan request
	stopCh chan struct{}
	doneCh chan struct{}

	epgEpoch atomic.Uint64
	recEpoch atomic.Uint64

	mu         sync.RWMutex
	closed     bool
	cache      map[string]cacheEntry
	vdrVersion string
	greeting   string
	connected  bool
	lastErr    string
}

// New creates and starts a new SVDRP client worker.
func New(cfg Config) *Client {
	if cfg.Addr == "" {
		cfg.Addr = "127.0.0.1:26419"
	}
	if cfg.DialTimeout <= 0 {
		cfg.DialTimeout = 2 * time.Second
	}
	if cfg.CommandTimeout <= 0 {
		cfg.CommandTimeout = 5 * time.Second
	}
	if cfg.IdleTimeout <= 0 {
		cfg.IdleTimeout = 25 * time.Second
	}
	if cfg.CacheTTL <= 0 {
		cfg.CacheTTL = 2 * time.Second
	}
	if cfg.QueueLimit <= 0 {
		cfg.QueueLimit = 64
	}
	c := &Client{
		cfg:    cfg,
		highCh: make(chan request, 32),
		normCh: make(chan request, cfg.QueueLimit),
		bgCh:   make(chan request, 128),
		stopCh: make(chan struct{}),
		doneCh: make(chan struct{}),
		cache:  make(map[string]cacheEntry),
	}
	go c.worker()
	return c
}

// Close shuts down the worker and closes any open connection.
func (c *Client) Close() {
	c.mu.Lock()
	if c.closed {
		c.mu.Unlock()
		return
	}
	c.closed = true
	close(c.stopCh)
	c.mu.Unlock()
	<-c.doneCh
}

// Status returns connection metadata (connected flag, VDR version, last error).
func (c *Client) Status() (connected bool, version string, lastErr string) {
	c.mu.RLock()
	defer c.mu.RUnlock()
	return c.connected, c.vdrVersion, c.lastErr
}

// EPGEpoch increments whenever EPG caches should be invalidated (via Invalidate
// or InvalidatePrefix("LSTE")).
func (c *Client) EPGEpoch() uint64 {
	return c.epgEpoch.Load()
}

// RecEpoch increments whenever recording caches should be invalidated.
func (c *Client) RecEpoch() uint64 {
	return c.recEpoch.Load()
}

// HasPriorityPending reports whether urgent remote-control commands are queued.
func (c *Client) HasPriorityPending() bool {
	return len(c.highCh) > 0
}

// Invalidate drops all cached SVDRP responses and bumps cache epochs.
func (c *Client) Invalidate() {
	c.mu.Lock()
	c.cache = make(map[string]cacheEntry)
	c.mu.Unlock()
	c.epgEpoch.Add(1)
	c.recEpoch.Add(1)
}

// InvalidatePrefix drops cached entries whose command starts with any prefix.
func (c *Client) InvalidatePrefix(prefixes ...string) {
	c.mu.Lock()
	for k := range c.cache {
		for _, p := range prefixes {
			if strings.HasPrefix(k, p) {
				delete(c.cache, k)
				break
			}
		}
	}
	c.mu.Unlock()
	for _, p := range prefixes {
		if strings.HasPrefix(p, "LSTE") || strings.HasPrefix(p, "PLUG avgweb EPG") || strings.HasPrefix(p, "PLUG avgweb LTIM") || p == "" {
			c.epgEpoch.Add(1)
			break
		}
	}
	for _, p := range prefixes {
		if strings.HasPrefix(p, "PLUG avgweb LREC") || strings.HasPrefix(p, "PLUG avgweb RSEQ") || strings.HasPrefix(p, "LSTR") || p == "" {
			c.recEpoch.Add(1)
			break
		}
	}
}

// Do executes a raw SVDRP command at normal priority without caching.
func (c *Client) Do(ctx context.Context, cmd string) (Response, error) {
	return c.enqueue(ctx, cmd, prioNormal, c.cfg.CommandTimeout)
}

// DoPriority executes an urgent SVDRP command (such as HITK/VOLU/CHAN) ahead
// of all regular queries and background EPG chunks.
func (c *Client) DoPriority(ctx context.Context, cmd string) (Response, error) {
	return c.enqueue(ctx, cmd, prioHigh, c.cfg.CommandTimeout)
}

// DoBackground executes a chunked background query (such as per-channel LSTE)
// strictly below urgent remote keys and normal commands.
func (c *Client) DoBackground(ctx context.Context, cmd string) (Response, error) {
	return c.enqueue(ctx, cmd, prioBackground, c.cfg.CommandTimeout)
}

// Cached executes a read-only SVDRP command at normal priority and serves it
// from the short cache when fresh. ttl <= 0 uses the configured default CacheTTL.
func (c *Client) Cached(ctx context.Context, cmd string, ttl time.Duration) (Response, error) {
	return c.cachedWithPrio(ctx, cmd, ttl, prioNormal)
}

// CachedBackground executes a read-only polling SVDRP command at background
// priority so urgent remote keypresses (HITK/VOLU/CHAN) never wait behind
// periodic status or recording-list polls.
func (c *Client) CachedBackground(ctx context.Context, cmd string, ttl time.Duration) (Response, error) {
	return c.cachedWithPrio(ctx, cmd, ttl, prioBackground)
}

func (c *Client) cachedWithPrio(ctx context.Context, cmd string, ttl time.Duration, prio priorityLevel) (Response, error) {
	if ttl <= 0 {
		ttl = c.cfg.CacheTTL
	}
	now := time.Now()
	c.mu.RLock()
	if ent, ok := c.cache[cmd]; ok && now.Before(ent.expires) {
		c.mu.RUnlock()
		return ent.resp, nil
	}
	c.mu.RUnlock()

	return c.enqueueWithCache(ctx, cmd, prio, c.cfg.CommandTimeout, ttl)
}

func (c *Client) enqueue(ctx context.Context, cmd string, prio priorityLevel, timeout time.Duration) (Response, error) {
	return c.enqueueWithCache(ctx, cmd, prio, timeout, 0)
}

func (c *Client) enqueueWithCache(ctx context.Context, cmd string, prio priorityLevel, timeout, cacheTTL time.Duration) (Response, error) {
	if strings.ContainsAny(cmd, "\r\n") {
		return Response{}, errors.New("ungültige SVDRP-Zeile")
	}
	c.mu.RLock()
	closed := c.closed
	c.mu.RUnlock()
	if closed {
		return Response{}, ErrUnavailable
	}
	if ctx == nil {
		ctx = context.Background()
	}
	req := request{
		ctx:      ctx,
		cmd:      cmd,
		timeout:  timeout,
		prio:     prio,
		cacheTTL: cacheTTL,
		reply:    make(chan result, 1),
	}
	var ch chan request
	switch prio {
	case prioHigh:
		ch = c.highCh
	case prioBackground:
		ch = c.bgCh
	default:
		ch = c.normCh
	}
	if prio == prioBackground {
		// Background chunks wait for queue space rather than failing bursty loaders.
		select {
		case ch <- req:
		case <-ctx.Done():
			return Response{}, ctx.Err()
		case <-c.stopCh:
			return Response{}, ErrUnavailable
		}
	} else {
		select {
		case ch <- req:
		case <-ctx.Done():
			return Response{}, ctx.Err()
		case <-c.stopCh:
			return Response{}, ErrUnavailable
		default:
			return Response{}, fmt.Errorf("%w: Warteschlange voll", ErrUnavailable)
		}
	}
	select {
	case res := <-req.reply:
		return res.resp, res.err
	case <-ctx.Done():
		return Response{}, ctx.Err()
	case <-c.stopCh:
		return Response{}, ErrUnavailable
	}
}

func (c *Client) worker() {
	defer close(c.doneCh)
	var conn net.Conn
	var reader *bufio.Reader
	idle := time.NewTimer(c.cfg.IdleTimeout)
	defer idle.Stop()
	const remoteGrace = 120 * time.Millisecond
	var bgResumeAt time.Time
	bgTimer := time.NewTimer(time.Hour)
	bgTimer.Stop()
	defer bgTimer.Stop()

	closeConn := func() {
		if conn != nil {
			_ = conn.SetDeadline(time.Now().Add(150 * time.Millisecond))
			_, _ = io.WriteString(conn, "QUIT\r\n")
			_ = conn.Close()
			conn = nil
			reader = nil
		}
	}
	defer closeConn()

	ensureConn := func(ctx context.Context) error {
		if conn != nil {
			return nil
		}
		d := net.Dialer{Timeout: c.cfg.DialTimeout}
		nc, err := d.DialContext(ctx, "tcp", c.cfg.Addr)
		if err != nil {
			c.setStatus(false, "", err.Error())
			return fmt.Errorf("%w: %v", ErrUnavailable, err)
		}
		var rawConn syscall.RawConn
		if tc, ok := nc.(*net.TCPConn); ok {
			_ = tc.SetNoDelay(true)
			rawConn, _ = tc.SyscallConn()
		}
		_ = nc.SetDeadline(time.Now().Add(c.cfg.DialTimeout))
		qar := &quickAckReader{conn: nc, raw: rawConn}
		qar.arm()
		rd := bufio.NewReaderSize(qar, 64*1024)
		greet, err := readResponse(rd)
		if err != nil || greet.Code != 220 {
			_ = nc.Close()
			msg := "ungültige Begrüßung"
			if err != nil {
				msg = err.Error()
			}
			c.setStatus(false, "", msg)
			return fmt.Errorf("%w: %s", ErrUnavailable, msg)
		}
		conn = nc
		reader = rd
		ver := parseGreetingVersion(greet.Text())
		c.setStatus(true, ver, "")
		return nil
	}

	execReq := func(req request) {
		if req.ctx.Err() != nil {
			req.reply <- result{err: req.ctx.Err()}
			return
		}
		if req.cacheTTL > 0 {
			c.mu.RLock()
			if ent, ok := c.cache[req.cmd]; ok && time.Now().Before(ent.expires) {
				c.mu.RUnlock()
				req.reply <- result{resp: ent.resp}
				return
			}
			c.mu.RUnlock()
		}
		deadline := time.Now().Add(req.timeout)
		if d, ok := req.ctx.Deadline(); ok && d.Before(deadline) {
			deadline = d
		}
		var lastErr error
		for attempt := 0; attempt < 2; attempt++ {
			if err := ensureConn(req.ctx); err != nil {
				lastErr = err
				break
			}
			_ = conn.SetDeadline(deadline)
			if _, err := io.WriteString(conn, req.cmd+"\r\n"); err != nil {
				_ = conn.Close()
				conn, reader = nil, nil
				lastErr = fmt.Errorf("%w: %v", ErrUnavailable, err)
				c.setStatus(false, "", err.Error())
				continue
			}
			resp, err := readResponse(reader)
			if err != nil {
				_ = conn.Close()
				conn, reader = nil, nil
				lastErr = fmt.Errorf("%w: %v", ErrUnavailable, err)
				c.setStatus(false, "", err.Error())
				// Retry once on clean EOF/reset (e.g., VDR restarted or idle closed socket).
				if attempt == 0 && req.ctx.Err() == nil && time.Now().Before(deadline) {
					continue
				}
				break
			}
			c.setConnected(true)
			if req.cacheTTL > 0 && (resp.OK() || resp.Code == 550 || resp.Code == 901) {
				c.mu.Lock()
				c.cache[req.cmd] = cacheEntry{resp: resp, expires: time.Now().Add(req.cacheTTL)}
				c.mu.Unlock()
			}
			req.reply <- result{resp: resp}
			return
		}
		req.reply <- result{err: lastErr}
	}

	resetIdle := func() {
		if !idle.Stop() {
			select {
			case <-idle.C:
			default:
			}
		}
		idle.Reset(c.cfg.IdleTimeout)
	}

	for {
		// Tier 1: ALWAYS drain high-priority remote commands first.
		select {
		case <-c.stopCh:
			return
		case req := <-c.highCh:
			execReq(req)
			bgResumeAt = time.Now().Add(remoteGrace)
			resetIdle()
			continue
		default:
		}

		// Tier 2: drain normal commands before any background EPG chunk.
		select {
		case <-c.stopCh:
			return
		case req := <-c.highCh:
			execReq(req)
			bgResumeAt = time.Now().Add(remoteGrace)
			resetIdle()
			continue
		case req := <-c.normCh:
			execReq(req)
			resetIdle()
			continue
		default:
		}

		// Give VDR's single-core CPU / OSD a brief grace window after a remote
		// keypress before resuming background EPG chunks.
		var bgReady <-chan request
		var graceWait <-chan time.Time
		if rem := time.Until(bgResumeAt); rem > 0 {
			if !bgTimer.Stop() {
				select {
				case <-bgTimer.C:
				default:
				}
			}
			bgTimer.Reset(rem)
			graceWait = bgTimer.C
		} else {
			bgReady = c.bgCh
		}

		// Tier 3: block waiting on any eligible tier, grace window, or idle timer.
		select {
		case <-c.stopCh:
			return
		case req := <-c.highCh:
			execReq(req)
			bgResumeAt = time.Now().Add(remoteGrace)
			resetIdle()
		case req := <-c.normCh:
			execReq(req)
			resetIdle()
		case req := <-bgReady:
			execReq(req)
			resetIdle()
		case <-graceWait:
		case <-idle.C:
			closeConn()
			idle.Reset(c.cfg.IdleTimeout)
		}
	}
}

func (c *Client) setStatus(connected bool, version, lastErr string) {
	c.mu.Lock()
	c.connected = connected
	if version != "" {
		c.vdrVersion = version
	}
	c.lastErr = lastErr
	c.mu.Unlock()
}

func (c *Client) setConnected(connected bool) {
	c.mu.Lock()
	c.connected = connected
	if connected {
		c.lastErr = ""
	}
	c.mu.Unlock()
}

func readResponse(r *bufio.Reader) (Response, error) {
	var resp Response
	for {
		line, err := r.ReadString('\n')
		if err != nil {
			return Response{}, err
		}
		line = strings.TrimRight(line, "\r\n")
		if len(line) < 3 {
			return Response{}, fmt.Errorf("kurze SVDRP-Antwort: %q", line)
		}
		code, err := strconv.Atoi(line[:3])
		if err != nil {
			return Response{}, fmt.Errorf("ungültiger SVDRP-Code: %q", line)
		}
		resp.Code = code
		payload := ""
		if len(line) > 4 {
			payload = line[4:]
		}
		resp.Lines = append(resp.Lines, payload)
		if len(line) == 3 || line[3] == ' ' {
			return resp, nil
		}
		if line[3] != '-' {
			return Response{}, fmt.Errorf("ungültiges SVDRP-Trennzeichen: %q", line)
		}
	}
}

func parseGreetingVersion(text string) string {
	// e.g. "reelbox SVDRP VideoDiskRecorder 2.8.4; Sat Dec 26 22:50:44 2026; UTF-8"
	const marker = "VideoDiskRecorder "
	idx := strings.Index(text, marker)
	if idx < 0 {
		return ""
	}
	rest := text[idx+len(marker):]
	if semi := strings.IndexByte(rest, ';'); semi >= 0 {
		rest = rest[:semi]
	}
	return strings.TrimSpace(rest)
}

// quickAckReader re-arms Linux TCP_QUICKACK on every Read so VDR's two-write
// SVDRP responses (fflush(f) followed by Reply(215, ...)) never hit the 40 ms
// Nagle + Delayed-ACK stall.
type quickAckReader struct {
	conn net.Conn
	raw  syscall.RawConn
}

func (q *quickAckReader) arm() {
	if q.raw != nil {
		_ = q.raw.Control(func(fd uintptr) {
			_ = syscall.SetsockoptInt(int(fd), syscall.IPPROTO_TCP, syscall.TCP_QUICKACK, 1)
		})
	}
}

func (q *quickAckReader) Read(p []byte) (int, error) {
	q.arm()
	n, err := q.conn.Read(p)
	if n > 0 {
		q.arm()
	}
	return n, err
}

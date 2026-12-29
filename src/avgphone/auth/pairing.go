// SPDX-License-Identifier: GPL-2.0-only
// Package auth handles device pairing via 6-digit PIN or rotating single-use
// QR ticket, session cookies, rate limiting, and CSRF checks.
package auth

import (
	"crypto/rand"
	"crypto/subtle"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"math/big"
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"syscall"
	"time"
)

const (
	CookieName = "avgpair"
	maxFailsIP = 5
	maxFails   = 24
	maxSession = 12
	qrLifetime = 120 * time.Second
)

type scanTicket struct {
	value string
	until time.Time
}

// Manager owns the per-boot pairing PIN, rotating QR tokens, and active sessions.
type Manager struct {
	mu       sync.Mutex
	pin      string
	pinFile      string
	qrFile       string
	sessionsFile string
	current  scanTicket
	previous scanTicket
	sessions map[string]string // cookie token -> client IP
	fails    map[string]int
	attempts int
	resetAt  time.Time
}

// NewManager initializes a pairing manager with ephemeral per-boot PIN/QR files
// in stateDir and in-memory sessions.
func NewManager(stateDir string) (*Manager, error) {
	return NewManagerWithSessions(stateDir, "")
}

// NewManagerWithSessions initializes a pairing manager whose ephemeral PIN/QR
// files stay in stateDir (RAM) while paired sessions persist atomically
// (mode 0600) in sessionsDir/sessions.json.
func NewManagerWithSessions(stateDir, sessionsDir string) (*Manager, error) {
	pin, err := generatePIN()
	if err != nil {
		return nil, err
	}
	m := &Manager{
		pin:      pin,
		sessions: make(map[string]string),
		fails:    make(map[string]int),
		resetAt:  time.Now().Add(time.Minute),
	}
	if stateDir != "" {
		if err := os.MkdirAll(stateDir, 0750); err != nil {
			return nil, err
		}
		m.pinFile = filepath.Join(stateDir, "pair.pin")
		m.qrFile = filepath.Join(stateDir, "pair.qr")
		if err := writeAtomic(m.pinFile, []byte(pin+"\n")); err != nil {
			return nil, err
		}
	}
	if sessionsDir != "" {
		m.sessionsFile = filepath.Join(sessionsDir, "sessions.json")
		m.loadSessions()
	}
	if err := m.rotateQR(time.Now()); err != nil {
		return nil, err
	}
	return m, nil
}

// PIN returns the current 6-digit pairing code (intended for TV display / local setup).
func (m *Manager) PIN() string {
	m.mu.Lock()
	defer m.mu.Unlock()
	return m.pin
}

// QRToken returns the active single-use QR ticket, rotating it if nearing expiry.
func (m *Manager) QRToken() string {
	m.mu.Lock()
	defer m.mu.Unlock()
	now := time.Now()
	if now.After(m.current.until.Add(-30 * time.Second)) {
		_ = m.rotateQR(now)
	}
	return m.current.value
}

// QRPayload returns the URL encoded in the pairing QR code.
func (m *Manager) QRPayload(host string) string {
	return fmt.Sprintf("http://%s/#q=%s", host, m.QRToken())
}

// Pair validates either a 6-digit PIN or a `q:<token>` QR ticket and issues a
// session token bound to clientIP.
func (m *Manager) Pair(clientIP, secret string) (string, int, error) {
	m.mu.Lock()
	defer m.mu.Unlock()

	now := time.Now()
	if now.After(m.resetAt) {
		m.fails = make(map[string]int)
		m.attempts = 0
		m.resetAt = now.Add(time.Minute)
	}
	if m.fails[clientIP] >= maxFailsIP || m.attempts >= maxFails || len(m.sessions) >= maxSession {
		return "", http.StatusTooManyRequests, errors.New("zu viele Kopplungsversuche")
	}

	secret = strings.TrimSpace(secret)
	scanned := m.acceptsQR(secret, now)
	pinOK := len(secret) == 6 && subtle.ConstantTimeCompare([]byte(m.pin), []byte(secret)) == 1
	if !scanned && !pinOK {
		m.fails[clientIP]++
		m.attempts++
		return "", http.StatusForbidden, errors.New("ungültiger Code")
	}

	var raw [32]byte
	if _, err := rand.Read(raw[:]); err != nil {
		return "", http.StatusServiceUnavailable, err
	}
	token := hex.EncodeToString(raw[:])
	if scanned {
		m.current = scanTicket{}
		m.previous = scanTicket{}
		_ = m.rotateQR(now)
	}
	m.sessions[token] = clientIP
	m.saveSessionsLocked()
	return token, http.StatusOK, nil
}

// IsPaired reports whether the HTTP request carries a valid paired session
// cookie for clientIP.
func (m *Manager) IsPaired(r *http.Request, clientIP string) bool {
	c, err := r.Cookie(CookieName)
	if err != nil || len(c.Value) != 64 {
		return false
	}
	m.mu.Lock()
	ip, ok := m.sessions[c.Value]
	m.mu.Unlock()
	return ok && ip == clientIP
}

// Unpair removes the session cookie if present.
func (m *Manager) Unpair(r *http.Request) {
	if c, err := r.Cookie(CookieName); err == nil {
		m.mu.Lock()
		delete(m.sessions, c.Value)
		m.saveSessionsLocked()
		m.mu.Unlock()
	}
}

// SessionCount returns the number of currently paired devices.
func (m *Manager) SessionCount() int {
	m.mu.Lock()
	defer m.mu.Unlock()
	return len(m.sessions)
}

// SetCookie writes the HttpOnly SameSite=Strict pairing cookie.
func SetCookie(w http.ResponseWriter, token string) {
	http.SetCookie(w, &http.Cookie{
		Name:     CookieName,
		Value:    token,
		Path:     "/",
		MaxAge:   180 * 24 * 3600,
		HttpOnly: true,
		SameSite: http.SameSiteStrictMode,
	})
}

// ClearCookie expires the pairing cookie.
func ClearCookie(w http.ResponseWriter) {
	http.SetCookie(w, &http.Cookie{
		Name:     CookieName,
		Value:    "",
		Path:     "/",
		MaxAge:   -1,
		HttpOnly: true,
		SameSite: http.SameSiteStrictMode,
	})
}

// CheckCSRF validates Origin/X-ReelBox headers on state-changing requests.
func CheckCSRF(r *http.Request, expectedHost string) bool {
	if r.Header.Get("X-ReelBox") != "1" {
		return false
	}
	if sec := r.Header.Get("Sec-Fetch-Site"); sec != "" && sec != "same-origin" && sec != "none" {
		return false
	}
	origin := r.Header.Get("Origin")
	if origin != "" && origin != "http://"+expectedHost && origin != "https://"+expectedHost {
		return false
	}
	return true
}

func (m *Manager) acceptsQR(body string, now time.Time) bool {
	if !strings.HasPrefix(body, "q:") {
		return false
	}
	cand := body[2:]
	if len(cand) != 22 {
		return false
	}
	matched := 0
	for _, t := range []scanTicket{m.current, m.previous} {
		if len(t.value) == len(cand) && now.Before(t.until) {
			matched |= subtle.ConstantTimeCompare([]byte(cand), []byte(t.value))
		}
	}
	return matched == 1
}

func (m *Manager) rotateQR(now time.Time) error {
	var raw [16]byte
	if _, err := rand.Read(raw[:]); err != nil {
		return err
	}
	val := base64.RawURLEncoding.EncodeToString(raw[:])
	if m.qrFile != "" {
		if err := writeAtomic(m.qrFile, []byte(val+"\n")); err != nil {
			return err
		}
	}
	m.previous = m.current
	m.current = scanTicket{value: val, until: now.Add(qrLifetime)}
	return nil
}

func generatePIN() (string, error) {
	n, err := rand.Int(rand.Reader, big.NewInt(1000000))
	if err != nil {
		return "", err
	}
	return fmt.Sprintf("%06d", n.Int64()), nil
}

func writeAtomic(path string, data []byte) error {
	dir := filepath.Dir(path)
	tmp, err := os.CreateTemp(dir, ".pair-*")
	if err != nil {
		return err
	}
	name := tmp.Name()
	if _, err := tmp.Write(data); err != nil {
		tmp.Close()
		os.Remove(name)
		return err
	}
	if err := tmp.Chmod(0600); err != nil {
		tmp.Close()
		os.Remove(name)
		return err
	}
	if err := tmp.Sync(); err != nil {
		tmp.Close()
		os.Remove(name)
		return err
	}
	if err := tmp.Close(); err != nil {
		os.Remove(name)
		return err
	}
	if err := os.Rename(name, path); err != nil {
		os.Remove(name)
		return err
	}
	if d, err := os.Open(dir); err == nil {
		_ = d.Sync()
		_ = d.Close()
	}
	return nil
}

func (m *Manager) loadSessions() {
	if m.sessionsFile == "" {
		return
	}
	fi, err := os.Lstat(m.sessionsFile)
	if err != nil || !fi.Mode().IsRegular() || fi.Mode().Perm()&0077 != 0 || fi.Size() > 64*1024 {
		return
	}
	if st, ok := fi.Sys().(*syscall.Stat_t); ok && os.Geteuid() == 0 && st.Uid != 0 {
		return
	}
	raw, err := os.ReadFile(m.sessionsFile)
	if err != nil {
		return
	}
	var stored map[string]string
	if json.Unmarshal(raw, &stored) != nil {
		return
	}
	for tok, ip := range stored {
		if len(m.sessions) >= maxSession {
			break
		}
		if len(tok) != 64 || ip == "" {
			continue
		}
		if _, err := hex.DecodeString(tok); err != nil {
			continue
		}
		m.sessions[tok] = ip
	}
}

func (m *Manager) saveSessionsLocked() {
	if m.sessionsFile == "" {
		return
	}
	dir := filepath.Dir(m.sessionsFile)
	if err := os.MkdirAll(dir, 0700); err != nil {
		return
	}
	_ = os.Chmod(dir, 0700)
	raw, err := json.Marshal(m.sessions)
	if err != nil {
		return
	}
	_ = writeAtomic(m.sessionsFile, append(raw, '\n'))
}

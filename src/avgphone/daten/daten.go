// SPDX-License-Identifier: GPL-2.0-only
// Package daten fetches, verifies (HTTPS + Ed25519 + SHA-256 + schema + size limits),
// and atomically publishes daten/ files without transmitting box identifiers.
package daten

import (
	"bytes"
	"context"
	"crypto/ed25519"
	"crypto/sha256"
	"crypto/tls"
	"crypto/x509"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"time"

	"vdrsystem.local/avgphone/produkt"
)

const (
	DefaultInterval  = 24 * time.Hour
	MaxSigBytes      = 512
	MaxManifestBytes = 64 * 1024
	MaxAnbieterBytes = 256 * 1024
	MaxOrderBytes    = 128 * 1024
	MaxLogosIdxBytes = 64 * 1024
	MaxVersionBytes  = 64 * 1024
	HTTPTimeout      = 12 * time.Second
	CacheSkewGrace   = 15 * time.Minute
	CacheSkewRetry   = 2 * time.Minute
)

// Config configures the data sync manager.
type Config struct {
	ConfigPath string        // /etc/vdr-daten/quelle.json
	PubKeyPath string        // /etc/vdr-daten/pubkey.ed25519
	BuiltinDir string        // /etc/vdr-daten
	RuntimeDir string        // /run/vdr-daten
	PersistDir string        // /aufnahme/vdr/daten (optional, only if writable)
	CAFile     string        // /etc/ssl/certs/ca-certificates.crt (optional override)
	BaseURL    string        // Optional override for quelle.json url
	Interval   time.Duration // Default 24h
	Now        func() time.Time
}

// UserAgent returns the privacy-safe HTTP User-Agent derived from produkt.json.
func UserAgent() string {
	return produkt.UserAgent()
}

type sourceConfig struct {
	Schema     int    `json:"schema"`
	URL        string `json:"url"`
	MinIntSec  int    `json:"min_intervall_sekunden"`
}

// Manifest mirrors daten/manifest.json.
type Manifest struct {
	Schema     int                     `json:"schema"`
	Generation int                     `json:"generation"`
	Stand      string                  `json:"stand"`
	Dateien    map[string]ManifestFile `json:"dateien"`
}

// ManifestFile holds hash and exact byte size of one data file.
type ManifestFile struct {
	SHA256       string `json:"sha256"`
	GroesseBytes int    `json:"groesse_bytes"`
}

type checkState struct {
	LastCheckUnix      int64  `json:"last_check_unix"`
	LastSuccessUnix    int64  `json:"last_success_unix,omitempty"`
	FailedSinceUnix    int64  `json:"failed_since_unix,omitempty"`
	CacheSkewSinceUnix int64  `json:"cache_skew_since_unix,omitempty"`
	LastResult         string `json:"last_result"`
	LastError          string `json:"last_error,omitempty"`
}

// Status is exposed via GET /api/daten and CLI.
type Status struct {
	Stand            string `json:"stand"`
	Generation       int    `json:"generation"`
	SourceDir        string `json:"sourceDir"`
	ProviderCount    int    `json:"providerCount"`
	RepoURL          string `json:"repoUrl"`
	PubKeyConfigured bool   `json:"pubKeyConfigured"`
	LastCheck        string `json:"lastCheck,omitempty"`
	LastSuccess      string `json:"lastSuccess,omitempty"`
	FailedSince      string `json:"failedSince,omitempty"`
	Verified         bool   `json:"verified"`
	LastResult       string `json:"lastResult"`
	LastError        string `json:"lastError,omitempty"`
}

// Manager coordinates daily and on-demand HTTPS data synchronization.
type Manager struct {
	cfg    Config
	mu     sync.Mutex
	client *http.Client
	nowFn  func() time.Time
	status Status
}

// NewManager creates a Manager and initializes the active status from local files.
func NewManager(cfg Config) *Manager {
	if cfg.ConfigPath == "" {
		cfg.ConfigPath = "/etc/vdr-daten/quelle.json"
	}
	if cfg.PubKeyPath == "" {
		cfg.PubKeyPath = "/etc/vdr-daten/pubkey.ed25519"
	}
	if cfg.BuiltinDir == "" {
		cfg.BuiltinDir = "/etc/vdr-daten"
	}
	if cfg.RuntimeDir == "" {
		cfg.RuntimeDir = "/run/vdr-daten"
	}
	if cfg.CAFile == "" {
		cfg.CAFile = "/etc/ssl/certs/ca-certificates.crt"
	}
	if cfg.Interval <= 0 {
		cfg.Interval = DefaultInterval
	}
	if cfg.Now == nil {
		cfg.Now = time.Now
	}
	if envURL := strings.TrimSpace(os.Getenv("AVG_DATEN_URL")); envURL != "" && cfg.BaseURL == "" {
		cfg.BaseURL = envURL
	}
	if envPK := strings.TrimSpace(os.Getenv("AVG_DATEN_PUBKEY")); envPK != "" {
		cfg.PubKeyPath = envPK
	}
	if envCA := strings.TrimSpace(os.Getenv("AVG_DATEN_CA_FILE")); envCA != "" {
		cfg.CAFile = envCA
	}

	m := &Manager{
		cfg:   cfg,
		nowFn: cfg.Now,
	}
	m.client = m.buildHTTPClient()
	m.refreshLocalStatusLocked()
	return m
}

func (m *Manager) buildHTTPClient() *http.Client {
	tlsCfg := &tls.Config{
		MinVersion: tls.VersionTLS12,
	}
	if m.cfg.CAFile != "" {
		if pemBytes, err := os.ReadFile(m.cfg.CAFile); err == nil && len(pemBytes) > 0 {
			pool := x509.NewCertPool()
			if pool.AppendCertsFromPEM(pemBytes) {
				tlsCfg.RootCAs = pool
			}
		}
	}
	dialer := &net.Dialer{
		Timeout:       6 * time.Second,
		KeepAlive:     0,
		FallbackDelay: 300 * time.Millisecond,
	}
	tr := &http.Transport{
		DialContext:         dialer.DialContext,
		TLSClientConfig:     tlsCfg,
		DisableKeepAlives:   true,
		TLSHandshakeTimeout: 6 * time.Second,
	}
	return &http.Client{
		Transport: tr,
		Timeout:   HTTPTimeout,
		CheckRedirect: func(req *http.Request, via []*http.Request) error {
			if len(via) >= 3 {
				return errors.New("zu viele Weiterleitungen")
			}
			if req.URL.Scheme != "https" {
				return errors.New("Weiterleitung auf unverschluesseltes HTTP verweigert")
			}
			req.Header.Set("User-Agent", UserAgent())
			return nil
		},
	}
}

func (m *Manager) resolvedBaseURL() string {
	if strings.TrimSpace(m.cfg.BaseURL) != "" {
		return strings.TrimRight(strings.TrimSpace(m.cfg.BaseURL), "/")
	}
	if raw, err := os.ReadFile(m.cfg.ConfigPath); err == nil {
		var sc sourceConfig
		if json.Unmarshal(raw, &sc) == nil && strings.TrimSpace(sc.URL) != "" {
			return strings.TrimRight(strings.TrimSpace(sc.URL), "/")
		}
	}
	return ""
}

func (m *Manager) loadPubKey() (ed25519.PublicKey, error) {
	raw, err := os.ReadFile(m.cfg.PubKeyPath)
	if err != nil {
		return nil, fmt.Errorf("oeffentlicher Schluessel fehlt: %w", err)
	}
	s := strings.TrimSpace(string(raw))
	if s == "" || strings.EqualFold(s, "UNCONFIGURED") {
		return nil, errors.New("oeffentlicher Ed25519-Schluessel noch nicht eingerichtet")
	}
	b, err := base64.StdEncoding.DecodeString(s)
	if err != nil || len(b) != ed25519.PublicKeySize {
		return nil, errors.New("ungueltiger oeffentlicher Ed25519-Schluessel")
	}
	return ed25519.PublicKey(b), nil
}

func (m *Manager) activeDirs() []string {
	dirs := []string{m.cfg.RuntimeDir}
	if m.cfg.PersistDir != "" {
		dirs = append(dirs, m.cfg.PersistDir)
	}
	dirs = append(dirs, m.cfg.BuiltinDir)
	return dirs
}

// ActiveDataDir returns the highest-priority valid data directory.
func (m *Manager) ActiveDataDir() string {
	for _, d := range m.activeDirs() {
		if d == "" {
			continue
		}
		if raw, err := os.ReadFile(filepath.Join(d, "anbieter.json")); err == nil {
			if _, _, err := validateAnbieter(raw); err == nil {
				return d
			}
		}
	}
	return m.cfg.BuiltinDir
}

func (m *Manager) refreshLocalStatusLocked() {
	dir := m.ActiveDataDir()
	st := Status{
		SourceDir: dir,
		RepoURL:   m.resolvedBaseURL(),
	}
	if _, err := m.loadPubKey(); err == nil {
		st.PubKeyConfigured = true
	}
	if raw, err := os.ReadFile(filepath.Join(dir, "anbieter.json")); err == nil {
		if stand, count, err := validateAnbieter(raw); err == nil {
			st.Stand = stand
			st.ProviderCount = count
		}
	}
	if raw, err := os.ReadFile(filepath.Join(dir, "manifest.json")); err == nil {
		var mf Manifest
		if json.Unmarshal(raw, &mf) == nil && mf.Schema == 1 {
			st.Generation = mf.Generation
			if mf.Stand != "" {
				st.Stand = mf.Stand
			}
		}
	}
	if cs, ok := m.readCheckState(); ok {
		if cs.LastCheckUnix > 0 {
			st.LastCheck = time.Unix(cs.LastCheckUnix, 0).UTC().Format(time.RFC3339)
		}
		if cs.LastSuccessUnix > 0 {
			st.LastSuccess = time.Unix(cs.LastSuccessUnix, 0).UTC().Format(time.RFC3339)
		}
		if cs.FailedSinceUnix > 0 {
			st.FailedSince = time.Unix(cs.FailedSinceUnix, 0).UTC().Format(time.RFC3339)
		}
		st.LastResult = cs.LastResult
		st.LastError = cs.LastError
		st.Verified = cs.LastSuccessUnix > 0 && cs.FailedSinceUnix == 0 &&
			(cs.LastResult == "aktualisiert" || cs.LastResult == "uebersprungen_tageslimit" || cs.LastResult == "wird_wiederholt")
	}
	if st.LastResult == "" {
		st.LastResult = "lokal"
	}
	m.status = st
}

// Status returns the current data state (thread-safe).
func (m *Manager) Status() Status {
	m.mu.Lock()
	defer m.mu.Unlock()
	m.refreshLocalStatusLocked()
	return m.status
}

func (m *Manager) checkStatePath() string {
	if m.cfg.PersistDir != "" && dirWritable(m.cfg.PersistDir) {
		return filepath.Join(m.cfg.PersistDir, "last-check.json")
	}
	return filepath.Join(m.cfg.RuntimeDir, "last-check.json")
}

func (m *Manager) readCheckState() (checkState, bool) {
	var best checkState
	found := false
	for _, p := range []string{
		filepath.Join(m.cfg.RuntimeDir, "last-check.json"),
		filepath.Join(m.cfg.PersistDir, "last-check.json"),
	} {
		if p == "last-check.json" {
			continue
		}
		if raw, err := os.ReadFile(p); err == nil {
			var cs checkState
			if json.Unmarshal(raw, &cs) == nil {
				if !found || cs.LastCheckUnix > best.LastCheckUnix {
					best = cs
					found = true
				}
			}
		}
	}
	return best, found
}

func (m *Manager) writeCheckState(result, errMsg string) {
	now := m.nowFn().Unix()
	prev, hadPrev := m.readCheckState()
	cs := checkState{
		LastCheckUnix:      now,
		LastSuccessUnix:    prev.LastSuccessUnix,
		FailedSinceUnix:    prev.FailedSinceUnix,
		CacheSkewSinceUnix: prev.CacheSkewSinceUnix,
		LastResult:         result,
		LastError:          errMsg,
	}
	switch result {
	case "aktualisiert":
		// Only a cryptographically verified Ed25519 manifest fetch counts as verified success.
		cs.LastSuccessUnix = now
		cs.FailedSinceUnix = 0
		cs.CacheSkewSinceUnix = 0
	case "wird_wiederholt":
		// Transient CDN cache skew (e.g. raw.githubusercontent.com ~5 min TTL):
		// keep previous verified state without raising a TV error; retry automatically later.
		cs.LastError = ""
		if cs.CacheSkewSinceUnix <= 0 {
			cs.CacheSkewSinceUnix = now
		}
	case "keine_neuigkeiten":
		// HTTP 404 is unsigned: never counts as verified success, keep prior timestamps.
		cs.CacheSkewSinceUnix = 0
	default:
		cs.CacheSkewSinceUnix = 0
		if !hadPrev || cs.FailedSinceUnix <= 0 {
			cs.FailedSinceUnix = now
		}
	}
	raw, err := json.Marshal(cs)
	if err != nil {
		return
	}
	_ = atomicWriteFile(filepath.Join(m.cfg.RuntimeDir, "last-check.json"), raw, 0o644)
	if m.cfg.PersistDir != "" && dirWritable(m.cfg.PersistDir) {
		_ = atomicWriteFile(filepath.Join(m.cfg.PersistDir, "last-check.json"), raw, 0o644)
	}
}

func (m *Manager) isCacheSkewWithinGrace() bool {
	prev, ok := m.readCheckState()
	if !ok || prev.CacheSkewSinceUnix <= 0 {
		return true
	}
	elapsed := m.nowFn().Unix() - prev.CacheSkewSinceUnix
	return elapsed >= 0 && elapsed <= int64(CacheSkewGrace.Seconds())
}

func validatePayloadForRel(rel string, body []byte) error {
	switch rel {
	case "anbieter.json":
		_, _, err := validateAnbieter(body)
		return err
	case "reihenfolgen.json":
		return validateReihenfolgen(body)
	case "logos/index.json":
		return validateLogosIndex(body)
	case "versionen.json":
		return validateVersionen(body)
	default:
		return errors.New("unbekannte Datei")
	}
}

func dirWritable(dir string) bool {
	if dir == "" {
		return false
	}
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return false
	}
	f, err := os.CreateTemp(dir, ".rwcheck-*")
	if err != nil {
		return false
	}
	name := f.Name()
	_ = f.Close()
	_ = os.Remove(name)
	return true
}

func atomicWriteFile(dst string, data []byte, mode os.FileMode) error {
	dir := filepath.Dir(dst)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	tmp, err := os.CreateTemp(dir, ".tmp-*")
	if err != nil {
		return err
	}
	tmpName := tmp.Name()
	cleanup := true
	defer func() {
		if cleanup {
			_ = os.Remove(tmpName)
		}
	}()
	if _, err := tmp.Write(data); err != nil {
		_ = tmp.Close()
		return err
	}
	if err := tmp.Chmod(mode); err != nil {
		_ = tmp.Close()
		return err
	}
	if err := tmp.Sync(); err != nil {
		_ = tmp.Close()
		return err
	}
	if err := tmp.Close(); err != nil {
		return err
	}
	if err := os.Rename(tmpName, dst); err != nil {
		return err
	}
	cleanup = false
	return nil
}

type httpStatusError struct {
	StatusCode int
	Path       string
}

func (e *httpStatusError) Error() string {
	return fmt.Sprintf("HTTP-Status %d fuer %s", e.StatusCode, e.Path)
}

func isHTTPNotFound(err error) bool {
	var se *httpStatusError
	return errors.As(err, &se) && se.StatusCode == http.StatusNotFound
}

func (m *Manager) fetchHTTPS(ctx context.Context, rawURL string, maxBytes int64) ([]byte, error) {
	u, err := url.Parse(rawURL)
	if err != nil || u.Scheme != "https" || u.Host == "" {
		return nil, fmt.Errorf("nur HTTPS-URLs erlaubt: %q", rawURL)
	}
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, u.String(), nil)
	if err != nil {
		return nil, err
	}
	// Privacy: send ONLY a fixed generic User-Agent, never cookies or box identifiers.
	req.Header = http.Header{
		"User-Agent": []string{UserAgent()},
		"Accept":     []string{"application/json, text/plain"},
	}
	resp, err := m.client.Do(req)
	if err != nil {
		return nil, err
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return nil, &httpStatusError{StatusCode: resp.StatusCode, Path: u.Path}
	}
	if resp.ContentLength > maxBytes {
		return nil, fmt.Errorf("Antwort zu gross (%d > %d B)", resp.ContentLength, maxBytes)
	}
	limited := io.LimitReader(resp.Body, maxBytes+1)
	data, err := io.ReadAll(limited)
	if err != nil {
		return nil, err
	}
	if int64(len(data)) > maxBytes {
		return nil, fmt.Errorf("Datei ueberschreitet Groessenlimit (%d B)", maxBytes)
	}
	return data, nil
}

// Sync fetches and verifies daten/ over HTTPS.
// If manual==false, checks at most once per configured Interval (default 24h).
// On ANY error, preserves the last known good state untouched!
func (m *Manager) Sync(ctx context.Context, manual bool) (Status, error) {
	m.mu.Lock()
	defer m.mu.Unlock()
	m.refreshLocalStatusLocked()

	if !manual {
		if cs, ok := m.readCheckState(); ok && cs.LastCheckUnix > 0 && cs.LastResult == "aktualisiert" && cs.FailedSinceUnix == 0 {
			age := m.nowFn().Sub(time.Unix(cs.LastCheckUnix, 0))
			if age >= 0 && age < m.cfg.Interval {
				m.status.LastResult = "uebersprungen_tageslimit"
				m.status.Verified = cs.LastSuccessUnix > 0
				return m.status, nil
			}
		}
	}

	// If system clock is clearly implausible (e.g. dead RTC without DVB-TDT), try SNTP before TLS.
	if m.nowFn().Year() < 2026 && os.Getenv("AVG_SKIP_SNTP") != "1" {
		sntpCtx, cancel := context.WithTimeout(ctx, 4*time.Second)
		_, _ = SyncClockViaSNTP(sntpCtx, nil, true)
		cancel()
	}

	baseURL := m.resolvedBaseURL()
	if baseURL == "" {
		err := errors.New("keine HTTPS-Datenquelle konfiguriert")
		m.writeCheckState("fehler", err.Error())
		m.refreshLocalStatusLocked()
		return m.status, err
	}
	pubKey, err := m.loadPubKey()
	if err != nil {
		m.writeCheckState("nicht_eingerichtet", err.Error())
		m.refreshLocalStatusLocked()
		return m.status, err
	}

	// 1. Fetch manifest.json + manifest.json.sig
	// Ein noch nicht vorhandenes Repository (HTTP 404 auf Manifest/Signatur) gilt
	// als "keine Neuigkeiten" ohne Fehlermeldung; der lokale Stand bleibt unveraendert.
	sigRaw, err := m.fetchHTTPS(ctx, baseURL+"/manifest.json.sig", MaxSigBytes)
	if err != nil {
		if isHTTPNotFound(err) {
			m.writeCheckState("keine_neuigkeiten", "")
			m.refreshLocalStatusLocked()
			return m.status, nil
		}
		m.writeCheckState("fehler", "Signatur-Abruf: "+err.Error())
		m.refreshLocalStatusLocked()
		return m.status, err
	}
	sigBytes, err := base64.StdEncoding.DecodeString(strings.TrimSpace(string(sigRaw)))
	if err != nil || len(sigBytes) != ed25519.SignatureSize {
		err = errors.New("ungueltiges Ed25519-Signaturformat")
		m.writeCheckState("fehler", err.Error())
		m.refreshLocalStatusLocked()
		return m.status, err
	}

	manifestRaw, err := m.fetchHTTPS(ctx, baseURL+"/manifest.json", MaxManifestBytes)
	if err != nil {
		if isHTTPNotFound(err) {
			m.writeCheckState("keine_neuigkeiten", "")
			m.refreshLocalStatusLocked()
			return m.status, nil
		}
		m.writeCheckState("fehler", "Manifest-Abruf: "+err.Error())
		m.refreshLocalStatusLocked()
		return m.status, err
	}

	// 2. Cryptographic Ed25519 signature check over exact manifest bytes
	if !ed25519.Verify(pubKey, manifestRaw, sigBytes) {
		// Transient CDN cache skew: new signature already served while manifest.json is still
		// the exact previously verified local copy (within CacheSkewGrace).
		if localMf, rerr := os.ReadFile(filepath.Join(m.ActiveDataDir(), "manifest.json")); rerr == nil &&
			bytes.Equal(manifestRaw, localMf) && m.isCacheSkewWithinGrace() {
			m.writeCheckState("wird_wiederholt", "")
			m.refreshLocalStatusLocked()
			return m.status, nil
		}
		err = errors.New("Ed25519-Signatur ungueltig (alter Stand bleibt erhalten)")
		m.writeCheckState("fehler", err.Error())
		m.refreshLocalStatusLocked()
		return m.status, err
	}

	// 3. Parse manifest and enforce anti-rollback on generation
	var mf Manifest
	if err := json.Unmarshal(manifestRaw, &mf); err != nil || mf.Schema != 1 || mf.Generation < 1 {
		err = errors.New("Manifest-Schema ungueltig")
		m.writeCheckState("fehler", err.Error())
		m.refreshLocalStatusLocked()
		return m.status, err
	}
	if m.status.Generation > 0 && mf.Generation < m.status.Generation {
		err = fmt.Errorf("Rueckschritt verweigert (Generation %d < aktuell %d)", mf.Generation, m.status.Generation)
		m.writeCheckState("fehler", err.Error())
		m.refreshLocalStatusLocked()
		return m.status, err
	}

	// 4. Download & verify every required file against manifest SHA-256 + exact size + semantic format
	required := []struct {
		rel      string
		maxBytes int64
	}{
		{"anbieter.json", MaxAnbieterBytes},
		{"reihenfolgen.json", MaxOrderBytes},
		{"logos/index.json", MaxLogosIdxBytes},
		{"versionen.json", MaxVersionBytes},
	}

	downloaded := make(map[string][]byte, len(required)+2)
	for _, req := range required {
		meta, ok := mf.Dateien[req.rel]
		if !ok {
			err = fmt.Errorf("Pflichtdatei fehlt im Manifest: %s", req.rel)
			m.writeCheckState("fehler", err.Error())
			m.refreshLocalStatusLocked()
			return m.status, err
		}
		if meta.GroesseBytes <= 0 || int64(meta.GroesseBytes) > req.maxBytes {
			err = fmt.Errorf("Dateigroesse im Manifest ungueltig fuer %s", req.rel)
			m.writeCheckState("fehler", err.Error())
			m.refreshLocalStatusLocked()
			return m.status, err
		}
		body, ferr := m.fetchHTTPS(ctx, baseURL+"/"+req.rel, req.maxBytes)
		if ferr != nil {
			m.writeCheckState("fehler", req.rel+": "+ferr.Error())
			m.refreshLocalStatusLocked()
			return m.status, ferr
		}
		sum := sha256.Sum256(body)
		sizeMismatch := len(body) != meta.GroesseBytes
		hashMismatch := hex.EncodeToString(sum[:]) != strings.ToLower(meta.SHA256)
		if sizeMismatch || hashMismatch {
			// CDN cache skew on raw.githubusercontent.com (~5 min TTL):
			// New signed manifest (gen > current) paired with an older, still schema-valid
			// payload file must NOT publish and must NOT show an error on TV, but retry later.
			if mf.Generation > m.status.Generation && validatePayloadForRel(req.rel, body) == nil && m.isCacheSkewWithinGrace() {
				m.writeCheckState("wird_wiederholt", "")
				m.refreshLocalStatusLocked()
				return m.status, nil
			}
			if sizeMismatch {
				err = fmt.Errorf("Groessenabweichung fuer %s (%d != %d)", req.rel, len(body), meta.GroesseBytes)
			} else {
				err = fmt.Errorf("SHA-256-Abweichung fuer %s", req.rel)
			}
			m.writeCheckState("fehler", err.Error())
			m.refreshLocalStatusLocked()
			return m.status, err
		}
		downloaded[req.rel] = body
	}

	// 5. Deep semantic format validation BEFORE touching active files
	if _, _, err := validateAnbieter(downloaded["anbieter.json"]); err != nil {
		m.writeCheckState("fehler", "anbieter.json: "+err.Error())
		m.refreshLocalStatusLocked()
		return m.status, err
	}
	if err := validateReihenfolgen(downloaded["reihenfolgen.json"]); err != nil {
		m.writeCheckState("fehler", "reihenfolgen.json: "+err.Error())
		m.refreshLocalStatusLocked()
		return m.status, err
	}
	if err := validateLogosIndex(downloaded["logos/index.json"]); err != nil {
		m.writeCheckState("fehler", "logos/index.json: "+err.Error())
		m.refreshLocalStatusLocked()
		return m.status, err
	}
	if err := validateVersionen(downloaded["versionen.json"]); err != nil {
		m.writeCheckState("fehler", "versionen.json: "+err.Error())
		m.refreshLocalStatusLocked()
		return m.status, err
	}

	downloaded["manifest.json"] = manifestRaw
	downloaded["manifest.json.sig"] = sigRaw

	// 6. Atomically publish to RuntimeDir (and PersistDir on HDD if writable)
	if err := publishDir(m.cfg.RuntimeDir, downloaded); err != nil {
		m.writeCheckState("fehler", "Speichern fehlgeschlagen: "+err.Error())
		m.refreshLocalStatusLocked()
		return m.status, err
	}
	if m.cfg.PersistDir != "" && dirWritable(m.cfg.PersistDir) {
		_ = publishDir(m.cfg.PersistDir, downloaded)
	}

	m.writeCheckState("aktualisiert", "")
	m.refreshLocalStatusLocked()
	return m.status, nil
}

func publishDir(dir string, files map[string][]byte) error {
	// Write payload files first, manifest.json last so readers never observe partial updates.
	order := []string{
		"anbieter.json",
		"reihenfolgen.json",
		"logos/index.json",
		"versionen.json",
		"manifest.json.sig",
		"manifest.json",
	}
	for _, rel := range order {
		data, ok := files[rel]
		if !ok {
			continue
		}
		if err := atomicWriteFile(filepath.Join(dir, filepath.FromSlash(rel)), data, 0o644); err != nil {
			return err
		}
	}
	return nil
}

// StartDailyLoop runs background checks at most once per 24 hours without blocking boot.
func (m *Manager) StartDailyLoop(ctx context.Context) {
	go func() {
		// Wait 90s after boot so TV, VDR and network settle first.
		select {
		case <-ctx.Done():
			return
		case <-time.After(90 * time.Second):
		}
		syncCtx, cancel := context.WithTimeout(ctx, 25*time.Second)
		_, _ = m.Sync(syncCtx, false)
		cancel()

		t := time.NewTicker(CacheSkewRetry)
		defer t.Stop()
		lastFull := m.nowFn()
		for {
			select {
			case <-ctx.Done():
				return
			case <-t.C:
				st := m.Status()
				if st.LastResult == "wird_wiederholt" {
					syncCtx, cancel := context.WithTimeout(ctx, 25*time.Second)
					_, _ = m.Sync(syncCtx, true)
					cancel()
					continue
				}
				if m.nowFn().Sub(lastFull) >= 6*time.Hour {
					lastFull = m.nowFn()
					syncCtx, cancel := context.WithTimeout(ctx, 25*time.Second)
					_, _ = m.Sync(syncCtx, false)
					cancel()
				}
			}
		}
	}()
}

// --- Semantic JSON validators ------------------------------------------------

func validateAnbieter(raw []byte) (string, int, error) {
	var doc struct {
		Schema  int    `json:"schema"`
		Stand   string `json:"stand"`
		Laender []struct {
			Code string `json:"code"`
			Name string `json:"name"`
		} `json:"laender"`
		Anbieter []struct {
			ID              string `json:"id"`
			Land            string `json:"land"`
			Name            string `json:"name"`
			Empfangsart     string `json:"empfangsart"`
			Startfrequenzen []struct {
				FrequenzKHz  int    `json:"frequenz_khz"`
				Symbolrate   int    `json:"symbolrate"`
				Modulation   string `json:"modulation"`
				Polarisation string `json:"polarisation"`
			} `json:"startfrequenzen"`
			Quellen []struct {
				Bezeichnung string `json:"bezeichnung"`
				URL         string `json:"url"`
			} `json:"quellen"`
		} `json:"anbieter"`
	}
	if err := json.Unmarshal(raw, &doc); err != nil {
		return "", 0, err
	}
	if doc.Schema != 1 || len(doc.Laender) == 0 || len(doc.Anbieter) == 0 {
		return "", 0, errors.New("ungueltiges Schema oder leere Listen")
	}
	for _, a := range doc.Anbieter {
		if a.ID == "" || len(a.Land) != 2 || a.Name == "" {
			return "", 0, fmt.Errorf("unvollstaendiger Anbieter %q", a.ID)
		}
		if a.Empfangsart != "dvb-c" && a.Empfangsart != "dvb-s" {
			return "", 0, fmt.Errorf("ungueltige Empfangsart %q", a.Empfangsart)
		}
		if len(a.Startfrequenzen) == 0 || len(a.Quellen) == 0 {
			return "", 0, fmt.Errorf("Anbieter %q ohne Startfrequenzen oder Quellen", a.ID)
		}
		for _, sf := range a.Startfrequenzen {
			if a.Empfangsart == "dvb-c" {
				if sf.FrequenzKHz < 47000 || sf.FrequenzKHz > 1002000 || sf.Symbolrate < 1000 || sf.Symbolrate > 7200 {
					return "", 0, fmt.Errorf("ungueltige DVB-C Parameter bei %q", a.ID)
				}
			} else {
				if sf.FrequenzKHz < 10700000 || sf.FrequenzKHz > 12750000 || (sf.Polarisation != "H" && sf.Polarisation != "V") {
					return "", 0, fmt.Errorf("ungueltige DVB-S Parameter bei %q", a.ID)
				}
			}
		}
	}
	return doc.Stand, len(doc.Anbieter), nil
}

func validateReihenfolgen(raw []byte) error {
	var doc struct {
		Schema       int `json:"schema"`
		Reihenfolgen []struct {
			ID    string   `json:"id"`
			Name  string   `json:"name"`
			TV    []string `json:"tv"`
			Radio []string `json:"radio"`
		} `json:"reihenfolgen"`
	}
	if err := json.Unmarshal(raw, &doc); err != nil {
		return err
	}
	if doc.Schema != 1 || len(doc.Reihenfolgen) == 0 {
		return errors.New("ungueltiges Schema oder leere Reihenfolgen")
	}
	for _, r := range doc.Reihenfolgen {
		if r.ID == "" || len(r.TV) == 0 {
			return fmt.Errorf("unvollstaendige Reihenfolge %q", r.ID)
		}
	}
	return nil
}

func validateLogosIndex(raw []byte) error {
	var doc struct {
		Schema int `json:"schema"`
		Logos  []struct {
			Datei string `json:"datei"`
			SPDX  string `json:"spdx"`
		} `json:"logos"`
	}
	if err := json.Unmarshal(raw, &doc); err != nil {
		return err
	}
	if doc.Schema != 1 {
		return errors.New("ungueltiges Schema")
	}
	for _, l := range doc.Logos {
		if l.Datei == "" || strings.Contains(l.Datei, "..") || l.SPDX == "" {
			return errors.New("ungueltiger Logo-Eintrag")
		}
	}
	return nil
}

func validateVersionen(raw []byte) error {
	var doc struct {
		Schema    int `json:"schema"`
		Versionen []struct {
			Version string `json:"version"`
			Abbild  struct {
				URL             string `json:"url"`
				SHA256          string `json:"sha256"`
				EnthaeltKarteBin bool  `json:"enthaelt_karte_bin"`
			} `json:"abbild"`
		} `json:"versionen"`
	}
	if err := json.Unmarshal(raw, &doc); err != nil {
		return err
	}
	if doc.Schema != 1 {
		return errors.New("ungueltiges Schema")
	}
	for _, v := range doc.Versionen {
		if v.Version == "" || !strings.HasPrefix(v.Abbild.URL, "https://") || len(v.Abbild.SHA256) != 64 || v.Abbild.EnthaeltKarteBin {
			return fmt.Errorf("ungueltiger Versionseintrag %q", v.Version)
		}
	}
	return nil
}

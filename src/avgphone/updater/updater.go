// SPDX-License-Identifier: GPL-2.0-only
// Package updater checks signed GitHub release metadata (from daten/versionen.json),
// enforces anti-downgrade, Ed25519 signature + SHA-256 verification, recording guards,
// and TV-confirmed installation into the free A/B slot (vdr_a / vdr_b).
package updater

import (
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
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"time"

	"vdrsystem.local/avgphone/daten"
	"vdrsystem.local/avgphone/produkt"
	"vdrsystem.local/avgphone/svdrp"
)

const (
	MaxImageBytes      = 64 * 1024 * 1024 // 64 MiB hard cap for zstd initrd
	MaxSigBytes        = 512
	ImminentRecLeadSec = 30 * 60 // Block update if a recording starts within 30 minutes
	DownloadTimeout    = 3 * time.Minute
)

// ReleaseAsset describes a public release image (always without karte.bin).
type ReleaseAsset struct {
	URL              string `json:"url"`
	SigURL           string `json:"sig_url,omitempty"`
	SHA256           string `json:"sha256"`
	GroesseBytes     int64  `json:"groesse_bytes"`
	EnthaeltKarteBin bool   `json:"enthaelt_karte_bin"`
}

// ReleaseEntry mirrors one item in daten/versionen.json.
type ReleaseEntry struct {
	Version     string       `json:"version"`
	Datum       string       `json:"datum"`
	Aenderungen []string     `json:"aenderungen"`
	Abbild      ReleaseAsset `json:"abbild"`
	QuellenGPL  struct {
		URL          string `json:"url"`
		SHA256       string `json:"sha256"`
		GroesseBytes int64  `json:"groesse_bytes"`
	} `json:"quellen_gpl"`
}

type versionenDoc struct {
	Schema    int            `json:"schema"`
	Stand     string         `json:"stand"`
	Kanal     string         `json:"kanal"`
	Aktuell   string         `json:"aktuell"`
	Versionen []ReleaseEntry `json:"versionen"`
}

// UpdateInfo summarizes update availability and guard status for TV OSD and Web-App.
type UpdateInfo struct {
	CurrentVersion string   `json:"currentVersion"`
	Available      bool     `json:"available"`
	LatestVersion  string   `json:"latestVersion,omitempty"`
	ReleaseDate    string   `json:"releaseDate,omitempty"`
	Changes        []string `json:"changes,omitempty"`
	SizeBytes      int64    `json:"sizeBytes,omitempty"`
	ActiveSlot     string   `json:"activeSlot"`
	FreeSlot       string   `json:"freeSlot"`
	CanInstall     bool     `json:"canInstall"`
	BlockedReason  string   `json:"blockedReason,omitempty"`
	TVConfirmOnly  bool     `json:"tvConfirmOnly"`
	CheckState     string   `json:"checkState"`            // "ok", "error", "unverified"
	CheckError     string   `json:"checkError,omitempty"`
	LastCheck      string   `json:"lastCheck,omitempty"`
	LastSuccess    string   `json:"lastSuccess,omitempty"`
	FailedSince    string   `json:"failedSince,omitempty"`
	CheckHint      string   `json:"checkHint,omitempty"`
}

// StagedUpdate represents a verified downloaded release image ready for slot flashing.
type StagedUpdate struct {
	Version   string
	ImagePath string
	SHA256    string
	SizeBytes int64
	FreeSlot  string
}

// Config configures the software updater.
type Config struct {
	VersionFile  string // /etc/vdr-version
	PubKeyPath   string // /etc/vdr-daten/pubkey.ed25519
	BootSlotFile string // /run/boot.slot
	StorageFile  string // /run/storage.mode
	ApplyScript  string // /usr/bin/avg-ota-apply
	StageDir     string // /tmp/vdr-ota
	CAFile       string // /etc/ssl/certs/ca-certificates.crt
	Daten        *daten.Manager
	SVDRP        *svdrp.Client
}

// Manager performs release checks, Ed25519/SHA-256 verification and guarded installation.
type Manager struct {
	cfg    Config
	client *http.Client
}

// NewManager creates an updater Manager.
func NewManager(cfg Config) *Manager {
	if cfg.VersionFile == "" {
		cfg.VersionFile = "/etc/vdr-version"
	}
	if cfg.PubKeyPath == "" {
		cfg.PubKeyPath = "/etc/vdr-daten/pubkey.ed25519"
	}
	if cfg.BootSlotFile == "" {
		cfg.BootSlotFile = "/run/boot.slot"
	}
	if cfg.StorageFile == "" {
		cfg.StorageFile = "/run/storage.mode"
	}
	if cfg.ApplyScript == "" {
		cfg.ApplyScript = "/usr/bin/avg-ota-apply"
	}
	if cfg.StageDir == "" {
		cfg.StageDir = "/tmp/vdr-ota"
	}
	if cfg.CAFile == "" {
		cfg.CAFile = "/etc/ssl/certs/ca-certificates.crt"
	}
	if envPK := strings.TrimSpace(os.Getenv("AVG_DATEN_PUBKEY")); envPK != "" {
		cfg.PubKeyPath = envPK
	}
	if envCA := strings.TrimSpace(os.Getenv("AVG_DATEN_CA_FILE")); envCA != "" {
		cfg.CAFile = envCA
	}
	m := &Manager{cfg: cfg}
	m.client = m.buildHTTPClient()
	return m
}

func (m *Manager) buildHTTPClient() *http.Client {
	tlsCfg := &tls.Config{MinVersion: tls.VersionTLS12}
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
	return &http.Client{
		Transport: &http.Transport{
			DialContext:         dialer.DialContext,
			TLSClientConfig:     tlsCfg,
			DisableKeepAlives:   true,
			TLSHandshakeTimeout: 8 * time.Second,
		},
		Timeout: DownloadTimeout,
		CheckRedirect: func(req *http.Request, via []*http.Request) error {
			if len(via) >= 5 {
				return errors.New("zu viele Weiterleitungen")
			}
			if req.URL.Scheme != "https" {
				return errors.New("Weiterleitung auf unverschluesseltes HTTP verweigert")
			}
			req.Header.Set("User-Agent", daten.UserAgent())
			return nil
		},
	}
}

// CompareSemVer compares two MAJOR.MINOR.PATCH version strings.
func CompareSemVer(a, b string) (int, error) {
	pa, err := parseSemVer(a)
	if err != nil {
		return 0, err
	}
	pb, err := parseSemVer(b)
	if err != nil {
		return 0, err
	}
	for i := 0; i < 3; i++ {
		if pa[i] < pb[i] {
			return -1, nil
		}
		if pa[i] > pb[i] {
			return 1, nil
		}
	}
	return 0, nil
}

func parseSemVer(v string) ([3]int, error) {
	var out [3]int
	v = strings.TrimPrefix(strings.TrimSpace(v), "v")
	parts := strings.Split(v, ".")
	if len(parts) != 3 {
		return out, fmt.Errorf("ungueltige SemVer-Version %q", v)
	}
	for i := 0; i < 3; i++ {
		n, err := strconv.Atoi(parts[i])
		if err != nil || n < 0 {
			return out, fmt.Errorf("ungueltige SemVer-Version %q", v)
		}
		out[i] = n
	}
	return out, nil
}

func (m *Manager) currentVersion() string {
	raw, err := os.ReadFile(m.cfg.VersionFile)
	if err != nil {
		return produkt.Version
	}
	v := strings.TrimSpace(string(raw))
	if _, err := parseSemVer(v); err != nil {
		return produkt.Version
	}
	return v
}

func (m *Manager) detectSlots() (active, free string) {
	raw, err := os.ReadFile(m.cfg.BootSlotFile)
	if err != nil {
		return "ram", ""
	}
	switch strings.TrimSpace(string(raw)) {
	case "vdr_a":
		return "vdr_a", "vdr_b"
	case "vdr_b":
		return "vdr_b", "vdr_a"
	default:
		return strings.TrimSpace(string(raw)), ""
	}
}

func (m *Manager) loadVersionen() (*versionenDoc, error) {
	dir := "/etc/vdr-daten"
	if m.cfg.Daten != nil {
		dir = m.cfg.Daten.ActiveDataDir()
	}
	raw, err := os.ReadFile(filepath.Join(dir, "versionen.json"))
	if err != nil {
		return nil, err
	}
	var doc versionenDoc
	if err := json.Unmarshal(raw, &doc); err != nil {
		return nil, err
	}
	if doc.Schema != 1 {
		return nil, errors.New("versionen.json Schema ungueltig")
	}
	return &doc, nil
}

func (m *Manager) loadPubKey() (ed25519.PublicKey, error) {
	raw, err := os.ReadFile(m.cfg.PubKeyPath)
	if err != nil {
		return nil, fmt.Errorf("oeffentlicher Ed25519-Schluessel fehlt: %w", err)
	}
	s := strings.TrimSpace(string(raw))
	if s == "" || strings.EqualFold(s, "UNCONFIGURED") {
		return nil, errors.New("oeffentlicher Ed25519-Schluessel nicht eingerichtet")
	}
	b, err := base64.StdEncoding.DecodeString(s)
	if err != nil || len(b) != ed25519.PublicKeySize {
		return nil, errors.New("ungueltiger oeffentlicher Ed25519-Schluessel")
	}
	return ed25519.PublicKey(b), nil
}

// CheckRecordingGuard returns an empty string if safe to update, or a German blocking reason
// if a recording is currently running or starts within ImminentRecLeadSec (30 min).
// Fail-safe: if VDR SVDRP is unreachable, blocks installation.
func (m *Manager) CheckRecordingGuard(ctx context.Context) string {
	if m.cfg.SVDRP == nil {
		return "VDR-Aufnahmepruefung nicht verfuegbar"
	}
	// 1. Check active timers via LSTT (bit 8 in flags = currently recording)
	lstt, err := m.cfg.SVDRP.Do(ctx, "LSTT")
	if err != nil {
		return "VDR fuer Aufnahmepruefung nicht erreichbar"
	}
	// Code 550 = "No timers defined" -> safe!
	if lstt.Code == 250 {
		for _, ln := range lstt.Lines {
			// Format: "<idx> <flags>:<channel>:..."
			fields := strings.Fields(ln)
			if len(fields) < 2 {
				continue
			}
			flagStr, _, ok := strings.Cut(fields[1], ":")
			if !ok {
				continue
			}
			flags, err := strconv.Atoi(flagStr)
			if err != nil {
				return "Timer-Status nicht lesbar (Sicherheitsabbruch)"
			}
			if flags&8 != 0 {
				return "Es laeuft gerade eine Aufnahme"
			}
		}
	} else if lstt.Code != 550 {
		return fmt.Sprintf("Unerwartete VDR-Antwort auf LSTT (%d)", lstt.Code)
	}

	// 2. Check next upcoming timer via NEXT rel
	nxt, err := m.cfg.SVDRP.Do(ctx, "NEXT rel")
	if err != nil {
		return "VDR fuer naechste Aufnahme nicht erreichbar"
	}
	if nxt.Code == 550 {
		return "" // No active timers scheduled
	}
	if nxt.Code != 250 || len(nxt.Lines) == 0 {
		return fmt.Sprintf("Unerwartete VDR-Antwort auf NEXT rel (%d)", nxt.Code)
	}
	parts := strings.Fields(nxt.Lines[0])
	if len(parts) < 2 {
		return "NEXT rel nicht lesbar (Sicherheitsabbruch)"
	}
	relSec, err := strconv.ParseInt(parts[1], 10, 64)
	if err != nil {
		return "NEXT rel Zeitangabe ungueltig"
	}
	if relSec <= 0 {
		return "Es laeuft gerade eine Aufnahme"
	}
	if relSec < ImminentRecLeadSec {
		mins := (relSec + 59) / 60
		return fmt.Sprintf("Naechste Aufnahme beginnt in %d Min. (Update gesperrt)", mins)
	}
	return ""
}

func checkHintForError(errMsg string) string {
	low := strings.ToLower(errMsg)
	switch {
	case strings.Contains(low, "no such host") || strings.Contains(low, "lookup "):
		return "Namensauflösung (DNS) fehlgeschlagen. Netzwerk, Router/DNS und Internetverbindung prüfen, danach erneut prüfen."
	case strings.Contains(low, "certificate") || strings.Contains(low, "x509") || strings.Contains(low, "tls"):
		return "Sichere HTTPS-Verbindung fehlgeschlagen. Uhrzeit/Datum und Internetverbindung prüfen, danach erneut prüfen."
	case strings.Contains(low, "dial tcp") || strings.Contains(low, "connect:") || strings.Contains(low, "unreachable") || strings.Contains(low, "timeout") || strings.Contains(low, "deadline exceeded"):
		return "Netzwerk- und Internetverbindung prüfen, danach erneut prüfen."
	case strings.Contains(low, "ed25519") || strings.Contains(low, "signatur ungueltig") || strings.Contains(low, "signaturformat") || strings.Contains(low, "sha-256") || strings.Contains(low, "rueckschritt"):
		return "Signatur- oder Prüfsummenfehler beim Abruf. Später erneut prüfen."
	case strings.Contains(low, "schluessel"):
		return "Öffentlicher Prüfschlüssel fehlt oder ist ungültig."
	default:
		return "Netzwerk- und Internetverbindung prüfen, danach erneut prüfen."
	}
}

// Check inspects the locally verified versionen.json against the installed version
// and reports the cryptographic verification status of the last online check.
func (m *Manager) Check(ctx context.Context) UpdateInfo {
	cur := m.currentVersion()
	active, free := m.detectSlots()
	info := UpdateInfo{
		CurrentVersion: cur,
		ActiveSlot:     active,
		FreeSlot:       free,
		TVConfirmOnly:  true,
		CheckState:     "unverified",
		CheckHint:      "Noch kein erfolgreich signierter Online-Abruf. Internetverbindung prüfen und ‚Erneut prüfen‘ wählen.",
	}

	if m.cfg.Daten != nil {
		ds := m.cfg.Daten.Status()
		info.LastCheck = ds.LastCheck
		info.LastSuccess = ds.LastSuccess
		info.FailedSince = ds.FailedSince
		if ds.LastResult == "wird_wiederholt" {
			info.CheckState = "pending"
			info.CheckHint = "Neue Daten werden gerade verteilt – Prüfung wird in Kürze automatisch wiederholt."
		} else if ds.Verified {
			info.CheckState = "ok"
			info.CheckHint = ""
		} else if ds.LastResult == "fehler" || ds.LastResult == "nicht_eingerichtet" {
			info.CheckState = "error"
			info.CheckError = ds.LastError
			info.CheckHint = checkHintForError(ds.LastError)
		} else {
			info.CheckState = "unverified"
			info.CheckHint = "Noch kein erfolgreich signierter Online-Abruf. Internetverbindung prüfen und ‚Erneut prüfen‘ wählen."
		}
	}

	doc, err := m.loadVersionen()
	if err != nil || len(doc.Versionen) == 0 {
		return info
	}

	// Pick highest version strictly greater than currentVersion (anti-downgrade default!)
	var best *ReleaseEntry
	for i := range doc.Versionen {
		cand := &doc.Versionen[i]
		cmp, err := CompareSemVer(cand.Version, cur)
		if err != nil || cmp <= 0 {
			continue
		}
		if best == nil {
			best = cand
		} else if c2, err := CompareSemVer(cand.Version, best.Version); err == nil && c2 > 0 {
			best = cand
		}
	}
	if best == nil {
		return info
	}

	info.Available = true
	info.LatestVersion = best.Version
	info.ReleaseDate = best.Datum
	info.Changes = append([]string(nil), best.Aenderungen...)
	info.SizeBytes = best.Abbild.GroesseBytes

	// Check installation prerequisites
	if best.Abbild.EnthaeltKarteBin {
		info.BlockedReason = "Abbild enthaelt unzulaessige karte.bin"
		return info
	}
	if free != "vdr_a" && free != "vdr_b" {
		info.BlockedReason = "Nur im Festplattenbetrieb (vdr_a/vdr_b) installierbar"
		return info
	}
	if recBlock := m.CheckRecordingGuard(ctx); recBlock != "" {
		info.BlockedReason = recBlock
		return info
	}
	info.CanInstall = true
	return info
}

func (m *Manager) findRelease(doc *versionenDoc, targetVersion string) (*ReleaseEntry, error) {
	if targetVersion == "" {
		// Choose highest version in doc
		var best *ReleaseEntry
		for i := range doc.Versionen {
			cand := &doc.Versionen[i]
			if best == nil {
				best = cand
			} else if c, err := CompareSemVer(cand.Version, best.Version); err == nil && c > 0 {
				best = cand
			}
		}
		if best == nil {
			return nil, errors.New("keine Version in versionen.json vorhanden")
		}
		return best, nil
	}
	for i := range doc.Versionen {
		if doc.Versionen[i].Version == targetVersion {
			return &doc.Versionen[i], nil
		}
	}
	return nil, fmt.Errorf("Version %q nicht in signierter versionen.json gefunden", targetVersion)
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
	req.Header = http.Header{
		"User-Agent": []string{daten.UserAgent()},
	}
	resp, err := m.client.Do(req)
	if err != nil {
		return nil, err
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return nil, fmt.Errorf("HTTP-Status %d fuer %s", resp.StatusCode, u.Path)
	}
	if resp.ContentLength > maxBytes {
		return nil, fmt.Errorf("Datei zu gross (%d > %d B)", resp.ContentLength, maxBytes)
	}
	data, err := io.ReadAll(io.LimitReader(resp.Body, maxBytes+1))
	if err != nil {
		return nil, err
	}
	if int64(len(data)) > maxBytes {
		return nil, fmt.Errorf("Datei ueberschreitet Groessenlimit (%d B)", maxBytes)
	}
	return data, nil
}

// DownloadAndVerify downloads a release image over HTTPS and checks:
//  1. Anti-downgrade (rejects candidate <= current unless allowDowngrade == true)
//  2. No karte.bin flag
//  3. Detached Ed25519 signature over exact image bytes
//  4. Exact SHA-256 and byte size matching signed versionen.json
func (m *Manager) DownloadAndVerify(ctx context.Context, targetVersion string, allowDowngrade bool) (StagedUpdate, error) {
	var staged StagedUpdate

	cur := m.currentVersion()
	_, free := m.detectSlots()
	if free != "vdr_a" && free != "vdr_b" {
		return staged, errors.New("kein freier Festplatten-Slot (vdr_a/vdr_b) verfuegbar")
	}

	doc, err := m.loadVersionen()
	if err != nil {
		return staged, err
	}
	rel, err := m.findRelease(doc, targetVersion)
	if err != nil {
		return staged, err
	}

	cmp, err := CompareSemVer(rel.Version, cur)
	if err != nil {
		return staged, err
	}
	if cmp < 0 && !allowDowngrade {
		return staged, fmt.Errorf("Rueckschritt von %s auf aeltere signierte Version %s ohne ausdrueckliche Wahl verweigert", cur, rel.Version)
	}
	if cmp == 0 && !allowDowngrade {
		return staged, fmt.Errorf("Version %s ist bereits installiert", cur)
	}
	if rel.Abbild.EnthaeltKarteBin {
		return staged, errors.New("Abbild mit karte.bin darf nicht ueber oeffentliche Releases geladen werden")
	}
	if rel.Abbild.GroesseBytes <= 0 || rel.Abbild.GroesseBytes > MaxImageBytes {
		return staged, errors.New("Abbildgroesse ausserhalb des erlaubten Bereichs")
	}

	pubKey, err := m.loadPubKey()
	if err != nil {
		return staged, err
	}

	sigURL := rel.Abbild.SigURL
	if sigURL == "" {
		sigURL = rel.Abbild.URL + ".sig"
	}
	sigRaw, err := m.fetchHTTPS(ctx, sigURL, MaxSigBytes)
	if err != nil {
		return staged, fmt.Errorf("Abbild-Signatur nicht ladbar: %w", err)
	}
	sigBytes, err := base64.StdEncoding.DecodeString(strings.TrimSpace(string(sigRaw)))
	if err != nil || len(sigBytes) != ed25519.SignatureSize {
		return staged, errors.New("ungueltige Ed25519-Signatur des Abbilds")
	}

	imgBytes, err := m.fetchHTTPS(ctx, rel.Abbild.URL, MaxImageBytes)
	if err != nil {
		return staged, fmt.Errorf("Abbild-Download fehlgeschlagen: %w", err)
	}
	if int64(len(imgBytes)) != rel.Abbild.GroesseBytes {
		return staged, fmt.Errorf("Abbildgroesse abweichend (%d != %d)", len(imgBytes), rel.Abbild.GroesseBytes)
	}

	sum := sha256.Sum256(imgBytes)
	gotHex := hex.EncodeToString(sum[:])
	if gotHex != strings.ToLower(rel.Abbild.SHA256) {
		return staged, errors.New("SHA-256 des geladenen Abbilds stimmt nicht mit versionen.json ueberein")
	}

	if !ed25519.Verify(pubKey, imgBytes, sigBytes) {
		return staged, errors.New("Ed25519-Signatur des geladenen Abbilds ungueltig")
	}

	if err := os.MkdirAll(m.cfg.StageDir, 0o700); err != nil {
		return staged, err
	}
	dst := filepath.Join(m.cfg.StageDir, "release.zst")
	tmp := dst + ".tmp"
	if err := os.WriteFile(tmp, imgBytes, 0o600); err != nil {
		return staged, err
	}
	if err := os.Rename(tmp, dst); err != nil {
		_ = os.Remove(tmp)
		return staged, err
	}

	staged = StagedUpdate{
		Version:   rel.Version,
		ImagePath: dst,
		SHA256:    gotHex,
		SizeBytes: int64(len(imgBytes)),
		FreeSlot:  free,
	}
	return staged, nil
}

// ApplyConfirmed performs all safety checks, downloads & verifies the image, and executes avg-ota-apply.
func (m *Manager) ApplyConfirmed(ctx context.Context, targetVersion string, allowDowngrade bool, confirmedAtTV bool) error {
	if !confirmedAtTV {
		return errors.New("Installation nur nach ausdruecklicher Bestaetigung am Fernseher erlaubt")
	}
	if reason := m.CheckRecordingGuard(ctx); reason != "" {
		return errors.New(reason)
	}
	staged, err := m.DownloadAndVerify(ctx, targetVersion, allowDowngrade)
	if err != nil {
		return err
	}
	defer os.Remove(staged.ImagePath)

	args := []string{
		"--image", staged.ImagePath,
		"--sha256", staged.SHA256,
		"--version", staged.Version,
		"--slot", staged.FreeSlot,
	}
	if allowDowngrade {
		args = append(args, "--allow-downgrade")
	}
	cmd := exec.CommandContext(ctx, m.cfg.ApplyScript, args...)
	out, err := cmd.CombinedOutput()
	if err != nil {
		return fmt.Errorf("avg-ota-apply fehlgeschlagen: %w (%s)", err, strings.TrimSpace(string(out)))
	}
	return nil
}

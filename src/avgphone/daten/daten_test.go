// SPDX-License-Identifier: GPL-2.0-only
package daten

import (
	"context"
	"crypto/ed25519"
	"crypto/rand"
	"crypto/sha256"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"encoding/pem"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"
)

func buildSignedDataset(t *testing.T, priv ed25519.PrivateKey, gen int, stand string, mutateFile string, mutateBody []byte) map[string][]byte {
	t.Helper()
	anbieter := []byte(`{"schema":1,"stand":"` + stand + `","laender":[{"code":"DE","name":"Deutschland"}],"anbieter":[{"id":"de-test","land":"DE","name":"Test Kabel","empfangsart":"dvb-c","netzkennung":61441,"symbolrate":6900,"reihenfolge_id":"de-standard","startfrequenzen":[{"system":"DVB-C","frequenz_khz":346000,"modulation":"QAM256","symbolrate":6900}],"quellen":[{"bezeichnung":"Testquelle","url":"https://example.invalid/test","geprueft":"2026-12-27"}]}]}`)
	reihen := []byte(`{"schema":1,"stand":"` + stand + `","reihenfolgen":[{"id":"de-standard","name":"DE","tv":["das erste"],"radio":["deutschlandfunk"]}]}`)
	logos := []byte(`{"schema":1,"stand":"` + stand + `","logos":[]}`)
	versionen := []byte(`{"schema":1,"stand":"` + stand + `","kanal":"stabil","aktuell":"","versionen":[]}`)

	files := map[string][]byte{
		"anbieter.json":     anbieter,
		"reihenfolgen.json": reihen,
		"logos/index.json":  logos,
		"versionen.json":    versionen,
	}
	mf := Manifest{
		Schema:     1,
		Generation: gen,
		Stand:      stand,
		Dateien:    map[string]ManifestFile{},
	}
	for rel, raw := range files {
		sum := sha256.Sum256(raw)
		mf.Dateien[rel] = ManifestFile{
			SHA256:       hex.EncodeToString(sum[:]),
			GroesseBytes: len(raw),
		}
	}
	mfBytes, err := json.Marshal(mf)
	if err != nil {
		t.Fatal(err)
	}
	sig := ed25519.Sign(priv, mfBytes)
	files["manifest.json"] = mfBytes
	files["manifest.json.sig"] = []byte(base64.StdEncoding.EncodeToString(sig) + "\n")

	if mutateFile != "" {
		files[mutateFile] = mutateBody
	}
	return files
}

func TestSyncHTTPSVerifyPrivacyRateLimitAndErrors(t *testing.T) {
	pub, priv, err := ed25519.GenerateKey(rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	_, otherPriv, err := ed25519.GenerateKey(rand.Reader)
	if err != nil {
		t.Fatal(err)
	}

	var (
		mu       sync.Mutex
		served   map[string][]byte
		reqCount int
		seenReqs []http.Header
		seenRawQ []string
	)
	served = buildSignedDataset(t, priv, 2, "2026-12-28", "", nil)

	ts := httptest.NewTLSServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		mu.Lock()
		reqCount++
		seenReqs = append(seenReqs, r.Header.Clone())
		seenRawQ = append(seenRawQ, r.URL.RawQuery)
		rel := strings.TrimPrefix(r.URL.Path, "/")
		data, ok := served[rel]
		mu.Unlock()
		if !ok {
			http.NotFound(w, r)
			return
		}
		_, _ = w.Write(data)
	}))
	defer ts.Close()

	td := t.TempDir()
	caFile := filepath.Join(td, "ca.pem")
	caPEM := pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: ts.Certificate().Raw})
	if err := os.WriteFile(caFile, caPEM, 0o644); err != nil {
		t.Fatal(err)
	}
	pubFile := filepath.Join(td, "pubkey.ed25519")
	if err := os.WriteFile(pubFile, []byte(base64.StdEncoding.EncodeToString(pub)+"\n"), 0o644); err != nil {
		t.Fatal(err)
	}

	builtinDir := filepath.Join(td, "builtin")
	runtimeDir := filepath.Join(td, "runtime")
	persistDir := filepath.Join(td, "persist")
	initFiles := buildSignedDataset(t, priv, 1, "2026-12-27", "", nil)
	if err := publishDir(builtinDir, initFiles); err != nil {
		t.Fatal(err)
	}

	now := time.Date(2026, 12, 28, 12, 0, 0, 0, time.UTC)
	mgr := NewManager(Config{
		PubKeyPath: pubFile,
		BuiltinDir: builtinDir,
		RuntimeDir: runtimeDir,
		PersistDir: persistDir,
		CAFile:     caFile,
		BaseURL:    ts.URL,
		Interval:   24 * time.Hour,
		Now:        func() time.Time { return now },
	})

	// 1. Valid HTTPS sync updates runtime + persist and leaks zero box identifiers
	st, err := mgr.Sync(context.Background(), false)
	if err != nil {
		t.Fatalf("valid sync failed: %v", err)
	}
	if st.Generation != 2 || st.Stand != "2026-12-28" || st.ProviderCount != 1 {
		t.Fatalf("unexpected status after sync: %+v", st)
	}
	mu.Lock()
	if reqCount != 6 {
		t.Fatalf("expected 6 HTTPS fetches, got %d", reqCount)
	}
	for i, hdr := range seenReqs {
		if ua := hdr.Get("User-Agent"); ua != UserAgent() {
			t.Fatalf("req %d bad User-Agent: %q", i, ua)
		}
		if hdr.Get("Cookie") != "" || hdr.Get("Authorization") != "" || hdr.Get("X-Device-Id") != "" {
			t.Fatalf("req %d leaked header: %v", i, hdr)
		}
		if seenRawQ[i] != "" {
			t.Fatalf("req %d leaked query: %q", i, seenRawQ[i])
		}
	}
	mu.Unlock()

	// 2. Daily rate limit: second automatic sync within 24h makes ZERO HTTP calls
	now = now.Add(2 * time.Hour)
	st, err = mgr.Sync(context.Background(), false)
	if err != nil || st.LastResult != "uebersprungen_tageslimit" {
		t.Fatalf("expected daily skip, got st=%+v err=%v", st, err)
	}
	mu.Lock()
	if reqCount != 6 {
		t.Fatalf("daily limit breached: reqCount=%d", reqCount)
	}
	mu.Unlock()

	// 3. Wrong Ed25519 signature rejected; last good state (gen 2, 2026-12-28) preserved!
	mu.Lock()
	served = buildSignedDataset(t, otherPriv, 3, "2026-12-29", "", nil)
	mu.Unlock()
	st, err = mgr.Sync(context.Background(), true)
	if err == nil {
		t.Fatal("expected bad signature error")
	}
	if st.Generation != 2 || st.Stand != "2026-12-28" {
		t.Fatalf("last good state corrupted after bad sig: %+v", st)
	}

	// 4. Tampered file (SHA-256 mismatch) rejected; last good state preserved!
	mu.Lock()
	served = buildSignedDataset(t, priv, 3, "2026-12-29", "anbieter.json", []byte(`{"tampered":true}`))
	mu.Unlock()
	st, err = mgr.Sync(context.Background(), true)
	if err == nil {
		t.Fatal("expected SHA-256 mismatch error")
	}
	if st.Generation != 2 || st.Stand != "2026-12-28" {
		t.Fatalf("last good state corrupted after hash mismatch: %+v", st)
	}

	// 5. Oversized file rejected; last good state preserved!
	big := make([]byte, MaxAnbieterBytes+100)
	for i := range big {
		big[i] = ' '
	}
	mu.Lock()
	served = buildSignedDataset(t, priv, 3, "2026-12-29", "anbieter.json", big)
	mu.Unlock()
	st, err = mgr.Sync(context.Background(), true)
	if err == nil {
		t.Fatal("expected oversize error")
	}
	if st.Generation != 2 || st.Stand != "2026-12-28" {
		t.Fatalf("last good state corrupted after oversize: %+v", st)
	}

	// 6. Rollback to older signed generation (gen 1 < gen 2) rejected!
	mu.Lock()
	served = buildSignedDataset(t, priv, 1, "2026-12-20", "", nil)
	mu.Unlock()
	st, err = mgr.Sync(context.Background(), true)
	if err == nil {
		t.Fatal("expected rollback rejection")
	}
	if st.Generation != 2 || st.Stand != "2026-12-28" {
		t.Fatalf("last good state corrupted after rollback attempt: %+v", st)
	}

	// 7. Plain HTTP URL strictly rejected!
	httpMgr := NewManager(Config{
		PubKeyPath: pubFile,
		BuiltinDir: builtinDir,
		RuntimeDir: runtimeDir,
		BaseURL:    "http://127.0.0.1:80",
	})
	if _, err := httpMgr.Sync(context.Background(), true); err == nil {
		t.Fatal("expected HTTP (non-HTTPS) URL to be rejected")
	}

	// 8. Missing repository (HTTP 404 on manifest.json.sig / manifest.json) means "keine Neuigkeiten" without error!
	mu.Lock()
	served = map[string][]byte{}
	mu.Unlock()
	st, err = mgr.Sync(context.Background(), true)
	if err != nil {
		t.Fatalf("HTTP 404 (missing repo) must not return error, got: %v", err)
	}
	if st.LastResult != "keine_neuigkeiten" || st.LastError != "" {
		t.Fatalf("expected keine_neuigkeiten without error, got: %+v", st)
	}
	if st.Generation != 2 || st.Stand != "2026-12-28" || st.ProviderCount != 1 {
		t.Fatalf("last good state altered on 404: %+v", st)
	}

	// 9. Signed manifest present (200), but referenced payload missing (404) MUST still fail as error!
	incomplete := buildSignedDataset(t, priv, 3, "2026-12-30", "", nil)
	delete(incomplete, "anbieter.json")
	mu.Lock()
	served = incomplete
	mu.Unlock()
	st, err = mgr.Sync(context.Background(), true)
	if err == nil {
		t.Fatal("expected error when signed manifest references missing 404 payload")
	}
	if st.Generation != 2 || st.Stand != "2026-12-28" {
		t.Fatalf("last good state corrupted on missing payload: %+v", st)
	}

	// 10. Offline / closed server fails cleanly and preserves last good state!
	ts.Close()
	st, err = mgr.Sync(context.Background(), true)
	if err == nil {
		t.Fatal("expected offline error")
	}
	if st.Generation != 2 || st.Stand != "2026-12-28" {
		t.Fatalf("last good state corrupted when offline: %+v", st)
	}
}

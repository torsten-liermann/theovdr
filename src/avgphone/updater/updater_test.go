// SPDX-License-Identifier: GPL-2.0-only
package updater

import (
	"bufio"
	"context"
	"crypto/ed25519"
	"crypto/rand"
	"crypto/sha256"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"encoding/pem"
	"fmt"
	"net"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"vdrsystem.local/avgphone/daten"
	"vdrsystem.local/avgphone/svdrp"
)

type fakeSVDRP struct {
	mu       sync.Mutex
	lsttResp string
	nextResp string
	ln       net.Listener
}

func startFakeSVDRP(t *testing.T, lsttResp, nextResp string) *fakeSVDRP {
	t.Helper()
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	fs := &fakeSVDRP{lsttResp: lsttResp, nextResp: nextResp, ln: ln}
	go func() {
		for {
			c, err := ln.Accept()
			if err != nil {
				return
			}
			go func(conn net.Conn) {
				defer conn.Close()
				_, _ = fmt.Fprintf(conn, "220 fake SVDRP ready\r\n")
				sc := bufio.NewScanner(conn)
				for sc.Scan() {
					line := strings.TrimSpace(sc.Text())
					fs.mu.Lock()
					lr, nr := fs.lsttResp, fs.nextResp
					fs.mu.Unlock()
					switch strings.ToUpper(line) {
					case "LSTT":
						_, _ = fmt.Fprintf(conn, "%s\r\n", lr)
					case "NEXT REL":
						_, _ = fmt.Fprintf(conn, "%s\r\n", nr)
					case "QUIT":
						_, _ = fmt.Fprintf(conn, "221 bye\r\n")
						return
					default:
						_, _ = fmt.Fprintf(conn, "250 OK\r\n")
					}
				}
			}(c)
		}
	}()
	t.Cleanup(func() { _ = ln.Close() })
	return fs
}

func TestUpdaterVerifyAntiDowngradeRecordingGuardAndTVConfirm(t *testing.T) {
	pub, priv, err := ed25519.GenerateKey(rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	_, wrongPriv, err := ed25519.GenerateKey(rand.Reader)
	if err != nil {
		t.Fatal(err)
	}

	imgNew := []byte("ZSTD-FAKE-PUBLIC-IMAGE-V1.2.0-NO-KARTE-BIN")
	imgNewSum := sha256.Sum256(imgNew)
	imgNewSig := ed25519.Sign(priv, imgNew)

	imgOld := []byte("ZSTD-FAKE-PUBLIC-IMAGE-V0.9.0-SIGNED")
	imgOldSum := sha256.Sum256(imgOld)
	imgOldSig := ed25519.Sign(priv, imgOld)

	imgBadSig := ed25519.Sign(wrongPriv, imgNew)

	var (
		mu       sync.Mutex
		useBadSg bool
	)
	ts := httptest.NewTLSServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.Header.Get("User-Agent") != daten.UserAgent() {
			http.Error(w, "bad ua", http.StatusBadRequest)
			return
		}
		mu.Lock()
		bad := useBadSg
		mu.Unlock()
		switch r.URL.Path {
		case "/v1.2.0/std-release-public.zst":
			_, _ = w.Write(imgNew)
		case "/v1.2.0/std-release-public.zst.sig":
			if bad {
				_, _ = w.Write([]byte(base64.StdEncoding.EncodeToString(imgBadSig)))
			} else {
				_, _ = w.Write([]byte(base64.StdEncoding.EncodeToString(imgNewSig)))
			}
		case "/v0.9.0/std-release-public.zst":
			_, _ = w.Write(imgOld)
		case "/v0.9.0/std-release-public.zst.sig":
			_, _ = w.Write([]byte(base64.StdEncoding.EncodeToString(imgOldSig)))
		default:
			http.NotFound(w, r)
		}
	}))
	defer ts.Close()

	td := t.TempDir()
	caFile := filepath.Join(td, "ca.pem")
	_ = os.WriteFile(caFile, pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: ts.Certificate().Raw}), 0o644)
	pubFile := filepath.Join(td, "pubkey.ed25519")
	_ = os.WriteFile(pubFile, []byte(base64.StdEncoding.EncodeToString(pub)+"\n"), 0o644)
	verFile := filepath.Join(td, "version")
	_ = os.WriteFile(verFile, []byte("1.0.0\n"), 0o644)
	slotFile := filepath.Join(td, "boot.slot")
	_ = os.WriteFile(slotFile, []byte("vdr_a\n"), 0o644)

	dataDir := filepath.Join(td, "daten")
	_ = os.MkdirAll(dataDir, 0o755)
	_ = os.WriteFile(filepath.Join(dataDir, "anbieter.json"),
		[]byte(`{"schema":1,"stand":"2026-12-27","laender":[{"code":"DE","name":"Deutschland"}],"anbieter":[{"id":"de-x","land":"DE","name":"X","empfangsart":"dvb-c","symbolrate":6900,"reihenfolge_id":"de-standard","startfrequenzen":[{"frequenz_khz":346000,"modulation":"QAM256","symbolrate":6900}],"quellen":[{"bezeichnung":"Q","url":"https://example.invalid","geprueft":"2026-12-27"}]}]}`), 0o644)

	vdoc := versionenDoc{
		Schema:  1,
		Stand:   "2026-12-27",
		Kanal:   "stabil",
		Aktuell: "1.2.0",
		Versionen: []ReleaseEntry{
			{
				Version:     "0.9.0",
				Datum:       "2026-12-01",
				Aenderungen: []string{"Alte Fassung"},
				Abbild: ReleaseAsset{
					URL:              ts.URL + "/v0.9.0/std-release-public.zst",
					SHA256:           hex.EncodeToString(imgOldSum[:]),
					GroesseBytes:     int64(len(imgOld)),
					EnthaeltKarteBin: false,
				},
			},
			{
				Version:     "1.2.0",
				Datum:       "2026-12-27",
				Aenderungen: []string{"Anbieterwahl", "HTTPS-Datenabruf"},
				Abbild: ReleaseAsset{
					URL:              ts.URL + "/v1.2.0/std-release-public.zst",
					SHA256:           hex.EncodeToString(imgNewSum[:]),
					GroesseBytes:     int64(len(imgNew)),
					EnthaeltKarteBin: false,
				},
			},
		},
	}
	vbytes, _ := json.Marshal(vdoc)
	_ = os.WriteFile(filepath.Join(dataDir, "versionen.json"), vbytes, 0o644)

	// Fake apply script that records invocation args
	applyLog := filepath.Join(td, "apply.log")
	applyScript := filepath.Join(td, "avg-ota-apply")
	_ = os.WriteFile(applyScript, []byte("#!/bin/sh\necho \"$*\" >"+applyLog+"\n"), 0o755)

	dm := daten.NewManager(daten.Config{BuiltinDir: dataDir, RuntimeDir: dataDir, PubKeyPath: pubFile, CAFile: caFile})
	fs := startFakeSVDRP(t, "550 No timers defined", "550 No active timers")
	sv := svdrp.New(svdrp.Config{Addr: fs.ln.Addr().String(), DialTimeout: time.Second, CommandTimeout: time.Second})
	defer sv.Close()

	mgr := NewManager(Config{
		VersionFile:  verFile,
		PubKeyPath:   pubFile,
		BootSlotFile: slotFile,
		ApplyScript:  applyScript,
		StageDir:     filepath.Join(td, "stage"),
		CAFile:       caFile,
		Daten:        dm,
		SVDRP:        sv,
	})

	// 1. Check finds 1.2.0 > 1.0.0 with changelog and free slot vdr_b
	info := mgr.Check(context.Background())
	if !info.Available || info.LatestVersion != "1.2.0" || info.FreeSlot != "vdr_b" || !info.CanInstall {
		t.Fatalf("unexpected Check info: %+v", info)
	}

	// 2. Active recording blocks update
	fs.mu.Lock()
	fs.lsttResp = "250 1 9:1:2026-12-27:2000:2100:50:99:Tagesschau:"
	fs.mu.Unlock()
	sv.InvalidatePrefix("LSTT", "NEXT")
	infoRec := mgr.Check(context.Background())
	if infoRec.CanInstall || !strings.Contains(infoRec.BlockedReason, "Aufnahme") {
		t.Fatalf("active recording did not block: %+v", infoRec)
	}

	// 3. Imminent recording (in 600s < 1800s) blocks update
	fs.mu.Lock()
	fs.lsttResp = "250 1 1:1:2026-12-27:2000:2100:50:99:Film:"
	fs.nextResp = "250 1 600"
	fs.mu.Unlock()
	sv.InvalidatePrefix("LSTT", "NEXT")
	infoImm := mgr.Check(context.Background())
	if infoImm.CanInstall || !strings.Contains(infoImm.BlockedReason, "beginnt in") {
		t.Fatalf("imminent recording did not block: %+v", infoImm)
	}

	// Clear timers
	fs.mu.Lock()
	fs.lsttResp = "550 No timers defined"
	fs.nextResp = "550 No active timers"
	fs.mu.Unlock()
	sv.InvalidatePrefix("LSTT", "NEXT")

	// 4. Anti-downgrade: signed 0.9.0 MUST be rejected without explicit allowDowngrade!
	if _, err := mgr.DownloadAndVerify(context.Background(), "0.9.0", false); err == nil {
		t.Fatal("expected anti-downgrade rejection for signed 0.9.0")
	}
	// With explicit allowDowngrade=true, signed 0.9.0 is accepted!
	stOld, err := mgr.DownloadAndVerify(context.Background(), "0.9.0", true)
	if err != nil || stOld.Version != "0.9.0" {
		t.Fatalf("explicit downgrade failed: %v", err)
	}
	_ = os.Remove(stOld.ImagePath)

	// 5. Invalid Ed25519 signature rejected!
	mu.Lock()
	useBadSg = true
	mu.Unlock()
	if _, err := mgr.DownloadAndVerify(context.Background(), "1.2.0", false); err == nil {
		t.Fatal("expected invalid Ed25519 signature rejection")
	}
	mu.Lock()
	useBadSg = false
	mu.Unlock()

	// 6. Without TV confirmation, ApplyConfirmed MUST fail!
	if err := mgr.ApplyConfirmed(context.Background(), "1.2.0", false, false); err == nil {
		t.Fatal("expected refusal without TV confirmation")
	}

	// 7. With TV confirmation, ApplyConfirmed downloads, verifies and invokes avg-ota-apply for vdr_b!
	if err := mgr.ApplyConfirmed(context.Background(), "1.2.0", false, true); err != nil {
		t.Fatalf("confirmed apply failed: %v", err)
	}
	gotArgs, err := os.ReadFile(applyLog)
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(string(gotArgs), "--version 1.2.0") || !strings.Contains(string(gotArgs), "--slot vdr_b") {
		t.Fatalf("unexpected apply args: %q", string(gotArgs))
	}
}

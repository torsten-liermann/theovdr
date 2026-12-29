// SPDX-License-Identifier: GPL-2.0-only
package main

import (
	"encoding/json"
	"errors"
	"fmt"
	"net/http"
	"net/http/httptest"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"vdrsystem.local/avgphone/media"
	"vdrsystem.local/avgphone/nas"
	"vdrsystem.local/avgphone/server"
	"vdrsystem.local/avgphone/svdrp"
)

// --- Review 2 Befund 1: Two simultaneous same-name recordings on different channels in reversed order + inUse rejection ---
func TestReview2_Befund1_SimultaneousSameNameRecordingsReversedOrder(t *testing.T) {
	t.Parallel()
	lab := startVDRLab(t, labOpts{startVDR: true, withRecording: false})
	_, sampleTS := ensureLabAssets(t)

	// Create two simultaneous recordings of the SAME title ("Tagesschau") starting in the
	// SAME minute ("2026-12-26.20.15") on DIFFERENT channels (ARD vs ZDF), with reversed
	// channel/instance suffixes (.2-0.rec = ARD, .1-0.rec = ZDF) so alphabetical directory
	// order (.1-0 before .2-0) differs from channel/VDR order.
	recZDF := filepath.Join(lab.videoDir, "Tagesschau", "2026-12-26.20.15.1-0.rec")
	recARD := filepath.Join(lab.videoDir, "Tagesschau", "2026-12-26.20.15.2-0.rec")
	for _, item := range []struct {
		dir, chID, chName string
	}{
		{recARD, "C-1-1019-11100", "Das Erste HD"},
		{recZDF, "C-1-1079-11110", "ZDF HD"},
	} {
		if err := os.MkdirAll(item.dir, 0755); err != nil {
			t.Fatal(err)
		}
		_ = os.WriteFile(filepath.Join(item.dir, "00001.ts"), sampleTS, 0644)
		_ = os.WriteFile(filepath.Join(item.dir, "info"),
			[]byte(fmt.Sprintf("C %s %s\nT Tagesschau\nS Ausgabe %s\nF 25\nX 5 0B deu HD\n", item.chID, item.chName, item.chName)), 0644)
		gen := exec.Command(filepath.Join(lab.binDir, "usr/bin/vdr"), "--genindex="+item.dir)
		gen.Env = append(os.Environ(), "LD_LIBRARY_PATH="+filepath.Join(lab.binDir, "lib/x86_64-linux-gnu"))
		if out, err := gen.CombinedOutput(); err != nil {
			t.Fatalf("genindex %s: %v: %s", item.dir, err, out)
		}
	}

	// Trigger VDR scan; add recARD first, then recZDF so VDR's list order is reversed vs dir order!
	lab.rawSVDRP("UPDR")
	time.Sleep(350 * time.Millisecond)
	lab.svdrpClient.Invalidate()

	code, body := lab.doJSON(lab.rawClient, "GET", "/api/recordings", nil)
	if code != 200 {
		t.Fatalf("GET /api/recordings failed: %d %s", code, body)
	}
	var listResp struct {
		Recordings []server.RecordingDetail `json:"recordings"`
	}
	if err := json.Unmarshal([]byte(body), &listResp); err != nil {
		t.Fatal(err)
	}
	if len(listResp.Recordings) != 2 {
		t.Fatalf("expected 2 recordings, got %d: %s", len(listResp.Recordings), body)
	}

	// Verify VDR plugin avgweb reports the EXACT channel for each exact fileName.
	byFile := map[string]server.RecordingDetail{}
	for _, r := range listResp.Recordings {
		byFile[r.FileName] = r
	}
	if byFile[recARD].ChannelID != "C-1-1019-11100" || byFile[recZDF].ChannelID != "C-1-1079-11110" {
		t.Fatalf("wrong channel assignment per fileName: ARD=%+v ZDF=%+v", byFile[recARD], byFile[recZDF])
	}

	// Start TV replay on recZDF -> deleting or renaming recZDF while in use MUST be rejected with reason!
	code, body = lab.doJSON(lab.pairedClient, "POST", "/api/recordings/play", map[string]any{
		"fileName": recZDF,
	})
	if code != 200 {
		t.Fatalf("POST /api/recordings/play failed: %d %s", code, body)
	}
	code, body = lab.doJSON(lab.pairedClient, "DELETE", "/api/recordings", map[string]any{
		"fileName": recZDF,
	})
	if code != http.StatusConflict || !strings.Contains(body, `"in_use"`) || !strings.Contains(body, "wiedergegeben") {
		t.Fatalf("deleting in-use recording MUST be rejected with reason, got %d %s", code, body)
	}
	// Stop replay via HITK Stop
	lab.rawSVDRP("HITK Stop")
	time.Sleep(250 * time.Millisecond)

	// Rename ONLY recARD by full fileName -> recZDF MUST stay untouched at its exact path and name!
	code, body = lab.doJSON(lab.pairedClient, "POST", "/api/recordings/rename", map[string]any{
		"fileName": recARD,
		"name":     "ARD~Tagesschau_ARD",
	})
	if code != 200 {
		t.Fatalf("rename recARD failed: %d %s", code, body)
	}
	if _, err := os.Stat(recZDF); err != nil {
		t.Fatalf("recZDF vanished when recARD was renamed: %v", err)
	}

	// Delete ONLY recZDF by full fileName -> renamed ARD recording MUST remain intact!
	code, body = lab.doJSON(lab.pairedClient, "DELETE", "/api/recordings", map[string]any{
		"fileName": recZDF,
	})
	if code != 200 {
		t.Fatalf("delete recZDF failed: %d %s", code, body)
	}
	lab.svdrpClient.Invalidate()
	code, body = lab.doJSON(lab.rawClient, "GET", "/api/recordings", nil)
	if code != 200 || !strings.Contains(body, "Tagesschau_ARD") || strings.Contains(body, recZDF) {
		t.Fatalf("wrong recording survived delete! got %d %s", code, body)
	}
}

// --- Review 2 Befund 2: Re-cutting an already-edited (%...) recording when a second edited version (%%...) exists ---
func TestReview2_Befund2_SecondEditedVersionRequiresConfirm(t *testing.T) {
	t.Parallel()
	lab := startVDRLab(t, labOpts{startVDR: true, withRecording: false})
	_, sampleTS := ensureLabAssets(t)

	// First edited recording (%Testsendung) with cut marks
	firstEdited := filepath.Join(lab.videoDir, "%Testsendung", "2026-12-26.20.15.1-0.rec")
	// Existing SECOND edited version (%%Testsendung) with sentinel file!
	secondEdited := filepath.Join(lab.videoDir, "%%Testsendung", "2026-12-26.20.15.1-0.rec")

	for _, dir := range []string{firstEdited, secondEdited} {
		if err := os.MkdirAll(dir, 0755); err != nil {
			t.Fatal(err)
		}
		_ = os.WriteFile(filepath.Join(dir, "00001.ts"), sampleTS, 0644)
		_ = os.WriteFile(filepath.Join(dir, "info"), []byte("C C-1-1079-11110 ZDF HD\nT Testsendung\nF 25\nX 5 0B deu HD\n"), 0644)
		gen := exec.Command(filepath.Join(lab.binDir, "usr/bin/vdr"), "--genindex="+dir)
		gen.Env = append(os.Environ(), "LD_LIBRARY_PATH="+filepath.Join(lab.binDir, "lib/x86_64-linux-gnu"))
		if out, err := gen.CombinedOutput(); err != nil {
			t.Fatalf("genindex %s: %v: %s", dir, err, out)
		}
	}
	_ = os.WriteFile(filepath.Join(firstEdited, "marks"), []byte("0:00:00.01 Start\n0:00:04.01 Ende\n"), 0644)
	sentinel := filepath.Join(secondEdited, "sentinel.txt")
	_ = os.WriteFile(sentinel, []byte("zweite-schnittfassung"), 0644)

	lab.rawSVDRP("UPDR")
	time.Sleep(350 * time.Millisecond)
	lab.svdrpClient.Invalidate()

	// 1. Listing via avgweb LREC MUST report editedExists=true for %Testsendung pointing to %%Testsendung!
	code, body := lab.doJSON(lab.rawClient, "GET", "/api/recordings", nil)
	if code != 200 {
		t.Fatalf("GET /api/recordings: %d %s", code, body)
	}
	var listResp struct {
		Recordings []server.RecordingDetail `json:"recordings"`
	}
	_ = json.Unmarshal([]byte(body), &listResp)
	foundFirst := false
	for _, r := range listResp.Recordings {
		if r.FileName == firstEdited {
			foundFirst = true
			if !r.EditedExists || r.EditedFileName != secondEdited {
				t.Fatalf("expected editedExists=true and editedFileName=%q for %%Testsendung, got %+v", secondEdited, r)
			}
		}
	}
	if !foundFirst {
		t.Fatalf("firstEdited %q missing from LREC: %s", firstEdited, body)
	}

	// 2. Cutting %Testsendung WITHOUT confirmOverwrite MUST return 409 requiresConfirm and preserve sentinel!
	code, body = lab.doJSON(lab.pairedClient, "POST", "/api/recordings/cut", map[string]any{
		"fileName": firstEdited,
	})
	if code != http.StatusConflict || !strings.Contains(body, `"edited_exists"`) || !strings.Contains(body, `"requiresConfirm":true`) {
		t.Fatalf("cutting %%Testsendung over existing %%%%Testsendung MUST require confirm, got %d %s", code, body)
	}
	time.Sleep(300 * time.Millisecond)
	if _, err := os.Stat(sentinel); err != nil {
		t.Fatalf("second edited version sentinel was overwritten without confirmation: %v", err)
	}

	// 3. Cutting WITH confirmOverwrite: true AND exact editedFileName succeeds!
	code, body = lab.doJSON(lab.pairedClient, "POST", "/api/recordings/cut", map[string]any{
		"fileName":         firstEdited,
		"confirmOverwrite": true,
		"editedFileName":   secondEdited,
	})
	if code != http.StatusAccepted {
		t.Fatalf("confirmed second-cut failed: %d %s", code, body)
	}
}

// --- Review 2 Befund 3: 15-minute show inside 10-minute post-margin + FindEventTimer / NEWT_EV ---
func TestReview2_Befund3_PostMargin15MinShowAndAmbiguousTimer(t *testing.T) {
	t.Parallel()
	lab := startVDRLab(t, labOpts{startVDR: false, withEPG: false})

	// Configure VDR's native setup margins (2 min before, 10 min after) and VPS off!
	setupPath := filepath.Join(lab.cfgDir, "setup.conf")
	setupRaw, _ := os.ReadFile(setupPath)
	setupRaw = append(setupRaw, []byte("MarginStart = 2\nMarginStop = 10\nUseVps = 0\n")...)
	_ = os.WriteFile(setupPath, setupRaw, 0644)

	// Schedule on Das Erste HD (future, 2 hours from now):
	// Event 5001: 30-min show "Hauptsendung" [T0, T0+30m]
	// Event 5002: 15-min show "Kurzmagazin"  [T0+30m, T0+45m] -> 10m post-margin covers 2/3 of this!
	// Event 5003: 30-min show "Spaetsendung" [T0+45m, T0+75m]
	t0 := ((time.Now().Unix() / 3600) + 2) * 3600
	epg := fmt.Sprintf(
		"C C-1-1019-11100 Das Erste HD\n"+
			"E 5001 %d 1800 4E FF\nT Hauptsendung\nS Teil 1\nD Lange Beschreibung der Hauptsendung.\ne\n"+
			"E 5002 %d 900 4E FF\nT Kurzmagazin\nS 15 Minuten\nD Kurze Sendung direkt im Nachlauf.\ne\n"+
			"E 5003 %d 1800 4E FF\nT Spaetsendung\nS Nacht\nD Spaetprogramm.\ne\nc\n",
		t0, t0+1800, t0+2700,
	)
	_ = os.WriteFile(filepath.Join(lab.cfgDir, "epg.data"), []byte(epg), 0644)

	lab.startMockAndVDR()
	lab.svdrpClient.Invalidate()

	// 1. Create timer for Event 5001 via VDR's native cTimer(const cEvent *) constructor (NEWT_EV)!
	code, body := lab.doJSON(lab.pairedClient, "POST", "/api/timers", map[string]any{
		"channelId":  "C-1-1019-11100",
		"eventId":    5001,
		"eventStart": t0,
	})
	if code != http.StatusCreated {
		t.Fatalf("POST /api/timers (NEWT_EV) failed: %d %s", code, body)
	}
	var created server.TimerView
	_ = json.Unmarshal([]byte(body), &created)
	wantStart := svdrp.GermanUnix(t0 - 2*60).Format("1504")
	wantStop := svdrp.GermanUnix(t0 + 1800 + 10*60).Format("1504")
	if created.Start != wantStart || created.Stop != wantStop {
		t.Fatalf("VDR cTimer(Event) margins mismatch: got %s-%s, want %s-%s (body=%s)", created.Start, created.Stop, wantStart, wantStop, body)
	}

	// 2. Ask VDR (EVTIMER) for Event 5001 -> MUST be uniquely "deletable" with its ID & check line!
	code, body = lab.doJSON(lab.rawClient, "GET",
		fmt.Sprintf("/api/epg/timer?channelId=C-1-1019-11100&eventId=5001&start=%d", t0), nil)
	if code != 200 {
		t.Fatalf("EVTIMER 5001 failed: %d %s", code, body)
	}
	var st1 server.EventTimerState
	_ = json.Unmarshal([]byte(body), &st1)
	if st1.Result != "deletable" || st1.Action != "delete" || !st1.WillRecord || st1.TimerID != created.ID || st1.TimerCheck != created.Check {
		t.Fatalf("Event 5001 expected deletable timer %d, got %+v", created.ID, st1)
	}

	// 3. Ask VDR (EVTIMER) for the 15-min show Event 5002 sitting inside the 10-min post-margin!
	// MUST return result="none", action="record", willRecord=false (NEVER match Event 5001's timer!).
	code, body = lab.doJSON(lab.rawClient, "GET",
		fmt.Sprintf("/api/epg/timer?channelId=C-1-1019-11100&eventId=5002&start=%d", t0+1800), nil)
	if code != 200 {
		t.Fatalf("EVTIMER 5002 failed: %d %s", code, body)
	}
	var st2 server.EventTimerState
	_ = json.Unmarshal([]byte(body), &st2)
	if st2.Result != "none" || st2.Action != "record" || st2.WillRecord || st2.TimerID != 0 {
		t.Fatalf("15-min show in post-margin MUST NOT match previous timer! got %+v", st2)
	}

	// 4. Add a manual timer covering BOTH Event 5002 and Event 5003 -> MUST return "mehrdeutig" / action="timers"!
	code, body = lab.doJSON(lab.pairedClient, "POST", "/api/timers", map[string]any{
		"channelId": "C-1-1019-11100",
		"title":     "Blockaufnahme",
		"startUnix": t0 + 1800 - 120,
		"endUnix":   t0 + 4500 + 600,
	})
	if code != http.StatusCreated {
		t.Fatalf("manual block timer failed: %d %s", code, body)
	}
	code, body = lab.doJSON(lab.rawClient, "GET",
		fmt.Sprintf("/api/epg/timer?channelId=C-1-1019-11100&eventId=5002&start=%d", t0+1800), nil)
	if code != 200 {
		t.Fatalf("EVTIMER 5002 after block timer failed: %d %s", code, body)
	}
	var st2Amb server.EventTimerState
	_ = json.Unmarshal([]byte(body), &st2Amb)
	if st2Amb.Result != "mehrdeutig" || st2Amb.Action != "timers" || !st2Amb.WillRecord {
		t.Fatalf("multi-event block timer MUST be mehrdeutig -> timers, got %+v", st2Amb)
	}
}

// --- Review 2 Befund 4: Failed detach keeps retrying (never false fallback) + NAS~ timer records on internal disk ---
type flakyDetachBackend struct {
	mu              sync.Mutex
	mounted         bool
	healthErr       error
	forceUnmountErr error
	lieOnUnmount    bool // returns nil from ForceUnmount while still mounted!
	forceCalls      atomic.Int32
	isMountedCalls  atomic.Int32
}

func (b *flakyDetachBackend) Check(t nas.Target, password string) (int64, error) {
	return 100 << 30, nil
}
func (b *flakyDetachBackend) Activate(t nas.Target, password string, mountDir string) (int64, error) {
	if err := os.MkdirAll(mountDir, 0755); err != nil {
		return 0, err
	}
	b.mu.Lock()
	b.mounted = true
	b.mu.Unlock()
	return 100 << 30, nil
}
func (b *flakyDetachBackend) Unmount(mountDir string) error {
	return b.ForceUnmount(mountDir)
}
func (b *flakyDetachBackend) ForceUnmount(mountDir string) error {
	b.forceCalls.Add(1)
	b.mu.Lock()
	defer b.mu.Unlock()
	if b.forceUnmountErr != nil {
		return b.forceUnmountErr
	}
	if !b.lieOnUnmount {
		b.mounted = false
	}
	return nil
}
func (b *flakyDetachBackend) IsMounted(mountDir string) (bool, error) {
	b.isMountedCalls.Add(1)
	b.mu.Lock()
	defer b.mu.Unlock()
	return b.mounted, nil
}
func (b *flakyDetachBackend) HealthCheck(mountDir string) (int64, error) {
	b.mu.Lock()
	err := b.healthErr
	b.mu.Unlock()
	if err != nil {
		return 0, err
	}
	return 100 << 30, nil
}

func TestReview2_Befund4_NASVerifiedDetachRetryAndInternalDiskRecording(t *testing.T) {
	t.Parallel()
	lab := startVDRLab(t, labOpts{startVDR: true, withRecording: false})
	_, sampleTS := ensureLabAssets(t)

	// Fixed video dir on internal disk is lab.videoDir; NAS mounts ONLY at <videoDir>/NAS!
	nasMountDir := filepath.Join(lab.videoDir, "NAS")
	nasSock := filepath.Join(lab.dir, "nas-r2.sock")
	backend := &flakyDetachBackend{}

	var updrCalls atomic.Int32
	helper, err := nas.NewHelper(nas.HelperConfig{
		SocketPath:     nasSock,
		PlanDir:        filepath.Join(lab.dir, "r2-plan"),
		SecretPath:     filepath.Join(lab.dir, ".r2-smb"),
		MountDir:       nasMountDir,
		OpTimeout:      400 * time.Millisecond,
		HealthInterval: 60 * time.Millisecond,
		HealthTimeout:  120 * time.Millisecond,
		OnFallback: func(string) {
			updrCalls.Add(1)
			lab.rawSVDRP("UPDR")
		},
		Backend: backend,
	})
	if err != nil {
		t.Fatal(err)
	}
	if err := helper.Start(); err != nil {
		t.Fatal(err)
	}
	defer helper.Close()

	cl := nas.NewClient(nasSock, false, func() {
		updrCalls.Add(1)
		lab.rawSVDRP("UPDR")
	})

	// 1. Activate NFS mount on <videoDir>/NAS and program an existing VDR timer targeting NAS~Tatort.
	if _, code, err := cl.Handle(nas.Request{Action: "check", Protocol: "nfs", Address: "192.168.1.10", Share: "/export/rec"}); err != nil || code != 200 {
		t.Fatalf("check: %d %v", code, err)
	}
	if _, code, err := cl.Handle(nas.Request{Action: "activate", Protocol: "nfs", Address: "192.168.1.10", Share: "/export/rec"}); err != nil || code != 200 {
		t.Fatalf("activate: %d %v", code, err)
	}
	tomorrow := svdrp.GermanNow().Add(24 * time.Hour).Format("2006-01-02")
	lab.rawSVDRP(fmt.Sprintf("NEWT 1:C-1-1019-11100:%s:2015:2145:50:99:NAS~Tatort:", tomorrow))

	// 2. NAS fails AND ForceUnmount fails -> fallbackActive MUST stay FALSE, detachPending TRUE, and retries MUST keep incrementing!
	backend.mu.Lock()
	backend.healthErr = errors.New("stale NFS handle")
	backend.forceUnmountErr = errors.New("target is busy")
	backend.mu.Unlock()

	deadline := time.Now().Add(2 * time.Second)
	for time.Now().Before(deadline) {
		st := cl.Status()
		if st.DetachPending && st.DetachAttempts >= 3 {
			break
		}
		time.Sleep(40 * time.Millisecond)
	}
	st := cl.Status()
	if st.FallbackActive {
		t.Fatalf("fallbackActive MUST remain false while detach fails! got %+v", st)
	}
	if !st.DetachPending || st.DetachAttempts < 3 || st.Phase != "detach_pending" {
		t.Fatalf("expected repeated detach retries with detachPending=true, got %+v", st)
	}

	// 3. Even if ForceUnmount returns nil while IsMounted STILL reports true, fallback MUST NOT be declared!
	backend.mu.Lock()
	backend.forceUnmountErr = nil
	backend.lieOnUnmount = true
	backend.mu.Unlock()
	prevAttempts := st.DetachAttempts
	time.Sleep(200 * time.Millisecond)
	st = cl.Status()
	if st.FallbackActive || !st.DetachPending || st.DetachAttempts <= prevAttempts {
		t.Fatalf("lied unmount (still mounted) MUST NOT complete fallback! got %+v", st)
	}

	// 4. Now allow genuine verified detach -> fallbackActive becomes TRUE, detachPending becomes FALSE!
	backend.mu.Lock()
	backend.lieOnUnmount = false
	backend.mu.Unlock()
	deadline = time.Now().Add(2 * time.Second)
	for time.Now().Before(deadline) {
		if cl.Status().FallbackActive {
			break
		}
		time.Sleep(40 * time.Millisecond)
	}
	st = cl.Status()
	if !st.FallbackActive || st.DetachPending || st.Phase != "fallback" {
		t.Fatalf("expected verified fallback active after detach succeeded, got %+v", st)
	}

	// 5. Existing VDR timer targeting NAS~Tatort now writes to <videoDir>/NAS/Tatort/<ts>.rec
	// which sits directly on the INTERNAL disk (<videoDir>), and VDR sees it via PLUG avgweb LREC!
	fallbackRecDir := filepath.Join(nasMountDir, "Tatort", "2026-12-27.20.15.1-0.rec")
	if err := os.MkdirAll(fallbackRecDir, 0755); err != nil {
		t.Fatal(err)
	}
	_ = os.WriteFile(filepath.Join(fallbackRecDir, "00001.ts"), sampleTS, 0644)
	_ = os.WriteFile(filepath.Join(fallbackRecDir, "info"), []byte("C C-1-1019-11100 Das Erste HD\nT Tatort\nF 25\nX 5 0B deu HD\n"), 0644)
	gen := exec.Command(filepath.Join(lab.binDir, "usr/bin/vdr"), "--genindex="+fallbackRecDir)
	gen.Env = append(os.Environ(), "LD_LIBRARY_PATH="+filepath.Join(lab.binDir, "lib/x86_64-linux-gnu"))
	if out, err := gen.CombinedOutput(); err != nil {
		t.Fatalf("genindex fallback rec: %v: %s", err, out)
	}
	lab.rawSVDRP("UPDR")
	time.Sleep(350 * time.Millisecond)
	lab.svdrpClient.Invalidate()
	code, body := lab.doJSON(lab.rawClient, "GET", "/api/recordings", nil)
	if code != 200 || !strings.Contains(body, fallbackRecDir) {
		t.Fatalf("VDR did not expose fallback recording under internal NAS dir: %d %s", code, body)
	}

	// 6. When NAS is later re-activated, rescueLocalFallbackDir MUST move the local recording
	// out of <videoDir>/NAS into <videoDir>/NAS_Lokal before mounting so it is never hidden!
	backend.mu.Lock()
	backend.healthErr = nil
	backend.mu.Unlock()
	if _, code, err := cl.Handle(nas.Request{Action: "check", Protocol: "nfs", Address: "192.168.1.10", Share: "/export/rec"}); err != nil || code != 200 {
		t.Fatalf("re-check: %d %v", code, err)
	}
	if _, code, err := cl.Handle(nas.Request{Action: "activate", Protocol: "nfs", Address: "192.168.1.10", Share: "/export/rec"}); err != nil || code != 200 {
		t.Fatalf("re-activate: %d %v", code, err)
	}
	rescued := filepath.Join(lab.videoDir, "NAS_Lokal", "Tatort", "2026-12-27.20.15.1-0.rec")
	if _, err := os.Stat(rescued); err != nil {
		t.Fatalf("local fallback recording was NOT rescued before re-mount: %v", err)
	}
}

// --- Review 2 Befund 5: Arbitrarily long pause with browser heartbeat + <= 1 min cleanup when browser closes ---
func TestReview2_Befund5_LongPauseWithHeartbeatAndClosedBrowserCleanup(t *testing.T) {
	t.Parallel()
	if media.IdleTimeout > 60*time.Second {
		t.Fatalf("default media.IdleTimeout=%v exceeds 1 minute limit", media.IdleTimeout)
	}
	ffmpeg, err := exec.LookPath("ffmpeg")
	if err != nil {
		t.Skip("ffmpeg not installed")
	}
	// Generate a 14-second H.264+AAC recording (~7 segments of 2s, longer than RecAheadSegs=3 so pacedFeed pauses!)
	tsCmd := exec.Command(ffmpeg,
		"-hide_banner", "-v", "error",
		"-f", "lavfi", "-i", "testsrc=duration=14:size=320x180:rate=25",
		"-f", "lavfi", "-i", "sine=frequency=440:duration=14",
		"-c:v", "libx264", "-preset", "ultrafast", "-g", "25",
		"-c:a", "aac", "-ar", "48000", "-ac", "2",
		"-f", "mpegts", "pipe:1",
	)
	tsBytes, err := tsCmd.Output()
	if err != nil || len(tsBytes) < 20000 {
		t.Fatalf("generate 14s TS failed: %v", err)
	}

	// Range-capable streamdev-like server that tracks Range reconnects!
	var rangeReqs atomic.Int32
	sd := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		total := int64(len(tsBytes))
		start := int64(0)
		if rng := r.Header.Get("Range"); strings.HasPrefix(rng, "bytes=") {
			spec := strings.TrimPrefix(rng, "bytes=")
			if s, _, ok := strings.Cut(spec, "-"); ok {
				if v, err := strconv.ParseInt(s, 10, 64); err == nil && v >= 0 {
					start = v
				}
			}
			if start >= total {
				w.Header().Set("Content-Range", fmt.Sprintf("bytes */%d", total))
				w.WriteHeader(http.StatusRequestedRangeNotSatisfiable)
				return
			}
			rangeReqs.Add(1)
			w.Header().Set("Content-Type", "video/mp2t")
			w.Header().Set("Content-Range", fmt.Sprintf("bytes %d-%d/%d", start, total-1, total))
			w.Header().Set("Content-Length", strconv.FormatInt(total-start, 10))
			w.WriteHeader(http.StatusPartialContent)
			_, _ = w.Write(tsBytes[start:])
			return
		}
		w.Header().Set("Content-Type", "video/mp2t")
		w.Header().Set("Content-Length", strconv.FormatInt(total, 10))
		_, _ = w.Write(tsBytes)
	}))
	defer sd.Close()

	workDir := t.TempDir()
	// Use short IdleTimeout=1.5s and StreamPauseClose=500ms to test a pause > 2x IdleTimeout quickly!
	mgr := media.NewManager(media.Config{
		StreamdevAddr:    strings.TrimPrefix(sd.URL, "http://"),
		WorkDir:          workDir,
		FFmpegPath:       ffmpeg,
		MaxViewers:       6,
		IdleTimeout:      1500 * time.Millisecond,
		RecAheadSegs:     2,
		RecKeepBehind:    2,
		StreamPauseClose: 500 * time.Millisecond,
	})
	defer mgr.Close()

	sess, err := mgr.StartRecording(1, 0, false, "")
	if err != nil {
		t.Fatalf("StartRecording: %v", err)
	}

	// Fetch playlist + init + part0 to simulate initial MSE buffering, then PAUSE for 3.5s (> 2x IdleTimeout!)
	// while sending ONLY explicit Ping heartbeats (ZERO segment/playlist fetches during pause!).
	rec := httptest.NewRecorder()
	mgr.ServeAsset(rec, httptest.NewRequest("GET", sess.Playlist, nil), sess.ID, "stream.m3u8")
	if rec.Code != 200 {
		t.Fatalf("initial playlist: %d", rec.Code)
	}
	rec = httptest.NewRecorder()
	mgr.ServeAsset(rec, httptest.NewRequest("GET", "/part0.m4s", nil), sess.ID, "part0.m4s")
	if rec.Code != 200 {
		t.Fatalf("part0 failed: %d", rec.Code)
	}

	// Pause for 3.5 seconds (> 2.3x IdleTimeout) with heartbeat every 400ms and ZERO segment fetches!
	for i := 0; i < 9; i++ {
		time.Sleep(400 * time.Millisecond)
		if !mgr.Ping(sess.ID) {
			t.Fatalf("paused session died despite browser heartbeat at tick %d!", i)
		}
	}

	// Resume playback after long pause -> MUST deliver all remaining segments cleanly to #EXT-X-ENDLIST!
	seen := map[string]bool{"part0.m4s": true}
	endlist := false
	deadline := time.Now().Add(15 * time.Second)
	for !endlist && time.Now().Before(deadline) {
		mgr.Ping(sess.ID)
		m3u := httptest.NewRecorder()
		mgr.ServeAsset(m3u, httptest.NewRequest("GET", sess.Playlist, nil), sess.ID, "stream.m3u8")
		if m3u.Code != 200 {
			t.Fatalf("playlist gone after pause resume: %d", m3u.Code)
		}
		text := m3u.Body.String()
		for _, line := range strings.Split(text, "\n") {
			seg := strings.TrimSpace(line)
			if !strings.HasSuffix(seg, ".m4s") || seen[seg] {
				continue
			}
			sr := httptest.NewRecorder()
			mgr.ServeAsset(sr, httptest.NewRequest("GET", "/"+seg, nil), sess.ID, seg)
			if sr.Code != 200 || sr.Body.Len() < 100 {
				t.Fatalf("segment %s missing after resume: %d len=%d", seg, sr.Code, sr.Body.Len())
			}
			seen[seg] = true
		}
		if strings.Contains(text, "#EXT-X-ENDLIST") {
			endlist = true
		} else {
			time.Sleep(120 * time.Millisecond)
		}
	}
	if !endlist || len(seen) < 6 {
		t.Fatalf("playback did not complete after long pause: endlist=%v seen=%d", endlist, len(seen))
	}

	// Closed browser test: stop sending heartbeats without DELETE -> MUST free slot & temp dir promptly!
	cleanDeadline := time.Now().Add(5 * time.Second)
	for time.Now().Before(cleanDeadline) {
		if mgr.ActiveCount() == 0 {
			break
		}
		time.Sleep(100 * time.Millisecond)
	}
	if mgr.ActiveCount() != 0 {
		t.Fatalf("closed browser session was not reaped after IdleTimeout, active=%d", mgr.ActiveCount())
	}
	if left, _ := os.ReadDir(workDir); len(left) != 0 {
		t.Fatalf("HLS temp dirs leaked after browser close: %d", len(left))
	}
}

// --- Review 2 Befund 6: Bounded EPG store (time window + size) & lazy long descriptions ---
func TestReview2_Befund6_BoundedEPGCacheAndLazyDescriptions(t *testing.T) {
	t.Parallel()
	lab := startVDRLab(t, labOpts{startVDR: true, withEPG: true})

	// 1. Matrix GET /api/epg MUST omit long descriptions ("description" field absent/empty)!
	code, body := lab.doJSON(lab.rawClient, "GET", "/api/epg", nil)
	if code != 200 || !strings.Contains(body, "Winter in den Alpen") {
		t.Fatalf("GET /api/epg failed: %d %s", code, body)
	}
	if strings.Contains(body, "Beeindruckende Landschaften") || strings.Contains(body, `"description"`) {
		t.Fatalf("matrix EPG response MUST NOT include long descriptions! body=%s", body)
	}

	// 2. Opening a specific event via GET /api/epg/event fetches the full long description on demand!
	var epgResp struct {
		Rows []struct {
			Channel svdrp.Channel    `json:"channel"`
			Events  []server.EPGEvent `json:"events"`
		} `json:"rows"`
	}
	_ = json.Unmarshal([]byte(body), &epgResp)
	var sample server.EPGEvent
	for _, r := range epgResp.Rows {
		for _, ev := range r.Events {
			if ev.Title == "Winter in den Alpen" {
				sample = ev
			}
		}
	}
	if sample.EventID == 0 {
		t.Fatalf("sample event not found in matrix")
	}
	code, body = lab.doJSON(lab.rawClient, "GET",
		fmt.Sprintf("/api/epg/event?channelId=%s&eventId=%d&start=%d", sample.ChannelID, sample.EventID, sample.Start), nil)
	if code != 200 || !strings.Contains(body, "Beeindruckende Landschaften im Hochgebirge") {
		t.Fatalf("GET /api/epg/event did not lazily fetch long description: %d %s", code, body)
	}

	// 3. Hammer bounded epgStore with 300 synthetic channels across many windows via fake SVDRP ->
	// total cached channels MUST stay <= 250 and total cached events MUST stay <= 4000!
	baseNow := (time.Now().Unix() / 3600) * 3600
	var chLines strings.Builder
	chLines.WriteString("250-0 :TV\r\n")
	for ch := 1; ch <= 300; ch++ {
		sep := "-"
		if ch == 300 {
			sep = " "
		}
		fmt.Fprintf(&chLines, "250%s%d C-1-1000-%d Sender%03d;Lab:330000:C0M256:C:6900:5101=27:5102=deu@3:5104:0:%d:1:1000:0\r\n",
			sep, ch, 10000+ch, ch, 10000+ch)
	}
	chRespStr := chLines.String()

	fake := startFakeSVDRPTestServer(t, func(cmd string) string {
		if cmd == "LSTC :ids :groups" {
			return chRespStr
		}
		if strings.HasPrefix(cmd, "PLUG avgweb EPG ") {
			var req struct {
				ChannelID string `json:"channelId"`
				From      int64  `json:"from"`
				To        int64  `json:"to"`
			}
			_ = json.Unmarshal([]byte(strings.TrimPrefix(cmd, "PLUG avgweb EPG ")), &req)
			var b strings.Builder
			for i := 0; i < 20; i++ {
				st := req.From + int64(i*1800)
				sep := "-"
				if i == 19 {
					sep = " "
				}
				fmt.Fprintf(&b, `900%s{"eventId":%d,"channelId":%q,"start":%d,"duration":1800,"end":%d,"title":"Sendung %d","description":"Langer Text der nicht gecacht werden darf"}`+"\r\n",
					sep, i+1, req.ChannelID, st, st+1800, i+1)
			}
			return b.String()
		}
		return "250 OK\r\n"
	})
	svCl := svdrp.New(svdrp.Config{Addr: fake.ln.Addr().String(), CommandTimeout: 5 * time.Second})
	defer svCl.Close()
	srv := server.New(server.Config{
		AllowAnyHost: true,
		SVDRP:        svCl,
		Media:        media.NewManager(media.Config{WorkDir: t.TempDir()}),
	})
	hs := httptest.NewServer(srv)
	defer hs.Close()
	hc := &http.Client{Timeout: 15 * time.Second}

	// Request 4 different 6-hour windows across all 300 channels (would be 24,000 events unbounded!).
	for w := 0; w < 4; w++ {
		from := baseNow + int64(w*6*3600)
		to := from + 6*3600
		code, _ := doReqJSON(t, hc, hs.URL, "GET", fmt.Sprintf("/api/epg?from=%d&to=%d", from, to), nil)
		if code != 200 {
			t.Fatalf("window %d failed: %d", w, code)
		}
	}
	cachedCh, cachedEv := srv.EPGCacheStats()
	t.Logf("EPG cache stats after 300ch x 4 windows: channels=%d events=%d", cachedCh, cachedEv)
	if cachedCh > 250 || cachedEv > 4000 {
		t.Fatalf("EPG cache exceeded strict bounds! channels=%d (max 250), events=%d (max 4000)", cachedCh, cachedEv)
	}
}

// SPDX-License-Identifier: GPL-2.0-only
package main

import (
	"bufio"
	"crypto/rand"
	"crypto/sha1"
	"encoding/base64"
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"testing"
	"time"

	"vdrsystem.local/avgphone/nas"
	"vdrsystem.local/avgphone/server"
	"vdrsystem.local/avgphone/svdrp"
)

// --- Review 3 Befund 1: Resetting resume position to 00:00 MUST NOT crash VDR ---
func TestReview3_Befund1_ResumeDeleteDoesNotCrashVDR(t *testing.T) {
	t.Parallel()
	lab := startVDRLab(t, labOpts{startVDR: true, withRecording: true})

	recDir := filepath.Join(lab.videoDir, "Testsendung", "2026-12-26.20.15.1-0.rec")
	// Set an existing resume position first (10s = frame 250).
	code, body := lab.doJSON(lab.pairedClient, "PUT", "/api/recordings/resume", map[string]any{
		"fileName": recDir,
		"seconds":  10,
	})
	if code != 200 {
		t.Fatalf("initial PUT /api/recordings/resume (10s) failed: %d %s", code, body)
	}
	if _, err := os.Stat(filepath.Join(recDir, "resume")); err != nil {
		t.Fatalf("expected resume file on disk after saving 10s: %v", err)
	}

	// Now save resume at 00:00 (triggers cResumeFile::Delete()).
	// Before fix: cResumeFile::Delete() calls LOCK_RECORDINGS_WRITE while CmdRESUMER
	// already holds LOCK_RECORDINGS_WRITE -> NULL dereference -> VDR CRASHES!
	code, body = lab.doJSON(lab.pairedClient, "PUT", "/api/recordings/resume", map[string]any{
		"fileName": recDir,
		"seconds":  0,
	})
	if code != 200 {
		t.Fatalf("PUT /api/recordings/resume (0s) failed (VDR likely crashed): %d %s", code, body)
	}
	if _, err := os.Stat(filepath.Join(recDir, "resume")); !os.IsNotExist(err) {
		t.Fatalf("resume file should have been deleted on 00:00, stat err=%v", err)
	}

	// Verify VDR is still alive and responsive after resume.Delete()!
	ping := lab.rawSVDRP("PING")
	if len(ping) == 0 || !strings.HasPrefix(ping[0], "250 ") {
		t.Fatalf("VDR died or stopped responding after resume reset: %v", ping)
	}
	lab.svdrpClient.Invalidate()
	code, body = lab.doJSON(lab.rawClient, "GET", "/api/recordings", nil)
	if code != 200 || !strings.Contains(body, `"resumeSeconds":0`) || !strings.Contains(body, `"isNew":true`) {
		t.Fatalf("expected resumeSeconds=0 and isNew=true after reset, got %d %s", code, body)
	}
}

// --- Review 3 Befund 2: Disabling a VDR pattern timer on a channel with EPG MUST NOT deadlock ---
func TestReview3_Befund2_DisablePatternTimerDoesNotDeadlock(t *testing.T) {
	t.Parallel()
	lab := startVDRLab(t, labOpts{startVDR: true, withEPG: true})

	// Create a VDR 2.8.4 pattern timer ({Tagesschau}Tagesschau) on Das Erste HD (which has EPG).
	resp := lab.rawSVDRP("NEWT 1:C-1-1019-11100:MTWTFSS:0000:2359:50:99:{Tagesschau}Tagesschau:")
	if len(resp) == 0 || !strings.HasPrefix(resp[0], "250 ") {
		t.Fatalf("NEWT pattern timer failed: %v", resp)
	}
	lab.svdrpClient.Invalidate()

	code, body := lab.doJSON(lab.rawClient, "GET", "/api/timers", nil)
	if code != 200 {
		t.Fatalf("GET /api/timers failed: %d %s", code, body)
	}
	var listResp struct {
		Timers []server.TimerView `json:"timers"`
	}
	if err := json.Unmarshal([]byte(body), &listResp); err != nil {
		t.Fatal(err)
	}
	var pat *server.TimerView
	for i := range listResp.Timers {
		if listResp.Timers[i].Pattern {
			pat = &listResp.Timers[i]
			break
		}
	}
	if pat == nil || !pat.Active {
		t.Fatalf("expected active pattern timer in GET /api/timers, got %s", body)
	}

	// Disable the pattern timer via PUT /api/timers toggle="off".
	// Before fix: CmdMODT holds LOCK_SCHEDULES_READ and calls TriggerRespawn()
	// which acquires LOCK_SCHEDULES_WRITE -> permanent deadlock!
	start := time.Now()
	code, body = lab.doJSON(lab.pairedClient, "PUT", "/api/timers", map[string]any{
		"id":     pat.ID,
		"check":  pat.Check,
		"toggle": "off",
	})
	elapsed := time.Since(start)
	if code != 200 {
		t.Fatalf("disabling pattern timer failed after %v: %d %s", elapsed, code, body)
	}
	if strings.Contains(body, `"active":true`) {
		t.Fatalf("pattern timer remained active: %s", body)
	}

	// Re-enable and verify VDR main thread & SVDRP remain fully responsive!
	var updated server.TimerView
	if err := json.Unmarshal([]byte(body), &updated); err != nil {
		t.Fatal(err)
	}
	code, body = lab.doJSON(lab.pairedClient, "PUT", "/api/timers", map[string]any{
		"id":     updated.ID,
		"check":  updated.Check,
		"toggle": "on",
	})
	if code != 200 || !strings.Contains(body, `"active":true`) {
		t.Fatalf("re-enabling pattern timer failed: %d %s", code, body)
	}
	ping := lab.rawSVDRP("PING")
	if len(ping) == 0 || !strings.HasPrefix(ping[0], "250 ") {
		t.Fatalf("VDR unresponsive after pattern timer toggle: %v", ping)
	}
}

// --- Verify MainThreadHook 2-second timeout returns error cleanly instead of hanging ---
func TestReview3_MainThreadHookTimeout2s(t *testing.T) {
	t.Parallel()
	lab := startVDRLab(t, labOpts{startVDR: false, withRecording: true})
	setupPath := filepath.Join(lab.cfgDir, "setup.conf")
	setupRaw, _ := os.ReadFile(setupPath)
	setupRaw = append(setupRaw, []byte("OSDMessageTime = 5\n")...)
	_ = os.WriteFile(setupPath, setupRaw, 0644)
	lab.startMockAndVDR()

	// Queue a 5-second OSD message via SVDRP MESG so VDR's main thread blocks in
	// Skins.ProcessQueuedMessages() and cannot invoke MainThreadHook for ~5s.
	lab.rawSVDRP("MESG Hauptthread blockiert fuer 5 Sekunden")
	time.Sleep(1100 * time.Millisecond) // let main loop enter ProcessQueuedMessages()
	lab.svdrpClient.Invalidate()

	t0 := time.Now()
	code, body := lab.doJSON(lab.rawClient, "GET", "/api/recordings", nil)
	dt := time.Since(t0)
	if code != http.StatusServiceUnavailable || !strings.Contains(body, `"main_thread_timeout"`) {
		t.Fatalf("expected 503 main_thread_timeout while main thread is busy, got %d (%v) %s", code, dt, body)
	}
	if dt < 1800*time.Millisecond || dt > 3500*time.Millisecond {
		t.Fatalf("expected ~2s timeout, got %v", dt)
	}

	// Dismiss OSD message with HITK Back and verify subsequent LREC succeeds cleanly!
	lab.rawSVDRP("HITK Back")
	time.Sleep(600 * time.Millisecond)
	lab.svdrpClient.Invalidate()
	code, body = lab.doJSON(lab.rawClient, "GET", "/api/recordings", nil)
	if code != 200 || !strings.Contains(body, "Testsendung") {
		t.Fatalf("GET /api/recordings did not recover after main thread unblocked: %d %s", code, body)
	}
}

// --- Review 3 Befund 4: Stale button ("Aufnehmen") MUST NEVER execute a different action (delete timer!) ---
func TestReview3_Befund4_StaleButtonNeverExecutesDifferentAction(t *testing.T) {
	t.Parallel()
	chromeBin, err := exec.LookPath("chromium")
	if err != nil {
		t.Skip("chromium not installed")
	}
	lab := startVDRLab(t, labOpts{startVDR: true, withEPG: true})

	// Launch headless Chromium with CDP against lab.httpSrv so we test the REAL tv.html + tv.js!
	cdp := startHeadlessCDP(t, chromeBin)
	defer cdp.Close()

	// Navigate to /tv#epg and pair this browser session cleanly via the real /api/pair endpoint.
	cdp.Eval(fmt.Sprintf(`location.href = %q`, lab.httpSrv.URL+"/tv#epg"))
	cdp.WaitFor(`document.querySelectorAll('.matrix-ev').length >= 2`, 8*time.Second)

	// Pair the browser session in-page using the real PIN.
	pin := lab.authMgr.PIN()
	pairOK := cdp.EvalAsync(fmt.Sprintf(`(async () => {
		const r = await fetch('/api/pair', {
			method: 'POST', credentials: 'same-origin',
			headers: {'Content-Type': 'application/json', 'X-ReelBox': '1'},
			body: JSON.stringify({secret: %q})
		});
		return r.status;
	})()`, pin))
	if pairOK != "200" {
		t.Fatalf("in-browser pairing failed: %s", pairOK)
	}

	// Select future broadcast "Tatort: Die Brücke" on the tablet; verify red button shows "Aufnehmen".
	selected := cdp.Eval(`(() => {
		const btns = [...document.querySelectorAll('.matrix-ev')];
		const target = btns.find(b => b.textContent.includes('Tatort'));
		if (!target) return '';
		target.click();
		return document.getElementById('ckRedLabel').textContent.trim();
	})()`)
	if selected != "Aufnehmen" {
		t.Fatalf("expected red button to display 'Aufnehmen' for Tatort, got %q", selected)
	}
	// Let the async /api/epg/event detail load finish.
	time.Sleep(400 * time.Millisecond)

	// Meanwhile, another family member schedules the EXACT same future broadcast on their phone!
	code, body := lab.doJSON(lab.rawClient, "GET", "/api/epg", nil)
	if code != 200 {
		t.Fatalf("GET /api/epg: %d %s", code, body)
	}
	var epgResp struct {
		Rows []struct {
			Channel svdrp.Channel    `json:"channel"`
			Events  []server.EPGEvent `json:"events"`
		} `json:"rows"`
	}
	_ = json.Unmarshal([]byte(body), &epgResp)
	var tatort server.EPGEvent
	for _, r := range epgResp.Rows {
		for _, ev := range r.Events {
			if strings.Contains(ev.Title, "Tatort") {
				tatort = ev
			}
		}
	}
	if tatort.EventID == 0 {
		t.Fatalf("Tatort event not found in /api/epg")
	}
	code, body = lab.doJSON(lab.pairedClient, "POST", "/api/timers", map[string]any{
		"channelId":  tatort.ChannelID,
		"eventId":    tatort.EventID,
		"eventStart": tatort.Start,
	})
	if code != http.StatusCreated {
		t.Fatalf("second device scheduling Tatort failed: %d %s", code, body)
	}

	// Now the user on the tablet clicks the red button that STILL says "Aufnehmen"!
	// Before fix: tv.js queries /api/epg/timer, sees action="delete", and IMMEDIATELY DELETES the timer!
	// After fix: tv.js sees state changed, DOES NOTHING (timer survives!), refreshes display, and explains!
	cdp.Eval(`document.getElementById('ckRed').click()`)
	time.Sleep(1500 * time.Millisecond)

	// 1. The timer programmed by the phone MUST STILL EXIST in VDR!
	lab.svdrpClient.Invalidate()
	code, body = lab.doJSON(lab.rawClient, "GET", "/api/timers", nil)
	if code != 200 || !strings.Contains(body, "Tatort") {
		t.Fatalf("CRITICAL BUG: clicking 'Aufnehmen' DELETED the existing Tatort timer! timers=%s", body)
	}

	// 2. The banner on the tablet MUST explain the state change, and the button must be updated!
	bannerText := cdp.Eval(`document.getElementById('globalBanner').textContent.trim()`)
	if bannerText == "" || strings.Contains(strings.ToLower(bannerText), "gelöscht") {
		t.Fatalf("expected explanatory state-change banner (never deleted!), got %q", bannerText)
	}

	// 3. Also test backend state guard on another mutating button (favorite already changed by other device):
	// First device adds 3sat HD as favorite; second device tries the same stale "☆ Favorit" action (favorite: true).
	code, body = lab.doJSON(lab.pairedClient, "POST", "/api/channels/favorite", map[string]any{
		"identity": map[string]string{"channelId": "C-1-1079-11150", "name": "3sat HD"},
		"favorite": true,
	})
	if code != 200 {
		t.Fatalf("first favorite add failed: %d %s", code, body)
	}
	code, body = lab.doJSON(lab.pairedClient, "POST", "/api/channels/favorite", map[string]any{
		"identity": map[string]string{"channelId": "C-1-1079-11150", "name": "3sat HD"},
		"favorite": true,
	})
	if code != http.StatusConflict || !strings.Contains(body, `"state_changed"`) {
		t.Fatalf("stale favorite toggle MUST return 409 state_changed, got %d %s", code, body)
	}
}

// --- Review 3 Befund 5: Overwrite confirmation MUST bind to the exact full cut target ---
func TestReview3_Befund5_CutConfirmBindsToFullEditedTarget(t *testing.T) {
	t.Parallel()
	lab := startVDRLab(t, labOpts{startVDR: true, withRecording: false})
	ffmpeg, err := exec.LookPath("ffmpeg")
	if err != nil {
		t.Skip("ffmpeg not installed")
	}

	// Generate a 70-second TS recording so marks at 00:00:01 and 00:01:05 yield TWO DIFFERENT
	// VDR edited filenames: 2026-12-26.20.15.1-0.rec vs 2026-12-26.20.16.1-0.rec!
	tsCmd := exec.Command(ffmpeg,
		"-hide_banner", "-v", "error",
		"-f", "lavfi", "-i", "testsrc=duration=70:size=160x120:rate=25",
		"-f", "lavfi", "-i", "sine=frequency=440:duration=70",
		"-c:v", "libx264", "-preset", "ultrafast", "-g", "25",
		"-c:a", "aac", "-ar", "48000", "-ac", "2",
		"-muxrate", "1000000", "-f", "mpegts", "pipe:1",
	)
	longTS, err := tsCmd.Output()
	if err != nil || len(longTS) < 10000 {
		t.Fatalf("generate 70s TS failed: %v", err)
	}

	recDir := filepath.Join(lab.videoDir, "SchnittTest", "2026-12-26.20.15.1-0.rec")
	edited2015 := filepath.Join(lab.videoDir, "%SchnittTest", "2026-12-26.20.15.1-0.rec")
	edited2016 := filepath.Join(lab.videoDir, "%SchnittTest", "2026-12-26.20.16.1-0.rec")
	for _, dir := range []string{recDir, edited2015, edited2016} {
		if err := os.MkdirAll(dir, 0755); err != nil {
			t.Fatal(err)
		}
		_ = os.WriteFile(filepath.Join(dir, "00001.ts"), longTS, 0644)
		_ = os.WriteFile(filepath.Join(dir, "info"), []byte("C C-1-1079-11110 ZDF HD\nT SchnittTest\nF 25\nX 5 0B deu HD\n"), 0644)
		gen := exec.Command(filepath.Join(lab.binDir, "usr/bin/vdr"), "--genindex="+dir)
		gen.Env = append(os.Environ(), "LD_LIBRARY_PATH="+filepath.Join(lab.binDir, "lib/x86_64-linux-gnu"))
		if out, err := gen.CombinedOutput(); err != nil {
			t.Fatalf("genindex %s: %v: %s", dir, err, out)
		}
	}
	sentinel2015 := filepath.Join(edited2015, "sentinel_2015.txt")
	sentinel2016 := filepath.Join(edited2016, "sentinel_2016.txt")
	_ = os.WriteFile(sentinel2015, []byte("fassung-2015"), 0644)
	_ = os.WriteFile(sentinel2016, []byte("fassung-2016"), 0644)
	// Initial marks: first begin mark at 0:00:01.01 -> VDR target is edited2015.
	_ = os.WriteFile(filepath.Join(recDir, "marks"), []byte("0:00:01.01 Start\n0:01:08.01 Ende\n"), 0644)

	lab.rawSVDRP("UPDR")
	time.Sleep(400 * time.Millisecond)
	lab.svdrpClient.Invalidate()

	// 1. Device A starts cut -> gets 409 edited_exists naming edited2015.
	code, body := lab.doJSON(lab.pairedClient, "POST", "/api/recordings/cut", map[string]any{
		"fileName": recDir,
	})
	if code != http.StatusConflict || !strings.Contains(body, edited2015) {
		t.Fatalf("expected 409 naming edited2015 (%s), got %d %s", edited2015, code, body)
	}

	// 2. Meanwhile Device B shifts the first mark by +1 minute (to 0:01:01.01) -> VDR target is now edited2016!
	code, body = lab.doJSON(lab.pairedClient, "PUT", "/api/recordings/marks", map[string]any{
		"fileName": recDir,
		"marks": []map[string]any{
			{"seconds": 61.0, "comment": "Start+1m"},
			{"seconds": 68.0, "comment": "Ende"},
		},
	})
	if code != 200 {
		t.Fatalf("PUT marks failed: %d %s", code, body)
	}

	// 3a. Bare confirmOverwrite:true WITHOUT full editedFileName MUST be rejected and preserve sentinel2016!
	code, body = lab.doJSON(lab.pairedClient, "POST", "/api/recordings/cut", map[string]any{
		"fileName":         recDir,
		"confirmOverwrite": true,
	})
	if code != http.StatusConflict || !strings.Contains(body, `"requiresConfirm":true`) || !strings.Contains(body, edited2016) {
		t.Fatalf("bare confirmOverwrite without target MUST be rejected with new target %s, got %d %s", edited2016, code, body)
	}
	time.Sleep(400 * time.Millisecond)
	if _, err := os.Stat(sentinel2016); err != nil {
		t.Fatalf("CRITICAL: sentinel_2016 was overwritten without target match: %v", err)
	}

	// 3b. Confirmation with STALE edited2015 MUST ALSO be rejected and ask again for edited2016!
	code, body = lab.doJSON(lab.pairedClient, "POST", "/api/recordings/cut", map[string]any{
		"fileName":         recDir,
		"confirmOverwrite": true,
		"editedFileName":   edited2015,
	})
	if code != http.StatusConflict || !strings.Contains(body, `"requiresConfirm":true`) || !strings.Contains(body, edited2016) {
		t.Fatalf("stale editedFileName (%s) MUST be rejected and re-prompt with %s, got %d %s", edited2015, edited2016, code, body)
	}
	time.Sleep(400 * time.Millisecond)
	if _, err := os.Stat(sentinel2016); err != nil {
		t.Fatalf("CRITICAL: sentinel_2016 was overwritten despite stale editedFileName: %v", err)
	}

	// 4. Confirmation with the EXACT current target edited2016 succeeds (202 Accepted)!
	code, body = lab.doJSON(lab.pairedClient, "POST", "/api/recordings/cut", map[string]any{
		"fileName":         recDir,
		"confirmOverwrite": true,
		"editedFileName":   edited2016,
	})
	if code != http.StatusAccepted {
		t.Fatalf("exact-target confirmed cut failed: %d %s", code, body)
	}
}

// --- Review 3 Befund 6: NAS remount MUST wait until no recording is writing into MountDir ---
type remountNASBackend struct {
	mu           sync.Mutex
	mounted      bool
	healthErr    error
	activateCnt  atomic.Int32
}

func (b *remountNASBackend) Check(t nas.Target, password string) (int64, error) {
	return 200 << 30, nil
}
func (b *remountNASBackend) Activate(t nas.Target, password string, mountDir string) (int64, error) {
	if err := os.MkdirAll(mountDir, 0755); err != nil {
		return 0, err
	}
	b.mu.Lock()
	b.mounted = true
	b.mu.Unlock()
	b.activateCnt.Add(1)
	return 200 << 30, nil
}
func (b *remountNASBackend) Unmount(mountDir string) error {
	b.mu.Lock()
	b.mounted = false
	b.mu.Unlock()
	return nil
}
func (b *remountNASBackend) ForceUnmount(mountDir string) error {
	return b.Unmount(mountDir)
}
func (b *remountNASBackend) IsMounted(mountDir string) (bool, error) {
	b.mu.Lock()
	defer b.mu.Unlock()
	return b.mounted, nil
}
func (b *remountNASBackend) HealthCheck(mountDir string) (int64, error) {
	b.mu.Lock()
	err := b.healthErr
	b.mu.Unlock()
	if err != nil {
		return 0, err
	}
	return 200 << 30, nil
}

func TestReview3_Befund6_NASRemountWaitsUntilActiveRecordingEnds(t *testing.T) {
	t.Parallel()
	dir := t.TempDir()
	videoDir := filepath.Join(dir, "video")
	mountDir := filepath.Join(videoDir, "NAS")
	sock := filepath.Join(dir, "nas.sock")
	backend := &remountNASBackend{}

	var updrCalls atomic.Int32
	helper, err := nas.NewHelper(nas.HelperConfig{
		SocketPath:     sock,
		PlanDir:        filepath.Join(dir, "plan"),
		SecretPath:     filepath.Join(dir, ".avg-smb"),
		MountDir:       mountDir,
		OpTimeout:      400 * time.Millisecond,
		HealthInterval: 60 * time.Millisecond,
		HealthTimeout:  120 * time.Millisecond,
		OnFallback:     func(string) { updrCalls.Add(1) },
		Backend:        backend,
	})
	if err != nil {
		t.Fatal(err)
	}
	if err := helper.Start(); err != nil {
		t.Fatal(err)
	}
	defer helper.Close()

	cl := nas.NewClient(sock, false, func() { updrCalls.Add(1) })

	// 1. Mount NFS initially, then trigger outage -> fallback to local <videoDir>/NAS.
	if _, code, err := cl.Handle(nas.Request{Action: "check", Protocol: "nfs", Address: "192.168.1.10", Share: "/export/rec"}); err != nil || code != 200 {
		t.Fatalf("initial check: %d %v", code, err)
	}
	if _, code, err := cl.Handle(nas.Request{Action: "activate", Protocol: "nfs", Address: "192.168.1.10", Share: "/export/rec"}); err != nil || code != 200 {
		t.Fatalf("initial activate: %d %v", code, err)
	}
	backend.mu.Lock()
	backend.healthErr = errors.New("network unreachable")
	backend.mu.Unlock()
	deadline := time.Now().Add(2 * time.Second)
	for time.Now().Before(deadline) {
		if cl.Status().FallbackActive {
			break
		}
		time.Sleep(30 * time.Millisecond)
	}
	if !cl.Status().FallbackActive {
		t.Fatalf("expected fallbackActive=true, got %+v", cl.Status())
	}

	// 2. Simulate an ACTIVE local fallback recording writing into <videoDir>/NAS/Krimi/...rec
	// (with VDR's .timer marker file AND an open writable 00001.ts handle, just like cRecordControl/cRecorder!).
	activeRecDir := filepath.Join(mountDir, "Krimi", "2026-12-27.20.15.1-0.rec")
	if err := os.MkdirAll(activeRecDir, 0755); err != nil {
		t.Fatal(err)
	}
	timerMarker := filepath.Join(activeRecDir, ".timer")
	if err := os.WriteFile(timerMarker, []byte("1@reelbox\n"), 0644); err != nil {
		t.Fatal(err)
	}
	recFile, err := os.OpenFile(filepath.Join(activeRecDir, "00001.ts"), os.O_CREATE|os.O_RDWR, 0644)
	if err != nil {
		t.Fatal(err)
	}
	_, _ = recFile.Write([]byte("synthetic-ts-chunk-1"))

	// 3. NAS becomes reachable again and user triggers check + activate while recording is STILL RUNNING!
	backend.mu.Lock()
	backend.healthErr = nil
	backend.mu.Unlock()
	prevActivates := backend.activateCnt.Load()

	if _, code, err := cl.Handle(nas.Request{Action: "check", Protocol: "nfs", Address: "192.168.1.10", Share: "/export/rec"}); err != nil || code != 200 {
		t.Fatalf("re-check: %d %v", code, err)
	}
	st, code, err := cl.Handle(nas.Request{Action: "activate", Protocol: "nfs", Address: "192.168.1.10", Share: "/export/rec"})
	if err != nil || code != 200 {
		// Note: deferred remount returns status with exact notice (or non-destructive status).
		t.Fatalf("activate during active recording failed unexpectedly: %d %v %+v", code, err, st)
	}

	// Active recording MUST STILL BE IN PLACE under <videoDir>/NAS (NOT moved to NAS_Lokal!) and NAS NOT yet mounted!
	if _, serr := os.Stat(activeRecDir); serr != nil {
		t.Fatalf("CRITICAL: active recording was moved out of %s while still recording! err=%v", activeRecDir, serr)
	}
	if backend.activateCnt.Load() != prevActivates {
		t.Fatalf("CRITICAL: NAS was mounted immediately while recording was still writing into %s!", mountDir)
	}
	const wantNotice = "NAS wieder erreichbar, Umschaltung nach Aufnahmeende"
	if !strings.Contains(st.Message, wantNotice) || st.Phase != "remount_pending" {
		t.Fatalf("expected phase=remount_pending and notice %q, got %+v", wantNotice, st)
	}

	// Simulate VDR writing a second segment (00002.ts) to the same path while waiting -> MUST succeed!
	if err := os.WriteFile(filepath.Join(activeRecDir, "00002.ts"), []byte("synthetic-ts-chunk-2"), 0644); err != nil {
		t.Fatalf("segment switch 00002.ts failed during pending remount: %v", err)
	}

	// 4. Now the recording finishes (VDR closes 00001.ts and removes .timer) -> helper MUST automatically
	// rescue the finished recording to NAS_Lokal and mount NAS!
	_ = recFile.Close()
	_ = os.Remove(timerMarker)

	deadline = time.Now().Add(3 * time.Second)
	for time.Now().Before(deadline) {
		cur := cl.Status()
		if cur.Phase == "ready" && !cur.FallbackActive && backend.activateCnt.Load() > prevActivates {
			break
		}
		time.Sleep(40 * time.Millisecond)
	}
	cur := cl.Status()
	if cur.Phase != "ready" || cur.FallbackActive || backend.activateCnt.Load() <= prevActivates {
		t.Fatalf("NAS did not automatically remount after recording ended! status=%+v activates=%d", cur, backend.activateCnt.Load())
	}
	rescued := filepath.Join(videoDir, "NAS_Lokal", "Krimi", "2026-12-27.20.15.1-0.rec", "00002.ts")
	if _, serr := os.Stat(rescued); serr != nil {
		t.Fatalf("finished recording was not rescued to NAS_Lokal after recording ended: %v", serr)
	}
}

// --- Minimal stdlib-only Chromium CDP client for real tv.html + tv.js testing ---

type cdpSession struct {
	t    *testing.T
	cmd  *exec.Cmd
	conn net.Conn
	rd   *bufio.Reader
	seq  int
}

func startHeadlessCDP(t *testing.T, chromeBin string) *cdpSession {
	t.Helper()
	port := freeTCPPort(t)
	userDir := t.TempDir()
	cmd := exec.Command(chromeBin,
		"--headless=new",
		"--no-sandbox",
		"--disable-gpu",
		"--window-size=1280,860",
		"--user-data-dir="+userDir,
		fmt.Sprintf("--remote-debugging-port=%d", port),
		"about:blank",
	)
	cmd.SysProcAttr = &syscall.SysProcAttr{Setpgid: true}
	if err := cmd.Start(); err != nil {
		t.Fatalf("start chromium: %v", err)
	}
	var wsURL string
	deadline := time.Now().Add(8 * time.Second)
	for time.Now().Before(deadline) {
		resp, err := http.Get(fmt.Sprintf("http://127.0.0.1:%d/json/list", port))
		if err == nil {
			var targets []struct {
				Type                 string `json:"type"`
				WebSocketDebuggerURL string `json:"webSocketDebuggerUrl"`
			}
			_ = json.NewDecoder(resp.Body).Decode(&targets)
			resp.Body.Close()
			for _, tg := range targets {
				if tg.Type == "page" && tg.WebSocketDebuggerURL != "" {
					wsURL = tg.WebSocketDebuggerURL
					break
				}
			}
			if wsURL != "" {
				break
			}
		}
		time.Sleep(100 * time.Millisecond)
	}
	if wsURL == "" {
		_ = cmd.Process.Kill()
		_ = cmd.Wait()
		t.Fatalf("chromium CDP did not expose a page target")
	}

	// Minimal RFC 6455 WebSocket handshake on ws://127.0.0.1:<port><path>
	rest := strings.TrimPrefix(wsURL, "ws://")
	host, path, _ := strings.Cut(rest, "/")
	path = "/" + path
	conn, err := net.DialTimeout("tcp", host, 3*time.Second)
	if err != nil {
		_ = cmd.Process.Kill()
		_ = cmd.Wait()
		t.Fatalf("dial CDP ws: %v", err)
	}
	keyRaw := make([]byte, 16)
	_, _ = rand.Read(keyRaw)
	key := base64.StdEncoding.EncodeToString(keyRaw)
	req := fmt.Sprintf("GET %s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n",
		path, host, key)
	if _, err := conn.Write([]byte(req)); err != nil {
		t.Fatalf("CDP handshake write: %v", err)
	}
	rd := bufio.NewReader(conn)
	statusLine, err := rd.ReadString('\n')
	if err != nil || !strings.Contains(statusLine, "101") {
		t.Fatalf("CDP handshake failed: %q err=%v", statusLine, err)
	}
	for {
		line, err := rd.ReadString('\n')
		if err != nil || line == "\r\n" {
			break
		}
	}
	// Verify SHA1 import used (or skip accept check on loopback)
	_ = sha1.Size
	return &cdpSession{t: t, cmd: cmd, conn: conn, rd: rd}
}

func (c *cdpSession) Close() {
	if c.conn != nil {
		_ = c.conn.Close()
	}
	if c.cmd != nil && c.cmd.Process != nil {
		_ = syscall.Kill(-c.cmd.Process.Pid, syscall.SIGKILL)
		_ = c.cmd.Wait()
		time.Sleep(50 * time.Millisecond)
	}
}

func (c *cdpSession) writeFrame(payload []byte) {
	c.t.Helper()
	var hdr []byte
	hdr = append(hdr, 0x81) // FIN + text frame
	n := len(payload)
	switch {
	case n < 126:
		hdr = append(hdr, byte(0x80|n))
	case n < 65536:
		hdr = append(hdr, 0x80|126, byte(n>>8), byte(n))
	default:
		hdr = append(hdr, 0x80|127)
		var b [8]byte
		binary.BigEndian.PutUint64(b[:], uint64(n))
		hdr = append(hdr, b[:]...)
	}
	var mask [4]byte
	_, _ = rand.Read(mask[:])
	hdr = append(hdr, mask[:]...)
	masked := make([]byte, n)
	for i := 0; i < n; i++ {
		masked[i] = payload[i] ^ mask[i%4]
	}
	if _, err := c.conn.Write(append(hdr, masked...)); err != nil {
		c.t.Fatalf("CDP writeFrame: %v", err)
	}
}

func (c *cdpSession) readFrame() []byte {
	c.t.Helper()
	_ = c.conn.SetReadDeadline(time.Now().Add(10 * time.Second))
	for {
		var h [2]byte
		if _, err := io.ReadFull(c.rd, h[:]); err != nil {
			c.t.Fatalf("CDP readFrame hdr: %v", err)
		}
		opcode := h[0] & 0x0f
		masked := (h[1] & 0x80) != 0
		n := uint64(h[1] & 0x7f)
		if n == 126 {
			var b [2]byte
			_, _ = io.ReadFull(c.rd, b[:])
			n = uint64(binary.BigEndian.Uint16(b[:]))
		} else if n == 127 {
			var b [8]byte
			_, _ = io.ReadFull(c.rd, b[:])
			n = binary.BigEndian.Uint64(b[:])
		}
		var mask [4]byte
		if masked {
			_, _ = io.ReadFull(c.rd, mask[:])
		}
		buf := make([]byte, n)
		if _, err := io.ReadFull(c.rd, buf); err != nil {
			c.t.Fatalf("CDP readFrame body: %v", err)
		}
		if masked {
			for i := range buf {
				buf[i] ^= mask[i%4]
			}
		}
		if opcode == 0x8 {
			c.t.Fatalf("CDP websocket closed")
		}
		if opcode == 0x9 || opcode == 0xA {
			continue
		}
		return buf
	}
}

func (c *cdpSession) evalRaw(expr string, awaitPromise bool) string {
	c.t.Helper()
	c.seq++
	id := c.seq
	msg, _ := json.Marshal(map[string]any{
		"id":     id,
		"method": "Runtime.evaluate",
		"params": map[string]any{
			"expression":    expr,
			"returnByValue": true,
			"awaitPromise":  awaitPromise,
		},
	})
	c.writeFrame(msg)
	for {
		raw := c.readFrame()
		var resp struct {
			ID     int `json:"id"`
			Result struct {
				Result struct {
					Value any `json:"value"`
				} `json:"result"`
			} `json:"result"`
		}
		if json.Unmarshal(raw, &resp) == nil && resp.ID == id {
			if resp.Result.Result.Value == nil {
				return ""
			}
			return fmt.Sprint(resp.Result.Result.Value)
		}
	}
}

func (c *cdpSession) Eval(expr string) string      { return c.evalRaw(expr, false) }
func (c *cdpSession) EvalAsync(expr string) string { return c.evalRaw(expr, true) }

func (c *cdpSession) WaitFor(cond string, timeout time.Duration) {
	c.t.Helper()
	deadline := time.Now().Add(timeout)
	for time.Now().Before(deadline) {
		if c.Eval("Boolean(" + cond + ")") == "true" {
			return
		}
		time.Sleep(100 * time.Millisecond)
	}
	c.t.Fatalf("CDP WaitFor timed out: %s", cond)
}

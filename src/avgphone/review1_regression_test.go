// SPDX-License-Identifier: GPL-2.0-only
package main

import (
	"bufio"
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/http/cookiejar"
	"net/http/httptest"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"testing"
	"time"

	"vdrsystem.local/avgphone/auth"
	"vdrsystem.local/avgphone/media"
	"vdrsystem.local/avgphone/nas"
	"vdrsystem.local/avgphone/server"
	"vdrsystem.local/avgphone/svdrp"
)

// fakeSVDRPTestServer is a lightweight SVDRP stub for deterministic protocol tests.
type fakeSVDRPTestServer struct {
	ln       net.Listener
	mu       sync.Mutex
	handler  func(cmd string) string
	commands []string
	wg       sync.WaitGroup
}

func startFakeSVDRPTestServer(t *testing.T, handler func(cmd string) string) *fakeSVDRPTestServer {
	t.Helper()
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	f := &fakeSVDRPTestServer{ln: ln, handler: handler}
	f.wg.Add(1)
	go func() {
		defer f.wg.Done()
		for {
			c, err := ln.Accept()
			if err != nil {
				return
			}
			f.wg.Add(1)
			go func(conn net.Conn) {
				defer f.wg.Done()
				defer conn.Close()
				_, _ = conn.Write([]byte("220 fake SVDRP VideoDiskRecorder 2.8.4; Sat Dec 26 22:00:00 2026; UTF-8\r\n"))
				rd := bufio.NewReader(conn)
				for {
					line, err := rd.ReadString('\n')
					if err != nil {
						return
					}
					cmd := strings.TrimSpace(line)
					f.mu.Lock()
					f.commands = append(f.commands, cmd)
					h := f.handler
					f.mu.Unlock()
					if strings.EqualFold(cmd, "QUIT") {
						_, _ = conn.Write([]byte("221 closing\r\n"))
						return
					}
					_, _ = conn.Write([]byte(h(cmd)))
				}
			}(c)
		}
	}()
	t.Cleanup(func() {
		_ = ln.Close()
		f.wg.Wait()
	})
	return f
}

func (f *fakeSVDRPTestServer) Commands() []string {
	f.mu.Lock()
	defer f.mu.Unlock()
	cp := make([]string, len(f.commands))
	copy(cp, f.commands)
	return cp
}

func newTestAppWithFakeSVDRP(t *testing.T, handler func(cmd string) string) (*httptest.Server, *http.Client, *fakeSVDRPTestServer, *svdrp.Client) {
	t.Helper()
	fake := startFakeSVDRPTestServer(t, handler)
	cl := svdrp.New(svdrp.Config{
		Addr:           fake.ln.Addr().String(),
		DialTimeout:    time.Second,
		CommandTimeout: 3 * time.Second,
		CacheTTL:       50 * time.Millisecond,
	})
	t.Cleanup(cl.Close)
	authMgr, err := auth.NewManager(t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	mediaMgr := media.NewManager(media.Config{WorkDir: t.TempDir()})
	t.Cleanup(mediaMgr.Close)
	srv := server.New(server.Config{
		AllowAnyHost: true,
		SVDRP:        cl,
		Auth:         authMgr,
		Media:        mediaMgr,
	})
	hs := httptest.NewServer(srv)
	t.Cleanup(hs.Close)
	jar, _ := cookiejar.New(nil)
	hc := &http.Client{Jar: jar, Timeout: 5 * time.Second}
	code, body := doReqJSON(t, hc, hs.URL, "POST", "/api/pair", map[string]string{"secret": authMgr.PIN()})
	if code != 200 {
		t.Fatalf("pair failed: %d %s", code, body)
	}
	return hs, hc, fake, cl
}

func doReqJSON(t *testing.T, hc *http.Client, baseURL, method, path string, payload any) (int, string) {
	t.Helper()
	var body io.Reader
	if payload != nil {
		b, _ := json.Marshal(payload)
		body = bytes.NewReader(b)
	}
	req, err := http.NewRequest(method, baseURL+path, body)
	if err != nil {
		t.Fatal(err)
	}
	req.Header.Set("X-ReelBox", "1")
	req.Header.Set("Origin", baseURL)
	if payload != nil {
		req.Header.Set("Content-Type", "application/json")
	}
	resp, err := hc.Do(req)
	if err != nil {
		t.Fatal(err)
	}
	defer resp.Body.Close()
	raw, _ := io.ReadAll(resp.Body)
	return resp.StatusCode, string(raw)
}

// --- Befund 1: Same-day same-title timer mismatch & running recording confirmation ---
func TestBefund1_TimerIdentityAndRunningRecordingConfirm(t *testing.T) {
	t.Parallel()
	var mu sync.Mutex
	timers := map[int]string{
		1: "1:C-1-1019-11100:2026-12-27:1200:1215:50:99:Tagesschau:",
		2: "1:C-1-1019-11100:2026-12-27:2000:2015:50:99:Tagesschau:",
		3: "9:C-1-1079-11110:2026-12-27:1955:2030:50:99:Heute:", // flag 9 = Active(1)|Recording(8)
	}
	hs, hc, _, _ := newTestAppWithFakeSVDRP(t, func(cmd string) string {
		mu.Lock()
		defer mu.Unlock()
		if strings.HasPrefix(cmd, "PLUG avgweb DELT ") {
			var req struct {
				ID             int    `json:"id"`
				Check          string `json:"check"`
				ForceRecording bool   `json:"forceRecording"`
			}
			_ = json.Unmarshal([]byte(strings.TrimPrefix(cmd, "PLUG avgweb DELT ")), &req)
			cur, ok := timers[req.ID]
			if !ok {
				return `550 {"ok":false,"code":"not_found","error":"Timer nicht gefunden"}` + "\r\n"
			}
			if cur != req.Check {
				return `550 {"ok":false,"code":"mismatch","error":"Timer stimmt nicht mehr überein"}` + "\r\n"
			}
			if strings.HasPrefix(cur, "9:") && !req.ForceRecording {
				return `550 {"ok":false,"code":"timer_recording","requiresConfirm":true,"error":"Laufende Aufnahme"}` + "\r\n"
			}
			delete(timers, req.ID)
			return fmt.Sprintf(`900 {"ok":true,"id":%d}`+"\r\n", req.ID)
		}
		return "250 OK\r\n"
	})

	// 1a. Sending only an ID without check line MUST be rejected (400)!
	code, body := doReqJSON(t, hc, hs.URL, "DELETE", "/api/timers", map[string]any{"id": 1})
	if code == 200 {
		t.Fatalf("DELETE without check line MUST fail, got 200 (%s)", body)
	}

	// 1b. Sending ID 1 with mismatched check line (20:00 instead of 12:00) MUST NOT delete timer 1!
	code, body = doReqJSON(t, hc, hs.URL, "DELETE", "/api/timers", map[string]any{
		"id":    1,
		"check": timers[2],
	})
	mu.Lock()
	_, t1StillThere := timers[1]
	mu.Unlock()
	if code != http.StatusConflict || !t1StillThere {
		t.Fatalf("Timer 1 (12:00) was wrongly deleted when check pointed to 20:00! code=%d body=%s", code, body)
	}

	// 1c. Deleting a currently RECORDING timer (ID 3, flags=9) without confirmRecording MUST return 409 requiresConfirm!
	code, body = doReqJSON(t, hc, hs.URL, "DELETE", "/api/timers", map[string]any{
		"id":    3,
		"check": timers[3],
	})
	if code != http.StatusConflict || !strings.Contains(body, `"requiresConfirm":true`) {
		t.Fatalf("deleting active recording timer without confirm MUST return 409 requiresConfirm, got %d %s", code, body)
	}
	mu.Lock()
	_, t3StillThere := timers[3]
	mu.Unlock()
	if !t3StillThere {
		t.Fatalf("Recording timer 3 was deleted without confirmation!")
	}

	// 1d. With confirmRecording: true, deletion succeeds.
	code, body = doReqJSON(t, hc, hs.URL, "DELETE", "/api/timers", map[string]any{
		"id":               3,
		"check":            timers[3],
		"confirmRecording": true,
	})
	if code != 200 {
		t.Fatalf("confirmed deletion of recording timer failed: %d %s", code, body)
	}
}

// --- Befund 2: Stale recording/timer IDs after VDR restart MUST be rejected ---
func TestBefund2_StaleIDAfterVDRRestartRejected(t *testing.T) {
	t.Parallel()
	lab := startVDRLab(t, labOpts{startVDR: true, withRecording: true})
	_, sampleTS := ensureLabAssets(t)

	// Add a second recording ("Beta") so we have two recordings in VDR.
	rec2Dir := filepath.Join(lab.videoDir, "Beta", "2026-12-26.21.30.1-0.rec")
	if err := os.MkdirAll(rec2Dir, 0755); err != nil {
		t.Fatal(err)
	}
	_ = os.WriteFile(filepath.Join(rec2Dir, "00001.ts"), sampleTS, 0644)
	_ = os.WriteFile(filepath.Join(rec2Dir, "info"), []byte("C C-1-1019-11100 Das Erste HD\nT Beta\nF 25\nX 5 0B deu HD\n"), 0644)
	gen := exec.Command(filepath.Join(lab.binDir, "usr/bin/vdr"), "--genindex="+rec2Dir)
	gen.Env = append(os.Environ(), "LD_LIBRARY_PATH="+filepath.Join(lab.binDir, "lib/x86_64-linux-gnu"))
	if out, err := gen.CombinedOutput(); err != nil {
		t.Fatalf("genindex beta: %v: %s", err, out)
	}
	lab.rawSVDRP("UPDR")
	time.Sleep(300 * time.Millisecond)

	// Also add two timers: TimerA and TimerB
	tomorrow := svdrp.GermanNow().Add(24 * time.Hour).Format("2006-01-02")
	lab.rawSVDRP(fmt.Sprintf("NEWT 1:C-1-1019-11100:%s:2015:2100:50:99:TimerA:", tomorrow))
	lab.rawSVDRP(fmt.Sprintf("NEWT 1:C-1-1079-11110:%s:2100:2200:50:99:TimerB:", tomorrow))

	// Find which recording ID is Testsendung (ID 1) and remove it directly in VDR, then restart VDR so Beta gets ID 1!
	lstrBefore := lab.rawSVDRP("LSTR")
	var testID int
	for _, line := range lstrBefore {
		if strings.Contains(line, "Testsendung") {
			fields := strings.Fields(line[4:])
			testID, _ = strconv.Atoi(fields[0])
		}
	}
	if testID <= 0 {
		t.Fatalf("Testsendung not found in LSTR: %v", lstrBefore)
	}
	lab.rawSVDRP(fmt.Sprintf("DELR %d", testID))
	// Remove VDR's .del trash directory so on restart Beta receives the old ID 1 directly.
	_ = os.RemoveAll(filepath.Join(lab.videoDir, "Testsendung"))
	lab.rawSVDRP("DELT 1")
	// Let VDR's main loop flush timers.conf to disk before restarting VDR.
	time.Sleep(1200 * time.Millisecond)

	// Clean VDR restart -> VDR reassigns ID 1 to Beta and ID 1 to TimerB!
	if lab.vdrCmd != nil && lab.vdrCmd.Process != nil {
		_ = lab.vdrCmd.Process.Signal(syscall.SIGTERM)
		_ = lab.vdrCmd.Wait()
		lab.vdrCmd = nil
	}
	lab.startVDRProcess()
	lab.svdrpClient.Invalidate()

	// Sanity check: Beta is now ID 1 and TimerB is now ID 1 in VDR!
	if lstrNow := strings.Join(lab.rawSVDRP("LSTR"), "\n"); !strings.Contains(lstrNow, "1 ") || !strings.Contains(lstrNow, "Beta") {
		t.Fatalf("precondition failed: expected Beta as ID 1 after restart, got %s", lstrNow)
	}
	if lsttNow := strings.Join(lab.rawSVDRP("LSTT ID"), "\n"); !strings.Contains(lsttNow, "1 ") || !strings.Contains(lsttNow, "TimerB") {
		t.Fatalf("precondition failed: expected TimerB as ID 1 after restart, got %s", lsttNow)
	}

	// Stale client tries to delete old recording fileName (Testsendung) and old timer ID 1 (TimerA check line).
	oldRecFile := filepath.Join(lab.videoDir, "Testsendung", "2026-12-26.20.15.1-0.rec")
	code, body := lab.doJSON(lab.pairedClient, "DELETE", "/api/recordings", map[string]any{
		"fileName": oldRecFile,
	})
	if code == 200 {
		t.Fatalf("stale recording DELETE after VDR restart MUST fail, got 200 (%s)", body)
	}
	lstrAfter := strings.Join(lab.rawSVDRP("LSTR"), "\n")
	if !strings.Contains(lstrAfter, "Beta") {
		t.Fatalf("Beta recording was WRONGLY DELETED after VDR restart! LSTR: %s", lstrAfter)
	}

	code, body = lab.doJSON(lab.pairedClient, "DELETE", "/api/timers", map[string]any{
		"id":    1,
		"check": fmt.Sprintf("1:C-1-1019-11100:%s:2015:2100:50:99:TimerA:", tomorrow),
	})
	if code == 200 {
		t.Fatalf("stale timer DELETE after VDR restart MUST fail, got 200 (%s)", body)
	}
	lsttAfter := strings.Join(lab.rawSVDRP("LSTT ID"), "\n")
	if !strings.Contains(lsttAfter, "TimerB") {
		t.Fatalf("TimerB was WRONGLY DELETED after VDR restart! LSTT: %s", lsttAfter)
	}
}

// --- Befund 3: Existing edited version (%...) requires confirmation before cut ---
func TestBefund3_CutExistingEditedVersionRequiresConfirm(t *testing.T) {
	t.Parallel()
	lab := startVDRLab(t, labOpts{startVDR: true, withRecording: true})
	_, sampleTS := ensureLabAssets(t)

	recDir := filepath.Join(lab.videoDir, "Testsendung", "2026-12-26.20.15.1-0.rec")
	_ = os.WriteFile(filepath.Join(recDir, "marks"), []byte("0:00:00.01 Anfang\n0:00:04.01 Ende\n"), 0644)

	// Pre-existing edited version with sentinel file that MUST NOT be overwritten without confirmation.
	editedDir := filepath.Join(lab.videoDir, "%Testsendung", "2026-12-26.20.15.1-0.rec")
	if err := os.MkdirAll(editedDir, 0755); err != nil {
		t.Fatal(err)
	}
	_ = os.WriteFile(filepath.Join(editedDir, "00001.ts"), sampleTS, 0644)
	_ = os.WriteFile(filepath.Join(editedDir, "info"), []byte("C C-1-1079-11110 ZDF HD\nT Testsendung\nF 25\n"), 0644)
	sentinel := filepath.Join(editedDir, "sentinel.txt")
	_ = os.WriteFile(sentinel, []byte("alte-schnittfassung"), 0644)
	lab.rawSVDRP("UPDR")
	time.Sleep(250 * time.Millisecond)

	// Attempt cut WITHOUT confirmOverwrite -> MUST return 409 requiresConfirm and keep sentinel intact!
	code, body := lab.doJSON(lab.pairedClient, "POST", "/api/recordings/cut", map[string]any{
		"fileName": recDir,
	})
	if code != http.StatusConflict || !strings.Contains(body, `"requiresConfirm":true`) {
		t.Fatalf("cut over existing edited version MUST return 409 requiresConfirm, got %d %s", code, body)
	}
	time.Sleep(400 * time.Millisecond)
	if _, err := os.Stat(sentinel); err != nil {
		t.Fatalf("existing edited version sentinel was overwritten without confirmation: %v", err)
	}

	// With confirmOverwrite: true AND exact editedFileName -> cut starts cleanly (202 Accepted).
	code, body = lab.doJSON(lab.pairedClient, "POST", "/api/recordings/cut", map[string]any{
		"fileName":         recDir,
		"confirmOverwrite": true,
		"editedFileName":   editedDir,
	})
	if code != http.StatusAccepted {
		t.Fatalf("confirmed cut failed: %d %s", code, body)
	}
}

// --- Befund 4: Fixed German local time independent of TZ (winter, summer, both DST days) ---
func TestBefund4_GermanLocalTimeWinterSummerAndDST(t *testing.T) {
	t.Parallel()
	// Run in child process with POSIX TZ exactly as set in avgphone-run (and also UTC / America/New_York)
	// so Go's time.Local initialization cannot hide behind the host's /etc/localtime.
	if os.Getenv("BEFUND4_CHILD") == "1" {
		var gotNewt []string
		var mu sync.Mutex
		hs, hc, _, _ := newTestAppWithFakeSVDRP(t, func(cmd string) string {
			if strings.HasPrefix(cmd, "PLUG avgweb NEWT ") {
				var req struct {
					Spec string `json:"spec"`
				}
				_ = json.Unmarshal([]byte(strings.TrimPrefix(cmd, "PLUG avgweb NEWT ")), &req)
				mu.Lock()
				gotNewt = append(gotNewt, req.Spec)
				mu.Unlock()
				return fmt.Sprintf(`900 {"id":1,"check":%q}`+"\r\n", req.Spec)
			}
			return "250 OK\r\n"
		})

		cases := []struct {
			name      string
			startUTC  string
			endUTC    string
			wantDay   string
			wantStart string
			wantStop  string
		}{
			{"Winter CET", "2026-01-15T19:15:00Z", "2026-01-15T20:45:00Z", "2026-01-15", "2015", "2145"},
			{"Sommer CEST", "2026-07-15T18:15:00Z", "2026-07-15T19:45:00Z", "2026-07-15", "2015", "2145"},
			{"Fruehlingsumstellung", "2026-03-29T00:30:00Z", "2026-03-29T01:30:00Z", "2026-03-29", "0130", "0330"},
			{"Herbstumstellung vor", "2026-10-25T00:15:00Z", "2026-10-25T00:45:00Z", "2026-10-25", "0215", "0245"},
			{"Herbstumstellung nach", "2026-10-25T01:30:00Z", "2026-10-25T02:30:00Z", "2026-10-25", "0230", "0330"},
		}
		for i, tc := range cases {
			st, _ := time.Parse(time.RFC3339, tc.startUTC)
			en, _ := time.Parse(time.RFC3339, tc.endUTC)
			code, body := doReqJSON(t, hc, hs.URL, "POST", "/api/timers", map[string]any{
				"channelId": "C-1-1019-11100",
				"title":     tc.name,
				"startUnix": st.Unix(),
				"endUnix":   en.Unix(),
			})
			if code != 201 {
				t.Fatalf("%s: POST /api/timers failed: %d %s", tc.name, code, body)
			}
			mu.Lock()
			spec := gotNewt[i]
			mu.Unlock()
			wantFrag := fmt.Sprintf(":%s:%s:%s:", tc.wantDay, tc.wantStart, tc.wantStop)
			if !strings.Contains(spec, wantFrag) {
				t.Fatalf("%s (TZ=%s): got NEWT %q, want fragment %q", tc.name, os.Getenv("TZ"), spec, wantFrag)
			}
		}
		return
	}

	for _, tz := range []string{"CET-1CEST,M3.5.0/2,M10.5.0/3", "UTC", "America/New_York"} {
		tz := tz
		t.Run("TZ="+tz, func(t *testing.T) {
			cmd := exec.Command(os.Args[0], "-test.run=^TestBefund4_GermanLocalTimeWinterSummerAndDST$")
			cmd.Env = append(os.Environ(), "BEFUND4_CHILD=1", "TZ="+tz)
			if out, err := cmd.CombinedOutput(); err != nil {
				t.Fatalf("child TZ=%s failed: %v\n%s", tz, err, out)
			}
		})
	}
}

// --- Befund 5: NAS unmount failure honesty, soft mount, outage monitor & fallback to internal disk ---
type outageNASBackend struct {
	mu           sync.Mutex
	unmountErr   error
	healthErr    error
	healthDelay  time.Duration
	forceUnmCnt  atomic.Int32
}

func (b *outageNASBackend) Check(t nas.Target, password string) (int64, error) {
	return 100 << 30, nil
}
func (b *outageNASBackend) Activate(t nas.Target, password string, mountDir string) (int64, error) {
	return 100 << 30, os.MkdirAll(mountDir, 0755)
}
func (b *outageNASBackend) Unmount(mountDir string) error {
	b.mu.Lock()
	err := b.unmountErr
	b.mu.Unlock()
	return err
}
func (b *outageNASBackend) ForceUnmount(mountDir string) error {
	b.forceUnmCnt.Add(1)
	return nil
}
func (b *outageNASBackend) HealthCheck(mountDir string) (int64, error) {
	b.mu.Lock()
	delay := b.healthDelay
	err := b.healthErr
	b.mu.Unlock()
	if delay > 0 {
		time.Sleep(delay)
	}
	if err != nil {
		return 0, err
	}
	return 100 << 30, nil
}

func TestBefund5_NASUnmountFailureMustNotReportLocalAndNoHardNFS(t *testing.T) {
	t.Parallel()
	dir := t.TempDir()
	sock := filepath.Join(dir, "nas.sock")
	backend := &outageNASBackend{unmountErr: errors.New("device is busy")}

	var fbCount atomic.Int32
	helper, err := nas.NewHelper(nas.HelperConfig{
		SocketPath:     sock,
		PlanDir:        filepath.Join(dir, "plan"),
		SecretPath:     filepath.Join(dir, ".avg-smb"),
		MountDir:       filepath.Join(dir, "mnt"),
		OpTimeout:      500 * time.Millisecond,
		HealthInterval: 80 * time.Millisecond,
		HealthTimeout:  120 * time.Millisecond,
		OnFallback:     func(string) { fbCount.Add(1) },
		Backend:        backend,
	})
	if err != nil {
		t.Fatal(err)
	}
	if err := helper.Start(); err != nil {
		t.Fatal(err)
	}
	defer helper.Close()

	cl := nas.NewClient(sock, false, nil)
	if _, code, err := cl.Handle(nas.Request{
		Action: "check", Protocol: "nfs", Address: "192.168.1.10", Share: "/export/rec",
	}); err != nil || code != 200 {
		t.Fatalf("check failed: %d %v", code, err)
	}
	if _, code, err := cl.Handle(nas.Request{
		Action: "activate", Protocol: "nfs", Address: "192.168.1.10", Share: "/export/rec",
	}); err != nil || code != 200 {
		t.Fatalf("activate failed: %d %v", code, err)
	}

	// 5a. Switch to local while Unmount fails -> MUST NOT return success or claim mode=="local"!
	st, code, err := cl.Handle(nas.Request{Action: "local"})
	if err == nil || code == 200 || st.Mode == "local" {
		t.Fatalf("local switch MUST fail when unmount fails, got code=%d err=%v status=%+v", code, err, st)
	}

	// 5b. Simulate hanging NAS outage -> health monitor must time out boundedly, detach, and activate fallback!
	backend.mu.Lock()
	backend.healthDelay = 2 * time.Second // far longer than HealthTimeout=120ms
	backend.mu.Unlock()

	deadline := time.Now().Add(2 * time.Second)
	for time.Now().Before(deadline) {
		if cl.Status().FallbackActive {
			break
		}
		time.Sleep(40 * time.Millisecond)
	}
	st = cl.Status()
	if !st.FallbackActive || st.Phase != "fallback" || backend.forceUnmCnt.Load() < 1 || fbCount.Load() < 1 {
		t.Fatalf("expected automatic NAS outage fallback, got status=%+v forceUnm=%d fb=%d", st, backend.forceUnmCnt.Load(), fbCount.Load())
	}

	// 5c. During NAS fallback, new timers targeting NAS folder must be redirected to internal disk!
	var gotNewt string
	fake := startFakeSVDRPTestServer(t, func(cmd string) string {
		if strings.HasPrefix(cmd, "PLUG avgweb NEWT ") {
			var req struct {
				Spec string `json:"spec"`
			}
			_ = json.Unmarshal([]byte(strings.TrimPrefix(cmd, "PLUG avgweb NEWT ")), &req)
			gotNewt = req.Spec
			return fmt.Sprintf(`900 {"id":1,"check":%q}`+"\r\n", req.Spec)
		}
		return "250 OK\r\n"
	})
	svCl := svdrp.New(svdrp.Config{Addr: fake.ln.Addr().String()})
	defer svCl.Close()
	authMgr, _ := auth.NewManager(t.TempDir())
	srv := server.New(server.Config{
		AllowAnyHost: true,
		SVDRP:        svCl,
		Auth:         authMgr,
		Media:        media.NewManager(media.Config{WorkDir: t.TempDir()}),
		NAS:          cl,
	})
	hs := httptest.NewServer(srv)
	defer hs.Close()
	jar, _ := cookiejar.New(nil)
	hc := &http.Client{Jar: jar, Timeout: 5 * time.Second}
	doReqJSON(t, hc, hs.URL, "POST", "/api/pair", map[string]string{"secret": authMgr.PIN()})
	code, body := doReqJSON(t, hc, hs.URL, "POST", "/api/timers", map[string]any{
		"channelId": "C-1-1019-11100",
		"day":       "2026-12-28",
		"start":     "2015",
		"stop":      "2145",
		"folder":    "NAS",
		"title":     "Krimi",
	})
	if code != 201 || strings.Contains(gotNewt, "NAS~") || !strings.Contains(body, "interne") {
		t.Fatalf("timer during NAS fallback must land on internal disk, got code=%d newt=%q body=%s", code, gotNewt, body)
	}

	// 5d. Verify helper.go does not mount active NFS with "hard".
	rawHelper, err := os.ReadFile(filepath.Join("nas", "helper.go"))
	if err != nil {
		t.Fatal(err)
	}
	if strings.Contains(string(rawHelper), `",hard,`) {
		t.Fatalf("nas/helper.go still uses blocking NFS 'hard' mount option")
	}
}

// --- Befund 6: Recording playback does not drop segments for a slow viewer ---
func TestBefund6_RecordingPlaybackNoSegmentLossForSlowViewer(t *testing.T) {
	t.Parallel()
	ffmpeg, err := exec.LookPath("ffmpeg")
	if err != nil {
		t.Skip("ffmpeg not installed")
	}
	// Generate a 10-second H.264+AAC MPEG-TS sample (~10 segments) served at full burst speed!
	tsCmd := exec.Command(ffmpeg,
		"-hide_banner", "-v", "error",
		"-f", "lavfi", "-i", "testsrc=duration=10:size=320x180:rate=25",
		"-f", "lavfi", "-i", "sine=frequency=440:duration=10",
		"-c:v", "libx264", "-preset", "ultrafast", "-g", "25",
		"-c:a", "aac", "-ar", "48000", "-ac", "2",
		"-f", "mpegts", "pipe:1",
	)
	tsBytes, err := tsCmd.Output()
	if err != nil || len(tsBytes) < 10000 {
		t.Fatalf("failed to generate 10s TS: %v (len=%d)", err, len(tsBytes))
	}

	sd := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "video/mp2t")
		_, _ = w.Write(tsBytes)
	}))
	defer sd.Close()

	workDir := t.TempDir()
	mgr := media.NewManager(media.Config{
		StreamdevAddr: strings.TrimPrefix(sd.URL, "http://"),
		WorkDir:       workDir,
		FFmpegPath:    ffmpeg,
		MaxViewers:    6,
		IdleTimeout:   15 * time.Second,
	})
	defer mgr.Close()

	sess, err := mgr.StartRecording(1, 0, false, "")
	if err != nil {
		t.Fatalf("StartRecording failed: %v", err)
	}
	defer mgr.Stop(sess.ID)

	// Simulate a slow browser that takes 2.5 seconds before even starting to fetch segments!
	time.Sleep(2500 * time.Millisecond)

	recM3U := httptest.NewRecorder()
	mgr.ServeAsset(recM3U, httptest.NewRequest("GET", sess.Playlist, nil), sess.ID, "stream.m3u8")
	if recM3U.Code != http.StatusOK || !strings.Contains(recM3U.Body.String(), "part0.m4s") {
		t.Fatalf("part0.m4s was lost before slow viewer started! status=%d body=%s", recM3U.Code, recM3U.Body.String())
	}

	// Fetch init.mp4 and then every segment slowly until ENDLIST.
	recInit := httptest.NewRecorder()
	mgr.ServeAsset(recInit, httptest.NewRequest("GET", "/init.mp4", nil), sess.ID, "init.mp4")
	if recInit.Code != http.StatusOK || recInit.Body.Len() < 100 {
		t.Fatalf("init.mp4 lost: %d len=%d", recInit.Code, recInit.Body.Len())
	}

	seen := map[string]bool{}
	endlist := false
	deadline := time.Now().Add(15 * time.Second)
	for !endlist && time.Now().Before(deadline) {
		recM3U = httptest.NewRecorder()
		mgr.ServeAsset(recM3U, httptest.NewRequest("GET", sess.Playlist, nil), sess.ID, "stream.m3u8")
		if recM3U.Code != http.StatusOK {
			t.Fatalf("playlist disappeared mid-playback: %d", recM3U.Code)
		}
		text := recM3U.Body.String()
		for _, line := range strings.Split(text, "\n") {
			seg := strings.TrimSpace(line)
			if !strings.HasSuffix(seg, ".m4s") || seen[seg] {
				continue
			}
			recSeg := httptest.NewRecorder()
			mgr.ServeAsset(recSeg, httptest.NewRequest("GET", "/"+seg, nil), sess.ID, seg)
			if recSeg.Code != http.StatusOK || recSeg.Body.Len() < 100 {
				t.Fatalf("segment %s lost during slow playback: status=%d len=%d", seg, recSeg.Code, recSeg.Body.Len())
			}
			seen[seg] = true
			time.Sleep(180 * time.Millisecond)
		}
		if strings.Contains(text, "#EXT-X-ENDLIST") {
			endlist = true
		} else {
			time.Sleep(150 * time.Millisecond)
		}
	}
	if !endlist || len(seen) < 4 {
		t.Fatalf("recording playback did not complete cleanly: endlist=%v segments=%d", endlist, len(seen))
	}

	// Seek to an arbitrary offset (pos=time.4) and verify clean restart & cleanup on Stop.
	sought, err := mgr.SeekRecording(sess.ID, 4)
	if err != nil || sought.StartPos != 4 {
		t.Fatalf("SeekRecording failed: %v %+v", err, sought)
	}
	recSeekM3U := httptest.NewRecorder()
	mgr.ServeAsset(recSeekM3U, httptest.NewRequest("GET", sought.Playlist, nil), sought.ID, "stream.m3u8")
	if recSeekM3U.Code != http.StatusOK || !strings.Contains(recSeekM3U.Body.String(), "#EXTM3U") {
		t.Fatalf("seek playlist failed: %d %s", recSeekM3U.Code, recSeekM3U.Body.String())
	}
	mgr.Stop(sought.ID)
	if mgr.ActiveCount() != 0 {
		t.Fatalf("expected 0 active sessions after Stop, got %d", mgr.ActiveCount())
	}
	// Verify all temp HLS directories were cleaned up!
	left, _ := os.ReadDir(workDir)
	if len(left) != 0 {
		t.Fatalf("temp HLS dirs leaked after Stop: %d", len(left))
	}
}

// --- Befund 7: Zero LSTR <id> / LSTR <id> PATH calls (fdopen leak) via PLUG avgweb LREC & VDR patch ---
func TestBefund7_NoLSTRDetailLeakAndPatchValid(t *testing.T) {
	t.Parallel()
	recDir := "/run/vdr/video/Doku/Nordsee_Spezial/2026-12-26.20.15.1-0.rec"
	fake := startFakeSVDRPTestServer(t, func(cmd string) string {
		if cmd == "PLUG avgweb LREC" {
			return fmt.Sprintf(`900 {"fileName":%q,"id":1,"rawTitle":"Doku~Nordsee Spezial","title":"Nordsee Spezial","folder":"Doku","channelId":"C-1-1079-11150","channelName":"3sat HD","start":1766776500,"durationSeconds":120,"fps":25,"isNew":true,"hasVideo":true,"inUse":0,"resumeFrame":250,"resumeSeconds":10,"marks":[{"frame":125,"seconds":5,"comment":"Start"}],"editedExists":false}`+"\r\n", recDir)
		}
		return "250 OK\r\n"
	})
	cl := svdrp.New(svdrp.Config{Addr: fake.ln.Addr().String(), CacheTTL: 10 * time.Millisecond})
	defer cl.Close()
	authMgr, _ := auth.NewManager(t.TempDir())
	srv := server.New(server.Config{
		AllowAnyHost: true,
		SVDRP:        cl,
		Auth:         authMgr,
		Media:        media.NewManager(media.Config{WorkDir: t.TempDir()}),
	})
	hs := httptest.NewServer(srv)
	defer hs.Close()

	for i := 0; i < 2; i++ {
		cl.Invalidate()
		code, body := doReqJSON(t, &http.Client{Timeout: 3 * time.Second}, hs.URL, "GET", "/api/recordings", nil)
		if code != 200 || !strings.Contains(body, "Nordsee Spezial") || !strings.Contains(body, `"resumeSeconds":10`) || !strings.Contains(body, "3sat HD") {
			t.Fatalf("GET /api/recordings failed or missing plugin metadata: %d %s", code, body)
		}
	}

	detailRe := regexp.MustCompile(`^LSTR\b`)
	for _, cmd := range fake.Commands() {
		if detailRe.MatchString(cmd) {
			t.Fatalf("SVDRP LSTR command sent instead of PLUG avgweb LREC: %q", cmd)
		}
	}

	// Verify VDR patch exists under ../patches/ and applies cleanly (--dry-run) to vdr284/svdrp.c!
	patchPath := filepath.Join("..", "patches", "03-svdrp-lstr-fdopen-leak.patch")
	patchRaw, err := os.ReadFile(patchPath)
	if err != nil {
		t.Fatalf("VDR patch missing at %s: %v", patchPath, err)
	}
	root, err := findProjectRoot()
	if err == nil {
		vdrSrc := filepath.Join(root, "work/bewertung/vdr284")
		if _, serr := os.Stat(filepath.Join(vdrSrc, "svdrp.c")); serr == nil {
			pcmd := exec.Command("patch", "--dry-run", "-p1", "-d", vdrSrc)
			pcmd.Stdin = bytes.NewReader(patchRaw)
			if out, perr := pcmd.CombinedOutput(); perr != nil {
				t.Fatalf("VDR patch dry-run failed: %v\n%s", perr, out)
			}
		}
	}
}

// --- Befund 8: Chunked EPG, NOW/NEXT only, and HITK <= 100ms under 1/10 CPU with 3 clients x 200 ch x 7 days ---
func TestBefund8_EPGNowNextAndKeyLatencyUnderLoad(t *testing.T) {
	// Not parallel: real-time 1/10-CPU latency measurement must not contend with
	// 14 other VDR/FFmpeg test processes on the same core.
	// 8a. Verify mode=nownext NEVER sends monolithic bare "LSTE".
	hs, hc, fake, _ := newTestAppWithFakeSVDRP(t, func(cmd string) string {
		switch {
		case cmd == "LSTC :ids :groups":
			return "250-0 :TV\r\n" +
				"250-1 C-1-1019-11100 Das Erste HD;ARD:330000:C0M256:C:6900:5101=27:5102=deu@3:5104:0:11100:1:1019:0\r\n" +
				"250 2 C-1-1079-11110 ZDF HD;ZDFvision:450000:C0M256:C:6900:6110=27:6120=deu@3:6130:0:11110:1:1079:0\r\n"
		case strings.HasPrefix(cmd, "PLUG avgweb EPG "):
			var req struct {
				ChannelID string `json:"channelId"`
				Mode      string `json:"mode"`
			}
			_ = json.Unmarshal([]byte(strings.TrimPrefix(cmd, "PLUG avgweb EPG ")), &req)
			now := time.Now().Unix()
			return fmt.Sprintf(
				`900-{"eventId":1,"channelId":%q,"slot":"now","start":%d,"duration":3600,"end":%d,"title":"JetztSendung"}`+"\r\n"+
					`900 {"eventId":2,"channelId":%q,"slot":"next","start":%d,"duration":3600,"end":%d,"title":"DanachSendung"}`+"\r\n",
				req.ChannelID, now-300, now+3300, req.ChannelID, now+3300, now+6900)
		default:
			return "250 OK\r\n"
		}
	})

	code, body := doReqJSON(t, hc, hs.URL, "GET", "/api/epg?mode=nownext", nil)
	if code != 200 || !strings.Contains(body, "JetztSendung") {
		t.Fatalf("GET /api/epg?mode=nownext failed: %d %s", code, body)
	}
	for _, cmd := range fake.Commands() {
		if cmd == "LSTE" {
			t.Fatalf("mode=nownext MUST NOT call monolithic bare LSTE")
		}
	}

	// 8b. Real VDR 2.8.4 with 200 channels x 7 days EPG, 3 concurrent EPG clients,
	// measured with VDR CPU throttled to 1/10 of a single core: HITK must stay <= 100 ms!
	binDir, _ := ensureLabAssets(t)
	dir := t.TempDir()
	cfgDir := filepath.Join(dir, "cfg")
	videoDir := filepath.Join(dir, "video")
	cacheDir := filepath.Join(dir, "cache")
	mockDir := filepath.Join(dir, "mock")
	for _, p := range []string{filepath.Join(cfgDir, "plugins/streamdev-server"), videoDir, cacheDir, mockDir} {
		_ = os.MkdirAll(p, 0755)
	}
	if raw, err := os.ReadFile(filepath.Join(binDir, "etc/vdr/sources.conf")); err == nil {
		_ = os.WriteFile(filepath.Join(cfgDir, "sources.conf"), raw, 0644)
	}
	_ = os.WriteFile(filepath.Join(cfgDir, "svdrphosts.conf"), []byte("127.0.0.1\n"), 0644)

	// Build 200 channels and 7 days of EPG (168 1-hour events per channel = 33,600 events!)
	var chBuf, epgBuf strings.Builder
	chBuf.WriteString(":TV\n")
	baseNow := (time.Now().Unix() / 3600) * 3600
	for ch := 1; ch <= 200; ch++ {
		sid := 11000 + ch
		tid := 1000 + (ch / 20)
		chID := fmt.Sprintf("C-1-%d-%d", tid, sid)
		fmt.Fprintf(&chBuf, "Sender %03d HD;Lab:330000:C0M256:C:6900:5101=27:5102=deu@3:5104:0:%d:1:%d:0\n", ch, sid, tid)
		fmt.Fprintf(&epgBuf, "C %s Sender %03d HD\n", chID, ch)
		for h := 0; h < 7*24; h++ {
			st := baseNow - 1800 + int64(h*3600)
			fmt.Fprintf(&epgBuf, "E %d %d 3600 4E FF\nT Sendung %03d-%03d\nS Folge %d\nD Beschreibung fuer Sender %03d Stunde %03d im Sieben-Tage-Programm.\ne\n",
				h+1, st, ch, h, h, ch, h)
		}
		epgBuf.WriteString("c\n")
	}
	_ = os.WriteFile(filepath.Join(cfgDir, "channels.conf"), []byte(chBuf.String()), 0644)
	_ = os.WriteFile(filepath.Join(cfgDir, "epg.data"), []byte(epgBuf.String()), 0644)

	svdrpPort := freeTCPPort(t)
	mockLog := filepath.Join(mockDir, "mock.log")
	mf, _ := os.Create(mockLog)
	mockCmd := exec.Command(filepath.Join(binDir, "mock_ehd"),
		filepath.Join(mockDir, "ehd.bar"), filepath.Join(mockDir, "ehd.mode"))
	mockCmd.Stdout = mf
	mockCmd.Stderr = mf
	if err := mockCmd.Start(); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() {
		_ = mockCmd.Process.Signal(syscall.SIGKILL)
		_ = mockCmd.Wait()
	})
	for i := 0; i < 60; i++ {
		if raw, _ := os.ReadFile(mockLog); bytes.Contains(raw, []byte("MOCK_EHD: bereit")) {
			if _, serr := os.Stat(filepath.Join(mockDir, "ehd.bar")); serr == nil {
				break
			}
		}
		time.Sleep(50 * time.Millisecond)
	}
	time.Sleep(100 * time.Millisecond)

	// Start VDR pinned to 1 CPU core (taskset -c 0)
	vdrLog, _ := os.Create(filepath.Join(dir, "vdr.log"))
	vdrCmd := exec.Command("taskset", "-c", "0",
		filepath.Join(binDir, "usr/bin/vdr"),
		"-D-", "--no-kbd",
		"-v", videoDir, "-c", cfgDir,
		"--cachedir="+cacheDir, "--resdir="+cfgDir,
		"-E", filepath.Join(cfgDir, "epg.data"),
		"-l", "1", "-p", fmt.Sprintf("%d", svdrpPort),
		"-L", filepath.Join(binDir, "usr/lib/vdr"),
		"-P", "reelbox --truecolor 1",
		"-P", "avgweb",
	)
	vdrCmd.Stdout = vdrLog
	vdrCmd.Stderr = vdrLog
	vdrCmd.Env = append(os.Environ(),
		"HDSHM_BAR1_FILE="+filepath.Join(mockDir, "ehd.bar"),
		"HDSHM_LOCK_FILE="+filepath.Join(mockDir, "hdshm.lock"),
		"LD_LIBRARY_PATH="+filepath.Join(binDir, "lib/x86_64-linux-gnu"),
		"TZ=CET-1CEST,M3.5.0/2,M10.5.0/3",
	)
	if err := vdrCmd.Start(); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() {
		_ = vdrCmd.Process.Signal(syscall.SIGCONT)
		_ = vdrCmd.Process.Signal(syscall.SIGKILL)
		_ = vdrCmd.Wait()
	})
	vdrReady := false
	for i := 0; i < 200; i++ {
		if c, err := net.DialTimeout("tcp", fmt.Sprintf("127.0.0.1:%d", svdrpPort), 150*time.Millisecond); err == nil {
			_ = c.Close()
			vdrReady = true
			break
		}
		time.Sleep(100 * time.Millisecond)
	}
	if !vdrReady {
		raw, _ := os.ReadFile(filepath.Join(dir, "vdr.log"))
		t.Fatalf("VDR did not become ready on port %d: %s", svdrpPort, raw)
	}

	svdrpCl := svdrp.New(svdrp.Config{
		Addr:           fmt.Sprintf("127.0.0.1:%d", svdrpPort),
		DialTimeout:    2 * time.Second,
		CommandTimeout: 10 * time.Second,
		CacheTTL:       2 * time.Second,
	})
	defer svdrpCl.Close()
	authMgr, _ := auth.NewManager(filepath.Join(dir, "state"))
	srv := server.New(server.Config{
		AllowAnyHost: true,
		VideoDir:     videoDir,
		SVDRP:        svdrpCl,
		Auth:         authMgr,
		Media:        media.NewManager(media.Config{WorkDir: filepath.Join(dir, "hls")}),
	})
	appSrv := httptest.NewServer(srv)
	defer appSrv.Close()

	jar, _ := cookiejar.New(nil)
	remoteCl := &http.Client{Jar: jar, Timeout: 10 * time.Second}
	if code, body := doReqJSON(t, remoteCl, appSrv.URL, "POST", "/api/pair", map[string]string{"secret": authMgr.PIN()}); code != 200 {
		t.Fatalf("pair: %d %s", code, body)
	}
	// Warm initial SVDRP connection & channel list before starting the 1/10 CPU load measurement.
	if code, body := doReqJSON(t, remoteCl, appSrv.URL, "GET", "/api/channels", nil); code != 200 {
		t.Fatalf("warmup channels: %d %s", code, body)
	}

	// Throttle VDR process to 1/10 CPU (1ms run / 9ms SIGSTOP duty cycle) during load test!
	stopThrottle := make(chan struct{})
	throttleDone := make(chan struct{})
	go func() {
		defer close(throttleDone)
		defer func() { _ = vdrCmd.Process.Signal(syscall.SIGCONT) }()
		for {
			select {
			case <-stopThrottle:
				return
			default:
				_ = vdrCmd.Process.Signal(syscall.SIGCONT)
				time.Sleep(1 * time.Millisecond)
				_ = vdrCmd.Process.Signal(syscall.SIGSTOP)
				time.Sleep(9 * time.Millisecond)
			}
		}
	}()
	defer func() {
		close(stopThrottle)
		<-throttleDone
	}()

	// Launch 3 concurrent clients requesting the FULL 7 DAYS across ALL 200 CHANNELS
	// (33,600 events total per full sweep, served in bounded avgweb EPG pages).
	var epgWG sync.WaitGroup
	var epgErrors atomic.Int32
	var totalEventsSeen atomic.Int64
	fullTo := baseNow + 7*24*3600
	for c := 0; c < 3; c++ {
		epgWG.Add(1)
		go func() {
			defer epgWG.Done()
			cl := &http.Client{Timeout: 120 * time.Second}
			code, body := doReqJSON(t, cl, appSrv.URL, "GET", fmt.Sprintf("/api/epg?from=%d&to=%d", baseNow, fullTo), nil)
			if code != 200 {
				epgErrors.Add(1)
				return
			}
			var parsed struct {
				Rows []struct {
					Events []json.RawMessage `json:"events"`
				} `json:"rows"`
			}
			if err := json.Unmarshal([]byte(body), &parsed); err != nil || len(parsed.Rows) != 200 {
				epgErrors.Add(1)
				return
			}
			var cnt int64
			for _, row := range parsed.Rows {
				cnt += int64(len(row.Events))
			}
			totalEventsSeen.Add(cnt)
		}()
	}

	// Give EPG loaders 60ms to enter VDR SVDRP, then measure 10 remote key presses
	// (mix of rapid 60ms and 180ms gaps so background EPG pages actively resume between bursts).
	time.Sleep(60 * time.Millisecond)
	var maxKeyLatency time.Duration
	var latencies []time.Duration
	for i := 0; i < 10; i++ {
		t0 := time.Now()
		code, body := doReqJSON(t, remoteCl, appSrv.URL, "POST", "/api/key", map[string]string{"key": "Ok"})
		dt := time.Since(t0)
		if code != 200 {
			t.Fatalf("HITK #%d failed: %d %s", i, code, body)
		}
		latencies = append(latencies, dt)
		if dt > maxKeyLatency {
			maxKeyLatency = dt
		}
		if i%3 == 2 {
			time.Sleep(180 * time.Millisecond)
		} else {
			time.Sleep(60 * time.Millisecond)
		}
	}
	epgWG.Wait()
	if epgErrors.Load() > 0 {
		t.Fatalf("EPG loader errors: %d", epgErrors.Load())
	}
	// Each of the 3 clients MUST have received all 200 channels x ~168 events (7 full days >= 33,000 events each).
	if totalEventsSeen.Load() < 3*33000 {
		t.Fatalf("expected 3 x full 7d/200ch (>=99000 events), got %d", totalEventsSeen.Load())
	}
	t.Logf("HITK latencies under 3x200ch FULL 7-day EPG load (%d events total) at 1/10 CPU: %v (max=%v)", totalEventsSeen.Load(), latencies, maxKeyLatency)
	if maxKeyLatency > 100*time.Millisecond {
		t.Fatalf("HITK latency %v exceeded 100ms limit under 1/10 CPU full 7-day load!", maxKeyLatency)
	}
}

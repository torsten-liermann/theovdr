// SPDX-License-Identifier: GPL-2.0-only
package main

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"net/http"
	"net/http/cookiejar"
	"net/http/httptest"
	"os"
	"os/exec"
	"path/filepath"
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

// --- Review 4 Befund A: NAS -> local switch checks active recording & never detaches healthy NAS ---

type trackedNASBackend struct {
	mu                sync.Mutex
	mounted           bool
	healthErr         error
	unmountErr        error
	unmountCalls      atomic.Int32
	forceUnmountCalls atomic.Int32
}

func (b *trackedNASBackend) Check(t nas.Target, password string) (int64, error) {
	return 200 << 30, nil
}
func (b *trackedNASBackend) Activate(t nas.Target, password string, mountDir string) (int64, error) {
	if err := os.MkdirAll(mountDir, 0755); err != nil {
		return 0, err
	}
	b.mu.Lock()
	b.mounted = true
	b.mu.Unlock()
	return 200 << 30, nil
}
func (b *trackedNASBackend) Unmount(mountDir string) error {
	b.unmountCalls.Add(1)
	b.mu.Lock()
	defer b.mu.Unlock()
	if b.unmountErr != nil {
		return b.unmountErr
	}
	b.mounted = false
	return nil
}
func (b *trackedNASBackend) ForceUnmount(mountDir string) error {
	b.forceUnmountCalls.Add(1)
	b.mu.Lock()
	defer b.mu.Unlock()
	b.mounted = false
	return nil
}
func (b *trackedNASBackend) IsMounted(mountDir string) (bool, error) {
	b.mu.Lock()
	defer b.mu.Unlock()
	return b.mounted, nil
}
func (b *trackedNASBackend) HealthCheck(mountDir string) (int64, error) {
	b.mu.Lock()
	err := b.healthErr
	b.mu.Unlock()
	if err != nil {
		return 0, err
	}
	return 200 << 30, nil
}

func TestReview4_A_NASLocalSwitchChecksActiveRecordingAndNeverDetachesHealthyNAS(t *testing.T) {
	t.Parallel()
	dir := t.TempDir()
	videoDir := filepath.Join(dir, "video")
	mountDir := filepath.Join(videoDir, "NAS")
	sock := filepath.Join(dir, "nas-r4.sock")
	backend := &trackedNASBackend{}

	var updrCalls atomic.Int32
	helper, err := nas.NewHelper(nas.HelperConfig{
		SocketPath:     sock,
		PlanDir:        filepath.Join(dir, "plan"),
		SecretPath:     filepath.Join(dir, ".avg-smb"),
		MountDir:       mountDir,
		OpTimeout:      400 * time.Millisecond,
		HealthInterval: 50 * time.Millisecond,
		HealthTimeout:  120 * time.Millisecond,
		OnFallback:     func(string) { updrCalls.Add(1) },
		OnRemounted:    func() { updrCalls.Add(1) },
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

	// 1. Activate a healthy NFS mount.
	if _, code, err := cl.Handle(nas.Request{Action: "check", Protocol: "nfs", Address: "192.168.1.10", Share: "/export/rec"}); err != nil || code != 200 {
		t.Fatalf("check failed: %d %v", code, err)
	}
	if _, code, err := cl.Handle(nas.Request{Action: "activate", Protocol: "nfs", Address: "192.168.1.10", Share: "/export/rec"}); err != nil || code != 200 {
		t.Fatalf("activate failed: %d %v", code, err)
	}

	// 2. Start an active recording on the healthy NAS (open writable 00001.ts + .timer).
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
	_, _ = recFile.Write([]byte("active-nas-recording-chunk"))

	// Request switch to local while recording runs on NAS.
	// Before fix: case "local" skips active recording check, attempts immediate Unmount (or sets detachPending -> ForceUnmount)!
	st, code, err := cl.Handle(nas.Request{Action: "local"})
	if err != nil || code != 200 {
		t.Fatalf("local switch during active NAS recording should defer cleanly (200), got %d err=%v st=%+v", code, err, st)
	}
	if st.Phase != "local_pending" || !strings.Contains(st.Message, "Aufnahmeende") {
		t.Fatalf("expected phase=local_pending with Aufnahmeende notice, got %+v", st)
	}
	if backend.unmountCalls.Load() != 0 || backend.forceUnmountCalls.Load() != 0 {
		t.Fatalf("CRITICAL: healthy NAS was unmounted/detached during active recording! unmount=%d force=%d",
			backend.unmountCalls.Load(), backend.forceUnmountCalls.Load())
	}

	// Wait across several monitor ticks while recording is still active: healthy NAS must stay mounted!
	time.Sleep(250 * time.Millisecond)
	mounted, _ := backend.IsMounted(mountDir)
	if !mounted || backend.forceUnmountCalls.Load() != 0 || cl.Status().DetachPending {
		t.Fatalf("CRITICAL: monitor detached healthy NAS during active recording! mounted=%v force=%d st=%+v",
			mounted, backend.forceUnmountCalls.Load(), cl.Status())
	}
	if err := os.WriteFile(filepath.Join(activeRecDir, "00002.ts"), []byte("segment-2"), 0644); err != nil {
		t.Fatalf("segment switch failed while waiting for recording end: %v", err)
	}

	// 3. Finish recording -> monitor automatically completes clean switch to local (NEVER ForceUnmount!).
	_ = recFile.Close()
	_ = os.Remove(timerMarker)
	deadline := time.Now().Add(2 * time.Second)
	for time.Now().Before(deadline) {
		if cl.Status().Mode == "local" && cl.Status().Phase == "idle" {
			break
		}
		time.Sleep(30 * time.Millisecond)
	}
	st = cl.Status()
	if st.Mode != "local" || st.Phase != "idle" {
		t.Fatalf("deferred switch to local did not complete after recording ended: %+v", st)
	}
	if backend.forceUnmountCalls.Load() != 0 {
		t.Fatalf("healthy NAS must never be force-unmounted (MNT_DETACH), got %d calls", backend.forceUnmountCalls.Load())
	}

	// 4. Rejected switch (no active recording detected, but Unmount fails with EBUSY):
	// MUST return error AND MUST NEVER later detach or auto-switch the healthy NAS!
	if _, code, err := cl.Handle(nas.Request{Action: "check", Protocol: "nfs", Address: "192.168.1.10", Share: "/export/rec"}); err != nil || code != 200 {
		t.Fatalf("re-check failed: %d %v", code, err)
	}
	if _, code, err := cl.Handle(nas.Request{Action: "activate", Protocol: "nfs", Address: "192.168.1.10", Share: "/export/rec"}); err != nil || code != 200 {
		t.Fatalf("re-activate failed: %d %v", code, err)
	}
	backend.mu.Lock()
	backend.unmountErr = errors.New("device or resource busy")
	backend.mu.Unlock()
	prevUnmounts := backend.unmountCalls.Load()

	st, code, err = cl.Handle(nas.Request{Action: "local"})
	if err == nil || code != 409 {
		t.Fatalf("expected 409 rejection when Unmount returns EBUSY, got %d err=%v st=%+v", code, err, st)
	}

	// Now even if the busy condition clears later, the rejected switch MUST NOT happen by itself!
	time.Sleep(250 * time.Millisecond)
	backend.mu.Lock()
	backend.unmountErr = nil
	backend.mu.Unlock()
	time.Sleep(250 * time.Millisecond)

	mounted, _ = backend.IsMounted(mountDir)
	st = cl.Status()
	if !mounted || st.Mode != "nfs" || st.DetachPending || backend.forceUnmountCalls.Load() != 0 {
		t.Fatalf("CRITICAL: rejected local switch later detached/switched healthy NAS on its own! mounted=%v force=%d st=%+v",
			mounted, backend.forceUnmountCalls.Load(), st)
	}
	if backend.unmountCalls.Load() != prevUnmounts+1 {
		t.Fatalf("rejected local switch must not retry Unmount on its own: calls=%d want=%d",
			backend.unmountCalls.Load(), prevUnmounts+1)
	}
}

// --- Review 4 Punkt 1: Action finishing after 2s timeout is polled and real outcome shown ---

func buildSlowStopDummyPlugin(t *testing.T, root, workDir string) string {
	t.Helper()
	src := filepath.Join(workDir, "slowdummy.cpp")
	outSo := filepath.Join(workDir, "libvdr-slowdummy.so.14")
	code := `
#include <vdr/device.h>
#include <vdr/plugin.h>
#include <cstdio>
#include <string>
#include <vector>
#include <unistd.h>
#include <sys/stat.h>

class cLabSlowRecDev : public cDevice {
  std::vector<uchar> ts_;
  std::string holdFile_;
  size_t pos_ = 0;
  bool dvrOpen_ = false;
  int holdTicks_ = 0;
public:
  cLabSlowRecDev(const char *tsPath, const char *holdFile) : holdFile_(holdFile) {
    if (FILE *f = fopen(tsPath, "rb")) {
      fseek(f, 0, SEEK_END);
      long sz = ftell(f);
      fseek(f, 0, SEEK_SET);
      if (sz > 0) {
        ts_.resize((static_cast<size_t>(sz) / 188) * 188);
        if (fread(ts_.data(), 1, ts_.size(), f) != ts_.size()) ts_.clear();
      }
      fclose(f);
    }
  }
  int NumProvidedSystems(void) const override { return 1; }
  bool HasLock(int) const override { return true; }
  bool ProvidesSource(int Source) const override { return (Source & cSource::st_Mask) == cSource::stCable; }
  bool ProvidesTransponder(const cChannel *) const override { return true; }
  bool ProvidesChannel(const cChannel *, int Priority = IDLEPRIORITY, bool *NeedsDetachReceivers = nullptr) const override {
    if (NeedsDetachReceivers) *NeedsDetachReceivers = false;
    return Priority > LIVEPRIORITY && Priority < MAXPRIORITY;
  }
  bool SetChannelDevice(const cChannel *, bool) override { return true; }
  bool SetPid(cPidHandle *, int, bool) override { return true; }
  bool OpenDvr(void) override { dvrOpen_ = true; pos_ = 0; return true; }
  void CloseDvr(void) override { dvrOpen_ = false; }
  bool GetTSPacket(uchar *&Data) override {
    if (!dvrOpen_ || ts_.empty()) {
      usleep(10000);
      Data = nullptr;
      return true;
    }
    // While holdFile exists, withhold new TS packets for ~2.4s (simulating a long GOP waiting for next I-frame),
    // then remove holdFile and resume delivering I-frames so cRecorder::Stop() completes after ~2.4s!
    if (!holdFile_.empty() && access(holdFile_.c_str(), F_OK) == 0) {
      if (++holdTicks_ < 240) {
        usleep(10000);
        Data = nullptr;
        return true;
      }
      unlink(holdFile_.c_str());
      holdTicks_ = 0;
    }
    Data = ts_.data() + pos_;
    pos_ += 188;
    if (pos_ + 188 > ts_.size()) pos_ = 0;
    usleep(400);
    return true;
  }
};

class cPluginSlowDummy : public cPlugin {
  std::string tsPath_;
  std::string holdFile_;
public:
  const char *Version(void) override { return "1.0"; }
  const char *Description(void) override { return "Lab slow-GOP recorder tuner"; }
  bool ProcessArgs(int argc, char *argv[]) override {
    if (argc > 1) tsPath_ = argv[1];
    if (argc > 2) holdFile_ = argv[2];
    return true;
  }
  bool Initialize(void) override {
    new cLabSlowRecDev(tsPath_.c_str(), holdFile_.c_str());
    return true;
  }
};
VDRPLUGINCREATOR(cPluginSlowDummy);
`
	if err := os.WriteFile(src, []byte(code), 0644); err != nil {
		t.Fatal(err)
	}
	vdrInc := filepath.Join(root, "work/bewertung/build/inc284")
	if _, err := os.Stat(filepath.Join(vdrInc, "vdr/plugin.h")); err != nil {
		vdrInc = filepath.Join(root, "work/netboot/vdrsystem/build/vdr/include")
	}
	cmd := exec.Command("g++", "-O2", "-fPIC", "-std=gnu++17",
		"-D_GNU_SOURCE", "-D_FILE_OFFSET_BITS=64", "-D_LARGEFILE_SOURCE", "-D_LARGEFILE64_SOURCE",
		`-DPLUGIN_NAME_I18N="slowdummy"`, "-isystem", vdrInc,
		"-shared", src, "-o", outSo)
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("compile slowdummy plugin: %v\n%s", err, out)
	}
	return outSo
}

func TestReview4_1_SlowMainThreadActionPollsJobAndShowsRealOutcome(t *testing.T) {
	t.Parallel()
	chromeBin, err := exec.LookPath("chromium")
	if err != nil {
		t.Skip("chromium not installed")
	}
	ffmpeg, err := exec.LookPath("ffmpeg")
	if err != nil {
		t.Skip("ffmpeg not installed")
	}
	root, err := findProjectRoot()
	if err != nil {
		t.Fatal(err)
	}
	binDir, _ := ensureLabAssets(t)
	dir := t.TempDir()
	cfgDir := filepath.Join(dir, "cfg")
	videoDir := filepath.Join(dir, "video")
	cacheDir := filepath.Join(dir, "cache")
	mockDir := filepath.Join(dir, "mock")
	plugDir := filepath.Join(dir, "plugins")
	for _, p := range []string{cfgDir, videoDir, cacheDir, mockDir, plugDir} {
		_ = os.MkdirAll(p, 0755)
	}
	for _, so := range []string{"libvdr-reelbox.so.14", "libvdr-avgweb.so.14"} {
		if err := copyBin(filepath.Join(binDir, "usr/lib/vdr", so), filepath.Join(plugDir, so)); err != nil {
			t.Fatal(err)
		}
	}
	buildSlowStopDummyPlugin(t, root, plugDir)

	loopTS := filepath.Join(dir, "loop.ts")
	tsCmd := exec.Command(ffmpeg, "-hide_banner", "-v", "error",
		"-f", "lavfi", "-i", "testsrc=duration=2:size=160x120:rate=25",
		"-f", "lavfi", "-i", "sine=frequency=440:duration=2",
		"-c:v", "libx264", "-preset", "ultrafast", "-g", "25",
		"-c:a", "aac", "-ar", "48000", "-ac", "2",
		"-mpegts_pmt_start_pid", "4096", "-streamid", "0:5101", "-streamid", "1:5102",
		"-f", "mpegts", loopTS)
	if out, err := tsCmd.CombinedOutput(); err != nil {
		t.Fatalf("ffmpeg loop.ts: %v\n%s", err, out)
	}
	holdFile := filepath.Join(dir, "hold_iframe")

	if raw, err := os.ReadFile(filepath.Join(binDir, "etc/vdr/sources.conf")); err == nil {
		_ = os.WriteFile(filepath.Join(cfgDir, "sources.conf"), raw, 0644)
	}
	_ = os.WriteFile(filepath.Join(cfgDir, "svdrphosts.conf"), []byte("127.0.0.1\n"), 0644)
	_ = os.WriteFile(filepath.Join(cfgDir, "channels.conf"), []byte(
		":TV\nDas Erste HD;ARD:330000:C0M256:C:6900:5101=27:5102=deu@3:5104:0:11100:1:1019:0\n"), 0644)

	svdrpPort := freeTCPPort(t)
	mockLog := filepath.Join(mockDir, "mock.log")
	mf, _ := os.Create(mockLog)
	mockCmd := exec.Command(filepath.Join(binDir, "mock_ehd"),
		filepath.Join(mockDir, "ehd.bar"), filepath.Join(mockDir, "ehd.mode"))
	mockCmd.Stdout, mockCmd.Stderr = mf, mf
	if err := mockCmd.Start(); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = mockCmd.Process.Signal(syscall.SIGKILL); _ = mockCmd.Wait() })
	for i := 0; i < 60; i++ {
		if raw, _ := os.ReadFile(mockLog); bytes.Contains(raw, []byte("MOCK_EHD: bereit")) {
			if _, serr := os.Stat(filepath.Join(mockDir, "ehd.bar")); serr == nil {
				break
			}
		}
		time.Sleep(50 * time.Millisecond)
	}
	time.Sleep(100 * time.Millisecond)

	vdrLog, _ := os.Create(filepath.Join(dir, "vdr.log"))
	vdrCmd := exec.Command(filepath.Join(binDir, "usr/bin/vdr"),
		"-D-", "--no-kbd",
		"-v", videoDir, "-c", cfgDir, "--cachedir="+cacheDir, "--resdir="+cfgDir,
		"-E", filepath.Join(cfgDir, "epg.data"),
		"-l", "1", "-p", fmt.Sprintf("%d", svdrpPort),
		"-L", plugDir,
		"-P", "reelbox --truecolor 1",
		"-P", fmt.Sprintf("slowdummy %s %s", loopTS, holdFile),
		"-P", "avgweb",
	)
	vdrCmd.Stdout, vdrCmd.Stderr = vdrLog, vdrLog
	vdrCmd.Env = append(os.Environ(),
		"HDSHM_BAR1_FILE="+filepath.Join(mockDir, "ehd.bar"),
		"HDSHM_LOCK_FILE="+filepath.Join(mockDir, "hdshm.lock"),
		"LD_LIBRARY_PATH="+filepath.Join(binDir, "lib/x86_64-linux-gnu"),
		"TZ=CET-1CEST,M3.5.0/2,M10.5.0/3",
	)
	if err := vdrCmd.Start(); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = vdrCmd.Process.Signal(syscall.SIGKILL); _ = vdrCmd.Wait() })

	for i := 0; i < 100; i++ {
		if c, err := net.DialTimeout("tcp", fmt.Sprintf("127.0.0.1:%d", svdrpPort), 150*time.Millisecond); err == nil {
			_ = c.Close()
			break
		}
		time.Sleep(100 * time.Millisecond)
	}

	svdrpCl := svdrp.New(svdrp.Config{Addr: fmt.Sprintf("127.0.0.1:%d", svdrpPort), CommandTimeout: 10 * time.Second})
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

	// Create an active recording timer that starts immediately!
	jar, _ := cookiejar.New(nil)
	hc := &http.Client{Jar: jar, Timeout: 10 * time.Second}
	if code, body := doReqJSON(t, hc, appSrv.URL, "POST", "/api/pair", map[string]string{"secret": authMgr.PIN()}); code != 200 {
		t.Fatalf("pair: %d %s", code, body)
	}
	now := svdrp.GermanNow()
	if code, body := doReqJSON(t, hc, appSrv.URL, "POST", "/api/timers", map[string]any{
		"channelId": "C-1-1019-11100",
		"title":     "LaufendeAufnahme",
		"day":       now.Format("2006-01-02"),
		"start":     now.Add(-1 * time.Minute).Format("1504"),
		"stop":      now.Add(15 * time.Minute).Format("1504"),
	}); code != http.StatusCreated {
		t.Fatalf("create active timer: %d %s", code, body)
	}

	// Wait until VDR is genuinely recording (t.Recording == true).
	recording := false
	for i := 0; i < 40; i++ {
		svdrpCl.Invalidate()
		code, body := doReqJSON(t, hc, appSrv.URL, "GET", "/api/timers", nil)
		if code == 200 && strings.Contains(body, `"recording":true`) {
			recording = true
			break
		}
		time.Sleep(150 * time.Millisecond)
	}
	if !recording {
		t.Fatalf("timer did not enter recording state")
	}

	// Open real Headless Chromium on /tv#timers, pair it, and delete the running recording
	// while holdFile causes cRecordControls::Stop() to take ~2.4s (> 2.0s MainThreadHook timeout!).
	cdp := startHeadlessCDP(t, chromeBin)
	defer cdp.Close()
	cdp.Eval(fmt.Sprintf(`location.href = %q`, appSrv.URL+"/tv#timers"))
	cdp.WaitFor(`document.querySelectorAll('#timersList .act-del').length >= 1`, 8*time.Second)
	pairOK := cdp.EvalAsync(fmt.Sprintf(`(async () => {
		const r = await fetch('/api/pair', {
			method: 'POST', credentials: 'same-origin',
			headers: {'Content-Type': 'application/json', 'X-ReelBox': '1'},
			body: JSON.stringify({secret: %q})
		});
		return r.status;
	})()`, authMgr.PIN()))
	if pairOK != "200" {
		t.Fatalf("browser pair failed: %s", pairOK)
	}

	// Arm the 2.4s GOP delay right before clicking delete + confirm!
	if err := os.WriteFile(holdFile, []byte("1"), 0644); err != nil {
		t.Fatal(err)
	}
	cdp.Eval(`document.querySelector('#timersList .act-del').click()`)
	cdp.WaitFor(`document.getElementById('confirmDialog').open`, 4*time.Second)
	cdp.Eval(`document.getElementById('confirmDlgYes').click()`)

	// Wait up to 8s for the browser to poll the pending job and show the REAL outcome!
	deadline := time.Now().Add(8 * time.Second)
	for time.Now().Before(deadline) {
		cls := cdp.Eval(`document.getElementById('globalBanner').className`)
		txt := cdp.Eval(`document.getElementById('globalBanner').textContent.trim()`)
		cnt := cdp.Eval(`document.querySelectorAll('#timersList .act-del').length`)
		if cnt == "0" && strings.Contains(cls, "ok") && strings.Contains(txt, "gelöscht") {
			return // SUCCESS!
		}
		time.Sleep(150 * time.Millisecond)
	}
	t.Fatalf("browser did not poll pending job to real outcome! bannerClass=%q bannerText=%q remainingTimers=%s",
		cdp.Eval(`document.getElementById('globalBanner').className`),
		cdp.Eval(`document.getElementById('globalBanner').textContent.trim()`),
		cdp.Eval(`document.querySelectorAll('#timersList .act-del').length`),
	)
}

// --- Review 4 Punkt 2: Hung NAS file NEVER blocks VDR main thread; app reads local & NAS separately with timeout ---

func TestReview4_2_HungNASNeverBlocksVDRMainThreadAndLocalRecordingsStillLoad(t *testing.T) {
	t.Parallel()
	lab := startVDRLab(t, labOpts{startVDR: false, withRecording: true})
	_, sampleTS := ensureLabAssets(t)

	// Add a real resume (10s = frame 250) and marks to the internal-disk recording.
	localRec := filepath.Join(lab.videoDir, "Testsendung", "2026-12-26.20.15.1-0.rec")
	if err := os.WriteFile(filepath.Join(localRec, "resume"), []byte("I 250\n"), 0644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(localRec, "marks"), []byte("0:00:01.01 Start\n0:00:04.01 Ende\n"), 0644); err != nil {
		t.Fatal(err)
	}

	// Create a NAS recording under <videoDir>/NAS that is readable at VDR startup
	// (so VDR's startup scanner loads it into memory), then simulate a sudden NAS
	// hang by replacing its resume & marks files with blocking named FIFOs!
	nasRec := filepath.Join(lab.videoDir, "NAS", "HaengendeNAS", "2026-12-26.20.15.1-0.rec")
	if err := os.MkdirAll(nasRec, 0755); err != nil {
		t.Fatal(err)
	}
	_ = os.WriteFile(filepath.Join(nasRec, "00001.ts"), sampleTS, 0644)
	_ = os.WriteFile(filepath.Join(nasRec, "info"), []byte("C C-1-1019-11100 Das Erste HD\nT HaengendeNAS\nF 25\nX 5 0B deu HD\n"), 0644)
	gen := exec.Command(filepath.Join(lab.binDir, "usr/bin/vdr"), "--genindex="+nasRec)
	gen.Env = append(os.Environ(), "LD_LIBRARY_PATH="+filepath.Join(lab.binDir, "lib/x86_64-linux-gnu"))
	if out, err := gen.CombinedOutput(); err != nil {
		t.Fatalf("genindex nasRec: %v: %s", err, out)
	}

	lab.startMockAndVDR()
	// Wait until VDR has scanned both recordings into memory.
	for i := 0; i < 30; i++ {
		lines := lab.rawSVDRP("PLUG avgweb LREC")
		if strings.Contains(strings.Join(lines, "\n"), "HaengendeNAS") {
			break
		}
		time.Sleep(100 * time.Millisecond)
	}

	// Now simulate NAS hang: replace resume & marks on the NAS recording with blocking FIFOs!
	fifoResume := filepath.Join(nasRec, "resume")
	fifoMarks := filepath.Join(nasRec, "marks")
	_ = os.Remove(fifoResume)
	_ = os.Remove(fifoMarks)
	if err := syscall.Mkfifo(fifoResume, 0644); err != nil {
		t.Fatal(err)
	}
	if err := syscall.Mkfifo(fifoMarks, 0644); err != nil {
		t.Fatal(err)
	}
	// Ensure any blocked reader on the FIFOs unblocks on test cleanup.
	t.Cleanup(func() {
		for _, p := range []string{fifoResume, fifoMarks} {
			go func(fp string) {
				if f, err := os.OpenFile(fp, os.O_WRONLY|syscall.O_NONBLOCK, 0); err == nil {
					_ = f.Close()
				}
			}(p)
		}
	})
	lab.svdrpClient.Invalidate()

	// 1. Direct PLUG avgweb LREC MUST complete fast (pure RAM in MainThreadHook, ZERO NAS file access!).
	t0 := time.Now()
	lrecLines := lab.rawSVDRP("PLUG avgweb LREC")
	lrecDur := time.Since(t0)
	if len(lrecLines) == 0 || (!strings.HasPrefix(lrecLines[0], "900-") && !strings.HasPrefix(lrecLines[0], "900 ")) {
		t.Fatalf("PLUG avgweb LREC blocked or failed on hung NAS FIFO (%v): %v", lrecDur, lrecLines)
	}
	if lrecDur > 500*time.Millisecond {
		t.Fatalf("PLUG avgweb LREC took %v (must not block on NAS files in VDR!)", lrecDur)
	}

	// 2. GET /api/recordings MUST finish within bounded NAS timeout, return 200,
	// AND deliver full metadata (position, marks, size, duration) for the internal-disk recording!
	t1 := time.Now()
	code, body := lab.doJSON(lab.rawClient, "GET", "/api/recordings", nil)
	httpDur := time.Since(t1)
	if code != 200 {
		t.Fatalf("GET /api/recordings failed with hung NAS FIFO (%v): %d %s", httpDur, code, body)
	}
	if httpDur > 1500*time.Millisecond {
		t.Fatalf("GET /api/recordings took %v (exceeded bounded NAS timeout!)", httpDur)
	}
	var recResp struct {
		Recordings []struct {
			Title           string          `json:"title"`
			New             bool            `json:"isNew"`
			DurationSeconds float64         `json:"durationSeconds"`
			ResumeSeconds   float64         `json:"resumeSeconds"`
			SizeBytes       int64           `json:"sizeBytes"`
			MetaTimeout     bool            `json:"metaTimeout"`
			Marks           []svdrp.CutMark `json:"marks"`
		} `json:"recordings"`
	}
	if err := json.Unmarshal([]byte(body), &recResp); err != nil {
		t.Fatal(err)
	}
	foundLocalIdx, foundNASIdx := -1, -1
	for i := range recResp.Recordings {
		if recResp.Recordings[i].Title == "Testsendung" {
			foundLocalIdx = i
		} else if recResp.Recordings[i].Title == "HaengendeNAS" {
			foundNASIdx = i
		}
	}
	if foundLocalIdx < 0 || foundNASIdx < 0 {
		t.Fatalf("expected both Testsendung and HaengendeNAS in /api/recordings, got %s", body)
	}
	foundLocal := recResp.Recordings[foundLocalIdx]
	foundNAS := recResp.Recordings[foundNASIdx]
	if foundLocal.ResumeSeconds != 10 || foundLocal.New || len(foundLocal.Marks) != 2 || foundLocal.DurationSeconds <= 0 || foundLocal.SizeBytes <= 0 {
		t.Fatalf("internal-disk recording lost metadata while NAS hung: %+v", foundLocal)
	}
	if !foundNAS.MetaTimeout {
		t.Fatalf("hung NAS recording expected metaTimeout=true, got %+v", foundNAS)
	}

	// 3. VDR main thread MUST remain immediately responsive (HITK Ok < 100ms)!
	t2 := time.Now()
	code, body = lab.doJSON(lab.pairedClient, "POST", "/api/key", map[string]string{"key": "Ok"})
	if code != 200 || time.Since(t2) > 100*time.Millisecond {
		t.Fatalf("VDR main thread not responsive after hung NAS access: %d (%v) %s", code, time.Since(t2), body)
	}
}

// --- Review 4 Punkt 3: 200 key presses < 100ms under 1/10 CPU with 3 open pages + RSEQ + immediate wakeup ---

func TestReview4_3_200KeysUnder10PercentCPUWith3OpenPagesAndRSEQ(t *testing.T) {
	// Not parallel: real-time 1/10-CPU latency measurement must not contend with other tests.
	binDir, sampleTS := ensureLabAssets(t)
	dir := t.TempDir()
	cfgDir := filepath.Join(dir, "cfg")
	videoDir := filepath.Join(dir, "video")
	cacheDir := filepath.Join(dir, "cache")
	mockDir := filepath.Join(dir, "mock")
	for _, p := range []string{cfgDir, videoDir, cacheDir, mockDir} {
		_ = os.MkdirAll(p, 0755)
	}
	if raw, err := os.ReadFile(filepath.Join(binDir, "etc/vdr/sources.conf")); err == nil {
		_ = os.WriteFile(filepath.Join(cfgDir, "sources.conf"), raw, 0644)
	}
	_ = os.WriteFile(filepath.Join(cfgDir, "svdrphosts.conf"), []byte("127.0.0.1\n"), 0644)

	// 40 channels + 24h EPG + 5 recordings so all 3 pages (Recordings, Status, EPG) have real work.
	var chBuf, epgBuf strings.Builder
	chBuf.WriteString(":TV\n")
	baseNow := (time.Now().Unix() / 3600) * 3600
	for ch := 1; ch <= 40; ch++ {
		sid := 11000 + ch
		chID := fmt.Sprintf("C-1-1019-%d", sid)
		fmt.Fprintf(&chBuf, "Sender %02d HD;Lab:330000:C0M256:C:6900:5101=27:5102=deu@3:5104:0:%d:1:1019:0\n", ch, sid)
		fmt.Fprintf(&epgBuf, "C %s Sender %02d HD\n", chID, ch)
		for h := 0; h < 24; h++ {
			st := baseNow - 1800 + int64(h*3600)
			fmt.Fprintf(&epgBuf, "E %d %d 3600 4E FF\nT Sendung %02d-%02d\nS Folge %d\nD Beschreibung.\ne\n", h+1, st, ch, h, h)
		}
		epgBuf.WriteString("c\n")
	}
	_ = os.WriteFile(filepath.Join(cfgDir, "channels.conf"), []byte(chBuf.String()), 0644)
	_ = os.WriteFile(filepath.Join(cfgDir, "epg.data"), []byte(epgBuf.String()), 0644)

	for i := 1; i <= 5; i++ {
		recDir := filepath.Join(videoDir, fmt.Sprintf("Film_%02d", i), fmt.Sprintf("2026-12-26.20.%02d.1-0.rec", 10+i))
		_ = os.MkdirAll(recDir, 0755)
		_ = os.WriteFile(filepath.Join(recDir, "00001.ts"), sampleTS, 0644)
		_ = os.WriteFile(filepath.Join(recDir, "info"), []byte(fmt.Sprintf("C C-1-1019-11001 Sender 01 HD\nT Film %02d\nF 25\nX 5 0B deu HD\n", i)), 0644)
		gen := exec.Command(filepath.Join(binDir, "usr/bin/vdr"), "--genindex="+recDir)
		gen.Env = append(os.Environ(), "LD_LIBRARY_PATH="+filepath.Join(binDir, "lib/x86_64-linux-gnu"))
		_ = gen.Run()
	}

	svdrpPort := freeTCPPort(t)
	mockLog := filepath.Join(mockDir, "mock.log")
	mf, _ := os.Create(mockLog)
	mockCmd := exec.Command(filepath.Join(binDir, "mock_ehd"),
		filepath.Join(mockDir, "ehd.bar"), filepath.Join(mockDir, "ehd.mode"))
	mockCmd.Stdout, mockCmd.Stderr = mf, mf
	if err := mockCmd.Start(); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = mockCmd.Process.Signal(syscall.SIGKILL); _ = mockCmd.Wait() })
	for i := 0; i < 60; i++ {
		if raw, _ := os.ReadFile(mockLog); bytes.Contains(raw, []byte("MOCK_EHD: bereit")) {
			if _, serr := os.Stat(filepath.Join(mockDir, "ehd.bar")); serr == nil {
				break
			}
		}
		time.Sleep(50 * time.Millisecond)
	}
	time.Sleep(100 * time.Millisecond)

	vdrLog, _ := os.Create(filepath.Join(dir, "vdr.log"))
	vdrCmd := exec.Command("taskset", "-c", "0",
		filepath.Join(binDir, "usr/bin/vdr"),
		"-D-", "--no-kbd",
		"-v", videoDir, "-c", cfgDir, "--cachedir="+cacheDir, "--resdir="+cfgDir,
		"-E", filepath.Join(cfgDir, "epg.data"),
		"-l", "1", "-p", fmt.Sprintf("%d", svdrpPort),
		"-L", filepath.Join(binDir, "usr/lib/vdr"),
		"-P", "reelbox --truecolor 1",
		"-P", "avgweb",
	)
	vdrCmd.Stdout, vdrCmd.Stderr = vdrLog, vdrLog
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
	for i := 0; i < 100; i++ {
		if c, err := net.DialTimeout("tcp", fmt.Sprintf("127.0.0.1:%d", svdrpPort), 150*time.Millisecond); err == nil {
			_ = c.Close()
			break
		}
		time.Sleep(100 * time.Millisecond)
	}

	svdrpCl := svdrp.New(svdrp.Config{
		Addr:           fmt.Sprintf("127.0.0.1:%d", svdrpPort),
		DialTimeout:    2 * time.Second,
		CommandTimeout: 10 * time.Second,
		CacheTTL:       500 * time.Millisecond, // short cache so repeated page refreshes actually hit SVDRP!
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

	// 3a. Verify immediate main-thread wakeup: 5 back-to-back direct LREC calls on idle VDR
	// MUST each finish in < 80ms (before fix: waits up to 1000ms for Interface->GetKey(1000)!).
	for i := 0; i < 5; i++ {
		t0 := time.Now()
		resp, err := svdrpCl.Do(context.Background(), "PLUG avgweb LREC")
		dt := time.Since(t0)
		if err != nil || resp.Code != 900 {
			t.Fatalf("LREC #%d failed: err=%v resp=%+v", i, err, resp)
		}
		if dt > 80*time.Millisecond {
			t.Fatalf("LREC #%d waited %v on idle VDR (main thread not woken immediately!)", i, dt)
		}
		time.Sleep(120 * time.Millisecond)
	}

	// 3b. Verify RSEQ exists and stays stable when unchanged, and increments when recordings change!
	rseq1, err := svdrpCl.Do(context.Background(), "PLUG avgweb RSEQ")
	if err != nil || rseq1.Code != 900 || !strings.Contains(rseq1.Text(), `"recSeq"`) {
		t.Fatalf("PLUG avgweb RSEQ failed: err=%v resp=%+v", err, rseq1)
	}
	var seqObj1, seqObj2 struct {
		RecSeq   uint64 `json:"recSeq"`
		RecCount int    `json:"recCount"`
	}
	_ = json.Unmarshal([]byte(rseq1.Text()), &seqObj1)
	if seqObj1.RecCount != 5 {
		t.Fatalf("expected RSEQ recCount=5, got %+v", seqObj1)
	}

	// 3b-2. Verify repeated GET /api/recordings and GET /api/status do NOT call LREC when RSEQ is unchanged!
	fakeLRECCalls := atomic.Int32{}
	fakeRSEQCalls := atomic.Int32{}
	fakeSrv := startFakeSVDRPTestServer(t, func(cmd string) string {
		switch cmd {
		case "PLUG avgweb RSEQ":
			fakeRSEQCalls.Add(1)
			return `900 {"recSeq":7,"recCount":1,"timerSeq":1}` + "\r\n"
		case "PLUG avgweb LREC":
			fakeLRECCalls.Add(1)
			return `900 {"fileName":"/nonexistent/a/2026-12-26.20.15.1-0.rec","id":1,"rawTitle":"Film","title":"Film","start":1766776500,"fps":25,"hasVideo":true,"inUse":0}` + "\r\n"
		default:
			return "250 OK\r\n"
		}
	})
	fakeCl := svdrp.New(svdrp.Config{Addr: fakeSrv.ln.Addr().String(), CacheTTL: 1 * time.Millisecond})
	defer fakeCl.Close()
	fakeAuth, _ := auth.NewManager(t.TempDir())
	fakeHTTP := httptest.NewServer(server.New(server.Config{
		AllowAnyHost: true,
		SVDRP:        fakeCl,
		Auth:         fakeAuth,
		Media:        media.NewManager(media.Config{WorkDir: t.TempDir()}),
	}))
	defer fakeHTTP.Close()
	fakeHC := &http.Client{Timeout: 3 * time.Second}
	for i := 0; i < 4; i++ {
		if code, body := doReqJSON(t, fakeHC, fakeHTTP.URL, "GET", "/api/recordings", nil); code != 200 {
			t.Fatalf("fake GET /api/recordings #%d: %d %s", i, code, body)
		}
		if code, body := doReqJSON(t, fakeHC, fakeHTTP.URL, "GET", "/api/status", nil); code != 200 {
			t.Fatalf("fake GET /api/status #%d: %d %s", i, code, body)
		}
		if i == 1 {
			// Let the 1s RSEQ cache expire so RSEQ is queried again; LREC must STILL not be re-called!
			time.Sleep(1100 * time.Millisecond)
		}
	}
	if fakeLRECCalls.Load() != 1 || fakeRSEQCalls.Load() < 2 {
		t.Fatalf("expected exactly 1 LREC call while RSEQ unchanged (got LREC=%d RSEQ=%d)", fakeLRECCalls.Load(), fakeRSEQCalls.Load())
	}

	// Warm initial caches before starting 1/10 CPU throttling.
	_, _ = doReqJSON(t, remoteCl, appSrv.URL, "GET", "/api/channels", nil)
	_, _ = doReqJSON(t, remoteCl, appSrv.URL, "GET", "/api/recordings", nil)

	// Throttle VDR to 1/10 CPU (1ms SIGCONT / 9ms SIGSTOP).
	stopThrottle := make(chan struct{})
	throttleDone := make(chan struct{})
	var stopThrottleOnce sync.Once
	endThrottle := func() {
		stopThrottleOnce.Do(func() {
			close(stopThrottle)
			<-throttleDone
		})
	}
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
	defer endThrottle()

	// 3c. Run 3 open pages continuously (Recordings, Status, EPG) while firing 200 remote key presses!
	stopPages := make(chan struct{})
	var pagesWG sync.WaitGroup
	var pageErrs atomic.Int32
	startPage := func(path string, interval time.Duration) {
		pagesWG.Add(1)
		go func() {
			defer pagesWG.Done()
			cl := &http.Client{Timeout: 30 * time.Second}
			for {
				select {
				case <-stopPages:
					return
				default:
					req, _ := http.NewRequest("GET", appSrv.URL+path, nil)
					resp, err := cl.Do(req)
					if err != nil {
						select {
						case <-stopPages:
							return
						default:
							pageErrs.Add(1)
						}
					} else {
						_, _ = resp.Body.Read(make([]byte, 4096))
						_ = resp.Body.Close()
						if resp.StatusCode != 200 {
							pageErrs.Add(1)
						}
					}
					select {
					case <-stopPages:
						return
					case <-time.After(interval):
					}
				}
			}
		}()
	}
	startPage("/api/recordings", 80*time.Millisecond)
	startPage("/api/status", 80*time.Millisecond)
	startPage(fmt.Sprintf("/api/epg?from=%d&to=%d&limit=40", baseNow, baseNow+9000), 120*time.Millisecond)

	time.Sleep(100 * time.Millisecond)
	var maxLat time.Duration
	var totalLat time.Duration
	for i := 0; i < 200; i++ {
		t0 := time.Now()
		code, body := doReqJSON(t, remoteCl, appSrv.URL, "POST", "/api/key", map[string]string{"key": "Back"})
		dt := time.Since(t0)
		if code != 200 {
			close(stopPages)
			pagesWG.Wait()
			t.Fatalf("key #%d failed: %d %s", i+1, code, body)
		}
		totalLat += dt
		if dt > maxLat {
			maxLat = dt
		}
		// Mix 40ms rapid presses with periodic 150ms pauses so all 3 open pages
		// (Recordings, Status, EPG) actively compete on SVDRP throughout the 200 keys!
		if i%20 == 19 {
			time.Sleep(150 * time.Millisecond)
		} else {
			time.Sleep(40 * time.Millisecond)
		}
	}
	close(stopPages)
	pagesWG.Wait()

	// Verify RSEQ increments after a recording mutation (resume change).
	endThrottle()

	rec1 := filepath.Join(videoDir, "Film_01", "2026-12-26.20.11.1-0.rec")
	if code, body := doReqJSON(t, remoteCl, appSrv.URL, "PUT", "/api/recordings/resume", map[string]any{"fileName": rec1, "seconds": 2}); code != 200 {
		t.Fatalf("resume update: %d %s", code, body)
	}
	rseq2, err := svdrpCl.Do(context.Background(), "PLUG avgweb RSEQ")
	if err != nil || rseq2.Code != 900 {
		t.Fatalf("RSEQ after mutation: %v %+v", err, rseq2)
	}
	_ = json.Unmarshal([]byte(rseq2.Text()), &seqObj2)
	if seqObj2.RecSeq <= seqObj1.RecSeq {
		t.Fatalf("RSEQ did not increment after recording mutation: before=%d after=%d", seqObj1.RecSeq, seqObj2.RecSeq)
	}

	t.Logf("200 HITK presses with 3 open pages (Recordings, Status, EPG) at 1/10 CPU: avg=%v max=%v pageErrs=%d",
		totalLat/200, maxLat, pageErrs.Load())
	if pageErrs.Load() > 0 {
		t.Fatalf("open pages saw %d errors", pageErrs.Load())
	}
	if maxLat >= 100*time.Millisecond {
		t.Fatalf("max key latency %v >= 100ms under 1/10 CPU with 3 open pages!", maxLat)
	}
}

// --- Review 4 Punkt 4: VDR shuts down without the 2-second delay during pending MainThreadHook calls ---

func TestReview4_4_VDRShutsDownWithout2SecondDelay(t *testing.T) {
	t.Parallel()
	binDir, _ := ensureLabAssets(t)
	dir := t.TempDir()
	cfgDir := filepath.Join(dir, "cfg")
	videoDir := filepath.Join(dir, "video")
	cacheDir := filepath.Join(dir, "cache")
	mockDir := filepath.Join(dir, "mock")
	for _, p := range []string{cfgDir, videoDir, cacheDir, mockDir} {
		_ = os.MkdirAll(p, 0755)
	}
	if raw, err := os.ReadFile(filepath.Join(binDir, "etc/vdr/sources.conf")); err == nil {
		_ = os.WriteFile(filepath.Join(cfgDir, "sources.conf"), raw, 0644)
	}
	_ = os.WriteFile(filepath.Join(cfgDir, "svdrphosts.conf"), []byte("127.0.0.1\n"), 0644)
	_ = os.WriteFile(filepath.Join(cfgDir, "setup.conf"), []byte("OSDMessageTime = 5\n"), 0644)
	_ = os.WriteFile(filepath.Join(cfgDir, "channels.conf"), []byte(
		":TV\nDas Erste HD;ARD:330000:C0M256:C:6900:5101=27:5102=deu@3:5104:0:11100:1:1019:0\n"), 0644)

	svdrpPort := freeTCPPort(t)
	mockLog := filepath.Join(mockDir, "mock.log")
	mf, _ := os.Create(mockLog)
	mockCmd := exec.Command(filepath.Join(binDir, "mock_ehd"),
		filepath.Join(mockDir, "ehd.bar"), filepath.Join(mockDir, "ehd.mode"))
	mockCmd.Stdout, mockCmd.Stderr = mf, mf
	if err := mockCmd.Start(); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = mockCmd.Process.Signal(syscall.SIGKILL); _ = mockCmd.Wait() })
	for i := 0; i < 60; i++ {
		if raw, _ := os.ReadFile(mockLog); bytes.Contains(raw, []byte("MOCK_EHD: bereit")) {
			if _, serr := os.Stat(filepath.Join(mockDir, "ehd.bar")); serr == nil {
				break
			}
		}
		time.Sleep(50 * time.Millisecond)
	}
	time.Sleep(100 * time.Millisecond)

	vdrLog, _ := os.Create(filepath.Join(dir, "vdr.log"))
	vdrCmd := exec.Command(filepath.Join(binDir, "usr/bin/vdr"),
		"-D-", "--no-kbd",
		"-v", videoDir, "-c", cfgDir, "--cachedir="+cacheDir, "--resdir="+cfgDir,
		"-E", filepath.Join(cfgDir, "epg.data"),
		"-l", "1", "-p", fmt.Sprintf("%d", svdrpPort),
		"-L", filepath.Join(binDir, "usr/lib/vdr"),
		"-P", "reelbox --truecolor 1",
		"-P", "avgweb",
	)
	vdrCmd.Stdout, vdrCmd.Stderr = vdrLog, vdrLog
	vdrCmd.Env = append(os.Environ(),
		"HDSHM_BAR1_FILE="+filepath.Join(mockDir, "ehd.bar"),
		"HDSHM_LOCK_FILE="+filepath.Join(mockDir, "hdshm.lock"),
		"LD_LIBRARY_PATH="+filepath.Join(binDir, "lib/x86_64-linux-gnu"),
		"TZ=CET-1CEST,M3.5.0/2,M10.5.0/3",
	)
	if err := vdrCmd.Start(); err != nil {
		t.Fatal(err)
	}
	waitDone := make(chan struct{})
	go func() {
		_ = vdrCmd.Wait()
		close(waitDone)
	}()
	t.Cleanup(func() {
		select {
		case <-waitDone:
		default:
			_ = vdrCmd.Process.Signal(syscall.SIGKILL)
			<-waitDone
		}
	})

	addr := fmt.Sprintf("127.0.0.1:%d", svdrpPort)
	for i := 0; i < 100; i++ {
		if c, err := net.DialTimeout("tcp", addr, 150*time.Millisecond); err == nil {
			_ = c.Close()
			break
		}
		time.Sleep(100 * time.Millisecond)
	}

	rawCmd := func(c string) string {
		conn, err := net.DialTimeout("tcp", addr, 2*time.Second)
		if err != nil {
			return "DIAL_ERR: " + err.Error()
		}
		defer conn.Close()
		_ = conn.SetDeadline(time.Now().Add(5 * time.Second))
		buf := make([]byte, 4096)
		_, _ = conn.Read(buf) // greeting
		_, _ = conn.Write([]byte(c + "\r\n"))
		n, _ := conn.Read(buf)
		return string(buf[:n])
	}

	// Block VDR's main thread with a 5-second OSD MESG, then queue TWO waiting SVDRP
	// MainThreadHook requests (as in review4.md #4 where two connections hit Cancel(3)!).
	_ = rawCmd("MESG Shutdown-Test")
	time.Sleep(1100 * time.Millisecond)

	rep1Ch := make(chan string, 1)
	rep2Ch := make(chan string, 1)
	go func() { rep1Ch <- rawCmd("PLUG avgweb LREC") }()
	go func() { rep2Ch <- rawCmd("PLUG avgweb LREC") }()
	time.Sleep(150 * time.Millisecond)

	t0 := time.Now()
	if err := vdrCmd.Process.Signal(syscall.SIGTERM); err != nil {
		t.Fatalf("SIGTERM vdr: %v", err)
	}
	select {
	case <-waitDone:
	case <-time.After(5 * time.Second):
		t.Fatalf("VDR did not exit within 5s after SIGTERM")
	}
	exitDur := time.Since(t0)

	rep1 := <-rep1Ch
	rep2 := <-rep2Ch
	t.Logf("VDR SIGTERM exit duration with 2 waiting SVDRP calls: %v, rep1=%q rep2=%q", exitDur, strings.TrimSpace(rep1), strings.TrimSpace(rep2))

	if exitDur >= 1000*time.Millisecond {
		t.Fatalf("VDR shutdown delayed by %v (expected < 1s, no 2s MainThreadHook stall!)", exitDur)
	}
	if !strings.Contains(rep1+rep2, `"stopping"`) && !strings.Contains(rep1+rep2, "VDR wird beendet") {
		t.Fatalf("expected 'stopping' / 'VDR wird beendet' on waiting conn, got rep1=%q rep2=%q", rep1, rep2)
	}
}

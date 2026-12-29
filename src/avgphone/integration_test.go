// SPDX-License-Identifier: GPL-2.0-only
package main

import (
	"bufio"
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/http/cookiejar"
	"net/http/httptest"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"sync"
	"syscall"
	"testing"
	"time"

	"vdrsystem.local/avgphone/auth"
	"vdrsystem.local/avgphone/media"
	"vdrsystem.local/avgphone/nas"
	"vdrsystem.local/avgphone/server"
	"vdrsystem.local/avgphone/svdrp"
)

var (
	labOnce      sync.Once
	labBinDir    string
	labTSBytes   []byte
	labInitError error
)

func ensureLabAssets(t *testing.T) (binDir string, sampleTS []byte) {
	t.Helper()
	labOnce.Do(func() {
		// Locate project root containing work/netboot/vdrsystem/out/ram.gz
		root, err := findProjectRoot()
		if err != nil {
			labInitError = err
			return
		}
		ramGz := filepath.Join(root, "work/netboot/vdrsystem/out/ram.gz")
		mockEhd := filepath.Join(root, "work/netboot/vdrsystem/out/mock_ehd")
		if _, err := os.Stat(ramGz); err != nil {
			labInitError = fmt.Errorf("ram.gz fehlt: %w", err)
			return
		}
		dir, err := os.MkdirTemp("", "vdrweb-lab-bins-*")
		if err != nil {
			labInitError = err
			return
		}
		cmd := exec.Command("bash", "-ec", fmt.Sprintf(
			`gzip -dc %q | (cd %q && cpio -idmu --quiet usr/bin/vdr usr/lib/vdr/libvdr-reelbox.so.14 usr/lib/vdr/libvdr-epgsearch.so.14 usr/lib/vdr/libvdr-streamdev-server.so.14 usr/lib/vdr/libvdr-femon.so.14 lib/x86_64-linux-gnu/libcap.so.2 etc/vdr/sources.conf usr/share/fonts/Lato-Regular.ttf usr/share/fonts/Lato-Heavy.ttf 2>/dev/null || true)`,
			ramGz, dir))
		if out, err := cmd.CombinedOutput(); err != nil {
			labInitError = fmt.Errorf("cpio extract: %v: %s", err, out)
			return
		}
		if err := copyBin(mockEhd, filepath.Join(dir, "mock_ehd")); err != nil {
			labInitError = err
			return
		}
		// Copy our freshly built VDR plugin libvdr-avgweb.so.14 into the lab plugin dir.
		avgwebSo := filepath.Join(root, "work/netboot/vdrweb/plugin/libvdr-avgweb.so.14")
		if _, err := os.Stat(avgwebSo); err != nil {
			mk := exec.Command("make", "-C", filepath.Join(root, "work/netboot/vdrweb/plugin"))
			if out, merr := mk.CombinedOutput(); merr != nil {
				labInitError = fmt.Errorf("make plugin avgweb: %v: %s", merr, out)
				return
			}
		}
		if err := copyBin(avgwebSo, filepath.Join(dir, "usr/lib/vdr/libvdr-avgweb.so.14")); err != nil {
			labInitError = fmt.Errorf("copy libvdr-avgweb.so.14: %w", err)
			return
		}
		// Generate a 5-second H.264+AAC MPEG-TS recording sample (~3.1 MB CBR via
		// -muxrate 5M so VDR's FileSizeMBafterEdit() returns >= 2 MB for SVDRP EDIT).
		if ffmpeg, err := exec.LookPath("ffmpeg"); err == nil {
			tsCmd := exec.Command(ffmpeg,
				"-hide_banner", "-v", "error",
				"-f", "lavfi", "-i", "testsrc=duration=5:size=320x180:rate=25",
				"-f", "lavfi", "-i", "sine=frequency=440:duration=5",
				"-c:v", "libx264", "-preset", "ultrafast", "-g", "25",
				"-c:a", "aac", "-ar", "48000", "-ac", "2",
				"-muxrate", "5000000", "-f", "mpegts", "pipe:1",
			)
			if ts, err := tsCmd.Output(); err == nil && len(ts) > 1880 {
				labTSBytes = ts
			}
		}
		labBinDir = dir
	})
	if labInitError != nil {
		t.Fatalf("Labor-Binärdateien nicht bereit: %v", labInitError)
	}
	return labBinDir, labTSBytes
}

func findProjectRoot() (string, error) {
	wd, err := os.Getwd()
	if err != nil {
		return "", err
	}
	cur := wd
	for i := 0; i < 6; i++ {
		if _, err := os.Stat(filepath.Join(cur, "work/netboot/vdrsystem/out/ram.gz")); err == nil {
			return cur, nil
		}
		parent := filepath.Dir(cur)
		if parent == cur {
			break
		}
		cur = parent
	}
	return "", fmt.Errorf("Projektordner ab %s nicht gefunden", wd)
}

func copyBin(src, dst string) error {
	raw, err := os.ReadFile(src)
	if err != nil {
		return err
	}
	return os.WriteFile(dst, raw, 0755)
}

func freeTCPPort(t *testing.T) int {
	t.Helper()
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer ln.Close()
	return ln.Addr().(*net.TCPAddr).Port
}

type vdrLab struct {
	t             *testing.T
	dir           string
	binDir        string
	cfgDir        string
	videoDir      string
	svdrpPort     int
	streamdevPort int
	mockCmd       *exec.Cmd
	vdrCmd        *exec.Cmd
	svdrpClient   *svdrp.Client
	authMgr       *auth.Manager
	mediaMgr      *media.Manager
	nasHelper     *nas.Helper
	nasClient     *nas.Client
	httpSrv       *httptest.Server
	pairedClient  *http.Client
	rawClient     *http.Client
}

type labOpts struct {
	withRecording bool
	withEPG       bool
	startVDR      bool
}

func startVDRLab(t *testing.T, opts labOpts) *vdrLab {
	t.Helper()
	binDir, sampleTS := ensureLabAssets(t)
	dir := t.TempDir()
	cfgDir := filepath.Join(dir, "cfg")
	videoDir := filepath.Join(dir, "video")
	cacheDir := filepath.Join(dir, "cache")
	mockDir := filepath.Join(dir, "mock")
	for _, p := range []string{
		filepath.Join(cfgDir, "plugins/epgsearch"),
		filepath.Join(cfgDir, "plugins/streamdev-server"),
		videoDir, cacheDir, mockDir,
	} {
		if err := os.MkdirAll(p, 0755); err != nil {
			t.Fatal(err)
		}
	}
	if raw, err := os.ReadFile(filepath.Join(binDir, "etc/vdr/sources.conf")); err == nil {
		_ = os.WriteFile(filepath.Join(cfgDir, "sources.conf"), raw, 0644)
	}
	_ = os.WriteFile(filepath.Join(cfgDir, "svdrphosts.conf"), []byte("127.0.0.1\n"), 0644)
	_ = os.WriteFile(filepath.Join(cfgDir, "plugins/streamdev-server/streamdevhosts.conf"), []byte("127.0.0.1\n"), 0644)

	svdrpPort := freeTCPPort(t)
	streamdevPort := freeTCPPort(t)

	channels := strings.Join([]string{
		":Favoriten",
		"Das Erste HD;ARD:330000:C0M256:C:6900:5101=27:5102=deu@3;5106=deu@106:5104:0:11100:1:1019:0",
		"ZDF HD;ZDFvision:450000:C0M256:C:6900:6110=27:6120=deu@3;6122=deu@106:6130:0:11110:1:1079:0",
		":TV",
		"3sat HD;ZDFvision:450000:C0M256:C:6900:6510=27:6520=deu@3:6530:0:11150:1:1079:0",
		"arte HD;ZDFvision:450000:C0M256:C:6900:6610=27:6620=deu@3:6630:0:11160:1:1079:0",
		":Radio",
		"DLF;ZDFvision:450000:C0M256:C:6900:0:210=deu@3:0:0:28013:1:1079:0",
		"",
	}, "\n")
	_ = os.WriteFile(filepath.Join(cfgDir, "channels.conf"), []byte(channels), 0644)

	setup := fmt.Sprintf(
		"streamdev-server.HTTPServerPort = %d\nstreamdev-server.StartHTTPServer = 1\nstreamdev-server.MaxClients = 6\nstreamdev-server.AllowSuspend = 1\nstreamdev-server.SuspendMode = 1\n",
		streamdevPort,
	)
	_ = os.WriteFile(filepath.Join(cfgDir, "setup.conf"), []byte(setup), 0644)

	if opts.withEPG {
		now := (time.Now().Unix() / 300) * 300
		epg := fmt.Sprintf(
			"C C-1-1019-11100 Das Erste HD\n"+
				"E 1001 %d 3600 4E FF\nT Tagesschau Extra\nS Aktuelle Nachrichten\nD Nachrichten und Hintergründe aus Berlin.\ne\n"+
				"E 1002 %d 5400 4E FF\nT Tatort: Die Brücke\nS Kriminalfilm\nD Kommissarin ermittelt im Hafen.\ne\nc\n"+
				"C C-1-1079-11110 ZDF HD\n"+
				"E 2001 %d 3600 4E FF\nT Winter in den Alpen\nS Naturdokumentation\nD Beeindruckende Landschaften im Hochgebirge.\ne\n"+
				"E 2002 %d 3600 4E FF\nT heute journal\nS Nachrichtenmagazin\nD Berichte aus Politik und Kultur.\ne\nc\n"+
				"C C-1-1079-11150 3sat HD\n"+
				"E 3001 %d 3600 4E FF\nT Kulturzeit\nS Kulturmagazin\nD Literatur, Film und Theater.\ne\nc\n",
			now-900, now+2700, now-600, now+3000, now-300,
		)
		_ = os.WriteFile(filepath.Join(cfgDir, "epg.data"), []byte(epg), 0644)
	}

	if opts.withRecording && len(sampleTS) > 0 {
		recDir := filepath.Join(videoDir, "Testsendung", "2026-12-26.20.15.1-0.rec")
		if err := os.MkdirAll(recDir, 0755); err != nil {
			t.Fatal(err)
		}
		_ = os.WriteFile(filepath.Join(recDir, "00001.ts"), sampleTS, 0644)
		_ = os.WriteFile(filepath.Join(recDir, "info"), []byte("C C-1-1079-11110 ZDF HD\nT Testsendung\nS Folge 1\nD Beschreibung der Laboraufnahme.\nF 25\nX 5 0B deu HD\n"), 0644)
		gen := exec.Command(filepath.Join(binDir, "usr/bin/vdr"), "--genindex="+recDir)
		gen.Env = append(os.Environ(), "LD_LIBRARY_PATH="+filepath.Join(binDir, "lib/x86_64-linux-gnu"))
		if out, err := gen.CombinedOutput(); err != nil {
			t.Fatalf("vdr --genindex failed: %v: %s", err, out)
		}
	}

	lab := &vdrLab{
		t:             t,
		dir:           dir,
		binDir:        binDir,
		cfgDir:        cfgDir,
		videoDir:      videoDir,
		svdrpPort:     svdrpPort,
		streamdevPort: streamdevPort,
	}

	if opts.startVDR {
		lab.startMockAndVDR()
	}

	// Start avgphone components against this VDR instance
	lab.svdrpClient = svdrp.New(svdrp.Config{
		Addr:           fmt.Sprintf("127.0.0.1:%d", svdrpPort),
		DialTimeout:    1 * time.Second,
		CommandTimeout: 4 * time.Second,
		CacheTTL:       150 * time.Millisecond, // short cache in tests for crisp assertions
	})
	var err error
	lab.authMgr, err = auth.NewManager(filepath.Join(dir, "state"))
	if err != nil {
		t.Fatal(err)
	}
	lab.mediaMgr = media.NewManager(media.Config{
		StreamdevAddr: fmt.Sprintf("127.0.0.1:%d", streamdevPort),
		WorkDir:       filepath.Join(dir, "hls"),
		MaxViewers:    6,
	})
	_ = os.MkdirAll(filepath.Join(dir, "hls"), 0755)

	nasSock := filepath.Join(dir, "nas.sock")
	lab.nasHelper, err = nas.NewHelper(nas.HelperConfig{
		SocketPath:    nasSock,
		PlanDir:       filepath.Join(dir, "nas-plan"),
		SecretPath:    filepath.Join(dir, ".avg-smb"),
		MountDir:      filepath.Join(dir, "nas-mnt"),
		AllowLoopback: true,
		Backend:       &labNASBackend{},
	})
	if err != nil {
		t.Fatal(err)
	}
	if err := lab.nasHelper.Start(); err != nil {
		t.Fatal(err)
	}
	lab.nasClient = nas.NewClient(nasSock, true, func() {
		ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
		defer cancel()
		_, _ = lab.svdrpClient.Do(ctx, "UPDR")
	})

	srv := server.New(server.Config{
		AllowAnyHost: true,
		FontDir:      filepath.Join(binDir, "usr/share/fonts"),
		VideoDir:     lab.videoDir,
		SVDRP:        lab.svdrpClient,
		Auth:         lab.authMgr,
		Media:        lab.mediaMgr,
		NAS:          lab.nasClient,
	})
	lab.httpSrv = httptest.NewServer(srv)
	jar, _ := cookiejar.New(nil)
	lab.pairedClient = &http.Client{Jar: jar, Timeout: 8 * time.Second}
	lab.rawClient = &http.Client{Timeout: 8 * time.Second}

	// Pair lab.pairedClient using PIN
	code, body := lab.doJSON(lab.pairedClient, "POST", "/api/pair", map[string]string{"secret": lab.authMgr.PIN()})
	if code != 200 {
		t.Fatalf("lab pairing failed: %d %s", code, body)
	}

	t.Cleanup(lab.cleanup)
	return lab
}

func (l *vdrLab) startMockAndVDR() {
	l.t.Helper()
	mockDir := filepath.Join(l.dir, "mock")
	if l.mockCmd == nil {
		mockLog := filepath.Join(mockDir, "mock.log")
		lf, _ := os.Create(mockLog)
		l.mockCmd = exec.Command(filepath.Join(l.binDir, "mock_ehd"),
			filepath.Join(mockDir, "ehd.bar"), filepath.Join(mockDir, "ehd.mode"))
		l.mockCmd.Stdout = lf
		l.mockCmd.Stderr = lf
		if err := l.mockCmd.Start(); err != nil {
			l.t.Fatal(err)
		}
		deadline := time.Now().Add(4 * time.Second)
		for time.Now().Before(deadline) {
			if raw, _ := os.ReadFile(mockLog); bytes.Contains(raw, []byte("MOCK_EHD: bereit")) {
				if _, serr := os.Stat(filepath.Join(mockDir, "ehd.bar")); serr == nil {
					break
				}
			}
			time.Sleep(50 * time.Millisecond)
		}
		time.Sleep(100 * time.Millisecond)
	}
	l.startVDRProcess()
}

func (l *vdrLab) startVDRProcess() {
	l.t.Helper()
	mockDir := filepath.Join(l.dir, "mock")
	for attempt := 0; attempt < 2; attempt++ {
		vdrLog, _ := os.Create(filepath.Join(l.dir, "vdr.log"))
		cmd := exec.Command(filepath.Join(l.binDir, "usr/bin/vdr"),
			"-D-", "--no-kbd",
			"-v", l.videoDir,
			"-c", l.cfgDir,
			"--cachedir="+filepath.Join(l.dir, "cache"),
			"--resdir="+l.cfgDir,
			"-E", filepath.Join(l.cfgDir, "epg.data"),
			"-l", "1",
			"-p", fmt.Sprintf("%d", l.svdrpPort),
			"-L", filepath.Join(l.binDir, "usr/lib/vdr"),
			"-P", "reelbox --truecolor 1",
			"-P", "avgweb",
			"-P", "epgsearch",
			"-P", "streamdev-server",
			"-P", "femon",
		)
		cmd.Stdout = vdrLog
		cmd.Stderr = vdrLog
		cmd.Env = append(os.Environ(),
			"HDSHM_BAR1_FILE="+filepath.Join(mockDir, "ehd.bar"),
			"HDSHM_LOCK_FILE="+filepath.Join(mockDir, "hdshm.lock"),
			"LD_LIBRARY_PATH="+filepath.Join(l.binDir, "lib/x86_64-linux-gnu"),
			"TZ=CET-1CEST,M3.5.0/2,M10.5.0/3",
		)
		if err := cmd.Start(); err != nil {
			l.t.Fatal(err)
		}
		l.vdrCmd = cmd

		deadline := time.Now().Add(8 * time.Second)
		for time.Now().Before(deadline) {
			if c, err := net.DialTimeout("tcp", fmt.Sprintf("127.0.0.1:%d", l.svdrpPort), 150*time.Millisecond); err == nil {
				_ = c.Close()
				return
			}
			time.Sleep(100 * time.Millisecond)
		}
		l.killVDR()
		if attempt == 0 {
			time.Sleep(200 * time.Millisecond)
		}
	}
	raw, _ := os.ReadFile(filepath.Join(l.dir, "vdr.log"))
	l.t.Fatalf("VDR started nicht auf Port %d: %s", l.svdrpPort, raw)
}

func (l *vdrLab) killVDR() {
	if l.vdrCmd != nil && l.vdrCmd.Process != nil {
		_ = l.vdrCmd.Process.Signal(syscall.SIGKILL)
		_ = l.vdrCmd.Wait()
		l.vdrCmd = nil
	}
}

func (l *vdrLab) cleanup() {
	if l.httpSrv != nil {
		l.httpSrv.Close()
	}
	if l.mediaMgr != nil {
		l.mediaMgr.Close()
	}
	if l.svdrpClient != nil {
		l.svdrpClient.Close()
	}
	if l.nasHelper != nil {
		l.nasHelper.Close()
	}
	l.killVDR()
	if l.mockCmd != nil && l.mockCmd.Process != nil {
		_ = l.mockCmd.Process.Signal(syscall.SIGKILL)
		_ = l.mockCmd.Wait()
	}
}

func (l *vdrLab) rawSVDRP(cmds ...string) []string {
	l.t.Helper()
	conn, err := net.DialTimeout("tcp", fmt.Sprintf("127.0.0.1:%d", l.svdrpPort), 2*time.Second)
	if err != nil {
		l.t.Fatalf("rawSVDRP dial: %v", err)
	}
	defer conn.Close()
	_ = conn.SetDeadline(time.Now().Add(5 * time.Second))
	rd := bufio.NewReader(conn)
	readResp := func() []string {
		var lines []string
		for {
			line, err := rd.ReadString('\n')
			if err != nil {
				l.t.Fatalf("rawSVDRP read: %v", err)
			}
			line = strings.TrimRight(line, "\r\n")
			lines = append(lines, line)
			if len(line) >= 4 && line[3] == ' ' {
				return lines
			}
		}
	}
	readResp() // greeting
	var last []string
	for _, c := range cmds {
		_, _ = io.WriteString(conn, c+"\r\n")
		last = readResp()
	}
	_, _ = io.WriteString(conn, "QUIT\r\n")
	readResp()
	return last
}

func (l *vdrLab) doJSON(cl *http.Client, method, path string, payload any) (int, string) {
	l.t.Helper()
	var body io.Reader
	if payload != nil {
		b, _ := json.Marshal(payload)
		body = bytes.NewReader(b)
	}
	req, err := http.NewRequest(method, l.httpSrv.URL+path, body)
	if err != nil {
		l.t.Fatal(err)
	}
	req.Header.Set("X-ReelBox", "1")
	req.Header.Set("Origin", l.httpSrv.URL)
	if payload != nil {
		req.Header.Set("Content-Type", "application/json")
	}
	resp, err := cl.Do(req)
	if err != nil {
		l.t.Fatal(err)
	}
	defer resp.Body.Close()
	raw, _ := io.ReadAll(resp.Body)
	return resp.StatusCode, string(raw)
}

type labNASBackend struct{}

func (b *labNASBackend) Check(t nas.Target, password string) (int64, error) { return 200 << 30, nil }
func (b *labNASBackend) Activate(t nas.Target, password string, mountDir string) (int64, error) {
	return 200 << 30, os.MkdirAll(mountDir, 0755)
}
func (b *labNASBackend) Unmount(mountDir string) error { return nil }

// --- 1. Channels & Favorites (App -> VDR and VDR -> App) ---
func TestLabChannelsAndFavoritesBidirectional(t *testing.T) {
	t.Parallel()
	lab := startVDRLab(t, labOpts{startVDR: true})

	// App -> VDR: make channel 3 (3sat HD) a favorite using channel identity.
	code, body := lab.doJSON(lab.pairedClient, "POST", "/api/channels/favorite", map[string]any{
		"identity": map[string]string{"channelId": "C-1-1079-11150", "name": "3sat HD"},
		"favorite": true,
	})
	if code != 200 {
		t.Fatalf("favorite add failed: %d %s", code, body)
	}
	// Verify directly in VDR that 3sat HD is now channel #1 inside :Favoriten.
	vdrLines := lab.rawSVDRP("LSTC :ids :groups")
	if len(vdrLines) < 2 || !strings.Contains(vdrLines[1], "1 C-1-1079-11150 3sat HD") {
		t.Fatalf("VDR did not reflect favorite add: %v", vdrLines)
	}

	// VDR -> App: move channel 4 (arte HD) directly in VDR to position 1.
	lab.rawSVDRP("MOVC 4 1")
	lab.svdrpClient.Invalidate()

	code, body = lab.doJSON(lab.rawClient, "GET", "/api/channels", nil)
	if code != 200 {
		t.Fatalf("GET /api/channels failed: %d %s", code, body)
	}
	var chResp struct {
		Channels []svdrp.Channel `json:"channels"`
	}
	if err := json.Unmarshal([]byte(body), &chResp); err != nil {
		t.Fatal(err)
	}
	if len(chResp.Channels) < 1 || chResp.Channels[0].Name != "arte HD" || !chResp.Channels[0].Favorite {
		t.Fatalf("App did not reflect VDR MOVC change: %+v", chResp.Channels)
	}
}

// --- 2. EPG & Search (VDR -> App) ---
func TestLabEPGAndSearchBidirectional(t *testing.T) {
	t.Parallel()
	lab := startVDRLab(t, labOpts{startVDR: true, withEPG: true})

	// Inject a brand new event directly into VDR via PUTE!
	conn, err := net.DialTimeout("tcp", fmt.Sprintf("127.0.0.1:%d", lab.svdrpPort), 2*time.Second)
	if err != nil {
		t.Fatal(err)
	}
	rd := bufio.NewReader(conn)
	_, _ = rd.ReadString('\n')
	start := time.Now().Unix() + 1800
	_, _ = fmt.Fprintf(conn, "PUTE\r\n")
	_, _ = rd.ReadString('\n')
	_, _ = fmt.Fprintf(conn, "C C-1-1079-11160 arte HD\r\nE 9901 %d 3600 4E FF\r\nT Mitternachtskino Spezial\r\nS Regieklassiker\r\nD Ein seltener Film im Labor.\r\ne\r\nc\r\n.\r\n", start)
	_, _ = rd.ReadString('\n')
	_, _ = fmt.Fprintf(conn, "QUIT\r\n")
	_ = conn.Close()

	lab.svdrpClient.Invalidate()
	code, body := lab.doJSON(lab.rawClient, "GET", "/api/epg?q=Mitternachtskino", nil)
	if code != 200 || !strings.Contains(body, "Mitternachtskino Spezial") {
		t.Fatalf("EPG search did not find PUTE event: %d %s", code, body)
	}
	code, body = lab.doJSON(lab.rawClient, "GET", "/api/epg", nil)
	if code != 200 || !strings.Contains(body, "Winter in den Alpen") {
		t.Fatalf("EPG matrix missing initial events: %d %s", code, body)
	}
}

// --- 3. Timers (App -> VDR and VDR -> App) ---
func TestLabTimersBidirectional(t *testing.T) {
	t.Parallel()
	lab := startVDRLab(t, labOpts{startVDR: true, withEPG: true})

	// App -> VDR: create timer
	tomorrow := time.Now().Add(24 * time.Hour).Format("2006-01-02")
	code, body := lab.doJSON(lab.pairedClient, "POST", "/api/timers", map[string]any{
		"channelId": "C-1-1079-11110",
		"day":       tomorrow,
		"start":     "2015",
		"stop":      "2145",
		"title":     "Abendfilm",
	})
	if code != 201 {
		t.Fatalf("create timer failed: %d %s", code, body)
	}
	var created struct {
		ID    int    `json:"id"`
		Check string `json:"check"`
	}
	_ = json.Unmarshal([]byte(body), &created)
	if created.ID <= 0 || created.Check == "" {
		t.Fatalf("expected timer ID and check, got %+v (%s)", created, body)
	}
	// Verify directly in VDR
	vdrTimers := strings.Join(lab.rawSVDRP("LSTT ID"), "\n")
	if !strings.Contains(vdrTimers, "Abendfilm") {
		t.Fatalf("VDR missing created timer: %s", vdrTimers)
	}

	// App -> VDR: toggle timer OFF and verify in VDR (using ID + full check line)
	code, body = lab.doJSON(lab.pairedClient, "PUT", "/api/timers", map[string]any{
		"id":     created.ID,
		"check":  created.Check,
		"toggle": "off",
	})
	if code != 200 {
		t.Fatalf("toggle timer failed: %d %s", code, body)
	}
	var updated struct {
		ID    int    `json:"id"`
		Check string `json:"check"`
	}
	_ = json.Unmarshal([]byte(body), &updated)
	vdrTimers = strings.Join(lab.rawSVDRP("LSTT ID"), "\n")
	if !strings.Contains(vdrTimers, fmt.Sprintf("%d 0:C-1-1079-11110:", created.ID)) {
		t.Fatalf("VDR did not deactivate timer: %s", vdrTimers)
	}

	// VDR -> App: create a second timer directly in VDR via SVDRP NEWT
	lab.rawSVDRP(fmt.Sprintf("NEWT 1:C-1-1019-11100:%s:2200:2300:50:99:VDRDirekt:", tomorrow))
	lab.svdrpClient.Invalidate()
	code, body = lab.doJSON(lab.rawClient, "GET", "/api/timers", nil)
	if code != 200 || !strings.Contains(body, "VDRDirekt") {
		t.Fatalf("App missing timer created directly in VDR: %d %s", code, body)
	}

	// App -> VDR: stale old check line MUST fail (409), updated check line succeeds!
	code, body = lab.doJSON(lab.pairedClient, "DELETE", "/api/timers", map[string]any{
		"id":    created.ID,
		"check": created.Check,
	})
	if code != http.StatusConflict {
		t.Fatalf("delete with stale check line MUST fail 409, got %d %s", code, body)
	}
	code, body = lab.doJSON(lab.pairedClient, "DELETE", "/api/timers", map[string]any{
		"id":    updated.ID,
		"check": updated.Check,
	})
	if code != 200 {
		t.Fatalf("delete timer failed: %d %s", code, body)
	}
	vdrTimers = strings.Join(lab.rawSVDRP("LSTT ID"), "\n")
	if strings.Contains(vdrTimers, "Abendfilm") {
		t.Fatalf("VDR still has deleted timer: %s", vdrTimers)
	}
}

// --- 4. Search Timers via epgsearch (App -> VDR and VDR -> App) ---
func TestLabSearchTimersBidirectional(t *testing.T) {
	t.Parallel()
	lab := startVDRLab(t, labOpts{startVDR: true, withEPG: true})

	// App -> VDR: create search timer via epgsearch
	code, body := lab.doJSON(lab.pairedClient, "POST", "/api/searchtimers", map[string]any{
		"query":       "Tatort",
		"mode":        0,
		"useTitle":    true,
		"useSubtitle": true,
		"active":      true,
		"marginStart": 3,
		"marginStop":  12,
	})
	if code != 201 {
		t.Fatalf("create search timer failed: %d %s", code, body)
	}
	var stResp struct {
		ID int `json:"id"`
	}
	_ = json.Unmarshal([]byte(body), &stResp)
	if stResp.ID < 0 {
		t.Fatalf("invalid search timer ID: %s", body)
	}
	// Verify directly in VDR epgsearch
	lsts := strings.Join(lab.rawSVDRP("PLUG epgsearch LSTS"), "\n")
	if !strings.Contains(lsts, ":Tatort:") {
		t.Fatalf("epgsearch missing created search timer: %s", lsts)
	}

	// Preview matches via epgsearch QRYS
	code, body = lab.doJSON(lab.rawClient, "GET", fmt.Sprintf("/api/searchtimers/%d/preview", stResp.ID), nil)
	if code != 200 || !strings.Contains(body, "Tatort: Die Brücke") {
		t.Fatalf("epgsearch preview failed: %d %s", code, body)
	}

	// VDR -> App: add search timer directly via SVDRP PLUG epgsearch NEWS
	lab.rawSVDRP("PLUG epgsearch NEWS 0:Kulturzeit:0:::0:0:0:0:1:1:1:0:::1:0:0:1::50:99:2:10:0:0:0::1:0:1:1:1:0:0:0:0:0:0")
	lab.svdrpClient.Invalidate()
	code, body = lab.doJSON(lab.rawClient, "GET", "/api/searchtimers", nil)
	if code != 200 || !strings.Contains(body, "Kulturzeit") {
		t.Fatalf("App missing epgsearch rule created in VDR: %d %s", code, body)
	}

	// App -> VDR: delete search timer using identity
	code, body = lab.doJSON(lab.pairedClient, "DELETE", fmt.Sprintf("/api/searchtimers/%d", stResp.ID), map[string]any{
		"identity": map[string]string{"query": "Tatort", "directory": ""},
	})
	if code != 200 {
		t.Fatalf("delete search timer failed: %d %s", code, body)
	}
	lsts = strings.Join(lab.rawSVDRP("PLUG epgsearch LSTS"), "\n")
	if strings.Contains(lsts, ":Tatort:") {
		t.Fatalf("epgsearch still contains deleted search timer: %s", lsts)
	}
}

// --- 5. Recordings: streamdev playback, shared resume, marks, cut (EDIT), rename (MOVR), delete (DELR) ---
func TestLabRecordingsBidirectional(t *testing.T) {
	t.Parallel()
	lab := startVDRLab(t, labOpts{startVDR: true, withRecording: true})

	// List recordings
	code, body := lab.doJSON(lab.rawClient, "GET", "/api/recordings", nil)
	if code != 200 || !strings.Contains(body, "Testsendung") {
		t.Fatalf("GET /api/recordings failed: %d %s", code, body)
	}
	var listResp struct {
		Recordings []server.RecordingDetail `json:"recordings"`
	}
	if err := json.Unmarshal([]byte(body), &listResp); err != nil || len(listResp.Recordings) != 1 {
		t.Fatalf("parse recordings failed: %v (%s)", err, body)
	}
	recFile := listResp.Recordings[0].FileName
	recPath := filepath.Join(lab.videoDir, "Testsendung", "2026-12-26.20.15.1-0.rec")
	if recFile != recPath {
		t.Fatalf("expected fileName %q, got %q", recPath, recFile)
	}

	// Streamdev recording playback (unpaired viewer, keyed solely by full fileName!)
	code, body = lab.doJSON(lab.rawClient, "POST", "/api/watch", map[string]any{
		"kind": "recording", "fileName": recFile, "startSec": 0,
	})
	if code != 200 {
		t.Fatalf("POST /api/watch recording failed: %d %s", code, body)
	}
	var sess media.SessionInfo
	_ = json.Unmarshal([]byte(body), &sess)
	m3uResp, err := lab.rawClient.Get(lab.httpSrv.URL + sess.Playlist)
	if err != nil {
		t.Fatal(err)
	}
	m3uBody, _ := io.ReadAll(m3uResp.Body)
	m3uResp.Body.Close()
	if m3uResp.StatusCode != 200 || !strings.Contains(string(m3uBody), "#EXTM3U") {
		t.Fatalf("recording HLS playlist failed: %d %s", m3uResp.StatusCode, m3uBody)
	}
	lab.doJSON(lab.rawClient, "DELETE", "/api/watch/"+sess.ID, nil)

	// Shared Resume: App -> VDR (via PLUG avgweb RESUMER)
	code, body = lab.doJSON(lab.pairedClient, "PUT", "/api/recordings/resume", map[string]any{
		"fileName": recFile,
		"seconds":  2.0,
	})
	if code != 200 {
		t.Fatalf("PUT resume failed: %d %s", code, body)
	}
	rawResume, err := os.ReadFile(filepath.Join(recPath, "resume"))
	if err != nil || strings.TrimSpace(string(rawResume)) != "I 50" {
		t.Fatalf("VDR .rec/resume expected 'I 50', got %q err=%v", rawResume, err)
	}

	// Shared Resume: VDR -> App (TV writes I 75 -> Browser reads 3.0s)
	if err := os.WriteFile(filepath.Join(recPath, "resume"), []byte("I 75\n"), 0644); err != nil {
		t.Fatal(err)
	}
	lab.rawSVDRP("UPDR")
	time.Sleep(250 * time.Millisecond)
	lab.svdrpClient.Invalidate()
	code, body = lab.doJSON(lab.rawClient, "GET", "/api/recordings", nil)
	if code != 200 || !strings.Contains(body, `"resumeSeconds":3`) {
		t.Fatalf("App did not read VDR TV resume position: %d %s", code, body)
	}

	// Marks & VDR Cut (PLUG avgweb MARKSR + CUTR): App -> VDR
	code, body = lab.doJSON(lab.pairedClient, "PUT", "/api/recordings/marks", map[string]any{
		"fileName": recFile,
		"marks": []map[string]any{
			{"seconds": 0.0, "comment": "Start"},
			{"seconds": 4.0, "comment": "Ende"},
		},
	})
	if code != 200 {
		t.Fatalf("PUT marks failed: %d %s", code, body)
	}
	rawMarks, err := os.ReadFile(filepath.Join(recPath, "marks"))
	if err != nil || !strings.Contains(string(rawMarks), "0:00:00.") || !strings.Contains(string(rawMarks), "Start") || !strings.Contains(string(rawMarks), "Ende") {
		t.Fatalf("VDR .rec/marks unexpected: %q err=%v", rawMarks, err)
	}
	code, body = lab.doJSON(lab.pairedClient, "POST", "/api/recordings/cut", map[string]any{
		"fileName": recFile,
	})
	if code != 202 {
		t.Fatalf("POST cut failed: %d %s", code, body)
	}
	// Wait briefly for VDR cutter to finish the 4s cut and produce %Testsendung
	deadline := time.Now().Add(8 * time.Second)
	cutFound := false
	for time.Now().Before(deadline) {
		lstr := strings.Join(lab.rawSVDRP("LSTR"), "\n")
		if strings.Contains(lstr, "%Testsendung") {
			cutFound = true
			break
		}
		time.Sleep(150 * time.Millisecond)
	}
	if !cutFound {
		t.Fatalf("VDR cutter did not produce %%Testsendung: %v", lab.rawSVDRP("LSTR"))
	}

	// Rename: App -> VDR (PLUG avgweb MOVR); wait until VDR cutter finishes fdatasync on RAID1 and releases recording.
	renDeadline := time.Now().Add(15 * time.Second)
	for {
		code, body = lab.doJSON(lab.pairedClient, "POST", "/api/recordings/rename", map[string]any{
			"fileName": recFile,
			"name":     "Doku~Umbenannt",
		})
		if code == 200 || !strings.Contains(body, `"in_use"`) || time.Now().After(renDeadline) {
			break
		}
		time.Sleep(150 * time.Millisecond)
	}
	if code != 200 {
		t.Fatalf("rename failed: %d %s", code, body)
	}
	if lstr := strings.Join(lab.rawSVDRP("LSTR"), "\n"); !strings.Contains(lstr, "Doku~Umbenannt") {
		t.Fatalf("VDR missing renamed recording: %s", lstr)
	}

	// Rename: VDR -> App (direct SVDRP MOVR appears in App with new fileName).
	// Note: Right after a cut finishes, VDR's main loop displays the 5s OSD toast
	// "Editing process finished" inside Skins.ProcessQueuedMessages(), during which
	// MainThreadHook is paused and avgweb cleanly reports 503 main_thread_timeout.
	lab.rawSVDRP("MOVR 1 Doku~DirektVDR")
	getDeadline := time.Now().Add(8 * time.Second)
	for {
		lab.svdrpClient.Invalidate()
		code, body = lab.doJSON(lab.rawClient, "GET", "/api/recordings", nil)
		if code != http.StatusServiceUnavailable || !strings.Contains(body, "main_thread_timeout") || time.Now().After(getDeadline) {
			break
		}
		time.Sleep(500 * time.Millisecond)
	}
	if code != 200 || !strings.Contains(body, "DirektVDR") {
		t.Fatalf("App missing recording renamed directly in VDR: %d %s", code, body)
	}
	_ = json.Unmarshal([]byte(body), &listResp)
	var direktFile string
	for _, r := range listResp.Recordings {
		if strings.Contains(r.RawTitle, "DirektVDR") {
			direktFile = r.FileName
		}
	}
	if direktFile == "" {
		t.Fatalf("could not find DirektVDR fileName in %s", body)
	}

	// Delete: App -> VDR (PLUG avgweb DELR) using full fileName
	code, body = lab.doJSON(lab.pairedClient, "DELETE", "/api/recordings", map[string]any{
		"fileName": direktFile,
	})
	if code != 200 {
		t.Fatalf("delete recording failed: %d %s", code, body)
	}
	if lstr := strings.Join(lab.rawSVDRP("LSTR"), "\n"); strings.Contains(lstr, "DirektVDR") {
		t.Fatalf("VDR still lists deleted recording: %s", lstr)
	}
}

// --- 6. Unpaired client can watch, CANNOT modify anything ---
func TestLabUnpairedCannotModifyAnything(t *testing.T) {
	t.Parallel()
	lab := startVDRLab(t, labOpts{startVDR: true, withEPG: true, withRecording: true})

	// Read-only watching works without pairing
	for _, path := range []string{"/tv", "/", "/api/channels", "/api/epg", "/api/timers", "/api/searchtimers", "/api/recordings", "/api/status", "/tv.m3u"} {
		code, _ := lab.doJSON(lab.rawClient, "GET", path, nil)
		if code != 200 {
			t.Fatalf("unpaired GET %s should succeed, got %d", path, code)
		}
	}

	// Every mutating endpoint MUST return 401 Unauthorized without pairing cookie!
	mutations := []struct {
		method, path string
		body         any
	}{
		{"POST", "/api/key", map[string]string{"key": "Ok"}},
		{"POST", "/api/volume", map[string]string{"value": "+"}},
		{"POST", "/api/channel/tune", map[string]string{"channel": "2"}},
		{"POST", "/api/channels/favorite", map[string]any{"channelNumber": 3, "favorite": true}},
		{"POST", "/api/channels/move", map[string]any{"from": 3, "to": 1}},
		{"POST", "/api/timers", map[string]any{"channelId": "C-1-1079-11110", "day": "2026-12-30", "start": "2015", "stop": "2100", "title": "Hack"}},
		{"PUT", "/api/timers/1", map[string]any{"toggle": "off"}},
		{"DELETE", "/api/timers/1", nil},
		{"POST", "/api/searchtimers", map[string]any{"query": "Hack"}},
		{"PUT", "/api/searchtimers/0", map[string]any{"toggle": "off"}},
		{"DELETE", "/api/searchtimers/0", nil},
		{"POST", "/api/recordings/1/rename", map[string]string{"name": "Hack"}},
		{"PUT", "/api/recordings/1/marks", map[string]any{"marks": []any{}}},
		{"POST", "/api/recordings/1/cut", map[string]any{}},
		{"PUT", "/api/recordings/1/resume", map[string]any{"seconds": 10}},
		{"DELETE", "/api/recordings/1", nil},
		{"POST", "/api/nas", map[string]any{"action": "local"}},
	}
	for _, m := range mutations {
		code, body := lab.doJSON(lab.rawClient, m.method, m.path, m.body)
		if code != http.StatusUnauthorized {
			t.Fatalf("unpaired %s %s MUST return 401, got %d (%s)", m.method, m.path, code, body)
		}
	}

	// Verify VDR has zero timers & zero search timers & recording still named Testsendung
	if timers := strings.Join(lab.rawSVDRP("LSTT ID"), "\n"); !strings.Contains(timers, "550 No timers") {
		t.Fatalf("unpaired calls modified timers: %s", timers)
	}
	if lstr := strings.Join(lab.rawSVDRP("LSTR"), "\n"); !strings.Contains(lstr, "Testsendung") {
		t.Fatalf("unpaired calls modified recordings: %s", lstr)
	}
}

// --- 7. VDR Unreachable, Start, Crash/Kill, and Automatic Reconnect + Remote/Status ---
func TestLabVDRRestartUnreachableRemoteAndStatus(t *testing.T) {
	t.Parallel()
	// Start WITHOUT VDR first -> verify clean offline handling
	lab := startVDRLab(t, labOpts{startVDR: false, withEPG: true, withRecording: true})

	code, body := lab.doJSON(lab.rawClient, "GET", "/api/status", nil)
	if code != 200 || !strings.Contains(body, `"vdrOnline":false`) {
		t.Fatalf("expected vdrOnline:false when VDR unreachable, got %d %s", code, body)
	}
	code, _ = lab.doJSON(lab.rawClient, "GET", "/api/channels", nil)
	if code != http.StatusServiceUnavailable {
		t.Fatalf("expected 503 when VDR unreachable, got %d", code)
	}

	// Now start real VDR -> app must connect automatically!
	lab.startMockAndVDR()
	lab.svdrpClient.Invalidate()

	code, body = lab.doJSON(lab.pairedClient, "GET", "/api/status", nil)
	if code != 200 || !strings.Contains(body, `"vdrOnline":true`) || !strings.Contains(body, `"vdrVersion":"2.8.4"`) || !strings.Contains(body, `"healthy"`) {
		t.Fatalf("expected healthy VDR 2.8.4 status, got %d %s", code, body)
	}

	// Remote keys & volume via priority SVDRP queue
	code, body = lab.doJSON(lab.pairedClient, "POST", "/api/key", map[string]string{"key": "Ok"})
	if code != 200 {
		t.Fatalf("HITK Ok failed: %d %s", code, body)
	}
	code, body = lab.doJSON(lab.pairedClient, "POST", "/api/volume", map[string]string{"value": "+"})
	if code != 200 {
		t.Fatalf("VOLU + failed: %d %s", code, body)
	}

	// Kill VDR abruptly (SIGKILL) -> app must report offline cleanly without hanging
	lab.killVDR()
	lab.svdrpClient.Invalidate()
	code, body = lab.doJSON(lab.rawClient, "GET", "/api/status", nil)
	if code != 200 || !strings.Contains(body, `"vdrOnline":false`) {
		t.Fatalf("expected vdrOnline:false after VDR crash, got %d %s", code, body)
	}

	// Restart VDR on same port -> app must auto-reconnect!
	lab.startVDRProcess()
	lab.svdrpClient.Invalidate()
	code, body = lab.doJSON(lab.rawClient, "GET", "/api/channels", nil)
	if code != 200 || !strings.Contains(body, "ZDF HD") {
		t.Fatalf("expected auto-reconnect after VDR restart, got %d %s", code, body)
	}
}

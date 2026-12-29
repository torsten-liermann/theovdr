// SPDX-License-Identifier: GPL-2.0-only
package server

import (
	"bufio"
	"encoding/json"
	"io"
	"net"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"time"

	"vdrsystem.local/avgphone/auth"
	"vdrsystem.local/avgphone/media"
	"vdrsystem.local/avgphone/svdrp"
)

func startMockSVDRPForStatus(t *testing.T) (string, func()) {
	t.Helper()
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	done := make(chan struct{})
	go func() {
		defer close(done)
		for {
			conn, err := ln.Accept()
			if err != nil {
				return
			}
			go func(c net.Conn) {
				defer c.Close()
				_, _ = io.WriteString(c, "220 reelbox SVDRP VideoDiskRecorder 2.8.4; Sun Dec 27 07:37:58 2026; UTF-8\r\n")
				sc := bufio.NewScanner(c)
				for sc.Scan() {
					cmd := strings.TrimSpace(sc.Text())
					switch {
					case cmd == "QUIT":
						_, _ = io.WriteString(c, "221 reelbox closing connection\r\n")
						return
					case cmd == "PING":
						time.Sleep(15 * time.Millisecond)
						_, _ = io.WriteString(c, "250 reelbox is alive\r\n")
					case cmd == "PLUG":
						_, _ = io.WriteString(c, "214-Available plugins:\r\n214-reelbox v3.3.3 - ReelBox plugin\r\n214-mcli v1.0.1 - NetCeiver Client Application\r\n214 End of plugin list\r\n")
					case cmd == "CHAN":
						_, _ = io.WriteString(c, "250 1 ZDF HD\r\n")
					case cmd == "STAT DISK":
						_, _ = io.WriteString(c, "250 511MB 511MB 0%\r\n")
					case cmd == "PLUG reelbox STATUS":
						_, _ = io.WriteString(c, "900 state=healthy stalls=0 recoveries=0 stage=keine hdc=1 hdp=1 pts=100 stc=100 stream_rw=10/10\r\n")
					case cmd == "PLUG mcli GETTC":
						// Authentic mcli SVDRP reply uses code 215, NOT 900!
						_, _ = io.WriteString(c, "215-DVB_C_DEVICES=3\r\n215-DVB_S_DEVICES=0\r\n215-DVB_S2_DEVICES=0\r\n215 DVB_T_DEVICES=0\r\n")
					case cmd == "PLUG mcli CAMS":
						_, _ = io.WriteString(c, "900 {\"netceivers\":1,\"slots\":[{\"slot\":1,\"label\":\"Oberer Schacht\",\"status\":\"missing\",\"statusText\":\"kein Modul\",\"module\":\"\",\"useSids\":0,\"maxSids\":4},{\"slot\":0,\"label\":\"Unterer Schacht\",\"status\":\"ready\",\"statusText\":\"bereit\",\"module\":\"Troja 3.19\",\"useSids\":0,\"maxSids\":4}]}\r\n")
					case cmd == "LSTD":
						_, _ = io.WriteString(c, "250-1 [DP] \r\n250-2 [--] netceiver 2\r\n250-3 [--] netceiver 3\r\n250-4 [--] netceiver 4\r\n250-5 [--] \r\n250 6 [--] \r\n")
					case strings.HasPrefix(cmd, "PLUG femon STAT 1"), strings.HasPrefix(cmd, "PLUG femon STAT 2"), strings.HasPrefix(cmd, "PLUG femon STAT 3"):
						_, _ = io.WriteString(c, "900 Status LOCKED:SIGNAL:CARRIER:VITERBI:SYNC on device #1\r\n")
					case strings.HasPrefix(cmd, "PLUG femon STRG 1"), strings.HasPrefix(cmd, "PLUG femon STRG 2"), strings.HasPrefix(cmd, "PLUG femon STRG 3"):
						_, _ = io.WriteString(c, "900 91 on device #1\r\n")
					case strings.HasPrefix(cmd, "PLUG femon QUAL 1"), strings.HasPrefix(cmd, "PLUG femon QUAL 2"), strings.HasPrefix(cmd, "PLUG femon QUAL 3"):
						_, _ = io.WriteString(c, "900 97 on device #1\r\n")
					case strings.HasPrefix(cmd, "PLUG femon SGNL"), strings.HasPrefix(cmd, "PLUG femon CNRA"):
						_, _ = io.WriteString(c, "900 0,00 dBm on device #1\r\n")
					case strings.HasPrefix(cmd, "PLUG femon "):
						_, _ = io.WriteString(c, "901 not available\r\n")
					case strings.HasPrefix(cmd, "PLUG avgweb "):
						_, _ = io.WriteString(c, "900 {\"seq\":1,\"count\":0}\r\n")
					default:
						_, _ = io.WriteString(c, "500 unknown\r\n")
					}
				}
			}(conn)
		}
	}()
	return ln.Addr().String(), func() {
		_ = ln.Close()
		<-done
	}
}

func TestStatusMcli215AndHalfCloseHTTP10(t *testing.T) {
	svdrpAddr, stopSVDRP := startMockSVDRPForStatus(t)
	defer stopSVDRP()

	cl := svdrp.New(svdrp.Config{
		Addr:           svdrpAddr,
		DialTimeout:    time.Second,
		CommandTimeout: 2 * time.Second,
		IdleTimeout:    5 * time.Second,
		CacheTTL:       50 * time.Millisecond,
	})
	defer cl.Close()

	authMgr, err := auth.NewManager(t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	mediaMgr := media.NewManager(media.Config{WorkDir: t.TempDir()})
	defer mediaMgr.Close()

	srv := New(Config{
		AllowAnyHost: true,
		VideoDir:     t.TempDir(),
		SVDRP:        cl,
		Auth:         authMgr,
		Media:        mediaMgr,
	})
	ts := httptest.NewServer(srv)
	defer ts.Close()

	// 1. Simulate BusyBox `printf 'GET /api/status HTTP/1.0\r\n...' | nc` which half-closes TCP write immediately!
	addr := strings.TrimPrefix(ts.URL, "http://")
	conn, err := net.DialTimeout("tcp", addr, time.Second)
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	_, err = io.WriteString(conn, "GET /api/status HTTP/1.0\r\nHost: "+addr+"\r\n\r\n")
	if err != nil {
		t.Fatal(err)
	}
	if tc, ok := conn.(*net.TCPConn); ok {
		_ = tc.CloseWrite()
	}
	_ = conn.SetReadDeadline(time.Now().Add(3 * time.Second))
	rawResp, err := io.ReadAll(conn)
	if err != nil {
		t.Fatal(err)
	}
	respStr := string(rawResp)
	parts := strings.SplitN(respStr, "\r\n\r\n", 2)
	if len(parts) != 2 {
		t.Fatalf("unexpected raw HTTP response: %q", respStr)
	}

	var st struct {
		Ready     bool              `json:"ready"`
		VDROnline bool              `json:"vdrOnline"`
		VDRError  string            `json:"vdrError"`
		Card      map[string]string `json:"card"`
		MCLI      string            `json:"mcli"`
		Cams      []camSlotStatus   `json:"cams"`
		Tuners    []tunerStatus     `json:"tuners"`
	}
	if err := json.Unmarshal([]byte(parts[1]), &st); err != nil {
		t.Fatalf("unmarshal status JSON failed: %v (body=%s)", err, parts[1])
	}
	if !st.VDROnline || !st.Ready {
		t.Fatalf("half-close HTTP/1.0 /api/status failed: vdrOnline=%v ready=%v err=%q card=%v",
			st.VDROnline, st.Ready, st.VDRError, st.Card)
	}
	if st.Card["state"] != "healthy" {
		t.Fatalf("expected card.state=healthy, got %q (card=%v)", st.Card["state"], st.Card)
	}
	if !strings.Contains(st.MCLI, "DVB_C_DEVICES=3") {
		t.Fatalf("expected mcli to contain DVB_C_DEVICES=3 (from SVDRP 215), got %q", st.MCLI)
	}
	if len(st.Cams) != 2 || st.Cams[0].Label != "Oberer Schacht" || st.Cams[0].StatusText != "kein Modul" ||
		st.Cams[1].Label != "Unterer Schacht" || st.Cams[1].Module != "Troja 3.19" || st.Cams[1].StatusText != "bereit" {
		t.Fatalf("unexpected cams in status: %+v", st.Cams)
	}
	// Empty placeholder LSTD slots (#5, #6 without name/status/signal) should not clutter tuners.
	for _, tn := range st.Tuners {
		if !tn.Decoder && tn.Name == "" {
			t.Fatalf("unexpected unnamed empty tuner slot in status: %+v", tn)
		}
	}

	// 2. Also check normal HTTP/1.1 GET /api/status
	res, err := http.Get(ts.URL + "/api/status")
	if err != nil {
		t.Fatal(err)
	}
	defer res.Body.Close()
	body, _ := io.ReadAll(res.Body)
	if !strings.Contains(string(body), `"state":"healthy"`) || !strings.Contains(string(body), `DVB_C_DEVICES=3`) {
		t.Fatalf("HTTP/1.1 /api/status missing healthy card or DVB_C_DEVICES=3: %s", string(body))
	}
}

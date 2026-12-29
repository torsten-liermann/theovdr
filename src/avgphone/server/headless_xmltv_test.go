// SPDX-License-Identifier: GPL-2.0-only
package server

import (
	"bufio"
	"encoding/xml"
	"fmt"
	"net"
	"net/http"
	"net/http/httptest"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"vdrsystem.local/avgphone/auth"
	"vdrsystem.local/avgphone/media"
	"vdrsystem.local/avgphone/svdrp"
)

func startHeadlessFakeSVDRP(t *testing.T, lsttResp string) string {
	t.Helper()
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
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
					cmd := strings.ToUpper(strings.TrimSpace(sc.Text()))
					switch {
					case strings.HasPrefix(cmd, "LSTC"):
						_, _ = fmt.Fprintf(conn, "250-0 :Fernsehen\r\n")
						_, _ = fmt.Fprintf(conn, "250-1 C-1-1051-10301 Das Erste HD;ARD:386000:C0M256:C:6900:5101=27:5102=deu@3:0:0:10301:1:1051:0\r\n")
						_, _ = fmt.Fprintf(conn, "250-0 :Radio\r\n")
						_, _ = fmt.Fprintf(conn, "250 2 C-1-1079-28013 Deutschlandfunk;DRadio:450000:C0M256:C:6900:0:410=deu@3:0:0:28013:1:1079:0\r\n")
					case cmd == "LSTE":
						_, _ = fmt.Fprintf(conn, "215-C C-1-1051-10301 Das Erste HD\r\n")
						_, _ = fmt.Fprintf(conn, "215-E 1001 1766865600 900 4E 0\r\n")
						_, _ = fmt.Fprintf(conn, "215-T Tagesschau\r\n")
						_, _ = fmt.Fprintf(conn, "215-S Nachrichten\r\n")
						_, _ = fmt.Fprintf(conn, "215-D Aktuelle Meldungen|aus aller Welt\r\n")
						_, _ = fmt.Fprintf(conn, "215-e\r\n")
						_, _ = fmt.Fprintf(conn, "215-c\r\n")
						_, _ = fmt.Fprintf(conn, "215 End of EPG data\r\n")
					case cmd == "PLUG MCLI GETTC":
						_, _ = fmt.Fprintf(conn, "215 DVB_C_DEVICES=3\r\n")
					case cmd == "LSTT":
						_, _ = fmt.Fprintf(conn, "%s\r\n", lsttResp)
					case cmd == "QUIT":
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
	return ln.Addr().String()
}

func TestM3UXMLTVAndNetworkOnlyMode(t *testing.T) {
	addr := startHeadlessFakeSVDRP(t, "550 No timers defined")
	sv := svdrp.New(svdrp.Config{Addr: addr, DialTimeout: time.Second, CommandTimeout: time.Second})
	defer sv.Close()

	td := t.TempDir()
	authMgr, err := auth.NewManager(td)
	if err != nil {
		t.Fatal(err)
	}
	mediaMgr := media.NewManager(media.Config{StreamdevAddr: "127.0.0.1:1", WorkDir: td})
	defer mediaMgr.Close()

	modeFile := filepath.Join(td, "netzmodus")
	srv := New(Config{
		AllowAnyHost: true,
		ModeFile:     modeFile,
		SVDRP:        sv,
		Auth:         authMgr,
		Media:        mediaMgr,
	})

	// 1. M3U playlist links XMLTV and carries tvg-id, tvg-chno, group-title, radio="true"
	reqM3U := httptest.NewRequest(http.MethodGet, "http://192.168.1.50:8089/tv.m3u", nil)
	reqM3U.RemoteAddr = "127.0.0.1:40000"
	recM3U := httptest.NewRecorder()
	srv.ServeHTTP(recM3U, reqM3U)
	if recM3U.Code != http.StatusOK {
		t.Fatalf("M3U status=%d body=%s", recM3U.Code, recM3U.Body.String())
	}
	m3u := recM3U.Body.String()
	if !strings.Contains(m3u, `#EXTM3U url-tvg="http://192.168.1.50:8089/epg.xml"`) {
		t.Fatalf("M3U missing url-tvg header: %s", m3u)
	}
	if !strings.Contains(m3u, `tvg-id="C-1-1051-10301" tvg-chno="1"`) || !strings.Contains(m3u, `radio="true"`) {
		t.Fatalf("M3U missing channel attrs: %s", m3u)
	}

	// 2. XMLTV (/epg.xml) produces valid XML matching M3U channel IDs
	reqXML := httptest.NewRequest(http.MethodGet, "http://192.168.1.50:8089/epg.xml", nil)
	reqXML.RemoteAddr = "127.0.0.1:40001"
	recXML := httptest.NewRecorder()
	srv.ServeHTTP(recXML, reqXML)
	if recXML.Code != http.StatusOK {
		t.Fatalf("XMLTV status=%d body=%s", recXML.Code, recXML.Body.String())
	}
	var parsed xmltvDoc
	if err := xml.Unmarshal(recXML.Body.Bytes(), &parsed); err != nil {
		t.Fatalf("invalid XMLTV: %v\n%s", err, recXML.Body.String())
	}
	if len(parsed.Channels) != 2 || len(parsed.Programmes) != 1 {
		t.Fatalf("unexpected XMLTV counts: ch=%d prog=%d", len(parsed.Channels), len(parsed.Programmes))
	}
	if parsed.Programmes[0].Channel != "C-1-1051-10301" || parsed.Programmes[0].Title.Value != "Tagesschau" {
		t.Fatalf("unexpected XMLTV programme: %+v", parsed.Programmes[0])
	}

	// 3. Mode GET + POST switch to "network-only" (paired + CSRF)
	tok, _, err := authMgr.Pair("127.0.0.1", authMgr.PIN())
	if err != nil {
		t.Fatal(err)
	}
	reqSet := httptest.NewRequest(http.MethodPost, "http://127.0.0.1:8089/api/mode", strings.NewReader(`{"mode":"network-only"}`))
	reqSet.RemoteAddr = "127.0.0.1:40002"
	reqSet.Header.Set("X-ReelBox", "1")
	reqSet.AddCookie(&http.Cookie{Name: auth.CookieName, Value: tok})
	recSet := httptest.NewRecorder()
	srv.ServeHTTP(recSet, reqSet)
	if recSet.Code != http.StatusOK {
		t.Fatalf("POST /api/mode failed: %d %s", recSet.Code, recSet.Body.String())
	}

	reqGet := httptest.NewRequest(http.MethodGet, "http://127.0.0.1:8089/api/mode", nil)
	reqGet.RemoteAddr = "127.0.0.1:40003"
	recGet := httptest.NewRecorder()
	srv.ServeHTTP(recGet, reqGet)
	if recGet.Code != http.StatusOK || !strings.Contains(recGet.Body.String(), `"networkOnly":true`) || !strings.Contains(recGet.Body.String(), `"tunerCount":3`) {
		t.Fatalf("GET /api/mode unexpected: %d %s", recGet.Code, recGet.Body.String())
	}
}

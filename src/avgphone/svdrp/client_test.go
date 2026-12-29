// SPDX-License-Identifier: GPL-2.0-only
package svdrp

import (
	"bufio"
	"context"
	"fmt"
	"net"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

type fakeSVDRP struct {
	ln       net.Listener
	mu       sync.Mutex
	handler  func(cmd string) string
	conns    atomic.Int32
	commands []string
	wg       sync.WaitGroup
}

func startFakeSVDRP(t *testing.T, handler func(cmd string) string) *fakeSVDRP {
	t.Helper()
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	f := &fakeSVDRP{ln: ln, handler: handler}
	f.wg.Add(1)
	go func() {
		defer f.wg.Done()
		for {
			c, err := ln.Accept()
			if err != nil {
				return
			}
			f.conns.Add(1)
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
						_, _ = conn.Write([]byte("221 fake closing\r\n"))
						return
					}
					resp := h(cmd)
					_, _ = conn.Write([]byte(resp))
				}
			}(c)
		}
	}()
	return f
}

func (f *fakeSVDRP) close() {
	_ = f.ln.Close()
	f.wg.Wait()
}

func TestSingleConnectionCacheAndReconnect(t *testing.T) {
	t.Parallel()
	var calls atomic.Int32
	srv := startFakeSVDRP(t, func(cmd string) string {
		calls.Add(1)
		if cmd == "LSTC :ids :groups" {
			return "250-0 :Favoriten\r\n250 1 C-1-1079-11110 ZDF HD;ZDFvision:450000:C0M256:C:6900:6110=27:6120=deu@3:6130:0:11110:1:1079:0\r\n"
		}
		return "250 OK\r\n"
	})
	defer srv.close()

	cl := New(Config{
		Addr:           srv.ln.Addr().String(),
		DialTimeout:    time.Second,
		CommandTimeout: 2 * time.Second,
		CacheTTL:       500 * time.Millisecond,
	})
	defer cl.Close()

	// Multiple concurrent cached calls should hit SVDRP minimally and use 1 connection.
	r1, err := cl.Cached(context.Background(), "LSTC :ids :groups", 0)
	if err != nil || !r1.OK() {
		t.Fatalf("first call failed: %v %+v", err, r1)
	}
	r2, err := cl.Cached(context.Background(), "LSTC :ids :groups", 0)
	if err != nil || !r2.OK() {
		t.Fatalf("cached call failed: %v", err)
	}
	if calls.Load() != 1 {
		t.Fatalf("expected 1 SVDRP call due to cache, got %d", calls.Load())
	}
	if srv.conns.Load() != 1 {
		t.Fatalf("expected single persistent connection, got %d", srv.conns.Load())
	}
	conn, ver, _ := cl.Status()
	if !conn || ver != "2.8.4" {
		t.Fatalf("unexpected status: conn=%v ver=%q", conn, ver)
	}

	// Invalidate forces fresh query.
	cl.Invalidate()
	if _, err := cl.Cached(context.Background(), "LSTC :ids :groups", 0); err != nil {
		t.Fatalf("after invalidate failed: %v", err)
	}
	if calls.Load() != 2 {
		t.Fatalf("expected 2 SVDRP calls after invalidate, got %d", calls.Load())
	}
}

func TestPriorityJumpsQueue(t *testing.T) {
	t.Parallel()
	gate := make(chan struct{})
	var mu sync.Mutex
	var order []string

	srv := startFakeSVDRP(t, func(cmd string) string {
		if cmd == "SLOW0" {
			<-gate
		}
		mu.Lock()
		order = append(order, cmd)
		mu.Unlock()
		return "250 OK\r\n"
	})
	defer srv.close()

	cl := New(Config{Addr: srv.ln.Addr().String(), CommandTimeout: 3 * time.Second})
	defer cl.Close()

	var wg sync.WaitGroup
	wg.Add(1)
	go func() {
		defer wg.Done()
		_, _ = cl.Do(context.Background(), "SLOW0")
	}()
	// Give worker time to pick up SLOW0.
	time.Sleep(40 * time.Millisecond)

	for i := 1; i <= 3; i++ {
		name := fmt.Sprintf("NORM%d", i)
		wg.Add(1)
		go func() {
			defer wg.Done()
			_, _ = cl.Do(context.Background(), name)
		}()
	}
	time.Sleep(30 * time.Millisecond)
	wg.Add(1)
	go func() {
		defer wg.Done()
		_, _ = cl.DoPriority(context.Background(), "HITK Ok")
	}()
	time.Sleep(30 * time.Millisecond)
	close(gate)
	wg.Wait()

	mu.Lock()
	defer mu.Unlock()
	if len(order) != 5 || order[0] != "SLOW0" || order[1] != "HITK Ok" {
		t.Fatalf("expected HITK Ok right after SLOW0, got order %v", order)
	}
}

func TestParsersAndFormatters(t *testing.T) {
	t.Parallel()
	chs, groups := ParseChannels([]string{
		"0 :Favoriten",
		"1 C-1-1019-11100 Das Erste HD;ARD:330000:C0M256:C:6900:5101=27:5102=deu@3:5104:0:11100:1:1019:0",
		"0 :Radio",
		"2 C-1-1079-28013 DLF;ZDFvision:450000:C0M256:C:6900:0:210=deu@3:0:0:28013:1:1079:0",
	})
	if len(chs) != 2 || len(groups) != 2 {
		t.Fatalf("unexpected channels/groups: %+v %v", chs, groups)
	}
	if !chs[0].Favorite || chs[0].Radio || !chs[1].Radio || chs[1].Favorite {
		t.Fatalf("wrong flags: %+v", chs)
	}
	spec := FormatTimer(Timer{
		Active:    true,
		ChannelID: "C-1-1019-11100",
		Day:       "2026-12-27",
		Start:     "2015",
		Stop:      "2145",
		File:      "Tatort: Hamburg",
	})
	if spec != "1:C-1-1019-11100:2026-12-27:2015:2145:50:99:Tatort| Hamburg:" {
		t.Fatalf("unexpected timer spec: %q", spec)
	}
}

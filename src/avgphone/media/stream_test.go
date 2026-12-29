// SPDX-License-Identifier: GPL-2.0-only
package media

import (
	"context"
	"net/http"
	"net/http/httptest"
	"os/exec"
	"strings"
	"testing"
	"time"
)

func TestSixViewerLimitAndCleanRelease(t *testing.T) {
	t.Parallel()
	// Fake streamdev server streaming endless MPEG-TS null packets.
	tsPacket := make([]byte, 188*32)
	for i := 0; i < len(tsPacket); i += 188 {
		tsPacket[i] = 0x47
		tsPacket[i+1] = 0x1F
		tsPacket[i+2] = 0xFF
		tsPacket[i+3] = 0x10
	}
	sd := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "video/mp2t")
		w.WriteHeader(http.StatusOK)
		fl, _ := w.(http.Flusher)
		for {
			select {
			case <-r.Context().Done():
				return
			default:
				if _, err := w.Write(tsPacket); err != nil {
					return
				}
				if fl != nil {
					fl.Flush()
				}
				time.Sleep(25 * time.Millisecond)
			}
		}
	}))
	defer sd.Close()

	mgr := NewManager(Config{
		StreamdevAddr: strings.TrimPrefix(sd.URL, "http://"),
		WorkDir:       t.TempDir(),
		MaxViewers:    6,
		IdleTimeout:   5 * time.Second,
	})
	defer mgr.Close()

	// Open 6 concurrent linear TS viewers; the 7th must receive 429.
	cancels := make([]context.CancelFunc, 0, 6)
	done := make(chan struct{}, 6)
	for i := 0; i < 6; i++ {
		ctx, cancel := context.WithCancel(context.Background())
		cancels = append(cancels, cancel)
		go func() {
			defer func() { done <- struct{}{} }()
			req := httptest.NewRequest("GET", "/dvb/C-1-1079-11110.ts", nil).WithContext(ctx)
			rec := httptest.NewRecorder()
			mgr.ProxyTS(rec, req, "C-1-1079-11110")
		}()
	}

	deadline := time.Now().Add(3 * time.Second)
	for mgr.ActiveCount() < 6 && time.Now().Before(deadline) {
		time.Sleep(15 * time.Millisecond)
	}
	if mgr.ActiveCount() != 6 {
		t.Fatalf("expected 6 active viewers, got %d", mgr.ActiveCount())
	}

	// 7th viewer must be rejected with 429 Too Many Requests.
	req7 := httptest.NewRequest("GET", "/dvb/C-1-1079-11110.ts", nil)
	rec7 := httptest.NewRecorder()
	mgr.ProxyTS(rec7, req7, "C-1-1079-11110")
	if rec7.Code != http.StatusTooManyRequests {
		t.Fatalf("expected 429 for 7th viewer, got %d", rec7.Code)
	}

	// Release one viewer and verify a new one can connect.
	cancels[0]()
	<-done
	deadline = time.Now().Add(2 * time.Second)
	for mgr.ActiveCount() >= 6 && time.Now().Before(deadline) {
		time.Sleep(15 * time.Millisecond)
	}
	if mgr.ActiveCount() != 5 {
		t.Fatalf("expected 5 active viewers after release, got %d", mgr.ActiveCount())
	}

	for _, c := range cancels[1:] {
		c()
	}
	for i := 0; i < 5; i++ {
		<-done
	}
	if mgr.ActiveCount() != 0 {
		t.Fatalf("expected 0 active viewers after cleanup, got %d", mgr.ActiveCount())
	}
}

func TestHLSTransmuxWithRealFFmpeg(t *testing.T) {
	t.Parallel()
	ffmpeg, err := exec.LookPath("ffmpeg")
	if err != nil {
		t.Skip("ffmpeg not installed")
	}
	// Generate a real 3-second H.264+AAC MPEG-TS sample in memory via ffmpeg.
	cmd := exec.Command(ffmpeg,
		"-hide_banner", "-v", "error",
		"-f", "lavfi", "-i", "testsrc=duration=3:size=320x180:rate=25",
		"-f", "lavfi", "-i", "sine=frequency=440:duration=3",
		"-c:v", "libx264", "-preset", "ultrafast", "-g", "25",
		"-c:a", "aac", "-ar", "48000", "-ac", "2",
		"-f", "mpegts", "pipe:1",
	)
	tsBytes, err := cmd.Output()
	if err != nil || len(tsBytes) < 1880 {
		t.Fatalf("failed to generate synthetic TS: %v (len=%d)", err, len(tsBytes))
	}

	sd := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "video/mp2t")
		_, _ = w.Write(tsBytes)
	}))
	defer sd.Close()

	mgr := NewManager(Config{
		StreamdevAddr: strings.TrimPrefix(sd.URL, "http://"),
		WorkDir:       t.TempDir(),
		FFmpegPath:    ffmpeg,
		MaxViewers:    6,
	})
	defer mgr.Close()

	sess, err := mgr.StartLive("C-1-1079-11110", false, "")
	if err != nil {
		t.Fatalf("StartLive failed: %v", err)
	}
	req := httptest.NewRequest("GET", sess.Playlist, nil)
	rec := httptest.NewRecorder()
	mgr.ServeAsset(rec, req, sess.ID, "stream.m3u8")
	if rec.Code != http.StatusOK || !strings.Contains(rec.Body.String(), "#EXTM3U") {
		t.Fatalf("expected valid HLS playlist, got %d: %s", rec.Code, rec.Body.String())
	}
	recInit := httptest.NewRecorder()
	mgr.ServeAsset(recInit, httptest.NewRequest("GET", "/init.mp4", nil), sess.ID, "init.mp4")
	if recInit.Code != http.StatusOK || recInit.Body.Len() < 100 {
		t.Fatalf("expected valid init.mp4, got %d len=%d", recInit.Code, recInit.Body.Len())
	}
	mgr.Stop(sess.ID)
}

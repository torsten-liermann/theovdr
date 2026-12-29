// SPDX-License-Identifier: GPL-2.0-only
package auth

import (
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestPairingPINAndSingleUseQR(t *testing.T) {
	t.Parallel()
	dir := t.TempDir()
	mgr, err := NewManager(dir)
	if err != nil {
		t.Fatal(err)
	}
	pin := mgr.PIN()
	if len(pin) != 6 {
		t.Fatalf("expected 6-digit PIN, got %q", pin)
	}
	// File written with 0600
	st, err := os.Stat(filepath.Join(dir, "pair.pin"))
	if err != nil || st.Mode().Perm() != 0600 {
		t.Fatalf("unexpected pair.pin mode: %v %v", st, err)
	}

	// Wrong PIN fails and rate-limits after 5 attempts
	for i := 0; i < 5; i++ {
		_, code, err := mgr.Pair("192.168.1.10", "000000")
		if pin == "000000" {
			continue
		}
		if err == nil || code != http.StatusForbidden {
			t.Fatalf("attempt %d: expected 403, got %d %v", i, code, err)
		}
	}
	if pin != "000000" {
		if _, code, _ := mgr.Pair("192.168.1.10", pin); code != http.StatusTooManyRequests {
			t.Fatalf("expected 429 after 5 fails, got %d", code)
		}
	}

	// Different IP succeeds with PIN
	tok, code, err := mgr.Pair("192.168.1.20", pin)
	if err != nil || code != http.StatusOK || len(tok) != 64 {
		t.Fatalf("PIN pair failed: %d %v", code, err)
	}
	req := httptest.NewRequest("POST", "/api/key", nil)
	req.AddCookie(&http.Cookie{Name: CookieName, Value: tok})
	if !mgr.IsPaired(req, "192.168.1.20") {
		t.Fatal("expected paired session to be valid")
	}
	if mgr.IsPaired(req, "192.168.1.99") {
		t.Fatal("session must be bound to client IP")
	}

	// Single-use QR ticket works once, then rotates
	qrTok := mgr.QRToken()
	tok2, code, err := mgr.Pair("192.168.1.21", "q:"+qrTok)
	if err != nil || code != http.StatusOK || tok2 == "" {
		t.Fatalf("QR pair failed: %d %v", code, err)
	}
	if _, code, _ := mgr.Pair("192.168.1.22", "q:"+qrTok); code != http.StatusForbidden {
		t.Fatalf("reused QR ticket must be rejected, got %d", code)
	}
}

func TestQRSVGRenderingAndCSRF(t *testing.T) {
	t.Parallel()
	svg, err := RenderQRSVG("http://192.168.1.50:8089/#q=AbCdEfGhIjKlMnOpQrStUv")
	if err != nil {
		t.Fatal(err)
	}
	if !strings.HasPrefix(svg, "<svg ") || !strings.Contains(svg, `viewBox="0 0 37 37"`) {
		n := 120
		if len(svg) < n {
			n = len(svg)
		}
		t.Fatalf("unexpected SVG header: %s", svg[:n])
	}

	r := httptest.NewRequest("POST", "http://192.168.1.5:8089/api/timers", nil)
	if CheckCSRF(r, "192.168.1.5:8089") {
		t.Fatal("missing X-ReelBox must fail CSRF")
	}
	r.Header.Set("X-ReelBox", "1")
	r.Header.Set("Origin", "http://evil.example")
	if CheckCSRF(r, "192.168.1.5:8089") {
		t.Fatal("cross-origin must fail CSRF")
	}
	r.Header.Set("Origin", "http://192.168.1.5:8089")
	if !CheckCSRF(r, "192.168.1.5:8089") {
		t.Fatal("same-origin with X-ReelBox must pass CSRF")
	}
}

// SPDX-License-Identifier: GPL-2.0-only
package auth

import (
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"testing"
)

func TestPairingSessionsSurviveRestart(t *testing.T) {
	t.Parallel()
	ramDir := t.TempDir()
	persistDir := filepath.Join(t.TempDir(), "avgphone")

	mgr1, err := NewManagerWithSessions(ramDir, persistDir)
	if err != nil {
		t.Fatal(err)
	}
	// Ephemeral PIN/QR stay in RAM, persistDir stays untouched until first Pair()
	if _, err := os.Stat(filepath.Join(ramDir, "pair.pin")); err != nil {
		t.Fatalf("expected pair.pin in ramDir: %v", err)
	}
	if _, err := os.Stat(filepath.Join(persistDir, "pair.pin")); !os.IsNotExist(err) {
		t.Fatalf("pair.pin must not be written to persistent dir")
	}
	if _, err := os.Stat(filepath.Join(persistDir, "sessions.json")); !os.IsNotExist(err) {
		t.Fatalf("sessions.json must not be created before first Pair()")
	}

	tok, code, err := mgr1.Pair("192.168.1.55", mgr1.PIN())
	if err != nil || code != http.StatusOK {
		t.Fatalf("pair failed: %d %v", code, err)
	}
	fi, err := os.Stat(filepath.Join(persistDir, "sessions.json"))
	if err != nil || fi.Mode().Perm() != 0600 {
		t.Fatalf("expected sessions.json mode 0600, got %v %v", fi, err)
	}
	dfi, err := os.Stat(persistDir)
	if err != nil || dfi.Mode().Perm() != 0700 {
		t.Fatalf("expected persistDir mode 0700, got %v %v", dfi, err)
	}

	// Simulate reboot: fresh RAM stateDir, same persistent sessionsDir
	ramDir2 := t.TempDir()
	mgr2, err := NewManagerWithSessions(ramDir2, persistDir)
	if err != nil {
		t.Fatal(err)
	}
	req := httptest.NewRequest("POST", "/api/key", nil)
	req.AddCookie(&http.Cookie{Name: CookieName, Value: tok})
	if !mgr2.IsPaired(req, "192.168.1.55") {
		t.Fatal("pairing session did not survive restart")
	}
	if mgr2.IsPaired(req, "192.168.1.99") {
		t.Fatal("reloaded session must stay bound to original client IP")
	}

	// Unpair must also persist across restart
	mgr2.Unpair(req)
	mgr3, err := NewManagerWithSessions(t.TempDir(), persistDir)
	if err != nil {
		t.Fatal(err)
	}
	if mgr3.IsPaired(req, "192.168.1.55") {
		t.Fatal("unpaired session must not reappear after restart")
	}
}

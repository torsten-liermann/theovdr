// SPDX-License-Identifier: GPL-2.0-only
package nas

import (
	"bytes"
	"os"
	"path/filepath"
	"strings"
	"sync/atomic"
	"testing"
	"time"
)

func TestNASPersistedAutoRemountAndPermissionCheck(t *testing.T) {
	t.Parallel()
	dir := t.TempDir()
	planDir := filepath.Join(dir, "nas")
	secretPath := filepath.Join(planDir, ".avg-smb")
	mountDir := filepath.Join(dir, "vdr-video", "NAS")
	const secret = "Persist!Pass2026"

	backend1 := &fakeMountBackend{expectedPassword: secret, freeBytes: 250 << 30}
	h1, err := NewHelper(HelperConfig{
		SocketPath:     filepath.Join(dir, "nas1.sock"),
		PlanDir:        planDir,
		SecretPath:     secretPath,
		MountDir:       mountDir,
		Backend:        backend1,
		HealthInterval: 50 * time.Millisecond,
	})
	if err != nil {
		t.Fatal(err)
	}
	if err := h1.Start(); err != nil {
		t.Fatal(err)
	}
	c1 := NewClient(filepath.Join(dir, "nas1.sock"), false, nil)
	if _, code, err := c1.Handle(Request{Action: "check", Protocol: "smb", Address: "192.168.1.20", Share: "aufnahmen", User: "reel", Password: secret}); err != nil || code != 200 {
		t.Fatalf("check failed: %d %v", code, err)
	}
	if _, code, err := c1.Handle(Request{Action: "activate", Protocol: "smb", Address: "192.168.1.20", Share: "aufnahmen", User: "reel"}); err != nil || code != 200 {
		t.Fatalf("activate failed: %d %v", code, err)
	}
	h1.Close()

	// Simulate reboot: fresh Helper must auto-remount from netz.json + 0600 .avg-smb
	var updr atomic.Int32
	var logBuf bytes.Buffer
	backend2 := &fakeMountBackend{expectedPassword: secret, freeBytes: 250 << 30}
	h2, err := NewHelper(HelperConfig{
		SocketPath:     filepath.Join(dir, "nas2.sock"),
		PlanDir:        planDir,
		SecretPath:     secretPath,
		MountDir:       mountDir,
		Backend:        backend2,
		HealthInterval: 50 * time.Millisecond,
		OnRemounted:    func() { updr.Add(1) },
		Log:            &logBuf,
	})
	if err != nil {
		t.Fatal(err)
	}
	if err := h2.Start(); err != nil {
		t.Fatal(err)
	}
	defer h2.Close()

	c2 := NewClient(filepath.Join(dir, "nas2.sock"), false, nil)
	deadline := time.Now().Add(3 * time.Second)
	var st Status
	for time.Now().Before(deadline) {
		st = c2.Status()
		if st.Phase == "ready" && st.Mode == "smb" {
			break
		}
		time.Sleep(30 * time.Millisecond)
	}
	if st.Phase != "ready" || st.Mode != "smb" || backend2.activated.Load() < 1 || updr.Load() < 1 {
		t.Fatalf("expected auto-remount ready, got st=%+v act=%d updr=%d", st, backend2.activated.Load(), updr.Load())
	}
	if strings.Contains(logBuf.String(), secret) {
		t.Fatalf("secret leaked in remount log!")
	}

	// Insecure permissions (0644) on secret file must be rejected on boot
	if err := os.Chmod(secretPath, 0644); err != nil {
		t.Fatal(err)
	}
	h3, err := NewHelper(HelperConfig{
		SocketPath: filepath.Join(dir, "nas3.sock"),
		PlanDir:    planDir,
		SecretPath: secretPath,
		MountDir:   mountDir,
		Backend:    &fakeMountBackend{expectedPassword: secret},
	})
	if err != nil {
		t.Fatal(err)
	}
	if err := h3.Start(); err != nil {
		t.Fatal(err)
	}
	defer h3.Close()
	st3 := NewClient(filepath.Join(dir, "nas3.sock"), false, nil).Status()
	if st3.Phase != "auth" {
		t.Fatalf("expected phase=auth for world-readable secret, got %+v", st3)
	}
}

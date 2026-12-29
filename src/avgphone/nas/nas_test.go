// SPDX-License-Identifier: GPL-2.0-only
package nas

import (
	"bytes"
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"strings"
	"sync/atomic"
	"testing"
)

type fakeMountBackend struct {
	expectedPassword string
	freeBytes        int64
	activated        atomic.Int32
	unmounted        atomic.Int32
}

func (f *fakeMountBackend) Check(t Target, password string) (int64, error) {
	if t.Protocol == "smb" && password != f.expectedPassword {
		return 0, errors.New("auth failed")
	}
	return f.freeBytes, nil
}

func (f *fakeMountBackend) Activate(t Target, password string, mountDir string) (int64, error) {
	if t.Protocol == "smb" && password != f.expectedPassword {
		return 0, errors.New("auth failed")
	}
	if err := os.MkdirAll(mountDir, 0755); err != nil {
		return 0, err
	}
	f.activated.Add(1)
	return f.freeBytes, nil
}

func (f *fakeMountBackend) Unmount(mountDir string) error {
	f.unmounted.Add(1)
	return nil
}

func TestSMBAndNFSBrowserSetupWithoutPasswordLeak(t *testing.T) {
	t.Parallel()
	dir := t.TempDir()
	sock := filepath.Join(dir, "nas.sock")
	planDir := filepath.Join(dir, "plan")
	secretPath := filepath.Join(dir, ".avg-smb")
	mountDir := filepath.Join(dir, "mnt")

	const secret = "Geheim!SMB-Passwort-2026"
	var logBuf bytes.Buffer
	backend := &fakeMountBackend{expectedPassword: secret, freeBytes: 500 << 30}

	helper, err := NewHelper(HelperConfig{
		SocketPath: sock,
		PlanDir:    planDir,
		SecretPath: secretPath,
		MountDir:   mountDir,
		Backend:    backend,
		Log:        &logBuf,
	})
	if err != nil {
		t.Fatal(err)
	}
	if err := helper.Start(); err != nil {
		t.Fatal(err)
	}
	defer helper.Close()

	var updrCalls atomic.Int32
	client := NewClient(sock, false, func() { updrCalls.Add(1) })

	// 1. Validation rejects public IP and comma in password.
	if _, code, err := client.Handle(Request{
		Action: "check", Protocol: "smb", Address: "8.8.8.8", Share: "video", User: "reel", Password: secret,
	}); err == nil || code != 400 {
		t.Fatalf("public IP must fail 400, got %d %v", code, err)
	}
	if _, code, err := client.Handle(Request{
		Action: "check", Protocol: "smb", Address: "192.168.1.10", Share: "video", User: "reel", Password: "bad,password",
	}); err == nil || code != 400 {
		t.Fatalf("comma in password must fail 400, got %d %v", code, err)
	}

	// 2. Wrong password returns 403.
	if _, code, err := client.Handle(Request{
		Action: "check", Protocol: "smb", Address: "192.168.1.10", Share: "video", User: "reel", Password: "wrong",
	}); err == nil || code != 403 {
		t.Fatalf("wrong password must fail 403, got %d %v", code, err)
	}

	// 3. Valid SMB check -> activate -> UPDR called.
	st, code, err := client.Handle(Request{
		Action: "check", Protocol: "smb", Address: "192.168.1.10", Share: "video", User: "reel", Password: secret,
	})
	if err != nil || code != 200 || st.Phase != "checked" || st.FreeBytes != 500<<30 {
		t.Fatalf("SMB check failed: %d %v %+v", code, err, st)
	}
	st, code, err = client.Handle(Request{
		Action: "activate", Protocol: "smb", Address: "192.168.1.10", Share: "video", User: "reel",
	})
	if err != nil || code != 200 || st.Mode != "smb" || st.Phase != "ready" {
		t.Fatalf("SMB activate failed: %d %v %+v", code, err, st)
	}
	if updrCalls.Load() != 1 {
		t.Fatalf("expected UPDR callback after activate, got %d", updrCalls.Load())
	}

	// Verify secret file mode is 0600 and public plan/status/logs NEVER contain password!
	fi, err := os.Stat(secretPath)
	if err != nil || fi.Mode().Perm() != 0600 {
		t.Fatalf("expected 0600 secret file, got %v %v", fi, err)
	}
	pubRaw, _ := os.ReadFile(filepath.Join(planDir, "netz.json"))
	stRaw, _ := json.Marshal(client.Status())
	if strings.Contains(string(pubRaw), secret) || strings.Contains(string(stRaw), secret) || strings.Contains(logBuf.String(), secret) {
		t.Fatalf("PASSWORD LEAKED! pub=%s status=%s log=%s", pubRaw, stRaw, logBuf.String())
	}

	// 4. Switch to NFS removes SMB secret!
	st, code, err = client.Handle(Request{
		Action: "check", Protocol: "nfs", Address: "192.168.1.10", Share: "/export/reelbox",
	})
	if err != nil || code != 200 || st.Phase != "checked" {
		t.Fatalf("NFS check failed: %d %v", code, err)
	}
	st, code, err = client.Handle(Request{
		Action: "activate", Protocol: "nfs", Address: "192.168.1.10", Share: "/export/reelbox",
	})
	if err != nil || code != 200 || st.Mode != "nfs" {
		t.Fatalf("NFS activate failed: %d %v", code, err)
	}
	if _, err := os.Stat(secretPath); !os.IsNotExist(err) {
		t.Fatalf("SMB secret must be deleted after switching to NFS")
	}

	// 5. Switch back to local.
	st, code, err = client.Handle(Request{Action: "local"})
	if err != nil || code != 200 || st.Mode != "local" {
		t.Fatalf("switch to local failed: %d %v", code, err)
	}
	if updrCalls.Load() != 3 {
		t.Fatalf("expected 3 UPDR callbacks (smb, nfs, local), got %d", updrCalls.Load())
	}
}

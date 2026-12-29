// SPDX-License-Identifier: GPL-2.0-only
package server

import (
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestSanitizeDiagnosticText(t *testing.T) {
	in := "LAN 192.168.178.42 fe80::2e0:f4ff:fe1f:8c56%eth0 MAC aa:bb:cc:dd:ee:ff user@example.org password=geheim"
	out := SanitizeDiagnosticText(in)
	for _, bad := range []string{"192.168.178.42", "fe80::", "aa:bb:cc:dd:ee:ff", "user@example.org", "geheim"} {
		if strings.Contains(out, bad) {
			t.Fatalf("SanitizeDiagnosticText leaked %q in %q", bad, out)
		}
	}
}

func TestHandleDiagnoseIncludesSanitizedLogread(t *testing.T) {
	td := t.TempDir()
	fakeLogread := filepath.Join(td, "logread")
	script := "#!/bin/sh\necho 'Dec 29 14:00:00 reelbox vdr: TEST_LOGREAD_MARKER lan=192.168.178.55 mac=aa:bb:cc:dd:ee:ff'\n"
	if err := os.WriteFile(fakeLogread, []byte(script), 0o755); err != nil {
		t.Fatal(err)
	}
	oldPath := os.Getenv("PATH")
	t.Setenv("PATH", td+":"+oldPath)

	srv := New(Config{AllowAnyHost: true})
	rec := httptest.NewRecorder()
	req := httptest.NewRequest(http.MethodGet, "/api/diagnose", nil)
	srv.handleDiagnose(rec, req)

	body := rec.Body.String()
	if !strings.Contains(body, "TEST_LOGREAD_MARKER") {
		t.Fatalf("handleDiagnose missing logread output:\n%s", body)
	}
	if strings.Contains(body, "192.168.178.55") || strings.Contains(body, "aa:bb:cc:dd:ee:ff") {
		t.Fatalf("handleDiagnose leaked IP/MAC from logread:\n%s", body)
	}
}

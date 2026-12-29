// SPDX-License-Identifier: GPL-2.0-only
package server

import (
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

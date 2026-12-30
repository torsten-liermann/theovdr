// SPDX-License-Identifier: GPL-2.0-only
package main

import (
	"bytes"
	"compress/gzip"
	"crypto/sha256"
	"encoding/hex"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"testing"
)

func TestPerformInstallRequiresDoubleConfirmation(t *testing.T) {
	disk := DiskInspection{
		Device:    "/dev/sda",
		Name:      "sda",
		SizeBytes: 512 * 1024 * 1024,
	}
	if _, err := performInstall(InstallOptions{TargetDisk: disk, Confirm1: false, Confirm2: false}); err == nil {
		t.Fatal("expected error without confirmations")
	}
	if _, err := performInstall(InstallOptions{TargetDisk: disk, Confirm1: true, Confirm2: false}); err == nil {
		t.Fatal("expected error with only confirm1")
	}
	if _, err := performInstall(InstallOptions{TargetDisk: disk, Confirm1: false, Confirm2: true}); err == nil {
		t.Fatal("expected error with only confirm2")
	}
}

func TestPerformInstallRejectsUSBDisk(t *testing.T) {
	disk := DiskInspection{
		Device:    "/dev/sdb",
		Name:      "sdb",
		IsUSB:     true,
		SizeBytes: 512 * 1024 * 1024,
	}
	if _, err := performInstall(InstallOptions{TargetDisk: disk, Confirm1: true, Confirm2: true}); err == nil {
		t.Fatal("expected error when targeting USB disk")
	}
}

func TestExtractFirmwareFromCpioGz(t *testing.T) {
	td := t.TempDir()
	gzPath := filepath.Join(td, "AVGH.GZ")
	payload := []byte("TEST_FIRMWARE_BYTES_12345")

	var cpio bytes.Buffer
	writeEntry := func(name string, data []byte) {
		hdr := fmt.Sprintf("070701%08x%08x%08x%08x%08x%08x%08x%08x%08x%08x%08x%08x%08x",
			1, 0100644, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(name)+1, 0)
		cpio.WriteString(hdr)
		cpio.WriteString(name)
		cpio.WriteByte(0)
		for cpio.Len()%4 != 0 {
			cpio.WriteByte(0)
		}
		cpio.Write(data)
		for cpio.Len()%4 != 0 {
			cpio.WriteByte(0)
		}
	}
	writeEntry("etc/hello", []byte("hi"))
	writeEntry("karte.bin", payload)
	writeEntry("TRAILER!!!", nil)

	var gzBuf bytes.Buffer
	zw := gzip.NewWriter(&gzBuf)
	_, _ = zw.Write(cpio.Bytes())
	_ = zw.Close()
	if err := os.WriteFile(gzPath, gzBuf.Bytes(), 0o644); err != nil {
		t.Fatal(err)
	}

	inner, got, err := extractFirmwareFromCpioGz(gzPath)
	if err != nil {
		t.Fatalf("extractFirmwareFromCpioGz failed: %v", err)
	}
	if inner != "karte.bin" || !bytes.Equal(got, payload) {
		t.Fatalf("unexpected extracted payload: inner=%q got=%q", inner, got)
	}
}

func TestVerifyFirmwareRejectsUnknownHash(t *testing.T) {
	td := t.TempDir()
	p := filepath.Join(td, "linux.bin")
	if err := os.WriteFile(p, []byte("not-a-real-firmware"), 0o644); err != nil {
		t.Fatal(err)
	}
	sz, sha, known, _, err := verifyFirmwareFile(p)
	if err != nil {
		t.Fatal(err)
	}
	if known {
		t.Fatal("unknown firmware must not be marked KnownValid")
	}
	want := sha256.Sum256([]byte("not-a-real-firmware"))
	if sz != 19 || sha != hex.EncodeToString(want[:]) {
		t.Fatalf("unexpected size/sha: %d %s", sz, sha)
	}
}

func TestDiagnosticReportHasNoPersonalDataAndIncludesLogread(t *testing.T) {
	td := t.TempDir()
	fakeLogread := filepath.Join(td, "logread")
	script := "#!/bin/sh\necho 'Dec 29 14:15:00 reelbox usb: USB_LOGREAD_MARKER ip=192.168.178.99 mac=aa:bb:cc:dd:ee:ff'\n"
	if err := os.WriteFile(fakeLogread, []byte(script), 0o755); err != nil {
		t.Fatal(err)
	}
	t.Setenv("PATH", td+":"+os.Getenv("PATH"))

	rep := SystemReport{
		ProductName:    "TestVDR",
		ProductVersion: "1.0.0",
		Hardware: HardwareInfo{
			MainboardName: "Kontron KT690/mITX 192.168.1.5 aa:bb:cc:dd:ee:ff",
			MainboardID:   "1002:7910",
		},
	}
	out := buildDiagnosticReport(rep)
	if !strings.Contains(out, "USB_LOGREAD_MARKER") {
		t.Fatalf("diagnostic report missing logread output:\n%s", out)
	}
	for _, bad := range []string{"192.168.1.5", "192.168.178.99", "aa:bb:cc:dd:ee:ff"} {
		if strings.Contains(out, bad) {
			t.Fatalf("diagnostic report leaked %q: %s", bad, out)
		}
	}
}

func TestConsoleFormattingUmlautsWidthAndWording4a(t *testing.T) {
	if got := formatAufnahmen(0); got != "keine Aufnahmen" {
		t.Fatalf("formatAufnahmen(0) = %q", got)
	}
	if got := formatAufnahmen(1); got != "1 Aufnahme" {
		t.Fatalf("formatAufnahmen(1) = %q", got)
	}
	if got := formatAufnahmen(4); got != "4 Aufnahmen" {
		t.Fatalf("formatAufnahmen(4) = %q", got)
	}

	rep := SystemReport{
		ProductName:    "TestVDR",
		ProductVersion: "1.0.5",
		Hardware: HardwareInfo{
			MainboardName:   "Kontron KT690/mITX (ReelBox Avantgarde II, AMD RS690)",
			TestedReference: true,
		},
		ActiveFirmware: &FirmwareCandidate{
			SourceDesc: "/dev/sda1:/BOOT/KARTE.BIN",
			SHA256:     "5b1fc8899281741f5e3b9e316d13019726dfbd3669403b892f079ceb8e8a48c0",
		},
		InternalDisks: []DiskInspection{{
			Device:          "/dev/sda",
			Model:           "WDC WD3200AAJS",
			SizeBytes:       320 * 1000 * 1000 * 1000,
			DetectedOS:      "installiert",
			DetectedOSLabel: "TestVDR (bereits installiert)",
			RecordingCount:  4,
		}},
	}
	prodName = "TestVDR"
	prodVersion = "1.0.5"
	prodSubtitle = "VDR für die ReelBox Avantgarde II"

	scr := buildMainMenuScreen(rep)
	rendered := formatConsoleScreen(scr)
	ansiRe := regexp.MustCompile(`\x1b\[[0-9;]*[A-Za-z]`)
	plain := ansiRe.ReplaceAllString(rendered, "")

	for i, ln := range strings.Split(plain, "\n") {
		if w := len([]rune(ln)); w > consoleMaxCols {
			t.Fatalf("line %d exceeds %d cols (%d): %q", i+1, consoleMaxCols, w, ln)
		}
	}
	for _, forbidden := range []string{
		"–", "—", "„", "“",
		"Aufnahme(n)",
		"Startmenue", "GEPRUEFT", "geaendert", "unveraendert", "Zurueck",
		"A/B-Installation", "Doppelbestaetigung", "Doppelbestätigung",
	} {
		if strings.Contains(plain, forbidden) {
			t.Fatalf("rendered USB screen contains forbidden token %q:\n%s", forbidden, plain)
		}
	}
	for _, required := range []string{"USB-Startmenü", "GEPRÜFT", "4 Aufnahmen", "geändert", "unverändert", "Zurück"} {
		if !strings.Contains(plain, required) {
			t.Fatalf("rendered USB screen missing required text %q:\n%s", required, plain)
		}
	}
}

func TestInitUsbStripsCIDRAndClearsScreen4b(t *testing.T) {
	raw, err := os.ReadFile("../init-usb")
	if err != nil {
		t.Fatalf("cannot read ../init-usb: %v", err)
	}
	txt := string(raw)
	if !strings.Contains(txt, "startet, bitte warten") {
		t.Fatal("init-usb missing immediate boot progress banner")
	}
	if strings.Contains(txt, `http://%s:8089/tv' "$(cat /run/avg.address)"`) {
		t.Fatal("init-usb still passes raw CIDR from /run/avg.address into URL")
	}
	if !strings.Contains(txt, `lan_ip=${lan_cidr%%/*}`) {
		t.Fatal("init-usb missing CIDR mask stripping for /run/avg.address")
	}
	if !strings.Contains(txt, "Ersteinrichtung") || !strings.Contains(txt, "Sendersuche") || !strings.Contains(txt, "Gelb") {
		t.Fatal("init-usb live message missing TV continuation instructions")
	}
}

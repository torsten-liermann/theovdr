// SPDX-License-Identifier: GPL-2.0-only
// Read-only hardware, disk, OS (empty / Original ReelBox / BM2LTS / 378 / installed),
// recording, and HD-card firmware (SHA-256 verified) detection for the USB installer.
package main

import (
	"bytes"
	"compress/gzip"
	"crypto/sha256"
	"encoding/hex"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
)

const (
	// Known verified ReelBox eHD (DeCypher 8100) firmware size & SHA-256.
	KnownFirmwareBytes = 6581368
)

// KnownFirmwareHashes lists verified SHA-256 checksums of ReelBox eHD linux.bin / karte.bin.
var KnownFirmwareHashes = map[string]string{
	"5b1fc8899281741f5e3b9e316d13019726dfbd3669403b892f079ceb8e8a48c0": "ReelBox eHD DeCypher 8100 (MIPS Linux 2.6.12.6, 6.581.368 B)",
}

type HardwareInfo struct {
	MainboardID     string   `json:"mainboardId"`
	MainboardName   string   `json:"mainboardName"`
	BoardSupport    string   `json:"boardSupport"` // geprueft, ungeprueft_belegt, nicht_unterstuetzt, unbekannt
	PanelDevice     string   `json:"panelDevice"`
	CPUModel        string   `json:"cpuModel"`
	RAMMiB          int      `json:"ramMiB"`
	HDCardPresent   bool     `json:"hdCardPresent"`
	TestedReference bool     `json:"testedReference"`
	Notice          string   `json:"notice"`
	PCIIDs          []string `json:"pciIds"`
}

type PartitionInfo struct {
	Device    string `json:"device"`
	SizeBytes int64  `json:"sizeBytes"`
	FSType    string `json:"fsType"`
	Label     string `json:"label"`
	UUID      string `json:"uuid"`
	PartUUID  string `json:"partUuid"`
}

type FirmwareCandidate struct {
	SourceDesc string `json:"sourceDesc"`
	DiskDev    string `json:"diskDev"`
	PartDev    string `json:"partDev"`
	InnerPath  string `json:"innerPath"`
	SizeBytes  int64  `json:"sizeBytes"`
	SHA256     string `json:"sha256"`
	KnownValid bool   `json:"knownValid"`
	KnownDesc  string `json:"knownDesc,omitempty"`
	RAMPath    string `json:"ramPath,omitempty"`
}

type DiskInspection struct {
	Device            string             `json:"device"` // e.g. /dev/sda
	Name              string             `json:"name"`   // e.g. sda
	Model             string             `json:"model"`
	SizeBytes         int64              `json:"sizeBytes"`
	IsUSB             bool               `json:"isUsb"`
	Removable         bool               `json:"removable"`
	Partitions        []PartitionInfo    `json:"partitions"`
	DetectedOS        string             `json:"detectedOs"`      // leer, original, bm2lts, 378, installiert, unbekannt
	DetectedOSLabel   string             `json:"detectedOsLabel"` // human-readable German label
	OSDetails         []string           `json:"osDetails"`
	RecordingCount    int                `json:"recordingCount"`
	RecordingSamples  []string           `json:"recordingSamples"`
	FirmwareFound     *FirmwareCandidate `json:"firmwareFound,omitempty"`
	UnknownFirmwares  []FirmwareCandidate `json:"unknownFirmwares,omitempty"`
	Has378DualLayout  bool               `json:"has378DualLayout"`
}

type USBTarget struct {
	Device     string `json:"device"`
	FSType     string `json:"fsType"`
	Label      string `json:"label"`
	SizeBytes  int64  `json:"sizeBytes"`
	FreeBytes  int64  `json:"freeBytes"`
	IsBootUSB  bool   `json:"isBootUsb"`
}

type SystemReport struct {
	ProductName    string             `json:"productName"`
	ProductVersion string             `json:"productVersion"`
	Hardware       HardwareInfo       `json:"hardware"`
	InternalDisks  []DiskInspection   `json:"internalDisks"`
	USBDisks       []DiskInspection   `json:"usbDisks"`
	ActiveFirmware *FirmwareCandidate `json:"activeFirmware,omitempty"`
	NetworkOnly    bool               `json:"networkOnly"`
}

func detectHardware() HardwareInfo {
	pci := map[string]bool{}
	var pciList []string
	if entries, err := os.ReadDir("/sys/bus/pci/devices"); err == nil {
		for _, e := range entries {
			v, err1 := os.ReadFile(filepath.Join("/sys/bus/pci/devices", e.Name(), "vendor"))
			d, err2 := os.ReadFile(filepath.Join("/sys/bus/pci/devices", e.Name(), "device"))
			if err1 == nil && err2 == nil {
				vs := strings.TrimPrefix(strings.ToLower(strings.TrimSpace(string(v))), "0x")
				ds := strings.TrimPrefix(strings.ToLower(strings.TrimSpace(string(d))), "0x")
				if vs != "" && ds != "" {
					id := vs + ":" + ds
					if !pci[id] {
						pci[id] = true
						pciList = append(pciList, id)
					}
				}
			}
		}
	}
	sort.Strings(pciList)

	hw := HardwareInfo{
		MainboardID:   "unknown",
		MainboardName: "Unbekannte Hauptplatine",
		BoardSupport:  "unbekannt",
		PanelDevice:   "/dev/ttyS1",
		HDCardPresent: pci["1905:8100"],
		PCIIDs:        pciList,
	}
	if _, err := os.Stat("/run/mock_ehd.env"); err == nil {
		hw.HDCardPresent = true
	}

	switch {
	case pci["1002:7910"]:
		hw.MainboardID = "1002:7910"
		hw.MainboardName = "Kontron KT690/mITX (ReelBox Avantgarde II, AMD RS690)"
		hw.BoardSupport = "geprueft"
		hw.PanelDevice = "/dev/ttyS1"
	case pci["8086:27a0"]:
		hw.MainboardID = "8086:27a0"
		hw.MainboardName = "Kontron 986LCD-M/mITX (ältere ReelBox Avantgarde, Intel 945GM)"
		hw.BoardSupport = "ungeprueft_belegt"
		hw.PanelDevice = "/dev/ttyS2"
	case pci["8086:0709"]:
		hw.MainboardID = "8086:0709"
		hw.MainboardName = "ReelBox Avantgarde III / ICE (nicht unterstützt)"
		hw.BoardSupport = "nicht_unterstuetzt"
		hw.PanelDevice = "/dev/ttyS0"
	}

	if raw, err := os.ReadFile("/proc/cpuinfo"); err == nil {
		for _, ln := range strings.Split(string(raw), "\n") {
			if strings.HasPrefix(ln, "model name") {
				if _, val, ok := strings.Cut(ln, ":"); ok {
					hw.CPUModel = strings.TrimSpace(val)
					break
				}
			}
		}
	}
	if raw, err := os.ReadFile("/proc/meminfo"); err == nil {
		for _, ln := range strings.Split(string(raw), "\n") {
			if strings.HasPrefix(ln, "MemTotal:") {
				fields := strings.Fields(ln)
				if len(fields) >= 2 {
					if kb, err := strconv.Atoi(fields[1]); err == nil {
						hw.RAMMiB = kb / 1024
					}
				}
				break
			}
		}
	}

	var devs []string
	if hw.MainboardID != "1002:7910" {
		devs = append(devs, "abweichende Hauptplatine ("+hw.MainboardName+")")
	}
	if !hw.HDCardPresent {
		devs = append(devs, "keine HD-Karte (PCI 1905:8100)")
	}
	if len(devs) == 0 {
		hw.TestedReference = true
		hw.Notice = "Geprüft bisher nur auf einer AVG II (KT690/mITX) mit HD-Karte und NetCeiver mit 3x DVB-C."
	} else {
		hw.TestedReference = false
		hw.Notice = "Geprüft bisher nur auf einer AVG II (KT690/mITX) mit HD-Karte und NetCeiver mit 3x DVB-C. Abweichung: " + strings.Join(devs, "; ") + "."
	}
	return hw
}

func isUSBSysBlock(name string) bool {
	realPath, err := filepath.EvalSymlinks(filepath.Join("/sys/block", name))
	if err != nil {
		return false
	}
	return strings.Contains(realPath, "/usb")
}

func readSysInt64(path string) int64 {
	raw, err := os.ReadFile(path)
	if err != nil {
		return 0
	}
	v, _ := strconv.ParseInt(strings.TrimSpace(string(raw)), 10, 64)
	return v
}

func readSysString(path string) string {
	raw, err := os.ReadFile(path)
	if err != nil {
		return ""
	}
	return strings.TrimSpace(string(raw))
}

func blkidValue(dev, tag string) string {
	out, err := exec.Command("blkid", "-s", tag, "-o", "value", dev).Output()
	if err != nil {
		return ""
	}
	return strings.TrimSpace(string(out))
}

func ensureDiskRO(diskName string) {
	_ = exec.Command("blockdev", "--setro", "/dev/"+diskName).Run()
	matches, _ := filepath.Glob("/dev/" + diskName + "[0-9]*")
	for _, p := range matches {
		_ = exec.Command("blockdev", "--setro", p).Run()
	}
	matchesP, _ := filepath.Glob("/dev/" + diskName + "p[0-9]*")
	for _, p := range matchesP {
		_ = exec.Command("blockdev", "--setro", p).Run()
	}
}

func verifyFirmwareFile(path string) (size int64, sha string, known bool, desc string, err error) {
	f, err := os.Open(path)
	if err != nil {
		return 0, "", false, "", err
	}
	defer f.Close()
	fi, err := f.Stat()
	if err != nil || !fi.Mode().IsRegular() {
		return 0, "", false, "", fmt.Errorf("keine regulaere Datei")
	}
	h := sha256.New()
	n, err := io.Copy(h, io.LimitReader(f, 16*1024*1024))
	if err != nil {
		return 0, "", false, "", err
	}
	sha = hex.EncodeToString(h.Sum(nil))
	if d, ok := KnownFirmwareHashes[sha]; ok && n == KnownFirmwareBytes {
		return n, sha, true, d, nil
	}
	return n, sha, false, "", nil
}

// extractFirmwareFromCpioGz scans a gzip-compressed newc CPIO archive (such as 378 AVGH.GZ)
// for karte.bin or fw/karte.bin, returning its exact bytes if found.
func extractFirmwareFromCpioGz(gzPath string) (innerName string, data []byte, err error) {
	f, err := os.Open(gzPath)
	if err != nil {
		return "", nil, err
	}
	defer f.Close()
	gr, err := gzip.NewReader(f)
	if err != nil {
		return "", nil, err
	}
	defer gr.Close()

	hdr := make([]byte, 110)
	for {
		if _, err := io.ReadFull(gr, hdr); err != nil {
			if err == io.EOF || err == io.ErrUnexpectedEOF {
				return "", nil, os.ErrNotExist
			}
			return "", nil, err
		}
		if !bytes.Equal(hdr[:6], []byte("070701")) && !bytes.Equal(hdr[:6], []byte("070702")) {
			return "", nil, fmt.Errorf("ungueltiger CPIO-Header")
		}
		filesize, err1 := strconv.ParseInt(string(hdr[54:62]), 16, 64)
		namesize, err2 := strconv.ParseInt(string(hdr[94:102]), 16, 64)
		if err1 != nil || err2 != nil || namesize <= 0 || namesize > 4096 || filesize < 0 || filesize > 128*1024*1024 {
			return "", nil, fmt.Errorf("ungueltige CPIO-Groesse")
		}
		nameBuf := make([]byte, namesize)
		if _, err := io.ReadFull(gr, nameBuf); err != nil {
			return "", nil, err
		}
		name := strings.TrimSuffix(string(nameBuf), "\x00")
		namePad := (4 - ((110 + namesize) % 4)) % 4
		if namePad > 0 {
			if _, err := io.CopyN(io.Discard, gr, namePad); err != nil {
				return "", nil, err
			}
		}
		if name == "TRAILER!!!" {
			return "", nil, os.ErrNotExist
		}
		clean := strings.TrimPrefix(name, "./")
		if clean == "karte.bin" || clean == "fw/karte.bin" || clean == "linux.bin" {
			buf := make([]byte, filesize)
			if _, err := io.ReadFull(gr, buf); err != nil {
				return "", nil, err
			}
			return clean, buf, nil
		}
		dataPad := (4 - (filesize % 4)) % 4
		if _, err := io.CopyN(io.Discard, gr, filesize+dataPad); err != nil {
			return "", nil, err
		}
	}
}

func saveFirmwareToRAM(data []byte, dst string) error {
	if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
		return err
	}
	tmp := dst + ".tmp"
	if err := os.WriteFile(tmp, data, 0o644); err != nil {
		return err
	}
	return os.Rename(tmp, dst)
}

func countRecordingsUnder(root string, maxSamples int) (int, []string) {
	count := 0
	var samples []string
	if fi, err := os.Stat(root); err != nil || !fi.IsDir() {
		return 0, nil
	}
	_ = filepath.Walk(root, func(path string, info os.FileInfo, err error) error {
		if err != nil || info == nil || !info.IsDir() {
			return nil
		}
		if strings.HasSuffix(info.Name(), ".rec") {
			count++
			if len(samples) < maxSamples {
				rel, rerr := filepath.Rel(root, filepath.Dir(path))
				if rerr == nil && rel != "." && rel != "" {
					samples = append(samples, rel)
				} else {
					samples = append(samples, info.Name())
				}
			}
			return filepath.SkipDir
		}
		return nil
	})
	return count, samples
}

func mountRO(dev, fsType, mnt string) bool {
	_ = os.MkdirAll(mnt, 0o755)
	var opts string
	switch fsType {
	case "ext4", "ext3", "ext2":
		opts = "ro,noload,nosuid,nodev,noexec"
		if exec.Command("mount", "-t", "ext4", "-o", opts, dev, mnt).Run() == nil {
			return true
		}
		return exec.Command("mount", "-t", fsType, "-o", "ro,nosuid,nodev,noexec", dev, mnt).Run() == nil
	case "vfat":
		return exec.Command("mount", "-t", "vfat", "-o", "codepage=437,iocharset=iso8859-1,ro,nosuid,nodev,noexec", dev, mnt).Run() == nil
	case "jfs":
		return exec.Command("mount", "-t", "jfs", "-o", "ro,nosuid,nodev,noexec", dev, mnt).Run() == nil
	default:
		if fsType != "" {
			return exec.Command("mount", "-t", fsType, "-o", "ro,nosuid,nodev,noexec", dev, mnt).Run() == nil
		}
		return false
	}
}

func inspectDisk(diskName, usbBootDir string) DiskInspection {
	dev := "/dev/" + diskName
	ensureDiskRO(diskName)
	sizeSectors := readSysInt64(filepath.Join("/sys/block", diskName, "size"))
	di := DiskInspection{
		Device:          dev,
		Name:            diskName,
		Model:           readSysString(filepath.Join("/sys/block", diskName, "device", "model")),
		SizeBytes:       sizeSectors * 512,
		IsUSB:           isUSBSysBlock(diskName),
		Removable:       readSysString(filepath.Join("/sys/block", diskName, "removable")) == "1",
		DetectedOS:      "leer",
		DetectedOSLabel: "Leere Platte (keine Partitionen)",
	}
	if di.Model == "" {
		di.Model = "unbekanntes Laufwerk"
	}

	// Discover partitions under /sys/block/<diskName>/<diskName>*
	entries, _ := os.ReadDir(filepath.Join("/sys/block", diskName))
	var partNames []string
	for _, e := range entries {
		if !e.IsDir() {
			continue
		}
		if strings.HasPrefix(e.Name(), diskName) {
			if _, err := os.Stat(filepath.Join("/sys/block", diskName, e.Name(), "partition")); err == nil {
				partNames = append(partNames, e.Name())
			}
		}
	}
	sort.Strings(partNames)

	if len(partNames) == 0 {
		// Check if whole disk has a filesystem without partition table
		fs := blkidValue(dev, "TYPE")
		if fs != "" {
			di.DetectedOS = "unbekannt"
			di.DetectedOSLabel = "Unbekanntes Dateisystem ohne Partitionstabelle (" + fs + ")"
		}
		return di
	}

	di.DetectedOS = "unbekannt"
	di.DetectedOSLabel = "Vorhandene Partitionen (unbekanntes System)"

	has378Boot := false
	hasTheoBoot := false
	hasAvgArchiv := false
	hasOriginal := false
	hasBM2LTS := false

	mnt := "/run/probe-mnt"
	for _, pn := range partNames {
		pdev := "/dev/" + pn
		pinfo := PartitionInfo{
			Device:    pdev,
			SizeBytes: readSysInt64(filepath.Join("/sys/block", diskName, pn, "size")) * 512,
			FSType:    blkidValue(pdev, "TYPE"),
			Label:     blkidValue(pdev, "LABEL"),
			UUID:      blkidValue(pdev, "UUID"),
			PartUUID:  blkidValue(pdev, "PARTUUID"),
		}
		di.Partitions = append(di.Partitions, pinfo)

		if pinfo.FSType == "" || pinfo.FSType == "swap" {
			continue
		}
		if !mountRO(pdev, pinfo.FSType, mnt) {
			continue
		}

		// 1. Inspect boot/system markers
		if pinfo.FSType == "vfat" && strings.EqualFold(pinfo.Label, "REELBOX") {
			if fileExistsNonEmpty(filepath.Join(mnt, "AVGH.GZ")) {
				has378Boot = true
				di.OSDetails = append(di.OSDetails, fmt.Sprintf("%s: 378-Startpartition (AVGH.GZ)", pdev))
			}
			if fileExistsNonEmpty(filepath.Join(mnt, "VDR_A.ZST")) || fileExistsNonEmpty(filepath.Join(mnt, "VDR_B.ZST")) {
				hasTheoBoot = true
				di.OSDetails = append(di.OSDetails, fmt.Sprintf("%s: A/B-Startpartition (VDR_A/B.ZST)", pdev))
			}
		}

		if pinfo.FSType == "ext4" && strings.EqualFold(pinfo.Label, "AVGARCHIV") {
			hasAvgArchiv = true
			di.OSDetails = append(di.OSDetails, fmt.Sprintf("%s: Archivpartition AVGARCHIV", pdev))
		}

		// BM2LTS detection
		bmMarkers := []string{
			"etc/bm2lts", "etc/bm2lts-version", "usr/share/bm2lts", "var/lib/bm2lts",
			"etc/vdr/bm2lts.conf", "usr/sbin/bm2lts-setup",
		}
		for _, m := range bmMarkers {
			if _, err := os.Stat(filepath.Join(mnt, m)); err == nil {
				hasBM2LTS = true
			}
		}
		for _, txtFile := range []string{"etc/issue", "etc/os-release", "etc/motd", "boot/grub/grub.cfg", "etc/reel/version"} {
			if raw, err := os.ReadFile(filepath.Join(mnt, txtFile)); err == nil {
				if strings.Contains(strings.ToLower(string(raw)), "bm2lts") {
					hasBM2LTS = true
				}
			}
		}
		if hasBM2LTS {
			di.OSDetails = append(di.OSDetails, fmt.Sprintf("%s: BM2LTS-Systempartition", pdev))
		}

		// Original ReelBox software detection (outputs/reelvdr layout)
		origMarkers := []string{
			"etc/init.d/decypher",
			"etc/init/decypher.conf",
			"usr/share/reel/hdimage/linux.bin",
			"etc/default/sysconfig.factory.avg",
			"etc/init.d/reelvdr",
		}
		origHits := 0
		for _, m := range origMarkers {
			if _, err := os.Stat(filepath.Join(mnt, m)); err == nil {
				origHits++
			}
		}
		if origHits > 0 && !hasBM2LTS {
			hasOriginal = true
			di.OSDetails = append(di.OSDetails, fmt.Sprintf("%s: Original ReelBox-Systempartition", pdev))
		}
		if pinfo.FSType == "jfs" {
			if _, err := os.Stat(filepath.Join(mnt, "recordings")); err == nil {
				di.OSDetails = append(di.OSDetails, fmt.Sprintf("%s: JFS-Medienpartition (/media/hd)", pdev))
			}
		}

		// 2. Count existing recordings (never silently deleted!)
		recDirs := []string{
			"recordings",
			"media/hd/recordings",
			"media/hd/video",
			"video",
			"vdr-video",
			"srv/vdr/video",
			"var/lib/video",
		}
		for _, rd := range recDirs {
			c, samps := countRecordingsUnder(filepath.Join(mnt, rd), 5-len(di.RecordingSamples))
			if c > 0 {
				di.RecordingCount += c
				di.RecordingSamples = append(di.RecordingSamples, samps...)
			}
		}

		// 3. Search HD-card firmware (linux.bin / karte.bin) on partition
		fwPaths := []string{
			"usr/share/reel/hdimage/linux.bin",
			"opt/linux.bin",
			"media/hd/opt/linux.bin",
			"boot/linux.bin",
			"etc/reel/linux.bin",
			"BOOT/KARTE.BIN",
			"boot/karte.bin",
			"vdr/fw/karte.bin",
			"karte.bin",
			"linux.bin",
		}
		for _, rel := range fwPaths {
			full := filepath.Join(mnt, rel)
			if !fileExistsNonEmpty(full) {
				continue
			}
			sz, sha, known, desc, err := verifyFirmwareFile(full)
			if err != nil {
				continue
			}
			cand := FirmwareCandidate{
				SourceDesc: fmt.Sprintf("%s:/%s", pdev, rel),
				DiskDev:    dev,
				PartDev:    pdev,
				InnerPath:  rel,
				SizeBytes:  sz,
				SHA256:     sha,
				KnownValid: known,
				KnownDesc:  desc,
			}
			if known && di.FirmwareFound == nil {
				if raw, rerr := os.ReadFile(full); rerr == nil {
					if saveFirmwareToRAM(raw, "/fw/karte.bin") == nil {
						cand.RAMPath = "/fw/karte.bin"
					}
				}
				cCopy := cand
				di.FirmwareFound = &cCopy
			} else if !known {
				di.UnknownFirmwares = append(di.UnknownFirmwares, cand)
			}
		}

		// 4. If 378 AVGH.GZ is present and firmware not yet found, inspect AVGH.GZ CPIO
		if di.FirmwareFound == nil && fileExistsNonEmpty(filepath.Join(mnt, "AVGH.GZ")) {
			if inner, raw, err := extractFirmwareFromCpioGz(filepath.Join(mnt, "AVGH.GZ")); err == nil && len(raw) > 0 {
				sum := sha256.Sum256(raw)
				sha := hex.EncodeToString(sum[:])
				desc, known := KnownFirmwareHashes[sha]
				cand := FirmwareCandidate{
					SourceDesc: fmt.Sprintf("%s:/AVGH.GZ!%s", pdev, inner),
					DiskDev:    dev,
					PartDev:    pdev,
					InnerPath:  "AVGH.GZ!" + inner,
					SizeBytes:  int64(len(raw)),
					SHA256:     sha,
					KnownValid: known && int64(len(raw)) == KnownFirmwareBytes,
					KnownDesc:  desc,
				}
				if cand.KnownValid {
					if saveFirmwareToRAM(raw, "/fw/karte.bin") == nil {
						cand.RAMPath = "/fw/karte.bin"
					}
					cCopy := cand
					di.FirmwareFound = &cCopy
				} else {
					di.UnknownFirmwares = append(di.UnknownFirmwares, cand)
				}
			}
		}

		_ = exec.Command("umount", mnt).Run()
	}

	// Determine primary OS classification
	switch {
	case hasTheoBoot && hasAvgArchiv:
		di.DetectedOS = "installiert"
		di.DetectedOSLabel = productNameVersion() + " (bestehende A/B-Installation)"
		di.Has378DualLayout = true
	case has378Boot && hasAvgArchiv:
		di.DetectedOS = "378"
		di.DetectedOSLabel = "Entwicklungsversion 378 (REELBOX + AVGARCHIV)"
		di.Has378DualLayout = true
	case has378Boot:
		di.DetectedOS = "378"
		di.DetectedOSLabel = "Entwicklungsversion 378 (Startpartition REELBOX)"
	case hasBM2LTS:
		di.DetectedOS = "bm2lts"
		di.DetectedOSLabel = "BM2LTS-Installation"
	case hasOriginal:
		di.DetectedOS = "original"
		di.DetectedOSLabel = "Original ReelBox-Software (ReelVDR)"
	}

	// Also allow manual firmware drop-in on USB stick if not found on disk
	if di.FirmwareFound == nil && usbBootDir != "" {
		for _, rel := range []string{"karte.bin", "linux.bin", "FIRMWARE/linux.bin", "FIRMWARE/karte.bin"} {
			full := filepath.Join(usbBootDir, rel)
			if !fileExistsNonEmpty(full) {
				continue
			}
			sz, sha, known, desc, err := verifyFirmwareFile(full)
			if err == nil && known {
				if raw, rerr := os.ReadFile(full); rerr == nil {
					if saveFirmwareToRAM(raw, "/fw/karte.bin") == nil {
						di.FirmwareFound = &FirmwareCandidate{
							SourceDesc: "USB-Stick:/" + rel,
							InnerPath:  rel,
							SizeBytes:  sz,
							SHA256:     sha,
							KnownValid: true,
							KnownDesc:  desc,
							RAMPath:    "/fw/karte.bin",
						}
						break
					}
				}
			}
		}
	}

	return di
}

func fileExistsNonEmpty(p string) bool {
	fi, err := os.Stat(p)
	return err == nil && fi.Mode().IsRegular() && fi.Size() > 0
}

func inspectSystem(usbBootDir string) SystemReport {
	loadProdukt()
	rep := SystemReport{
		ProductName:    prodName,
		ProductVersion: prodVersion,
		Hardware:       detectHardware(),
	}

	entries, _ := os.ReadDir("/sys/block")
	var names []string
	for _, e := range entries {
		n := e.Name()
		if strings.HasPrefix(n, "loop") || strings.HasPrefix(n, "ram") || strings.HasPrefix(n, "zram") ||
			strings.HasPrefix(n, "dm-") || strings.HasPrefix(n, "sr") {
			continue
		}
		if readSysInt64(filepath.Join("/sys/block", n, "size")) <= 0 {
			continue
		}
		names = append(names, n)
	}
	sort.Strings(names)

	for _, n := range names {
		di := inspectDisk(n, usbBootDir)
		if di.IsUSB || di.Removable {
			// Skip inspecting boot USB stick as internal disk
			rep.USBDisks = append(rep.USBDisks, di)
		} else {
			rep.InternalDisks = append(rep.InternalDisks, di)
			if di.FirmwareFound != nil && rep.ActiveFirmware == nil {
				fw := *di.FirmwareFound
				rep.ActiveFirmware = &fw
			}
		}
	}

	// Final fallback: check USB boot dir directly even if no internal disk exists
	if rep.ActiveFirmware == nil && usbBootDir != "" {
		for _, rel := range []string{"karte.bin", "linux.bin", "FIRMWARE/linux.bin", "FIRMWARE/karte.bin"} {
			full := filepath.Join(usbBootDir, rel)
			if !fileExistsNonEmpty(full) {
				continue
			}
			sz, sha, known, desc, err := verifyFirmwareFile(full)
			if err == nil && known {
				if raw, rerr := os.ReadFile(full); rerr == nil {
					if saveFirmwareToRAM(raw, "/fw/karte.bin") == nil {
						rep.ActiveFirmware = &FirmwareCandidate{
							SourceDesc: "USB-Stick:/" + rel,
							InnerPath:  rel,
							SizeBytes:  sz,
							SHA256:     sha,
							KnownValid: true,
							KnownDesc:  desc,
							RAMPath:    "/fw/karte.bin",
						}
						break
					}
				}
			}
		}
	}

	rep.NetworkOnly = (rep.ActiveFirmware == nil)
	return rep
}

func formatBytes(b int64) string {
	const (
		kib = 1024
		mib = 1024 * kib
		gib = 1024 * mib
	)
	switch {
	case b >= gib:
		return fmt.Sprintf("%.1f GiB", float64(b)/float64(gib))
	case b >= mib:
		return fmt.Sprintf("%.1f MiB", float64(b)/float64(mib))
	case b >= kib:
		return fmt.Sprintf("%.1f KiB", float64(b)/float64(kib))
	default:
		return fmt.Sprintf("%d B", b)
	}
}

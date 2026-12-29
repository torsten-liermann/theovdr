// SPDX-License-Identifier: GPL-2.0-only
// Full read-only disk backup onto USB storage (gzip compressed, FAT32-safe splitting, SHA-256 verified)
// before any destructive disk modification.
package main

import (
	"compress/gzip"
	"crypto/sha256"
	"encoding/hex"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"time"
)

const fat32ChunkBytes = 1900 * 1024 * 1024 // 1.9 GiB safe split threshold for FAT32

type BackupResult struct {
	TargetDir    string   `json:"targetDir"`
	Files        []string `json:"files"`
	RawDiskBytes int64    `json:"rawDiskBytes"`
	RawSHA256    string   `json:"rawSha256"`
	WrittenBytes int64    `json:"writtenBytes"`
}

func fsFreeBytes(dir string) int64 {
	var st syscall.Statfs_t
	if err := syscall.Statfs(dir, &st); err != nil {
		return 0
	}
	return int64(st.Bavail) * int64(st.Bsize)
}

// findWritableBackupDir looks for a second USB partition or remounts the boot USB stick rw
// (into BACKUP/) and returns the directory plus a cleanup function that syncs & restores ro.
func findWritableBackupDir(explicitDir string) (dir string, cleanup func(), err error) {
	if explicitDir != "" {
		if err := os.MkdirAll(explicitDir, 0o755); err != nil {
			return "", nil, err
		}
		return explicitDir, func() {}, nil
	}

	// 1. Prefer a second USB disk/partition (not boot USB LABEL=VDR_USB)
	bootUSBDev := ""
	if raw, err := os.ReadFile("/run/usb.dev"); err == nil {
		bootUSBDev = strings.TrimSpace(string(raw))
	}
	entries, _ := os.ReadDir("/sys/block")
	for _, e := range entries {
		n := e.Name()
		if !isUSBSysBlock(n) && readSysString(filepath.Join("/sys/block", n, "removable")) != "1" {
			continue
		}
		parts, _ := filepath.Glob("/dev/" + n + "[0-9]*")
		for _, p := range parts {
			if p == bootUSBDev {
				continue
			}
			fs := blkidValue(p, "TYPE")
			if fs != "vfat" && fs != "ext4" && fs != "ext3" && fs != "ext2" {
				continue
			}
			mnt := "/run/usb-backup"
			_ = os.MkdirAll(mnt, 0o755)
			_ = exec.Command("blockdev", "--setrw", "/dev/"+n).Run()
			_ = exec.Command("blockdev", "--setrw", p).Run()
			opts := "rw,nosuid,nodev,noexec"
			if fs == "vfat" {
				opts = "codepage=437,iocharset=iso8859-1," + opts
			}
			if exec.Command("mount", "-t", fs, "-o", opts, p, mnt).Run() == nil {
				outDir := filepath.Join(mnt, "BACKUP")
				if os.MkdirAll(outDir, 0o755) == nil && fsFreeBytes(outDir) > 16*1024*1024 {
					return outDir, func() {
						_ = exec.Command("sync").Run()
						_ = exec.Command("umount", mnt).Run()
						_ = exec.Command("blockdev", "--setro", p).Run()
					}, nil
				}
				_ = exec.Command("umount", mnt).Run()
			}
		}
	}

	// 2. Fall back to boot USB stick itself (remount /run/usb-ro -> /run/usb-backup rw)
	if bootUSBDev != "" {
		diskBase := strings.TrimRight(filepath.Base(bootUSBDev), "0123456789")
		mnt := "/run/usb-backup"
		_ = os.MkdirAll(mnt, 0o755)
		_ = exec.Command("blockdev", "--setrw", "/dev/"+diskBase).Run()
		_ = exec.Command("blockdev", "--setrw", bootUSBDev).Run()
		if exec.Command("mount", "-t", "vfat", "-o", "codepage=437,iocharset=iso8859-1,rw,nosuid,nodev,noexec", bootUSBDev, mnt).Run() == nil {
			outDir := filepath.Join(mnt, "BACKUP")
			if os.MkdirAll(outDir, 0o755) == nil && fsFreeBytes(outDir) > 16*1024*1024 {
				return outDir, func() {
					_ = exec.Command("sync").Run()
					_ = exec.Command("umount", mnt).Run()
					_ = exec.Command("blockdev", "--setro", bootUSBDev).Run()
				}, nil
			}
			_ = exec.Command("umount", mnt).Run()
		}
	}

	return "", nil, fmt.Errorf("kein beschreibbares USB-Ziel mit ausreichend freiem Speicher gefunden")
}

type splitFileWriter struct {
	basePath     string
	maxChunk     int64
	partIdx      int
	curFile      *os.File
	curWritten   int64
	totalWritten int64
	files        []string
}

func (w *splitFileWriter) openNext() error {
	if w.curFile != nil {
		if err := w.curFile.Sync(); err != nil {
			_ = w.curFile.Close()
			return err
		}
		if err := w.curFile.Close(); err != nil {
			return err
		}
		w.curFile = nil
	}
	var p string
	if w.partIdx == 0 {
		p = w.basePath
	} else {
		p = fmt.Sprintf("%s.part%02d", w.basePath, w.partIdx)
	}
	f, err := os.OpenFile(p, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, 0o644)
	if err != nil {
		return err
	}
	w.curFile = f
	w.curWritten = 0
	w.files = append(w.files, p)
	w.partIdx++
	return nil
}

func (w *splitFileWriter) Write(p []byte) (int, error) {
	written := 0
	for len(p) > 0 {
		if w.curFile == nil || (w.maxChunk > 0 && w.curWritten >= w.maxChunk) {
			if err := w.openNext(); err != nil {
				return written, err
			}
		}
		chunk := p
		if w.maxChunk > 0 && int64(len(chunk)) > w.maxChunk-w.curWritten {
			chunk = p[:w.maxChunk-w.curWritten]
		}
		n, err := w.curFile.Write(chunk)
		w.curWritten += int64(n)
		w.totalWritten += int64(n)
		written += n
		p = p[n:]
		if err != nil {
			return written, err
		}
	}
	return written, nil
}

func (w *splitFileWriter) Close() error {
	if w.curFile == nil {
		return nil
	}
	err1 := w.curFile.Sync()
	err2 := w.curFile.Close()
	w.curFile = nil
	if err1 != nil {
		return err1
	}
	return err2
}

// backupDiskToUSB creates a gzip-compressed image of disk.Device (strictly read-only!)
// plus SHA256SUMS and INFO.txt in backupDir.
func backupDiskToUSB(disk DiskInspection, explicitDir string, progress func(done, total int64)) (BackupResult, error) {
	var res BackupResult
	ensureDiskRO(disk.Name)

	targetDir, cleanup, err := findWritableBackupDir(explicitDir)
	if err != nil {
		return res, err
	}
	defer cleanup()

	ts := time.Now().UTC().Format("20060102-150405")
	subDir := filepath.Join(targetDir, fmt.Sprintf("sicherung-%s-%s", disk.Name, ts))
	if err := os.MkdirAll(subDir, 0o755); err != nil {
		return res, err
	}

	src, err := os.Open(disk.Device)
	if err != nil {
		return res, fmt.Errorf("Quellplatte %s nicht lesbar: %w", disk.Device, err)
	}
	defer src.Close()

	baseImg := filepath.Join(subDir, fmt.Sprintf("%s-%s.img.gz", disk.Name, disk.DetectedOS))
	sw := &splitFileWriter{basePath: baseImg, maxChunk: fat32ChunkBytes}
	gz, err := gzip.NewWriterLevel(sw, gzip.BestSpeed)
	if err != nil {
		return res, err
	}

	rawHash := sha256.New()
	buf := make([]byte, 1024*1024)
	var copied int64
	lastReport := time.Now()
	for {
		n, rerr := src.Read(buf)
		if n > 0 {
			if _, werr := rawHash.Write(buf[:n]); werr != nil {
				_ = gz.Close()
				_ = sw.Close()
				return res, werr
			}
			if _, werr := gz.Write(buf[:n]); werr != nil {
				_ = gz.Close()
				_ = sw.Close()
				return res, fmt.Errorf("Schreiben der Sicherung fehlgeschlagen (USB voll?): %w", werr)
			}
			copied += int64(n)
			if progress != nil && time.Since(lastReport) >= 500*time.Millisecond {
				progress(copied, disk.SizeBytes)
				lastReport = time.Now()
			}
		}
		if rerr == io.EOF {
			break
		}
		if rerr != nil {
			_ = gz.Close()
			_ = sw.Close()
			return res, fmt.Errorf("Lesefehler auf %s: %w", disk.Device, rerr)
		}
	}
	if err := gz.Close(); err != nil {
		_ = sw.Close()
		return res, err
	}
	if err := sw.Close(); err != nil {
		return res, err
	}
	if progress != nil {
		progress(copied, disk.SizeBytes)
	}

	rawSHA := hex.EncodeToString(rawHash.Sum(nil))

	// Write SHA256SUMS of all created image files + raw disk info
	var sumLines []string
	for _, fpath := range sw.files {
		f, err := os.Open(fpath)
		if err != nil {
			return res, err
		}
		fh := sha256.New()
		_, err = io.Copy(fh, f)
		_ = f.Close()
		if err != nil {
			return res, err
		}
		sumLines = append(sumLines, fmt.Sprintf("%s  %s", hex.EncodeToString(fh.Sum(nil)), filepath.Base(fpath)))
	}
	if err := os.WriteFile(filepath.Join(subDir, "SHA256SUMS"), []byte(strings.Join(sumLines, "\n")+"\n"), 0o644); err != nil {
		return res, err
	}

	infoTxt := fmt.Sprintf("Sicherung der ReelBox-Festplatte vor der Installation von %s\n"+
		"Quelle:          %s (%s, %s)\n"+
		"Erkanntes OS:    %s\n"+
		"Aufnahmen:       %d\n"+
		"Rohgroesse:      %d Bytes\n"+
		"Roh-SHA256:      %s\n"+
		"Komprimiert:     %d Bytes (%d Datei(en))\n"+
		"Wiederherstellen: cat %s* | gzip -dc | dd of=/dev/sdX bs=4M status=progress\n",
		productNameVersion(), disk.Device, disk.Model, formatBytes(disk.SizeBytes),
		disk.DetectedOSLabel, disk.RecordingCount, copied, rawSHA,
		sw.totalWritten, len(sw.files), filepath.Base(baseImg))
	if err := os.WriteFile(filepath.Join(subDir, "INFO.txt"), []byte(infoTxt), 0o644); err != nil {
		return res, err
	}

	_ = exec.Command("sync").Run()
	res = BackupResult{
		TargetDir:    subDir,
		Files:        sw.files,
		RawDiskBytes: copied,
		RawSHA256:    rawSHA,
		WrittenBytes: sw.totalWritten,
	}
	return res, nil
}

// SPDX-License-Identifier: GPL-2.0-only
// Safe double-confirmed HDD installation for ReelBox Avantgarde II.
// Supports:
//   - Non-destructive 378 upgrade (preserves AVGARCHIV ext4 & recordings)
//   - Clean MBR + FAT16 (LABEL=REELBOX, SYSLINUX A/B) + ext4 (LABEL=AVGARCHIV) install
//   - Local HD-card firmware installation (from verified disk/USB candidate, never bundled)
//   - Automatic "Nur Netzwerk" configuration when no verified HD-card firmware is present
package main

import (
	"crypto/rand"
	"crypto/sha256"
	"encoding/hex"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"time"
)

type InstallOptions struct {
	TargetDisk       DiskInspection
	USBDir           string
	Firmware         *FirmwareCandidate
	Preserve378Data  bool // Keep existing AVGARCHIV (sda2) on 378 disks
	Confirm1         bool // First confirmation (disk & contents shown)
	Confirm2         bool // Second confirmation (explicit irreversible write approval)
	ExtraAppendArgs  string
	LogFn            func(string)
}

type InstallResult struct {
	DiskDevice     string `json:"diskDevice"`
	BootPart       string `json:"bootPart"`
	ArchPart       string `json:"archPart"`
	Mode           string `json:"mode"` // "fresh" or "upgrade-378"
	FirmwareSaved  bool   `json:"firmwareSaved"`
	NetworkOnly    bool   `json:"networkOnly"`
	PairID         string `json:"pairId"`
	BootPartUUID   string `json:"bootPartUuid"`
	ArchUUID       string `json:"archUuid"`
	ImageSHA256    string `json:"imageSha256"`
	LinuxSHA256    string `json:"linuxSha256"`
}

func sha256File(path string) (string, int64, error) {
	f, err := os.Open(path)
	if err != nil {
		return "", 0, err
	}
	defer f.Close()
	h := sha256.New()
	n, err := io.Copy(h, f)
	if err != nil {
		return "", 0, err
	}
	return hex.EncodeToString(h.Sum(nil)), n, nil
}

func copyVerified(src, dst, wantSHA string) error {
	tmp := dst + ".TMP"
	in, err := os.Open(src)
	if err != nil {
		return err
	}
	defer in.Close()
	out, err := os.OpenFile(tmp, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, 0o644)
	if err != nil {
		return err
	}
	if _, err := io.Copy(out, in); err != nil {
		_ = out.Close()
		_ = os.Remove(tmp)
		return err
	}
	if err := out.Sync(); err != nil {
		_ = out.Close()
		_ = os.Remove(tmp)
		return err
	}
	if err := out.Close(); err != nil {
		_ = os.Remove(tmp)
		return err
	}
	got, _, err := sha256File(tmp)
	if err != nil {
		_ = os.Remove(tmp)
		return err
	}
	if wantSHA != "" && got != wantSHA {
		_ = os.Remove(tmp)
		return fmt.Errorf("SHA-256-Abweichung fuer %s (%s != %s)", dst, got, wantSHA)
	}
	if err := os.Rename(tmp, dst); err != nil {
		_ = os.Remove(tmp)
		return err
	}
	return nil
}

func runCmd(name string, args ...string) error {
	cmd := exec.Command(name, args...)
	cmd.Env = append(os.Environ(), "MTOOLS_SKIP_CHECK=1")
	out, err := cmd.CombinedOutput()
	if err != nil {
		return fmt.Errorf("%s %s fehlgeschlagen: %w (%s)", name, strings.Join(args, " "), err, strings.TrimSpace(string(out)))
	}
	return nil
}

func randomHex16Bytes() (string, error) {
	var b [16]byte
	if _, err := rand.Read(b[:]); err != nil {
		return "", err
	}
	return hex.EncodeToString(b[:]), nil
}

func readFirstField(path string) string {
	raw, err := os.ReadFile(path)
	if err != nil {
		return ""
	}
	fields := strings.Fields(string(raw))
	if len(fields) == 0 {
		return ""
	}
	return strings.ToLower(strings.TrimSpace(fields[0]))
}

func partPath(diskDev string, num int) string {
	base := filepath.Base(diskDev)
	if len(base) > 0 && base[len(base)-1] >= '0' && base[len(base)-1] <= '9' {
		return fmt.Sprintf("%sp%d", diskDev, num)
	}
	return fmt.Sprintf("%s%d", diskDev, num)
}

func waitForBlockDevice(dev string, timeout time.Duration) error {
	deadline := time.Now().Add(timeout)
	for time.Now().Before(deadline) {
		if fi, err := os.Stat(dev); err == nil && (fi.Mode()&os.ModeDevice) != 0 {
			return nil
		}
		time.Sleep(100 * time.Millisecond)
	}
	return fmt.Errorf("Blockgeraet %s erschien nicht rechtzeitig", dev)
}

func writeFileAtomic(dst string, data []byte, mode os.FileMode) error {
	if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
		return err
	}
	tmp := dst + ".TMP"
	f, err := os.OpenFile(tmp, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, mode)
	if err != nil {
		return err
	}
	if _, err := f.Write(data); err != nil {
		_ = f.Close()
		_ = os.Remove(tmp)
		return err
	}
	if err := f.Sync(); err != nil {
		_ = f.Close()
		_ = os.Remove(tmp)
		return err
	}
	if err := f.Close(); err != nil {
		_ = os.Remove(tmp)
		return err
	}
	return os.Rename(tmp, dst)
}

func writeSyslinuxMBR(disk string) error {
	mbrPath := "/usr/share/syslinux/mbr.bin"
	mbrData, err := os.ReadFile(mbrPath)
	if err != nil || len(mbrData) < 440 {
		return fmt.Errorf("SYSLINUX mbr.bin fehlt unter %s", mbrPath)
	}
	df, err := os.OpenFile(disk, os.O_WRONLY, 0)
	if err != nil {
		return fmt.Errorf("MBR nicht schreibbar: %w", err)
	}
	if _, err := df.WriteAt(mbrData[:440], 0); err != nil {
		_ = df.Close()
		return fmt.Errorf("MBR-Schreibfehler: %w", err)
	}
	if err := df.Sync(); err != nil {
		_ = df.Close()
		return fmt.Errorf("MBR-Sync fehlgeschlagen: %w", err)
	}
	return df.Close()
}

func performInstall(opts InstallOptions) (InstallResult, error) {
	var res InstallResult
	logStep := func(s string) {
		if opts.LogFn != nil {
			opts.LogFn(s)
		}
	}

	// Hard guard: NEVER write without explicit double confirmation!
	if !opts.Confirm1 || !opts.Confirm2 {
		return res, fmt.Errorf("Installation verweigert: doppelte Bestaetigung erforderlich")
	}
	if opts.TargetDisk.Device == "" || opts.TargetDisk.IsUSB || opts.TargetDisk.Removable {
		return res, fmt.Errorf("ungueltige Zielplatte (%s) – nur interne Festplatten erlaubt", opts.TargetDisk.Device)
	}
	if opts.TargetDisk.SizeBytes < 256*1024*1024 {
		return res, fmt.Errorf("Zielplatte zu klein (%s, mindestens 256 MiB erforderlich)", formatBytes(opts.TargetDisk.SizeBytes))
	}

	linuxSrc := filepath.Join(opts.USBDir, "LINUX")
	sysSrc := filepath.Join(opts.USBDir, "SYSTEM.ZST")
	if !fileExistsNonEmpty(linuxSrc) || !fileExistsNonEmpty(sysSrc) {
		return res, fmt.Errorf("USB-Nutzdaten fehlen in %s (LINUX / SYSTEM.ZST)", opts.USBDir)
	}

	logStep("Pruefe Pruefsummen der USB-Installationsdateien...")
	linuxSHA, _, err := sha256File(linuxSrc)
	if err != nil {
		return res, err
	}
	if want := readFirstField(filepath.Join(opts.USBDir, "LINUX.SHA")); want != "" && want != linuxSHA {
		return res, fmt.Errorf("LINUX auf USB-Stick beschaedigt (SHA-256 stimmt nicht)")
	}
	sysSHA, _, err := sha256File(sysSrc)
	if err != nil {
		return res, err
	}
	if want := readFirstField(filepath.Join(opts.USBDir, "SYSTEM.SHA")); want != "" && want != sysSHA {
		return res, fmt.Errorf("SYSTEM.ZST auf USB-Stick beschaedigt (SHA-256 stimmt nicht)")
	}

	// Verify firmware in RAM before touching disk
	var fwBytes []byte
	var fwSHA string
	if opts.Firmware != nil && opts.Firmware.KnownValid {
		ramPath := opts.Firmware.RAMPath
		if ramPath == "" {
			ramPath = "/fw/karte.bin"
		}
		if raw, rerr := os.ReadFile(ramPath); rerr == nil && int64(len(raw)) == KnownFirmwareBytes {
			s := sha256.Sum256(raw)
			got := hex.EncodeToString(s[:])
			if got == opts.Firmware.SHA256 {
				fwBytes = raw
				fwSHA = got
			}
		}
	}

	disk := opts.TargetDisk.Device
	p1 := partPath(disk, 1)
	p2 := partPath(disk, 2)
	res.DiskDevice = disk
	res.BootPart = p1
	res.ArchPart = p2
	res.LinuxSHA256 = linuxSHA
	res.ImageSHA256 = sysSHA

	// Unlock target disk ONLY AFTER double confirmation + payload verification!
	if err := runCmd("blockdev", "--setrw", disk); err != nil {
		return res, err
	}

	upgradeInstalled := opts.Preserve378Data && opts.TargetDisk.DetectedOS == "installiert" &&
		opts.TargetDisk.Has378DualLayout &&
		len(opts.TargetDisk.Partitions) >= 2 &&
		opts.TargetDisk.Partitions[0].FSType == "vfat" &&
		opts.TargetDisk.Partitions[1].FSType == "ext4" &&
		strings.EqualFold(opts.TargetDisk.Partitions[1].Label, "AVGARCHIV") &&
		opts.TargetDisk.Partitions[0].SizeBytes >= 110*1024*1024

	upgrade378 := !upgradeInstalled && opts.Preserve378Data && opts.TargetDisk.Has378DualLayout &&
		len(opts.TargetDisk.Partitions) >= 2 &&
		opts.TargetDisk.Partitions[0].FSType == "vfat" &&
		opts.TargetDisk.Partitions[1].FSType == "ext4" &&
		strings.EqualFold(opts.TargetDisk.Partitions[1].Label, "AVGARCHIV") &&
		opts.TargetDisk.Partitions[0].SizeBytes >= 110*1024*1024

	if upgradeInstalled {
		res.Mode = "upgrade-installed"
		logStep("Aktualisiere bestehende Installation ohne Datenverlust (AVGARCHIV, Aufnahmen, Einstellungen & Kopplungen bleiben erhalten)...")
		_ = runCmd("blockdev", "--setrw", p1)
		_ = runCmd("blockdev", "--setrw", p2)
		if err := writeSyslinuxMBR(disk); err != nil {
			return res, err
		}
		logStep("Aktualisiere SYSLINUX-Bootloader auf Startpartition...")
		if err := runCmd("syslinux", "-i", p1); err != nil {
			return res, err
		}
	} else if upgrade378 {
		res.Mode = "upgrade-378"
		logStep("Uebernehme bestehendes 378-Partitionslayout (Aufnahmen auf AVGARCHIV bleiben erhalten)...")
		_ = runCmd("blockdev", "--setrw", p1)
		_ = runCmd("blockdev", "--setrw", p2)
		if err := writeSyslinuxMBR(disk); err != nil {
			return res, err
		}
		logStep("Aktualisiere SYSLINUX-Bootloader auf Startpartition...")
		if err := runCmd("syslinux", "-i", p1); err != nil {
			return res, err
		}
	} else {
		res.Mode = "fresh"
		logStep("Erstelle MBR-Partitionstabelle (128 MiB FAT16 REELBOX + ext4 AVGARCHIV)...")
		// 128 MiB FAT16 boot partition (start sector 2048, size 262144 sectors = 128 MiB) + rest ext4
		sfdiskInput := "label: dos\nstart=2048, size=262144, type=06, bootable\nstart=264192, type=83\n"
		cmd := exec.Command("sfdisk", "--force", "--wipe", "always", "--wipe-partitions", "always", disk)
		cmd.Stdin = strings.NewReader(sfdiskInput)
		if out, err := cmd.CombinedOutput(); err != nil {
			return res, fmt.Errorf("sfdisk fehlgeschlagen: %w (%s)", err, strings.TrimSpace(string(out)))
		}
		_ = exec.Command("blockdev", "--rereadpt", disk).Run()
		if err := waitForBlockDevice(p1, 5*time.Second); err != nil {
			return res, err
		}
		if err := waitForBlockDevice(p2, 5*time.Second); err != nil {
			return res, err
		}
		_ = runCmd("blockdev", "--setrw", p1)
		_ = runCmd("blockdev", "--setrw", p2)

		if err := writeSyslinuxMBR(disk); err != nil {
			return res, err
		}

		logStep("Formatiere Startpartition (FAT16 LABEL=REELBOX)...")
		if err := runCmd("mkfs.fat", "-F", "16", "-n", "REELBOX", p1); err != nil {
			return res, err
		}

		logStep("Installiere SYSLINUX-Bootloader auf Startpartition...")
		if err := runCmd("syslinux", "-i", p1); err != nil {
			return res, err
		}

		logStep("Formatiere Archivpartition (ext4 LABEL=AVGARCHIV)...")
		if err := runCmd("mke2fs", "-q", "-F", "-b", "4096", "-t", "ext4", "-T", "largefile", "-m", "0", "-L", "AVGARCHIV",
			"-E", "lazy_itable_init=0,nodiscard,lazy_journal_init=0", p2); err != nil {
			return res, err
		}
	}

	_ = exec.Command("sync").Run()
	bootPartUUID := blkidValue(p1, "PARTUUID")
	archUUID := blkidValue(p2, "UUID")
	if bootPartUUID == "" || archUUID == "" {
		return res, fmt.Errorf("PARTUUID (%q) oder Archiv-UUID (%q) nach Einrichtung nicht lesbar", bootPartUUID, archUUID)
	}
	pairID, err := randomHex16Bytes()
	if err != nil {
		return res, err
	}
	res.BootPartUUID = bootPartUUID
	res.ArchUUID = archUUID
	res.PairID = pairID

	// Mount p1 (REELBOX) and write kernel, A/B images, PAIR.ID, boot configs, optional KARTE.BIN
	mnt1 := "/run/inst-boot"
	mnt2 := "/run/inst-arch"
	_ = os.MkdirAll(mnt1, 0o755)
	_ = os.MkdirAll(mnt2, 0o755)

	if err := runCmd("mount", "-t", "vfat", "-o", "codepage=437,iocharset=iso8859-1,rw,nosuid,nodev,noexec,noatime", p1, mnt1); err != nil {
		return res, err
	}
	defer func() {
		_ = exec.Command("umount", mnt1).Run()
		_ = exec.Command("blockdev", "--flushbufs", p1).Run()
		_ = exec.Command("blockdev", "--setro", p1).Run()
	}()

	// If upgrading 378 and ldlinux.sys is missing, ensure syslinux is installed
	if !fileExistsNonEmpty(filepath.Join(mnt1, "ldlinux.sys")) && !fileExistsNonEmpty(filepath.Join(mnt1, "LDLINUX.SYS")) {
		_ = runCmd("umount", mnt1)
		if err := runCmd("syslinux", "-i", p1); err != nil {
			return res, err
		}
		if err := runCmd("mount", "-t", "vfat", "-o", "codepage=437,iocharset=iso8859-1,rw,nosuid,nodev,noexec,noatime", p1, mnt1); err != nil {
			return res, err
		}
	}

	// On 378 upgrade, check if free space requires removing AVGH.GZ to fit dual A/B slots
	if upgrade378 {
		st, _ := os.Stat(sysSrc)
		needBytes := int64(0)
		if st != nil {
			needBytes = st.Size()*2 + 12*1024*1024
		}
		if fsFreeBytes(mnt1) < needBytes {
			_ = os.Remove(filepath.Join(mnt1, "AVGH.GZ"))
			_ = exec.Command("sync").Run()
		}
	}

	logStep("Schreibe Kernel LINUX und pruefe SHA-256...")
	if err := copyVerified(linuxSrc, filepath.Join(mnt1, "LINUX"), linuxSHA); err != nil {
		return res, err
	}

	if upgradeInstalled && fileExistsNonEmpty(filepath.Join(mnt1, "VDR_A.ZST")) {
		// Vorherigen Stand als A/B-Rueckfall in VDR_B.ZST bewahren und neue Version in VDR_A.ZST schreiben.
		prevPath := filepath.Join(mnt1, "VDR_A.ZST")
		if fileExistsNonEmpty(filepath.Join(mnt1, "BOOT", "SLOT_B.CFG")) && fileExistsNonEmpty(filepath.Join(mnt1, "VDR_B.ZST")) {
			prevPath = filepath.Join(mnt1, "VDR_B.ZST")
		}
		if prevPath != filepath.Join(mnt1, "VDR_B.ZST") {
			if prevSHA, _, serr := sha256File(prevPath); serr == nil {
				logStep("Sichere vorheriges Systemabbild als Rueckfall in VDR_B.ZST...")
				if cerr := copyVerified(prevPath, filepath.Join(mnt1, "VDR_B.ZST"), prevSHA); cerr != nil {
					return res, cerr
				}
			}
		}
		logStep("Schreibe neues Systemabbild nach VDR_A.ZST und pruefe SHA-256...")
		if err := copyVerified(sysSrc, filepath.Join(mnt1, "VDR_A.ZST"), sysSHA); err != nil {
			return res, err
		}
	} else {
		logStep("Schreibe A/B-Systemabbilder VDR_A.ZST & VDR_B.ZST und pruefe SHA-256...")
		if err := copyVerified(sysSrc, filepath.Join(mnt1, "VDR_A.ZST"), sysSHA); err != nil {
			return res, err
		}
		if err := copyVerified(sysSrc, filepath.Join(mnt1, "VDR_B.ZST"), sysSHA); err != nil {
			return res, err
		}
	}

	pairContent := fmt.Sprintf("pair_id=%s\nboot_partuuid=%s\narch_uuid=%s\n", pairID, bootPartUUID, archUUID)
	if err := writeFileAtomic(filepath.Join(mnt1, "BOOT", "PAIR.ID"), []byte(pairContent), 0o644); err != nil {
		return res, err
	}

	if len(fwBytes) > 0 {
		logStep("Sichere gepruefte HD-Karten-Firmware auf Startpartition (/BOOT/KARTE.BIN)...")
		if err := writeFileAtomic(filepath.Join(mnt1, "BOOT", "KARTE.BIN"), fwBytes, 0o644); err != nil {
			return res, err
		}
		got, _, err := sha256File(filepath.Join(mnt1, "BOOT", "KARTE.BIN"))
		if err != nil || got != fwSHA {
			return res, fmt.Errorf("Pruefsummenfehler bei /BOOT/KARTE.BIN")
		}
	}

	extra := ""
	if strings.TrimSpace(opts.ExtraAppendArgs) != "" {
		extra = " " + strings.TrimSpace(opts.ExtraAppendArgs)
	}
	bootCfg := fmt.Sprintf(
		"DEFAULT vdr_a\n"+
			"ONTIMEOUT vdr_a\n"+
			"ONERROR vdr_b\n"+
			"PROMPT 0\n"+
			"TIMEOUT 8\n"+
			"INCLUDE /BOOT/SLOT_A.CFG\n"+
			"INCLUDE /BOOT/SLOT_B.CFG\n"+
			"LABEL vdr_a\n"+
			" KERNEL LINUX\n"+
			" APPEND initrd=VDR_A.ZST rdinit=/init avg.slot=vdr_a avg.boot_partuuid=%s console=tty0 vga=normal quiet loglevel=3 nomodeset pcie_aspm=off consoleblank=0 panic=15 memmap=256K$384M%s\n"+
			"LABEL vdr_b\n"+
			" KERNEL LINUX\n"+
			" APPEND initrd=VDR_B.ZST rdinit=/init avg.slot=vdr_b avg.boot_partuuid=%s console=tty0 vga=normal quiet loglevel=3 nomodeset pcie_aspm=off consoleblank=0 panic=15 memmap=256K$384M%s\n",
		bootPartUUID, extra, bootPartUUID, extra,
	)
	if err := writeFileAtomic(filepath.Join(mnt1, "extlinux.conf"), []byte(bootCfg), 0o644); err != nil {
		return res, err
	}
	if err := writeFileAtomic(filepath.Join(mnt1, "SYSLINUX.CFG"), []byte(bootCfg), 0o644); err != nil {
		return res, err
	}
	slotACfg := "DEFAULT vdr_a\nONTIMEOUT vdr_a\n"
	if err := writeFileAtomic(filepath.Join(mnt1, "BOOT", "SLOT_A.CFG"), []byte(slotACfg), 0o644); err != nil {
		return res, err
	}
	_ = os.Remove(filepath.Join(mnt1, "BOOT", "SLOT_B.CFG"))
	_ = exec.Command("sync").Run()

	if _, err := os.Stat("/usr/bin/avg-bootctl"); err == nil {
		logStep("Pruefe Startkonfiguration mit avg-bootctl...")
		if err := runCmd("/usr/bin/avg-bootctl", "verify-cfg", mnt1); err != nil {
			return res, err
		}
	}

	// Mount p2 (AVGARCHIV) and write avg.format, .disk-pair-id, firmware or network-only flag, first-setup marker
	logStep("Richte Archivpartition AVGARCHIV ein...")
	if err := runCmd("mount", "-t", "ext4", "-o", "rw,noatime,nosuid,nodev,noexec", p2, mnt2); err != nil {
		return res, err
	}
	defer func() {
		_ = exec.Command("sync").Run()
		_ = exec.Command("umount", mnt2).Run()
		_ = exec.Command("blockdev", "--flushbufs", p2).Run()
	}()

	avgFmt := fmt.Sprintf("ReelBox-Archiv-1\n%s\n", archUUID)
	if err := writeFileAtomic(filepath.Join(mnt2, "avg.format"), []byte(avgFmt), 0o644); err != nil {
		return res, err
	}
	if err := os.MkdirAll(filepath.Join(mnt2, "vdr-video"), 0o755); err != nil {
		return res, err
	}

	// Bei 378-Upgrade ohne bestehendes /aufnahme/vdr lassen wir /aufnahme/vdr unangelegt,
	// damit avg-migrate-std beim ersten Start die Erstmigration (plan/ + video/) durchfuehrt.
	// Die HD-Karten-Firmware liegt bereits geprueft unter sda1:/BOOT/KARTE.BIN.
	vdrDir := filepath.Join(mnt2, "vdr")
	hasExistingVdr := fileExistsNonEmpty(filepath.Join(vdrDir, "migration-378.state.json"))
	if upgrade378 && !hasExistingVdr {
		if len(fwBytes) > 0 {
			res.FirmwareSaved = true
			res.NetworkOnly = false
		} else {
			res.FirmwareSaved = false
			res.NetworkOnly = true
		}
	} else {
		if err := os.MkdirAll(filepath.Join(vdrDir, "fw"), 0o755); err != nil {
			return res, err
		}
		if err := os.MkdirAll(filepath.Join(vdrDir, "themes"), 0o755); err != nil {
			return res, err
		}
		if err := os.MkdirAll(filepath.Join(vdrDir, "plugins", "epgsearch"), 0o755); err != nil {
			return res, err
		}
		if err := os.MkdirAll(filepath.Join(vdrDir, "plugins", "streamdev-server"), 0o755); err != nil {
			return res, err
		}
		if err := writeFileAtomic(filepath.Join(vdrDir, ".disk-pair-id"), []byte(pairID+"\n"), 0o644); err != nil {
			return res, err
		}

		// Werkseinstellungen & gueltige Abgleichsdatei fuer avg-migrate-std (R1-konform)
		if !hasExistingVdr {
			stateJSON := []byte("{\n  \"version\": 3,\n  \"base_config_done\": true,\n  \"seen_recordings\": {},\n  \"timers_fingerprint\": \"\"\n}\n")
			if err := writeFileAtomic(filepath.Join(vdrDir, "migration-378.state.json"), stateJSON, 0o644); err != nil {
				return res, err
			}
			if err := writeFileAtomic(filepath.Join(vdrDir, "migration-378.state.json.bak"), stateJSON, 0o644); err != nil {
				return res, err
			}
			for _, pair := range [][2]string{
				{"/etc/vdr/setup.conf.factory", "setup.conf"},
				{"/etc/vdr/remote.conf", "remote.conf"},
				{"/etc/vdr/keymacros.conf", "keymacros.conf"},
				{"/etc/vdr/sources.conf", "sources.conf"},
				{"/etc/vdr/svdrphosts.conf", "svdrphosts.conf"},
				{"/etc/vdr/commands.conf", "commands.conf"},
				{"/etc/vdr/plugins/epgsearch/epgsearchmenu.conf", "plugins/epgsearch/epgsearchmenu.conf"},
				{"/etc/vdr/plugins/streamdev-server/streamdevhosts.conf", "plugins/streamdev-server/streamdevhosts.conf"},
			} {
				if raw, rerr := os.ReadFile(pair[0]); rerr == nil {
					_ = writeFileAtomic(filepath.Join(vdrDir, pair[1]), raw, 0o644)
				}
			}
			if themes, terr := os.ReadDir("/etc/vdr/themes"); terr == nil {
				for _, th := range themes {
					if raw, rerr := os.ReadFile(filepath.Join("/etc/vdr/themes", th.Name())); rerr == nil {
						_ = writeFileAtomic(filepath.Join(vdrDir, "themes", th.Name()), raw, 0o644)
					}
				}
			}
			_ = writeFileAtomic(filepath.Join(vdrDir, "channels.conf"), []byte{}, 0o644)
			_ = writeFileAtomic(filepath.Join(vdrDir, ".first-setup-pending"), []byte("1\n"), 0o644)
		}

		if len(fwBytes) > 0 {
			if err := writeFileAtomic(filepath.Join(vdrDir, "fw", "karte.bin"), fwBytes, 0o644); err != nil {
				return res, err
			}
			got, _, err := sha256File(filepath.Join(vdrDir, "fw", "karte.bin"))
			if err != nil || got != fwSHA {
				return res, fmt.Errorf("Pruefsummenfehler bei /aufnahme/vdr/fw/karte.bin")
			}
			res.FirmwareSaved = true
			res.NetworkOnly = false
		} else {
			logStep("Keine HD-Karten-Firmware gefunden -> aktiviere Betriebsart 'Nur Netzwerk'...")
			if err := writeFileAtomic(filepath.Join(vdrDir, "netzmodus"), []byte("network-only\n"), 0o644); err != nil {
				return res, err
			}
			res.FirmwareSaved = false
			res.NetworkOnly = true
		}
	}

	_ = exec.Command("sync").Run()
	logStep("Installation vollstaendig abgeschlossen und geprueft.")
	return res, nil
}

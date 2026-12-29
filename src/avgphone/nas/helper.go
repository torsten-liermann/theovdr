// SPDX-License-Identifier: GPL-2.0-only
package nas

import (
	"bufio"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"
)

type helperCmd struct {
	Action   string `json:"action"` // "status" | "check" | "activate" | "local"
	Target   Target `json:"target,omitempty"`
	Password string `json:"password,omitempty"`
}

type helperReply struct {
	OK                 bool    `json:"ok"`
	Mode               string  `json:"mode"`
	Phase              string  `json:"phase"`
	Target             *Target `json:"target,omitempty"`
	FreeBytes          int64   `json:"freeBytes,omitempty"`
	Message            string  `json:"message,omitempty"`
	HasChecked         bool    `json:"hasChecked,omitempty"`
	FallbackActive     bool    `json:"fallbackActive,omitempty"`
	DetachPending      bool    `json:"detachPending,omitempty"`
	DetachAttempts     int     `json:"detachAttempts,omitempty"`
	RemountPending     bool    `json:"remountPending,omitempty"`
	LocalSwitchPending bool    `json:"localSwitchPending,omitempty"`
}

type storedSMB struct {
	Target   Target `json:"target"`
	Password string `json:"password"`
}

// MountBackend abstracts the Linux mount/unmount operations so the full helper
// protocol and credential handling can be verified without root in lab tests.
type MountBackend interface {
	Check(t Target, password string) (freeBytes int64, err error)
	Activate(t Target, password string, mountDir string) (freeBytes int64, err error)
	Unmount(mountDir string) error
}

// HealthChecker is an optional extension implemented by backends to verify
// reachability of an active NAS mount within a bounded timeout.
type HealthChecker interface {
	HealthCheck(mountDir string) (freeBytes int64, err error)
}

// ForceUnmounter is an optional extension used during automatic outage fallback
// to detach a dead NAS mount (MNT_DETACH) so VDR is never blocked in D-state.
type ForceUnmounter interface {
	ForceUnmount(mountDir string) error
}

// MountVerifier is an optional extension implemented by backends to verify
// whether mountDir is still actively mounted after an unmount/detach attempt.
type MountVerifier interface {
	IsMounted(mountDir string) (bool, error)
}

// HelperConfig configures the privileged `--nas` daemon.
type HelperConfig struct {
	SocketPath        string
	PlanDir           string        // public netz.json directory (e.g. /aufnahme/plan)
	SecretPath        string        // root-only 0600 SMB credential file (e.g. /aufnahme/.avg-smb)
	MountDir          string        // VDR archive mountpoint (e.g. /run/vdr/video/NAS)
	SVDRPAddr         string        // optional VDR SVDRP address to verify active recordings (e.g. 127.0.0.1:26419)
	AllowLoopback     bool
	OpTimeout         time.Duration // bounded wait for check/activate/unmount (default 5s)
	HealthInterval    time.Duration // periodic check interval when NAS is active (default 5s)
	HealthTimeout     time.Duration // bounded wait for each health check (default 3s)
	OnFallback        func(reason string)
	OnRemounted       func()
	ActiveWriterCheck func(mountDir string) (bool, error)
	Backend           MountBackend
	Log               io.Writer // never receives passwords!
}

const remountDeferredNotice = "NAS wieder erreichbar, Umschaltung nach Aufnahmeende"
const localSwitchDeferredNotice = "Aufnahme auf dem NAS läuft noch, Umschaltung auf lokales Archiv nach Aufnahmeende"

// Helper runs the Unix-socket NAS helper daemon with bounded wait times,
// active mount health monitoring, and automatic fallback to the internal disk.
type Helper struct {
	cfg    HelperConfig
	ln     net.Listener
	stopCh chan struct{}
	wg     sync.WaitGroup

	mu                 sync.Mutex
	closed             bool
	mode               string
	phase              string
	mounted            bool
	fallbackActive     bool
	detachPending      bool
	detachAttempts     int
	remountPending     bool
	localSwitchPending bool
	pendingTarget      *Target
	pendingPass        string // in RAM only while waiting for active recording to end; never logged
	lastMessage        string
	activeTarget       *Target
	freeBytes          int64

	checkedTarget     *Target
	checkedPass       string
	checkedUntil      time.Time
	checkedFree       int64
	bootPass          string // in RAM only for initial boot remount; never logged
	bootRetryDeadline time.Time
}

// NewHelper creates a NAS helper daemon.
func NewHelper(cfg HelperConfig) (*Helper, error) {
	if cfg.SocketPath == "" {
		cfg.SocketPath = DefaultSocket
	}
	if cfg.PlanDir == "" {
		cfg.PlanDir = "/aufnahme/plan"
	}
	if cfg.SecretPath == "" {
		cfg.SecretPath = "/aufnahme/.avg-smb"
	}
	if cfg.MountDir == "" {
		cfg.MountDir = "/run/vdr/video/NAS"
	}
	if cfg.OpTimeout <= 0 {
		cfg.OpTimeout = 5 * time.Second
	}
	if cfg.HealthInterval <= 0 {
		cfg.HealthInterval = 5 * time.Second
	}
	if cfg.HealthTimeout <= 0 {
		cfg.HealthTimeout = 3 * time.Second
	}
	if cfg.Backend == nil {
		cfg.Backend = &linuxMountBackend{}
	}
	if cfg.Log == nil {
		cfg.Log = io.Discard
	}
	h := &Helper{
		cfg:    cfg,
		stopCh: make(chan struct{}),
		mode:   "local",
		phase:  "idle",
	}
	h.loadPersisted()
	return h, nil
}

// Start binds the Unix socket and starts the request loop and NAS health monitor.
func (h *Helper) Start() error {
	_ = os.Remove(h.cfg.SocketPath)
	if err := os.MkdirAll(filepath.Dir(h.cfg.SocketPath), 0755); err != nil {
		return err
	}
	ln, err := net.Listen("unix", h.cfg.SocketPath)
	if err != nil {
		return err
	}
	_ = os.Chmod(h.cfg.SocketPath, 0660)
	h.ln = ln
	h.wg.Add(2)
	go h.serve()
	go h.monitor()
	return nil
}

// Close stops the helper listener, health monitor, and removes the socket.
func (h *Helper) Close() {
	h.mu.Lock()
	if h.closed {
		h.mu.Unlock()
		return
	}
	h.closed = true
	close(h.stopCh)
	ln := h.ln
	h.mu.Unlock()

	if ln != nil {
		_ = ln.Close()
		_ = os.Remove(h.cfg.SocketPath)
	}
	h.wg.Wait()
}

func (h *Helper) serve() {
	defer h.wg.Done()
	for {
		c, err := h.ln.Accept()
		if err != nil {
			return
		}
		h.handleConn(c)
	}
}

// monitor periodically checks an active NAS mount within a bounded timeout.
// On outage it detaches the dead mount so VDR never blocks under LOCK_RECORDINGS_WRITE,
// marks fallbackActive=true, and routes new recordings to the internal disk.
func (h *Helper) monitor() {
	defer h.wg.Done()
	h.tryAutoMountPersisted()
	tick := time.NewTicker(h.cfg.HealthInterval)
	defer tick.Stop()
	for {
		select {
		case <-h.stopCh:
			return
		case <-tick.C:
			h.checkHealthOnce()
		}
	}
}

func (h *Helper) checkHealthOnce() {
	h.tryAutoMountPersisted()
	h.mu.Lock()
	remountPending := h.remountPending && h.pendingTarget != nil
	localSwitchPending := h.localSwitchPending && h.mode != "local"
	mounted := h.mounted
	shouldCheck := (h.mounted || h.detachPending) && h.mode != "local" && !h.fallbackActive
	mountDir := h.cfg.MountDir
	target := cloneTarget(h.activeTarget)
	h.mu.Unlock()

	if remountPending {
		h.tryCompletePendingRemount()
		return
	}

	if localSwitchPending {
		if !h.hasActiveRecordingInPath(mountDir, mounted) {
			h.tryCompletePendingLocalSwitch()
			return
		}
		if !shouldCheck {
			return
		}
	}

	if !shouldCheck {
		return
	}

	// Always verify NAS health before detaching: a healthy NAS MUST NEVER be
	// force-detached (MNT_DETACH), especially during an active recording!
	free, err := h.healthWithTimeout(mountDir, h.cfg.HealthTimeout)
	if err == nil {
		h.mu.Lock()
		if h.mounted && !h.fallbackActive {
			h.freeBytes = free
			if h.detachPending {
				h.detachPending = false
				h.detachAttempts = 0
				if h.localSwitchPending {
					h.phase = "local_pending"
					h.lastMessage = localSwitchDeferredNotice
				} else {
					h.phase = "ready"
					h.lastMessage = "Netzarchiv aktiv"
				}
			}
		}
		h.mu.Unlock()
		return
	}
	causeErr := err
	h.logf("NAS-Überwachung: Ausfall erkannt (%v), löse Mount %s", err, mountDir)

	// Detach AND verify mountDir is genuinely detached before declaring fallback active!
	detachErr := h.detachAndVerify(mountDir, h.cfg.OpTimeout)
	if detachErr != nil {
		h.mu.Lock()
		if h.mode != "local" {
			// Fallback is NOT complete while the dead mount is still attached; keep retrying!
			h.fallbackActive = false
			h.detachPending = true
			h.detachAttempts++
			h.phase = "detach_pending"
			h.freeBytes = 0
			h.lastMessage = fmt.Sprintf("NAS ausgefallen – Ablösen fehlgeschlagen (Versuch %d: %v), wird weiter versucht", h.detachAttempts, detachErr)
		}
		h.mu.Unlock()
		h.logf("NAS-Überwachung: Ablösen noch nicht vollzogen (%v), nächster Versuch folgt", detachErr)
		return
	}

	// Ensure mountDir exists as a plain local directory on the internal video disk so
	// already-programmed VDR timers targeting NAS~... record directly to the internal disk!
	_ = os.MkdirAll(mountDir, 0755)

	reason := "NAS nicht erreichbar – abgelöst, Rückfall auf interne Platte aktiv"
	if causeErr != nil {
		reason = fmt.Sprintf("NAS nicht erreichbar (%v) – abgelöst, Rückfall auf interne Platte aktiv", causeErr)
	}

	h.mu.Lock()
	triggered := false
	if h.mode != "local" {
		h.mounted = false
		h.detachPending = false
		h.detachAttempts = 0
		h.fallbackActive = true
		h.phase = "fallback"
		h.freeBytes = 0
		h.lastMessage = reason
		triggered = true
	}
	h.mu.Unlock()

	if target != nil {
		h.logf("NAS-Rückfall geprüft vollzogen: proto=%s addr=%s share=%s -> interne Platte (%s)", target.Protocol, target.Address, target.Share, mountDir)
	}
	if triggered && h.cfg.OnFallback != nil {
		h.cfg.OnFallback(reason)
	}
}

func (h *Helper) handleConn(c net.Conn) {
	defer c.Close()
	_ = c.SetDeadline(time.Now().Add(h.cfg.OpTimeout + 5*time.Second))
	line, err := bufio.NewReader(io.LimitReader(c, 4096)).ReadBytes('\n')
	if err != nil {
		return
	}
	var cmd helperCmd
	if err := json.Unmarshal(line, &cmd); err != nil {
		_ = json.NewEncoder(c).Encode(helperReply{OK: false, Mode: "local", Phase: "invalid", Message: "ungültige Anfrage"})
		return
	}
	reply := h.process(cmd)
	_ = json.NewEncoder(c).Encode(reply)
}

func (h *Helper) process(cmd helperCmd) helperReply {
	h.mu.Lock()
	defer h.mu.Unlock()

	now := time.Now()
	if h.checkedTarget != nil && now.After(h.checkedUntil) {
		h.checkedTarget = nil
		h.checkedPass = ""
		h.checkedFree = 0
	}

	switch cmd.Action {
	case "status":
		return helperReply{
			OK:                 true,
			Mode:               h.mode,
			Phase:              h.phase,
			Target:             cloneTarget(h.activeTarget),
			FreeBytes:          h.freeBytes,
			Message:            h.lastMessage,
			HasChecked:         h.checkedTarget != nil,
			FallbackActive:     h.fallbackActive,
			DetachPending:      h.detachPending,
			DetachAttempts:     h.detachAttempts,
			RemountPending:     h.remountPending,
			LocalSwitchPending: h.localSwitchPending,
		}

	case "check":
		if err := Validate(cmd.Target, cmd.Password, h.cfg.AllowLoopback); err != nil {
			return h.errReply("invalid", err.Error())
		}
		if cmd.Target.Protocol == "smb" && cmd.Password == "" {
			return h.errReply("auth", "SMB-Kennwort erforderlich")
		}
		h.logf("NAS-Prüfung gestartet: proto=%s addr=%s share=%s user=%s", cmd.Target.Protocol, cmd.Target.Address, cmd.Target.Share, cmd.Target.User)
		free, err := h.checkWithTimeout(cmd.Target, cmd.Password, h.cfg.OpTimeout)
		if err != nil {
			phase := "export"
			if cmd.Target.Protocol == "smb" {
				phase = "auth"
			}
			h.logf("NAS-Prüfung fehlgeschlagen: proto=%s addr=%s phase=%s", cmd.Target.Protocol, cmd.Target.Address, phase)
			return h.errReply(phase, "Freigabe nicht erreichbar, Zeitüberschreitung oder Anmeldung abgewiesen")
		}
		tCopy := cmd.Target
		h.checkedTarget = &tCopy
		h.checkedPass = cmd.Password
		h.checkedUntil = now.Add(3 * time.Minute)
		h.checkedFree = free
		h.phase = "checked"
		h.logf("NAS-Prüfung erfolgreich: proto=%s addr=%s share=%s frei=%d", tCopy.Protocol, tCopy.Address, tCopy.Share, free)
		msg := "Freigabe erreichbar. Jetzt aktivieren."
		if h.hasActiveRecordingInPath(h.cfg.MountDir, h.mounted) {
			msg = remountDeferredNotice
		}
		return helperReply{
			OK:                 true,
			Mode:               h.mode,
			Phase:              "checked",
			Target:             cloneTarget(&tCopy),
			FreeBytes:          free,
			Message:            msg,
			HasChecked:         true,
			FallbackActive:     h.fallbackActive,
			DetachPending:      h.detachPending,
			DetachAttempts:     h.detachAttempts,
			RemountPending:     h.remountPending,
			LocalSwitchPending: h.localSwitchPending,
		}

	case "activate":
		if err := Validate(cmd.Target, cmd.Password, h.cfg.AllowLoopback); err != nil {
			return h.errReply("invalid", err.Error())
		}
		pw := cmd.Password
		if h.checkedTarget == nil || *h.checkedTarget != cmd.Target {
			return h.errReply("invalid", "Freigabe muss zuerst geprüft werden")
		}
		if cmd.Target.Protocol == "smb" && pw == "" {
			pw = h.checkedPass
		}
		if cmd.Target.Protocol == "smb" && pw == "" {
			return h.errReply("auth", "SMB-Kennwort abgelaufen, bitte erneut prüfen")
		}
		// Never move or overmount MountDir while any recording is still writing into it!
		if h.hasActiveRecordingInPath(h.cfg.MountDir, h.mounted) {
			tCopy := cmd.Target
			h.pendingTarget = &tCopy
			h.pendingPass = pw
			h.remountPending = true
			h.localSwitchPending = false
			h.phase = "remount_pending"
			h.lastMessage = remountDeferredNotice
			h.logf("NAS-Aktivierung zurückgestellt: Aufnahme schreibt noch in %s (Umschaltung nach Aufnahmeende)", h.cfg.MountDir)
			return helperReply{
				OK:                 true,
				Mode:               h.mode,
				Phase:              "remount_pending",
				Target:             cloneTarget(&tCopy),
				FreeBytes:          h.checkedFree,
				Message:            remountDeferredNotice,
				HasChecked:         true,
				FallbackActive:     h.fallbackActive,
				DetachPending:      h.detachPending,
				DetachAttempts:     h.detachAttempts,
				RemountPending:     true,
				LocalSwitchPending: false,
			}
		}
		if h.mounted || h.detachPending {
			if err := h.unmountAndVerify(h.cfg.MountDir, h.cfg.OpTimeout); err != nil {
				h.logf("NAS-Aktivierung abgebrochen: vorheriges Aushängen fehlgeschlagen: %v", err)
				return h.errReply("unmount_failed", fmt.Sprintf("Bisheriges Netzarchiv konnte nicht ausgehängt werden: %v", err))
			}
			h.mounted = false
			h.detachPending = false
			h.detachAttempts = 0
		}
		// Move any recordings written locally into MountDir during an earlier NAS outage
		// out of the mountpoint so mounting the NAS never hides them underneath.
		if rescued, rerr := rescueLocalFallbackDir(h.cfg.MountDir); rerr != nil {
			h.logf("NAS-Aktivierung: Sichern lokaler Ausfallaufnahmen fehlgeschlagen: %v", rerr)
			return h.errReply("storage", fmt.Sprintf("Lokale Ausfallaufnahmen unter %s konnten nicht gesichert werden: %v", h.cfg.MountDir, rerr))
		} else if rescued > 0 {
			h.logf("NAS-Aktivierung: %d lokale Ausfall-Einträge nach NAS_Lokal gesichert", rescued)
		}
		free, err := h.activateWithTimeout(cmd.Target, pw, h.cfg.MountDir, h.cfg.OpTimeout)
		if err != nil {
			h.logf("NAS-Aktivierung fehlgeschlagen: proto=%s addr=%s", cmd.Target.Protocol, cmd.Target.Address)
			return h.errReply("storage", "Einbindung fehlgeschlagen oder Zeitüberschreitung")
		}
		// Persist public plan without password, and SMB password only in 0600 file.
		if err := h.savePublicPlan(cmd.Target); err != nil {
			_ = h.unmountWithTimeout(h.cfg.MountDir, h.cfg.OpTimeout)
			return h.errReply("storage", "Profil konnte nicht gespeichert werden")
		}
		if cmd.Target.Protocol == "smb" {
			if err := h.saveSMBSecret(cmd.Target, pw); err != nil {
				_ = h.unmountWithTimeout(h.cfg.MountDir, h.cfg.OpTimeout)
				_ = os.Remove(filepath.Join(h.cfg.PlanDir, "netz.json"))
				return h.errReply("storage", "SMB-Anmeldung konnte nicht gesichert werden")
			}
		} else {
			_ = os.Remove(h.cfg.SecretPath)
		}
		tCopy := cmd.Target
		h.mode = tCopy.Protocol
		h.phase = "ready"
		h.mounted = true
		h.fallbackActive = false
		h.detachPending = false
		h.detachAttempts = 0
		h.remountPending = false
		h.localSwitchPending = false
		h.pendingTarget = nil
		h.pendingPass = ""
		h.lastMessage = "Netzarchiv aktiv"
		h.activeTarget = &tCopy
		h.freeBytes = free
		h.checkedTarget = nil
		h.checkedPass = ""
		h.logf("NAS aktiviert: proto=%s addr=%s share=%s", tCopy.Protocol, tCopy.Address, tCopy.Share)
		return helperReply{
			OK:             true,
			Mode:           h.mode,
			Phase:          "ready",
			Target:         cloneTarget(&tCopy),
			FreeBytes:      free,
			Message:        "Netzarchiv aktiv",
			FallbackActive: false,
		}

	case "local":
		// Same active-recording guard as activate: never unmount a healthy NAS while
		// a recording is writing to it; defer switch cleanly until recording finishes.
		if h.mode != "local" && h.mounted && !h.detachPending {
			if h.hasActiveRecordingInPath(h.cfg.MountDir, true) {
				h.localSwitchPending = true
				h.remountPending = false
				h.pendingTarget = nil
				h.pendingPass = ""
				h.phase = "local_pending"
				h.lastMessage = localSwitchDeferredNotice
				h.logf("NAS-Rückwechsel zurückgestellt: Aufnahme schreibt noch in %s (Umschaltung nach Aufnahmeende)", h.cfg.MountDir)
				return helperReply{
					OK:                 true,
					Mode:               h.mode,
					Phase:              "local_pending",
					Target:             cloneTarget(h.activeTarget),
					FreeBytes:          h.freeBytes,
					Message:            localSwitchDeferredNotice,
					HasChecked:         h.checkedTarget != nil,
					FallbackActive:     h.fallbackActive,
					DetachPending:      h.detachPending,
					DetachAttempts:     h.detachAttempts,
					RemountPending:     false,
					LocalSwitchPending: true,
				}
			}
		}
		if h.mode != "local" && (h.mounted || h.detachPending) {
			wasDetachPending := h.detachPending
			if err := h.unmountAndVerify(h.cfg.MountDir, h.cfg.OpTimeout); err != nil {
				msg := fmt.Sprintf("Rückwechsel fehlgeschlagen: Netzarchiv konnte nicht ausgehängt werden (%v)", err)
				h.logf("NAS-Rückwechsel fehlgeschlagen: Aushängen von %s: %v", h.cfg.MountDir, err)
				if wasDetachPending {
					// Already in real NAS outage: keep detachPending for outage recovery.
					h.detachAttempts++
					h.fallbackActive = false
					h.phase = "detach_pending"
					h.lastMessage = msg
				} else {
					// Rejected switch on a healthy NAS: NEVER set detachPending or localSwitchPending!
					// A rejected switch must never be retried or force-detached on its own later.
					h.detachPending = false
					h.localSwitchPending = false
					h.fallbackActive = false
					h.phase = "ready"
				}
				return h.errReply("unmount_failed", msg)
			}
			h.mounted = false
			h.detachPending = false
			h.detachAttempts = 0
		}
		_ = os.Remove(filepath.Join(h.cfg.PlanDir, "netz.json"))
		_ = os.Remove(h.cfg.SecretPath)
		_ = os.Remove(h.cfg.SecretPath + ".new")
		h.mode = "local"
		h.phase = "idle"
		h.mounted = false
		h.fallbackActive = false
		h.detachPending = false
		h.detachAttempts = 0
		h.remountPending = false
		h.localSwitchPending = false
		h.pendingTarget = nil
		h.pendingPass = ""
		h.lastMessage = "Lokales Archiv aktiv"
		h.activeTarget = nil
		h.freeBytes = 0
		h.checkedTarget = nil
		h.checkedPass = ""
		h.logf("NAS deaktiviert, zurück zu lokalem Archiv (Anmeldedaten entfernt)")
		return helperReply{
			OK:             true,
			Mode:           "local",
			Phase:          "idle",
			Message:        "Lokales Archiv aktiv",
			FallbackActive: false,
		}

	default:
		return h.errReply("invalid", "unbekannte Aktion")
	}
}

func (h *Helper) checkWithTimeout(t Target, pw string, timeout time.Duration) (int64, error) {
	type res struct {
		free int64
		err  error
	}
	ch := make(chan res, 1)
	go func() {
		f, err := h.cfg.Backend.Check(t, pw)
		ch <- res{f, err}
	}()
	select {
	case r := <-ch:
		return r.free, r.err
	case <-time.After(timeout):
		return 0, errors.New("Zeitüberschreitung bei NAS-Prüfung")
	}
}

func (h *Helper) activateWithTimeout(t Target, pw, dir string, timeout time.Duration) (int64, error) {
	type res struct {
		free int64
		err  error
	}
	ch := make(chan res, 1)
	go func() {
		f, err := h.cfg.Backend.Activate(t, pw, dir)
		ch <- res{f, err}
	}()
	select {
	case r := <-ch:
		return r.free, r.err
	case <-time.After(timeout):
		return 0, errors.New("Zeitüberschreitung beim Einbinden des NAS")
	}
}

func (h *Helper) unmountWithTimeout(dir string, timeout time.Duration) error {
	ch := make(chan error, 1)
	go func() {
		ch <- h.cfg.Backend.Unmount(dir)
	}()
	select {
	case err := <-ch:
		return err
	case <-time.After(timeout):
		return errors.New("Zeitüberschreitung beim Aushängen")
	}
}

func (h *Helper) forceUnmountWithTimeout(dir string, timeout time.Duration) error {
	ch := make(chan error, 1)
	go func() {
		if fu, ok := h.cfg.Backend.(ForceUnmounter); ok {
			ch <- fu.ForceUnmount(dir)
			return
		}
		ch <- h.cfg.Backend.Unmount(dir)
	}()
	select {
	case err := <-ch:
		return err
	case <-time.After(timeout):
		return errors.New("Zeitüberschreitung beim Ablösen")
	}
}

func (h *Helper) healthWithTimeout(dir string, timeout time.Duration) (int64, error) {
	type res struct {
		free int64
		err  error
	}
	ch := make(chan res, 1)
	go func() {
		if hc, ok := h.cfg.Backend.(HealthChecker); ok {
			f, err := hc.HealthCheck(dir)
			ch <- res{f, err}
			return
		}
		if _, err := os.Stat(dir); err != nil {
			ch <- res{0, err}
			return
		}
		ch <- res{0, nil}
	}()
	select {
	case r := <-ch:
		return r.free, r.err
	case <-time.After(timeout):
		return 0, errors.New("Zeitüberschreitung bei NAS-Erreichbarkeit")
	}
}

func (h *Helper) unmountAndVerify(dir string, timeout time.Duration) error {
	if err := h.unmountWithTimeout(dir, timeout); err != nil {
		return err
	}
	return h.verifyDetachedWithTimeout(dir, timeout)
}

func (h *Helper) detachAndVerify(dir string, timeout time.Duration) error {
	if err := h.forceUnmountWithTimeout(dir, timeout); err != nil {
		return err
	}
	return h.verifyDetachedWithTimeout(dir, timeout)
}

func (h *Helper) verifyDetachedWithTimeout(dir string, timeout time.Duration) error {
	mv, ok := h.cfg.Backend.(MountVerifier)
	if !ok {
		return nil
	}
	type res struct {
		mounted bool
		err     error
	}
	ch := make(chan res, 1)
	go func() {
		m, err := mv.IsMounted(dir)
		ch <- res{m, err}
	}()
	select {
	case r := <-ch:
		if r.err != nil {
			return fmt.Errorf("Ablöseprüfung fehlgeschlagen: %w", r.err)
		}
		if r.mounted {
			return errors.New("Mountpunkt ist nach dem Ablösen noch eingehängt")
		}
		return nil
	case <-time.After(timeout):
		return errors.New("Zeitüberschreitung bei Ablöseprüfung")
	}
}

// rescueLocalFallbackDir moves any recordings written into mountDir on the
// internal disk during a NAS outage into a sibling folder (<parent>/NAS_Lokal)
// before mounting the NAS over mountDir so nothing is ever hidden under a mount.
func rescueLocalFallbackDir(mountDir string) (int, error) {
	entries, err := os.ReadDir(mountDir)
	if err != nil {
		if os.IsNotExist(err) {
			return 0, nil
		}
		return 0, err
	}
	if len(entries) == 0 {
		return 0, nil
	}
	rescueRoot := filepath.Join(filepath.Dir(filepath.Clean(mountDir)), "NAS_Lokal")
	if err := os.MkdirAll(rescueRoot, 0755); err != nil {
		return 0, err
	}
	moved := 0
	for _, e := range entries {
		src := filepath.Join(mountDir, e.Name())
		dst := filepath.Join(rescueRoot, e.Name())
		if _, err := os.Stat(dst); err == nil {
			dst = filepath.Join(rescueRoot, fmt.Sprintf("%s_%d", e.Name(), time.Now().Unix()))
		}
		if err := os.Rename(src, dst); err != nil {
			return moved, err
		}
		moved++
	}
	return moved, nil
}

// tryCompletePendingLocalSwitch completes a user-requested switch from NAS back to
// local archive once no recording writes to the NAS anymore (never uses MNT_DETACH!).
func (h *Helper) tryCompletePendingLocalSwitch() {
	h.mu.Lock()
	if !h.localSwitchPending || h.mode == "local" {
		h.mu.Unlock()
		return
	}
	mountDir := h.cfg.MountDir
	if h.hasActiveRecordingInPath(mountDir, h.mounted) {
		h.phase = "local_pending"
		h.lastMessage = localSwitchDeferredNotice
		h.mu.Unlock()
		return
	}
	if h.mounted {
		if err := h.unmountAndVerify(mountDir, h.cfg.OpTimeout); err != nil {
			h.logf("NAS-Rückwechsel nach Aufnahmeende: Aushängen fehlgeschlagen: %v", err)
			h.mu.Unlock()
			return
		}
		h.mounted = false
		h.detachPending = false
		h.detachAttempts = 0
	}
	_ = os.Remove(filepath.Join(h.cfg.PlanDir, "netz.json"))
	_ = os.Remove(h.cfg.SecretPath)
	_ = os.Remove(h.cfg.SecretPath + ".new")
	h.mode = "local"
	h.phase = "idle"
	h.mounted = false
	h.fallbackActive = false
	h.detachPending = false
	h.detachAttempts = 0
	h.remountPending = false
	h.localSwitchPending = false
	h.pendingTarget = nil
	h.pendingPass = ""
	h.lastMessage = "Lokales Archiv aktiv"
	h.activeTarget = nil
	h.freeBytes = 0
	h.checkedTarget = nil
	h.checkedPass = ""
	onRemounted := h.cfg.OnRemounted
	h.mu.Unlock()

	h.logf("NAS nach Aufnahmeende deaktiviert, zurück zu lokalem Archiv (Anmeldedaten entfernt)")
	if onRemounted != nil {
		onRemounted()
	}
}

// tryCompletePendingRemount completes a deferred NAS activation once no recording
// writes into MountDir anymore.
func (h *Helper) tryCompletePendingRemount() {
	h.mu.Lock()
	if !h.remountPending || h.pendingTarget == nil {
		h.mu.Unlock()
		return
	}
	mountDir := h.cfg.MountDir
	if h.hasActiveRecordingInPath(mountDir, h.mounted) {
		h.phase = "remount_pending"
		h.lastMessage = remountDeferredNotice
		h.mu.Unlock()
		return
	}
	target := *h.pendingTarget
	pw := h.pendingPass
	if h.mounted || h.detachPending {
		if err := h.unmountAndVerify(mountDir, h.cfg.OpTimeout); err != nil {
			h.logf("NAS-Umschaltung nach Aufnahmeende: Aushängen fehlgeschlagen: %v", err)
			h.mu.Unlock()
			return
		}
		h.mounted = false
		h.detachPending = false
		h.detachAttempts = 0
	}
	// Re-check immediately before moving local fallback recordings and mounting.
	if h.hasActiveRecordingInPath(mountDir, false) {
		h.mu.Unlock()
		return
	}
	if rescued, rerr := rescueLocalFallbackDir(mountDir); rerr != nil {
		h.logf("NAS-Umschaltung nach Aufnahmeende: Sichern lokaler Aufnahmen fehlgeschlagen: %v", rerr)
		h.mu.Unlock()
		return
	} else if rescued > 0 {
		h.logf("NAS-Umschaltung nach Aufnahmeende: %d lokale Ausfall-Einträge nach NAS_Lokal gesichert", rescued)
	}
	free, err := h.activateWithTimeout(target, pw, mountDir, h.cfg.OpTimeout)
	if err != nil {
		h.logf("NAS-Umschaltung nach Aufnahmeende fehlgeschlagen: proto=%s addr=%s (%v)", target.Protocol, target.Address, err)
		h.mu.Unlock()
		return
	}
	if err := h.savePublicPlan(target); err != nil {
		_ = h.unmountWithTimeout(mountDir, h.cfg.OpTimeout)
		h.mu.Unlock()
		return
	}
	if target.Protocol == "smb" {
		if err := h.saveSMBSecret(target, pw); err != nil {
			_ = h.unmountWithTimeout(mountDir, h.cfg.OpTimeout)
			_ = os.Remove(filepath.Join(h.cfg.PlanDir, "netz.json"))
			h.mu.Unlock()
			return
		}
	} else {
		_ = os.Remove(h.cfg.SecretPath)
	}
	tCopy := target
	h.mode = tCopy.Protocol
	h.phase = "ready"
	h.mounted = true
	h.fallbackActive = false
	h.detachPending = false
	h.detachAttempts = 0
	h.remountPending = false
	h.pendingTarget = nil
	h.pendingPass = ""
	h.lastMessage = "Netzarchiv aktiv"
	h.activeTarget = &tCopy
	h.freeBytes = free
	h.checkedTarget = nil
	h.checkedPass = ""
	onRemounted := h.cfg.OnRemounted
	h.mu.Unlock()

	h.logf("NAS nach Aufnahmeende aktiviert: proto=%s addr=%s share=%s", tCopy.Protocol, tCopy.Address, tCopy.Share)
	if onRemounted != nil {
		onRemounted()
	}
}

// hasActiveRecordingInPath returns true if any recording (or cut/copy/move) is
// currently writing inside mountDir, verified via injected checker, VDR avgweb LREC,
// VDR's .timer marker files, and open writable file descriptors in /proc/*/fd.
func (h *Helper) hasActiveRecordingInPath(mountDir string, mounted bool) bool {
	cleanMount := filepath.Clean(mountDir)
	if cleanMount == "" || cleanMount == "." || cleanMount == "/" {
		return false
	}
	if h.cfg.ActiveWriterCheck != nil {
		if busy, err := h.cfg.ActiveWriterCheck(cleanMount); err == nil && busy {
			return true
		}
	}
	if h.cfg.SVDRPAddr != "" {
		if busy, err := checkVDRRecordingInPath(h.cfg.SVDRPAddr, cleanMount); err == nil && busy {
			return true
		}
	}
	if hasOpenWritableFDInPath(cleanMount) {
		return true
	}
	if !mounted {
		if hasTimerMarkerInPath(cleanMount) {
			return true
		}
	} else {
		timeout := 500 * time.Millisecond
		if h.cfg.OpTimeout > 0 && h.cfg.OpTimeout < timeout {
			timeout = h.cfg.OpTimeout
		}
		if hasTimerMarkerInPathBounded(cleanMount, timeout) {
			return true
		}
	}
	return false
}

func hasTimerMarkerInPathBounded(mountDir string, timeout time.Duration) bool {
	ch := make(chan bool, 1)
	go func() {
		ch <- hasTimerMarkerInPath(mountDir)
	}()
	select {
	case found := <-ch:
		return found
	case <-time.After(timeout):
		return false
	}
}

func pathWithinDir(candidate, dir string) bool {
	if candidate == "" || dir == "" {
		return false
	}
	c := filepath.Clean(candidate)
	d := filepath.Clean(dir)
	return c == d || strings.HasPrefix(c, d+string(filepath.Separator))
}

var errStopTimerWalk = errors.New("stop walk")

func hasTimerMarkerInPath(mountDir string) bool {
	found := false
	_ = filepath.WalkDir(mountDir, func(path string, d fs.DirEntry, err error) error {
		if err != nil {
			return nil
		}
		if !d.IsDir() && d.Name() == ".timer" {
			found = true
			return errStopTimerWalk
		}
		return nil
	})
	return found
}

func hasOpenWritableFDInPath(mountDir string) bool {
	procs, err := os.ReadDir("/proc")
	if err != nil {
		return false
	}
	for _, pe := range procs {
		if !pe.IsDir() {
			continue
		}
		pidName := pe.Name()
		if _, err := strconv.Atoi(pidName); err != nil {
			continue
		}
		fdDir := filepath.Join("/proc", pidName, "fd")
		fds, err := os.ReadDir(fdDir)
		if err != nil {
			continue
		}
		for _, fe := range fds {
			target, err := os.Readlink(filepath.Join(fdDir, fe.Name()))
			if err != nil {
				continue
			}
			target = strings.TrimSuffix(target, " (deleted)")
			if !pathWithinDir(target, mountDir) {
				continue
			}
			// Check open flags in /proc/<pid>/fdinfo/<fd>: O_WRONLY (1) or O_RDWR (2).
			infoRaw, err := os.ReadFile(filepath.Join("/proc", pidName, "fdinfo", fe.Name()))
			if err != nil {
				continue
			}
			for _, line := range strings.Split(string(infoRaw), "\n") {
				if strings.HasPrefix(line, "flags:") {
					valStr := strings.TrimSpace(strings.TrimPrefix(line, "flags:"))
					if flags, perr := strconv.ParseUint(valStr, 8, 64); perr == nil {
						if (flags & 3) != 0 {
							return true
						}
					}
					break
				}
			}
		}
	}
	return false
}

func checkVDRRecordingInPath(svdrpAddr, mountDir string) (bool, error) {
	conn, err := net.DialTimeout("tcp", svdrpAddr, 1500*time.Millisecond)
	if err != nil {
		return false, err
	}
	defer conn.Close()
	_ = conn.SetDeadline(time.Now().Add(3 * time.Second))
	rd := bufio.NewReader(conn)
	readResp := func() (int, []string, error) {
		var lines []string
		code := 0
		for {
			line, err := rd.ReadString('\n')
			if err != nil {
				return 0, nil, err
			}
			line = strings.TrimRight(line, "\r\n")
			if len(line) < 3 {
				continue
			}
			code, _ = strconv.Atoi(line[:3])
			if len(line) > 4 {
				lines = append(lines, line[4:])
			}
			if len(line) == 3 || line[3] == ' ' {
				return code, lines, nil
			}
		}
	}
	if _, _, err := readResp(); err != nil {
		return false, err
	}
	if _, err := io.WriteString(conn, "PLUG avgweb LREC\r\n"); err != nil {
		return false, err
	}
	code, lines, err := readResp()
	_, _ = io.WriteString(conn, "QUIT\r\n")
	if err != nil {
		return false, err
	}
	if code != 900 {
		return false, nil
	}
	const writeUsageMask = 1 | 4 | 8 | 16 // ruTimer(1) | ruCut(4) | ruMove(8) | ruCopy(16)
	for _, ln := range lines {
		var rec struct {
			FileName       string `json:"fileName"`
			EditedFileName string `json:"editedFileName"`
			InUse          int    `json:"inUse"`
		}
		if json.Unmarshal([]byte(ln), &rec) != nil {
			continue
		}
		if (rec.InUse & writeUsageMask) == 0 {
			continue
		}
		if pathWithinDir(rec.FileName, mountDir) || pathWithinDir(rec.EditedFileName, mountDir) {
			return true, nil
		}
	}
	return false, nil
}

func (h *Helper) errReply(phase, msg string) helperReply {
	return helperReply{
		OK:                 false,
		Mode:               h.mode,
		Phase:              phase,
		Target:             cloneTarget(h.activeTarget),
		FreeBytes:          h.freeBytes,
		Message:            msg,
		HasChecked:         h.checkedTarget != nil,
		FallbackActive:     h.fallbackActive,
		DetachPending:      h.detachPending,
		DetachAttempts:     h.detachAttempts,
		RemountPending:     h.remountPending,
		LocalSwitchPending: h.localSwitchPending,
	}
}

func (h *Helper) logf(format string, args ...any) {
	_, _ = fmt.Fprintf(h.cfg.Log, format+"\n", args...)
}

func syncDirPath(dir string) {
	if d, err := os.Open(dir); err == nil {
		_ = d.Sync()
		_ = d.Close()
	}
}

func (h *Helper) savePublicPlan(t Target) error {
	if err := os.MkdirAll(h.cfg.PlanDir, 0755); err != nil {
		return err
	}
	raw, err := json.MarshalIndent(t, "", "  ")
	if err != nil {
		return err
	}
	dst := filepath.Join(h.cfg.PlanDir, "netz.json")
	tmp := dst + ".new"
	_ = os.Remove(tmp)
	f, err := os.OpenFile(tmp, os.O_CREATE|os.O_EXCL|os.O_WRONLY|syscall.O_NOFOLLOW, 0644)
	if err != nil {
		return err
	}
	if _, err := f.Write(raw); err != nil {
		f.Close()
		_ = os.Remove(tmp)
		return err
	}
	if err := f.Sync(); err != nil {
		f.Close()
		_ = os.Remove(tmp)
		return err
	}
	if err := f.Close(); err != nil {
		_ = os.Remove(tmp)
		return err
	}
	if err := os.Rename(tmp, dst); err != nil {
		_ = os.Remove(tmp)
		return err
	}
	syncDirPath(h.cfg.PlanDir)
	return nil
}

func (h *Helper) saveSMBSecret(t Target, pw string) error {
	if err := os.MkdirAll(filepath.Dir(h.cfg.SecretPath), 0755); err != nil {
		return err
	}
	raw, err := json.Marshal(storedSMB{Target: t, Password: pw})
	if err != nil {
		return err
	}
	tmp := h.cfg.SecretPath + ".new"
	_ = os.Remove(tmp)
	f, err := os.OpenFile(tmp, os.O_CREATE|os.O_EXCL|os.O_WRONLY|syscall.O_NOFOLLOW, 0600)
	if err != nil {
		return err
	}
	if _, err := f.Write(raw); err != nil {
		f.Close()
		_ = os.Remove(tmp)
		return err
	}
	if err := f.Sync(); err != nil {
		f.Close()
		_ = os.Remove(tmp)
		return err
	}
	if err := f.Close(); err != nil {
		_ = os.Remove(tmp)
		return err
	}
	if err := os.Rename(tmp, h.cfg.SecretPath); err != nil {
		_ = os.Remove(tmp)
		return err
	}
	syncDirPath(filepath.Dir(h.cfg.SecretPath))
	return nil
}

func (h *Helper) loadPersisted() {
	raw, err := os.ReadFile(filepath.Join(h.cfg.PlanDir, "netz.json"))
	if err != nil {
		if os.IsNotExist(err) {
			_ = os.Remove(h.cfg.SecretPath)
		}
		return
	}
	var t Target
	if json.Unmarshal(raw, &t) != nil || Validate(t, "", h.cfg.AllowLoopback) != nil {
		return
	}
	h.activeTarget = &t
	h.mode = t.Protocol
	h.phase = "configured"
	if t.Protocol != "smb" {
		_ = os.Remove(h.cfg.SecretPath)
		h.bootRetryDeadline = time.Now().Add(90 * time.Second)
		return
	}
	fi, err := os.Lstat(h.cfg.SecretPath)
	if err != nil || !fi.Mode().IsRegular() || fi.Mode().Perm()&0077 != 0 {
		h.phase = "auth"
		h.lastMessage = "Gespeicherte SMB-Anmeldung fehlt oder hat unsichere Rechte"
		return
	}
	if st, ok := fi.Sys().(*syscall.Stat_t); ok && os.Geteuid() == 0 && st.Uid != 0 {
		h.phase = "auth"
		h.lastMessage = "Gespeicherte SMB-Anmeldung gehoert nicht root"
		return
	}
	secRaw, err := os.ReadFile(h.cfg.SecretPath)
	if err != nil {
		h.phase = "auth"
		h.lastMessage = "Gespeicherte SMB-Anmeldung unlesbar"
		return
	}
	var sec storedSMB
	if json.Unmarshal(secRaw, &sec) != nil || sec.Target != t || ValidatePassword(sec.Password) != nil {
		h.phase = "auth"
		h.lastMessage = "Gespeicherte SMB-Anmeldung ungueltig"
		return
	}
	h.bootPass = sec.Password
	h.bootRetryDeadline = time.Now().Add(90 * time.Second)
}

func (h *Helper) tryAutoMountPersisted() {
	h.mu.Lock()
	if h.phase != "configured" || h.mounted || h.activeTarget == nil || h.mode == "local" {
		h.mu.Unlock()
		return
	}
	target := *h.activeTarget
	pass := h.bootPass
	mountDir := h.cfg.MountDir
	deadline := h.bootRetryDeadline
	h.mu.Unlock()

	if target.Protocol == "smb" && pass == "" {
		return
	}
	if h.hasActiveRecordingInPath(mountDir, false) {
		return
	}
	if rescued, rerr := rescueLocalFallbackDir(mountDir); rerr != nil {
		h.logf("NAS-Starteinbindung: Sichern lokaler Aufnahmen fehlgeschlagen: %v", rerr)
		return
	} else if rescued > 0 {
		h.logf("NAS-Starteinbindung: %d lokale Ausfall-Eintraege nach NAS_Lokal gesichert", rescued)
	}
	free, err := h.activateWithTimeout(target, pass, mountDir, h.cfg.OpTimeout)
	if err == nil {
		h.mu.Lock()
		if h.phase == "configured" && h.activeTarget != nil && *h.activeTarget == target {
			h.mounted = true
			h.phase = "ready"
			h.fallbackActive = false
			h.freeBytes = free
			h.bootPass = ""
			h.lastMessage = "Netzarchiv aktiv"
		}
		onRemounted := h.cfg.OnRemounted
		h.mu.Unlock()
		h.logf("NAS beim Start wieder eingebunden: proto=%s addr=%s share=%s", target.Protocol, target.Address, target.Share)
		if onRemounted != nil {
			onRemounted()
		}
		return
	}
	if !deadline.IsZero() && time.Now().Before(deadline) {
		return
	}
	_ = os.MkdirAll(mountDir, 0755)
	reason := "Gespeichertes NAS beim Start nicht erreichbar – Rueckfall auf interne Platte aktiv"
	h.mu.Lock()
	triggered := false
	if h.phase == "configured" {
		h.fallbackActive = true
		h.phase = "fallback"
		h.bootPass = ""
		h.lastMessage = reason
		triggered = true
	}
	onFallback := h.cfg.OnFallback
	h.mu.Unlock()
	h.logf("NAS-Starteinbindung gescheitert (%v) – Rueckfall auf interne Platte (%s)", err, mountDir)
	if triggered && onFallback != nil {
		onFallback(reason)
	}
}

func cloneTarget(t *Target) *Target {
	if t == nil {
		return nil
	}
	cp := *t
	return &cp
}

// linuxMountBackend implements real SMB 3.1.1 (sealed) and NFS 4.1 mounts on the ReelBox.
//
// Mount-Entscheidung soft vs. hard (Datenverlust-Abwägung):
// VDR prüft Archivpfade unter globaler Schreibsperre LOCK_RECORDINGS_WRITE
// (vdr284/recording.c:1712–1723). Ein NFS-hard-Mount blockiert VFS-Aufrufe
// (access/stat/write) bei NAS-Ausfall zeitlich unbegrenzt im D-State und friert
// damit VDR-Bedienung, OSD, SVDRP und sämtliche Folgeaufnahmen vollständig ein.
// Daher bindet avgphone NFS 4.1 über TCP bewusst mit soft,timeo=30,retrans=2
// (~9 s Obergrenze) und SMB 3.1.1 mit soft,echo_interval=10 ein:
//   - Kurzzeitige Paketverluste fängt TCP samt RPC-Wiederholung ab.
//   - Bei echtem NAS-Ausfall liefern VFS-Aufrufe zeitnah EIO/ETIMEDOUT statt
//     D-State; die Überwachung löst den Mount ab und schaltet neue Aufnahmen auf
//     die interne Platte um.
//   - Verbleibendes Risiko: Eine bereits laufende Aufnahme auf das ausgefallene
//     NAS bricht nach der Timeout-Spanne mit Schreibfehler ab (auf einem toten
//     NAS läuft aber auch bei hard der AVG-II-Ringpuffer innerhalb von Sekunden
//     über, während hard zusätzlich alle weiteren Timer und die Bedienung zerstört).
type linuxMountBackend struct{}

func (b *linuxMountBackend) Check(t Target, password string) (int64, error) {
	if os.Geteuid() != 0 {
		return 0, errors.New("Mount erfordert root")
	}
	tmpDir, err := os.MkdirTemp("/tmp", "avg-nas-check-*")
	if err != nil {
		return 0, err
	}
	defer os.Remove(tmpDir)

	if err := b.mount(t, password, tmpDir, true); err != nil {
		return 0, err
	}
	defer syscall.Unmount(tmpDir, 0)

	var st syscall.Statfs_t
	if err := syscall.Statfs(tmpDir, &st); err != nil {
		return 0, err
	}
	return int64(st.Bavail) * int64(st.Bsize), nil
}

func (b *linuxMountBackend) Activate(t Target, password string, mountDir string) (int64, error) {
	if os.Geteuid() != 0 {
		return 0, errors.New("Mount erfordert root")
	}
	if err := os.MkdirAll(mountDir, 0755); err != nil {
		return 0, err
	}
	if err := b.mount(t, password, mountDir, false); err != nil {
		return 0, err
	}
	var st syscall.Statfs_t
	if err := syscall.Statfs(mountDir, &st); err != nil {
		_ = syscall.Unmount(mountDir, 0)
		return 0, err
	}
	return int64(st.Bavail) * int64(st.Bsize), nil
}

func (b *linuxMountBackend) HealthCheck(mountDir string) (int64, error) {
	var st syscall.Statfs_t
	if err := syscall.Statfs(mountDir, &st); err != nil {
		return 0, err
	}
	return int64(st.Bavail) * int64(st.Bsize), nil
}

func (b *linuxMountBackend) Unmount(mountDir string) error {
	if os.Geteuid() != 0 {
		return errors.New("Aushängen erfordert root")
	}
	return syscall.Unmount(mountDir, 0)
}

func (b *linuxMountBackend) ForceUnmount(mountDir string) error {
	if os.Geteuid() != 0 {
		return errors.New("Aushängen erfordert root")
	}
	if err := syscall.Unmount(mountDir, 0); err == nil {
		return nil
	}
	// Dead NAS fallback: detach from namespace so VDR stops traversing it immediately.
	return syscall.Unmount(mountDir, syscall.MNT_DETACH)
}

func (b *linuxMountBackend) IsMounted(mountDir string) (bool, error) {
	clean := filepath.Clean(mountDir)
	raw, err := os.ReadFile("/proc/self/mountinfo")
	if err == nil {
		for _, line := range strings.Split(string(raw), "\n") {
			fields := strings.Fields(line)
			if len(fields) >= 5 {
				mp := unescapeMountInfo(fields[4])
				if filepath.Clean(mp) == clean {
					return true, nil
				}
			}
		}
	}
	stDir, err1 := os.Stat(clean)
	stPar, err2 := os.Stat(filepath.Dir(clean))
	if err1 == nil && err2 == nil {
		s1, ok1 := stDir.Sys().(*syscall.Stat_t)
		s2, ok2 := stPar.Sys().(*syscall.Stat_t)
		if ok1 && ok2 && s1.Dev != s2.Dev {
			return true, nil
		}
	}
	return false, nil
}

func unescapeMountInfo(s string) string {
	r := strings.NewReplacer(`\040`, " ", `\011`, "\t", `\012`, "\n", `\134`, `\`)
	return r.Replace(s)
}

func ensureNASModules(proto string) {
	fsName := "cifs"
	loadFile := "/modules/nas/smb.load"
	if proto == "nfs" {
		fsName = "nfs4"
		loadFile = "/modules/nas/nfs.load"
	}
	if raw, err := os.ReadFile("/proc/filesystems"); err == nil {
		for _, ln := range strings.Split(string(raw), "\n") {
			fields := strings.Fields(ln)
			if len(fields) > 0 && fields[len(fields)-1] == fsName {
				return
			}
		}
	}
	raw, err := os.ReadFile(loadFile)
	if err != nil {
		return
	}
	for _, ln := range strings.Split(string(raw), "\n") {
		mod := strings.TrimSpace(ln)
		if mod == "" || strings.HasPrefix(mod, "#") {
			continue
		}
		for _, dir := range []string{"/modules", "/modules/nas"} {
			p := filepath.Join(dir, mod)
			if _, err := os.Stat(p); err == nil {
				_ = exec.Command("/bin/insmod", p).Run()
				break
			}
		}
	}
}

func (b *linuxMountBackend) mount(t Target, password, dir string, readOnly bool) error {
	flags := uintptr(syscall.MS_NODEV | syscall.MS_NOEXEC | syscall.MS_NOSUID)
	if readOnly {
		flags |= syscall.MS_RDONLY
	}
	switch t.Protocol {
	case "smb":
		ensureNASModules("smb")
		src := "//" + t.Address + "/" + t.Share
		opts := fmt.Sprintf("vers=3.1.1,seal,soft,echo_interval=10,ip=%s,username=%s,password=%s,uid=1000,gid=1000,iocharset=utf8",
			t.Address, t.User, password)
		return syscall.Mount(src, dir, "cifs", flags, opts)
	case "nfs":
		ensureNASModules("nfs")
		src := t.Address + ":" + t.Share
		opts := fmt.Sprintf("vers=4.1,proto=tcp,addr=%s,port=2049,sec=sys", t.Address)
		if readOnly {
			opts += ",soft,timeo=15,retrans=2"
		} else {
			opts += ",soft,timeo=30,retrans=2"
		}
		return syscall.Mount(src, dir, "nfs4", flags, opts)
	default:
		return errors.New("unbekanntes Protokoll")
	}
}

// SPDX-License-Identifier: GPL-2.0-only
// Package nas manages SMB 3.1.1 and NFS 4.1 archive configuration from the
// paired browser without requiring a keyboard at the ReelBox. Passwords are
// never returned, never written to public config files, and never logged.
package nas

import (
	"bufio"
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"net/netip"
	"regexp"
	"strings"
	"sync"
	"time"
	"unicode"
)

const DefaultSocket = "/run/avg-nas.sock"

var sharePartRe = regexp.MustCompile(`^[A-Za-z0-9][A-Za-z0-9._ -]{0,63}$`)
var userRe = regexp.MustCompile(`^[A-Za-z0-9._@\\-]{1,64}$`)

// Target describes a NAS share (without any password).
type Target struct {
	Protocol string `json:"protocol"`       // "smb" | "nfs" | "local"
	Address  string `json:"address"`        // private IPv4
	Share    string `json:"share"`          // SMB share name or NFS /export/path
	User     string `json:"user,omitempty"` // SMB username only
}

// Request is sent from the browser to configure/check/activate NAS.
// Password is write-only and never serialized back to any client or log.
type Request struct {
	Action   string `json:"action"` // "check" | "activate" | "local"
	Protocol string `json:"protocol,omitempty"`
	Address  string `json:"address,omitempty"`
	Share    string `json:"share,omitempty"`
	User     string `json:"user,omitempty"`
	Password string `json:"password,omitempty"`
}

// Status is returned by GET /api/nas. It NEVER includes any password.
type Status struct {
	Mode               string  `json:"mode"` // "local" | "smb" | "nfs"
	Phase              string  `json:"phase"`
	Target             *Target `json:"target,omitempty"`
	FreeBytes          int64   `json:"freeBytes,omitempty"`
	Message            string  `json:"message,omitempty"`
	HelperUp           bool    `json:"helperAvailable"`
	HasChecked         bool    `json:"hasChecked,omitempty"`
	FallbackActive     bool    `json:"fallbackActive,omitempty"`
	DetachPending      bool    `json:"detachPending,omitempty"`
	DetachAttempts     int     `json:"detachAttempts,omitempty"`
	RemountPending     bool    `json:"remountPending,omitempty"`
	LocalSwitchPending bool    `json:"localSwitchPending,omitempty"`
}

// Validate checks target parameters (and optional password for SMB).
func Validate(t Target, password string, allowLoopback bool) error {
	switch t.Protocol {
	case "smb":
		if err := validateIP(t.Address, allowLoopback); err != nil {
			return err
		}
		if !sharePartRe.MatchString(t.Share) || strings.HasSuffix(t.Share, " ") || strings.Contains(t.Share, "..") {
			return errors.New("ungültiger SMB-Freigabename")
		}
		if !userRe.MatchString(t.User) {
			return errors.New("ungültiger SMB-Benutzername")
		}
		if password != "" {
			if err := ValidatePassword(password); err != nil {
				return err
			}
		}
		return nil
	case "nfs":
		if err := validateIP(t.Address, allowLoopback); err != nil {
			return err
		}
		if t.User != "" || password != "" {
			return errors.New("NFS nutzt kein Kennwort")
		}
		if !strings.HasPrefix(t.Share, "/") || len(t.Share) > 128 {
			return errors.New("NFS-Pfad muss mit / beginnen")
		}
		for _, part := range strings.Split(t.Share[1:], "/") {
			if part == "" || part == "." || part == ".." || !sharePartRe.MatchString(part) {
				return errors.New("ungültiger NFS-Pfad")
			}
		}
		return nil
	default:
		return errors.New("Protokoll muss smb oder nfs sein")
	}
}

// ValidatePassword ensures SMB passwords are safe for mount options (no commas or control chars).
func ValidatePassword(pw string) error {
	if len(pw) == 0 || len(pw) > 128 {
		return errors.New("Kennwort muss 1 bis 128 Zeichen lang sein")
	}
	for _, r := range pw {
		if r == ',' || unicode.IsControl(r) {
			return errors.New("Kennwort darf weder Kommas noch Steuerzeichen enthalten")
		}
	}
	return nil
}

func validateIP(addr string, allowLoopback bool) error {
	ip, err := netip.ParseAddr(addr)
	if err != nil || !ip.Is4() {
		return errors.New("ungültige IPv4-Adresse")
	}
	if ip.IsPrivate() || (allowLoopback && ip.IsLoopback()) {
		return nil
	}
	return errors.New("nur private Heimnetz-Adressen sind zulässig")
}

// Client talks to the privileged `--nas` helper over a Unix domain socket.
type Client struct {
	socketPath    string
	allowLoopback bool
	onActivated   func() // e.g. SVDRP UPDR

	mu     sync.Mutex
	status Status
}

// NewClient constructs a NAS client pointing at socketPath.
func NewClient(socketPath string, allowLoopback bool, onActivated func()) *Client {
	if socketPath == "" {
		socketPath = DefaultSocket
	}
	return &Client{
		socketPath:    socketPath,
		allowLoopback: allowLoopback,
		onActivated:   onActivated,
		status:        Status{Mode: "local", Phase: "idle"},
	}
}

// Status returns the current NAS state (querying the helper when available).
// If the helper transitioned into automatic fallback after a NAS outage, it
// notifies VDR (SVDRP UPDR) once so VDR drops dead NAS paths immediately.
func (c *Client) Status() Status {
	reply, err := c.call(helperCmd{Action: "status"})
	c.mu.Lock()
	if err != nil {
		st := c.status
		st.HelperUp = false
		c.mu.Unlock()
		return st
	}
	wasFallback := c.status.FallbackActive
	wasRemountPending := c.status.RemountPending
	wasLocalPending := c.status.LocalSwitchPending
	c.status = Status{
		Mode:               reply.Mode,
		Phase:              reply.Phase,
		Target:             reply.Target,
		FreeBytes:          reply.FreeBytes,
		Message:            reply.Message,
		HelperUp:           true,
		HasChecked:         reply.HasChecked,
		FallbackActive:     reply.FallbackActive,
		DetachPending:      reply.DetachPending,
		DetachAttempts:     reply.DetachAttempts,
		RemountPending:     reply.RemountPending,
		LocalSwitchPending: reply.LocalSwitchPending,
	}
	st := c.status
	c.mu.Unlock()

	if ((!wasFallback && st.FallbackActive) ||
		(wasRemountPending && !st.RemountPending && st.Phase == "ready") ||
		(wasLocalPending && !st.LocalSwitchPending && st.Mode == "local")) && c.onActivated != nil {
		c.onActivated()
	}
	return st
}

// Handle executes a check, activate, or switch-to-local request via the helper.
func (c *Client) Handle(req Request) (Status, int, error) {
	switch req.Action {
	case "local":
		reply, err := c.call(helperCmd{Action: "local"})
		if err != nil {
			return c.Status(), 503, errors.New("NAS-Dienst nicht erreichbar")
		}
		if c.onActivated != nil && reply.OK && !reply.LocalSwitchPending {
			c.onActivated()
		}
		st := c.updateFromReply(reply)
		if !reply.OK {
			return st, 409, errors.New(reply.Message)
		}
		return st, 200, nil

	case "check", "activate":
		t := Target{
			Protocol: strings.ToLower(strings.TrimSpace(req.Protocol)),
			Address:  strings.TrimSpace(req.Address),
			Share:    strings.TrimSpace(req.Share),
			User:     strings.TrimSpace(req.User),
		}
		if req.Action == "check" && t.Protocol == "smb" && req.Password == "" {
			return c.Status(), 400, errors.New("SMB-Kennwort erforderlich")
		}
		if err := Validate(t, req.Password, c.allowLoopback); err != nil {
			return c.Status(), 400, err
		}
		reply, err := c.call(helperCmd{
			Action:   req.Action,
			Target:   t,
			Password: req.Password,
		})
		if err != nil {
			return c.Status(), 503, errors.New("NAS-Dienst nicht erreichbar")
		}
		if req.Action == "activate" && reply.OK && !reply.RemountPending && c.onActivated != nil {
			c.onActivated()
		}
		st := c.updateFromReply(reply)
		if !reply.OK {
			code := 409
			if reply.Phase == "auth" {
				code = 403
			}
			return st, code, errors.New(reply.Message)
		}
		return st, 200, nil

	default:
		return c.Status(), 400, errors.New("unbekannte NAS-Aktion")
	}
}

func (c *Client) updateFromReply(r helperReply) Status {
	c.mu.Lock()
	defer c.mu.Unlock()
	c.status = Status{
		Mode:               r.Mode,
		Phase:              r.Phase,
		Target:             r.Target,
		FreeBytes:          r.FreeBytes,
		Message:            r.Message,
		HelperUp:           true,
		HasChecked:         r.HasChecked,
		FallbackActive:     r.FallbackActive,
		DetachPending:      r.DetachPending,
		DetachAttempts:     r.DetachAttempts,
		RemountPending:     r.RemountPending,
		LocalSwitchPending: r.LocalSwitchPending,
	}
	return c.status
}

func (c *Client) call(cmd helperCmd) (helperReply, error) {
	conn, err := net.DialTimeout("unix", c.socketPath, 2*time.Second)
	if err != nil {
		return helperReply{}, err
	}
	defer conn.Close()
	_ = conn.SetDeadline(time.Now().Add(12 * time.Second))
	if err := json.NewEncoder(conn).Encode(cmd); err != nil {
		return helperReply{}, err
	}
	var reply helperReply
	line, err := bufio.NewReader(conn).ReadBytes('\n')
	if err != nil {
		return helperReply{}, fmt.Errorf("NAS-Antwort fehlgeschlagen: %w", err)
	}
	if err := json.Unmarshal(line, &reply); err != nil {
		return helperReply{}, err
	}
	return reply, nil
}

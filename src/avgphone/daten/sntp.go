// SPDX-License-Identifier: GPL-2.0-only
// Lightweight RFC 4330 SNTP client resolving NTP hostnames via DNS (IPv4/IPv6-safe).
package daten

import (
	"context"
	"encoding/binary"
	"errors"
	"fmt"
	"net"
	"os"
	"strings"
	"syscall"
	"time"
)

const ntpUnixEpochOffset = 2208988800 // seconds between 1900-01-01 and 1970-01-01

// DefaultNTPServers are standard public NTP pool hostnames used when neither
// AVG_NTP_SERVERS nor DHCP /run/net.ntp specifies a server.
var DefaultNTPServers = []string{
	"0.debian.pool.ntp.org",
	"1.debian.pool.ntp.org",
	"pool.ntp.org",
}

// NTPResult describes a single successful SNTP time query.
type NTPResult struct {
	Server string        `json:"server"`
	Addr   string        `json:"addr"`
	Time   time.Time     `json:"time"`
	Offset time.Duration `json:"offset"`
}

// ResolveNTPServers returns configured NTP servers in priority order:
// AVG_NTP_SERVERS env -> /run/net.ntp (DHCP option 42) -> DefaultNTPServers.
func ResolveNTPServers() []string {
	var out []string
	seen := map[string]bool{}
	add := func(s string) {
		for _, f := range strings.FieldsFunc(s, func(r rune) bool {
			return r == ',' || r == ' ' || r == '\t' || r == '\n' || r == '\r'
		}) {
			f = strings.TrimSpace(f)
			if f != "" && !seen[f] {
				seen[f] = true
				out = append(out, f)
			}
		}
	}
	if env := os.Getenv("AVG_NTP_SERVERS"); env != "" {
		add(env)
		if len(out) > 0 {
			return out
		}
	}
	if raw, err := os.ReadFile("/run/net.ntp"); err == nil {
		add(string(raw))
	}
	for _, d := range DefaultNTPServers {
		add(d)
	}
	return out
}

// QuerySNTP resolves server (host or host:port, default UDP port 123) via DNS
// and queries RFC 4330 SNTP time, gracefully tolerating missing IPv6 connectivity.
func QuerySNTP(ctx context.Context, server string) (NTPResult, error) {
	var res NTPResult
	host, port, err := net.SplitHostPort(server)
	if err != nil {
		host = strings.Trim(server, "[]")
		port = "123"
	}
	if host == "" {
		return res, errors.New("leerer NTP-Server")
	}

	var ips []net.IP
	if ip := net.ParseIP(host); ip != nil {
		ips = []net.IP{ip}
	} else {
		addrs, err := net.DefaultResolver.LookupIPAddr(ctx, host)
		if err != nil {
			return res, fmt.Errorf("DNS-Aufloesung fuer %s fehlgeschlagen: %w", host, err)
		}
		// Try IPv4 addresses first so IPv4-only LANs without IPv6 routing succeed immediately,
		// while still supporting IPv6-only networks if no IPv4 address works.
		var v4, v6 []net.IP
		for _, a := range addrs {
			if a.IP.To4() != nil {
				v4 = append(v4, a.IP)
			} else {
				v6 = append(v6, a.IP)
			}
		}
		ips = append(v4, v6...)
	}
	if len(ips) == 0 {
		return res, fmt.Errorf("keine IP-Adresse fuer %s", host)
	}

	var lastErr error
	for _, ip := range ips {
		addr := net.JoinHostPort(ip.String(), port)
		t, off, err := querySNTPAddr(ctx, addr)
		if err == nil {
			return NTPResult{Server: server, Addr: addr, Time: t, Offset: off}, nil
		}
		lastErr = err
		if ctx.Err() != nil {
			break
		}
	}
	if lastErr == nil {
		lastErr = errors.New("keine NTP-Antwort")
	}
	return res, lastErr
}

func querySNTPAddr(ctx context.Context, addr string) (time.Time, time.Duration, error) {
	dialer := net.Dialer{Timeout: 2 * time.Second}
	conn, err := dialer.DialContext(ctx, "udp", addr)
	if err != nil {
		return time.Time{}, 0, err
	}
	defer conn.Close()

	dl := time.Now().Add(2500 * time.Millisecond)
	if ctxDL, ok := ctx.Deadline(); ok && ctxDL.Before(dl) {
		dl = ctxDL
	}
	_ = conn.SetDeadline(dl)

	// RFC 4330 SNTPv4 client request: LI=0, VN=4, Mode=3 -> 0x23
	req := make([]byte, 48)
	req[0] = 0x23
	t0 := time.Now()
	if _, err := conn.Write(req); err != nil {
		return time.Time{}, 0, err
	}

	resp := make([]byte, 64)
	n, err := conn.Read(resp)
	t3 := time.Now()
	if err != nil {
		return time.Time{}, 0, err
	}
	if n < 48 {
		return time.Time{}, 0, fmt.Errorf("NTP-Antwort zu kurz (%d B)", n)
	}
	li := (resp[0] >> 6) & 0x3
	mode := resp[0] & 0x7
	stratum := resp[1]
	if li == 3 || stratum == 0 || (mode != 4 && mode != 5) {
		return time.Time{}, 0, fmt.Errorf("ungueltige NTP-Antwort (li=%d mode=%d stratum=%d)", li, mode, stratum)
	}
	secs := binary.BigEndian.Uint32(resp[40:44])
	frac := binary.BigEndian.Uint32(resp[44:48])
	if secs < ntpUnixEpochOffset {
		return time.Time{}, 0, errors.New("NTP-Zeitstempel vor 1970")
	}
	unixSec := int64(secs) - ntpUnixEpochOffset
	nsec := (int64(frac) * 1e9) >> 32
	srvTime := time.Unix(unixSec, nsec).UTC()
	// Estimate half-RTT adjustment
	rtt := t3.Sub(t0)
	if rtt > 0 && rtt < 5*time.Second {
		srvTime = srvTime.Add(rtt / 2)
	}
	offset := srvTime.Sub(t3)
	return srvTime, offset, nil
}

// SyncClockViaSNTP queries the first reachable server in servers (or ResolveNTPServers()
// when empty). When apply==true, sets the system clock via settimeofday if offset > 2s.
func SyncClockViaSNTP(ctx context.Context, servers []string, apply bool) (NTPResult, error) {
	if len(servers) == 0 {
		servers = ResolveNTPServers()
	}
	var lastErr error
	for _, srv := range servers {
		qCtx, cancel := context.WithTimeout(ctx, 3*time.Second)
		res, err := QuerySNTP(qCtx, srv)
		cancel()
		if err != nil {
			lastErr = err
			if ctx.Err() != nil {
				break
			}
			continue
		}
		if apply {
			absOff := res.Offset
			if absOff < 0 {
				absOff = -absOff
			}
			if absOff > 2*time.Second {
				tv := syscall.NsecToTimeval(res.Time.UnixNano())
				if serr := syscall.Settimeofday(&tv); serr != nil {
					return res, fmt.Errorf("Systemzeit konnte nicht gesetzt werden: %w", serr)
				}
			}
		}
		return res, nil
	}
	if lastErr == nil {
		lastErr = errors.New("kein NTP-Server erreichbar")
	}
	return NTPResult{}, lastErr
}

// SPDX-License-Identifier: GPL-2.0-only
package svdrp

import (
	"fmt"
	"strconv"
	"strings"
)

// Channel represents one VDR channel from LSTC :ids :groups.
type Channel struct {
	Number   int    `json:"number"`
	ID       string `json:"id"`
	Name     string `json:"name"`
	Provider string `json:"provider,omitempty"`
	Group    string `json:"group"`
	Favorite bool   `json:"favorite"`
	Radio    bool   `json:"radio"`
	Hevc     bool   `json:"hevc,omitempty"`
	Raw      string `json:"-"`
}

// ParseChannels parses the response lines of `LSTC :ids :groups`.
func ParseChannels(lines []string) ([]Channel, []string) {
	var channels []Channel
	var groups []string
	seenGroup := map[string]bool{}
	currentGroup := ""

	addGroup := func(g string) {
		if g != "" && !seenGroup[g] {
			seenGroup[g] = true
			groups = append(groups, g)
		}
	}

	for _, line := range lines {
		line = strings.TrimSpace(line)
		if line == "" {
			continue
		}
		if strings.HasPrefix(line, "0 :") {
			g := strings.TrimSpace(line[3:])
			if strings.HasPrefix(g, "@") {
				if sp := strings.IndexByte(g, ' '); sp >= 0 {
					g = strings.TrimSpace(g[sp+1:])
				} else {
					g = ""
				}
			}
			currentGroup = g
			addGroup(g)
			continue
		}
		sp1 := strings.IndexByte(line, ' ')
		if sp1 <= 0 {
			continue
		}
		num, err := strconv.Atoi(line[:sp1])
		if err != nil || num <= 0 {
			continue
		}
		rest := strings.TrimSpace(line[sp1+1:])
		sp2 := strings.IndexByte(rest, ' ')
		if sp2 <= 0 {
			continue
		}
		id := rest[:sp2]
		raw := rest[sp2+1:]
		fields := strings.Split(raw, ":")
		if len(fields) < 10 {
			continue
		}
		namePart := fields[0]
		name, prov, _ := strings.Cut(namePart, ";")
		if comma := strings.IndexByte(name, ','); comma >= 0 {
			name = name[:comma]
		}
		vpid := fields[5]
		radio := vpid == "" || vpid == "0" || strings.HasPrefix(vpid, "0=")
		hevc := !radio && strings.HasSuffix(vpid, "=36")
		group := currentGroup
		if group == "" {
			if radio {
				group = "Radio"
			} else {
				group = "TV"
			}
		}
		addGroup(group)
		fav := strings.EqualFold(currentGroup, "Favoriten") || strings.EqualFold(currentGroup, "Favorites")
		channels = append(channels, Channel{
			Number:   num,
			ID:       id,
			Name:     strings.TrimSpace(name),
			Provider: strings.TrimSpace(prov),
			Group:    group,
			Favorite: fav,
			Radio:    radio,
			Hevc:     hevc,
			Raw:      raw,
		})
	}
	return channels, groups
}

// Timer holds fields used to format manual/instant VDR timer specifications.
type Timer struct {
	Flags     int
	Active    bool
	Instant   bool
	VPS       bool
	ChannelID string
	Day       string
	Start     string
	Stop      string
	Priority  int
	Lifetime  int
	File      string
	Aux       string
}

// CutMark represents one VDR editing mark exchanged with `PLUG avgweb`.
type CutMark struct {
	Frame   int     `json:"frame,omitempty"`
	Seconds float64 `json:"seconds"`
	Comment string  `json:"comment,omitempty"`
}

// DiskStat represents VDR `STAT DISK` output.
type DiskStat struct {
	TotalMB     int `json:"totalMB"`
	FreeMB      int `json:"freeMB"`
	UsedPercent int `json:"usedPercent"`
}

// ParseDiskStat parses `STAT DISK` output, e.g. "1709392MB 264752MB 85%".
func ParseDiskStat(text string) (DiskStat, error) {
	fields := strings.Fields(text)
	if len(fields) < 3 {
		return DiskStat{}, fmt.Errorf("ungültiges STAT DISK: %q", text)
	}
	total, err1 := strconv.Atoi(strings.TrimSuffix(fields[0], "MB"))
	free, err2 := strconv.Atoi(strings.TrimSuffix(fields[1], "MB"))
	pct, err3 := strconv.Atoi(strings.TrimSuffix(fields[2], "%"))
	if err1 != nil || err2 != nil || err3 != nil {
		return DiskStat{}, fmt.Errorf("ungültiges STAT DISK: %q", text)
	}
	return DiskStat{TotalMB: total, FreeMB: free, UsedPercent: pct}, nil
}

// DeviceInfo represents one VDR device from `LSTD`.
type DeviceInfo struct {
	Number     int    `json:"number"`
	HasDecoder bool   `json:"hasDecoder"`
	Primary    bool   `json:"primary"`
	Name       string `json:"name"`
}

// ParseDevices parses `LSTD` lines, e.g. "1 [DP] ReelBox" or "2 [--] mcli DVB-C".
func ParseDevices(lines []string) []DeviceInfo {
	var devs []DeviceInfo
	for _, line := range lines {
		line = strings.TrimSpace(line)
		if line == "" {
			continue
		}
		sp := strings.IndexByte(line, ' ')
		if sp <= 0 {
			continue
		}
		num, err := strconv.Atoi(line[:sp])
		if err != nil {
			continue
		}
		rest := strings.TrimSpace(line[sp+1:])
		var flags, name string
		if strings.HasPrefix(rest, "[") {
			if closeIdx := strings.IndexByte(rest, ']'); closeIdx > 0 {
				flags = rest[1:closeIdx]
				name = strings.TrimSpace(rest[closeIdx+1:])
			}
		} else {
			name = rest
		}
		devs = append(devs, DeviceInfo{
			Number:     num,
			HasDecoder: strings.Contains(flags, "D"),
			Primary:    strings.Contains(flags, "P"),
			Name:       name,
		})
	}
	return devs
}

// PluginInfo represents a loaded VDR plugin from `PLUG`.
type PluginInfo struct {
	Name        string `json:"name"`
	Version     string `json:"version"`
	Description string `json:"description"`
}

// ParsePlugins parses `PLUG` response lines.
func ParsePlugins(lines []string) []PluginInfo {
	var out []PluginInfo
	for _, line := range lines {
		line = strings.TrimSpace(line)
		if line == "" || strings.HasPrefix(line, "Available plugins") || strings.HasPrefix(line, "End of plugin") {
			continue
		}
		left, desc, _ := strings.Cut(line, " - ")
		parts := strings.Fields(left)
		if len(parts) < 2 {
			continue
		}
		out = append(out, PluginInfo{
			Name:        parts[0],
			Version:     strings.TrimPrefix(parts[1], "v"),
			Description: strings.TrimSpace(desc),
		})
	}
	return out
}

// SearchTimer models an epgsearch rule from `PLUG epgsearch LSTS`.
type SearchTimer struct {
	ID           int      `json:"id"`
	Query        string   `json:"query"`
	UseTime      bool     `json:"useTime"`
	StartTime    string   `json:"startTime,omitempty"`
	StopTime     string   `json:"stopTime,omitempty"`
	UseChannel   int      `json:"useChannel"`
	ChannelRange string   `json:"channelRange,omitempty"`
	UseCase      bool     `json:"useCase"`
	Mode         int      `json:"mode"`
	UseTitle     bool     `json:"useTitle"`
	UseSubtitle  bool     `json:"useSubtitle"`
	UseDesc      bool     `json:"useDescription"`
	Active       bool     `json:"active"`
	UseDayOfWeek bool     `json:"useDayOfWeek"`
	DayOfWeek    int      `json:"dayOfWeek"`
	Directory    string   `json:"directory,omitempty"`
	Priority     int      `json:"priority"`
	Lifetime     int      `json:"lifetime"`
	MarginStart  int      `json:"marginStart"`
	MarginStop   int      `json:"marginStop"`
	AvoidRepeats bool     `json:"avoidRepeats"`
	RawFields    []string `json:"-"`
}

// DecodeEpgsearchText unescapes epgsearch special encoding (`|` -> `:`, `!^pipe^!` -> `|`).
func DecodeEpgsearchText(s string) string {
	s = strings.ReplaceAll(s, "|", ":")
	s = strings.ReplaceAll(s, "!^pipe^!", "|")
	return s
}

// EncodeEpgsearchText escapes strings for epgsearch SVDRP commands.
func EncodeEpgsearchText(s string) string {
	s = strings.ReplaceAll(s, "\r", " ")
	s = strings.ReplaceAll(s, "\n", " ")
	s = strings.ReplaceAll(s, "|", "!^pipe^!")
	s = strings.ReplaceAll(s, ":", "|")
	return strings.TrimSpace(s)
}

// ParseSearchTimers parses `PLUG epgsearch LSTS` output lines.
func ParseSearchTimers(lines []string) []SearchTimer {
	var out []SearchTimer
	for _, line := range lines {
		line = strings.TrimSpace(line)
		if line == "" || strings.HasPrefix(line, "no searches") {
			continue
		}
		f := strings.Split(line, ":")
		if len(f) < 29 {
			continue
		}
		id, err := strconv.Atoi(f[0])
		if err != nil {
			continue
		}
		useCh, _ := strconv.Atoi(f[5])
		mode, _ := strconv.Atoi(f[8])
		dow, _ := strconv.Atoi(f[17])
		prio, _ := strconv.Atoi(f[20])
		life, _ := strconv.Atoi(f[21])
		mStart, _ := strconv.Atoi(f[22])
		mStop, _ := strconv.Atoi(f[23])
		chRange := f[6]
		if useCh == 0 || chRange == "0" {
			chRange = ""
		}
		out = append(out, SearchTimer{
			ID:           id,
			Query:        DecodeEpgsearchText(f[1]),
			UseTime:      f[2] == "1",
			StartTime:    f[3],
			StopTime:     f[4],
			UseChannel:   useCh,
			ChannelRange: chRange,
			UseCase:      f[7] == "1",
			Mode:         mode,
			UseTitle:     f[9] == "1",
			UseSubtitle:  f[10] == "1",
			UseDesc:      f[11] == "1",
			Active:       f[15] == "1",
			UseDayOfWeek: f[16] == "1",
			DayOfWeek:    dow,
			Directory:    DecodeEpgsearchText(f[19]),
			Priority:     prio,
			Lifetime:     life,
			MarginStart:  mStart,
			MarginStop:   mStop,
			AvoidRepeats: f[28] == "1",
			RawFields:    f,
		})
	}
	return out
}

// SearchMatch represents one hit returned by `PLUG epgsearch QRYS`.
type SearchMatch struct {
	SearchID  int    `json:"searchId"`
	EventID   uint32 `json:"eventId"`
	Title     string `json:"title"`
	Subtitle  string `json:"subtitle,omitempty"`
	Start     int64  `json:"start"`
	End       int64  `json:"end"`
	ChannelID string `json:"channelId"`
	TimerMode int    `json:"timerMode"`
}

// ParseSearchMatches parses `PLUG epgsearch QRYS` lines.
func ParseSearchMatches(lines []string) []SearchMatch {
	var out []SearchMatch
	for _, line := range lines {
		f := strings.Split(line, ":")
		if len(f) < 11 {
			continue
		}
		sid, err := strconv.Atoi(f[0])
		if err != nil {
			continue
		}
		eid, _ := strconv.ParseUint(f[1], 10, 32)
		start, _ := strconv.ParseInt(f[4], 10, 64)
		end, _ := strconv.ParseInt(f[5], 10, 64)
		tm, _ := strconv.Atoi(f[10])
		out = append(out, SearchMatch{
			SearchID:  sid,
			EventID:   uint32(eid),
			Title:     DecodeEpgsearchText(f[2]),
			Subtitle:  DecodeEpgsearchText(f[3]),
			Start:     start,
			End:       end,
			ChannelID: f[6],
			TimerMode: tm,
		})
	}
	return out
}

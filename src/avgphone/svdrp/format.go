// SPDX-License-Identifier: GPL-2.0-only
package svdrp

import (
	"fmt"
	"strconv"
	"strings"
)

// FormatTimer builds a VDR timer specification string for `PLUG avgweb NEWT` / `MODT`.
func FormatTimer(t Timer) string {
	flags := t.Flags
	if flags == 0 {
		if t.Active {
			flags |= 1
		}
		if t.Instant {
			flags |= 2
		}
		if t.VPS {
			flags |= 4
		}
	}
	prio := t.Priority
	if prio <= 0 || prio > 99 {
		prio = 50
	}
	life := t.Lifetime
	if life <= 0 || life > 99 {
		life = 99
	}
	file := strings.ReplaceAll(strings.TrimSpace(t.File), ":", "|")
	file = strings.ReplaceAll(file, "\r", " ")
	file = strings.ReplaceAll(file, "\n", " ")
	if file == "" {
		file = "Aufnahme"
	}
	aux := strings.ReplaceAll(strings.ReplaceAll(t.Aux, "\r", " "), "\n", " ")
	return fmt.Sprintf("%d:%s:%s:%s:%s:%d:%d:%s:%s",
		flags, t.ChannelID, t.Day, t.Start, t.Stop, prio, life, file, aux)
}

// FormatSearchTimer formats a SearchTimer for `PLUG epgsearch NEWS` or `EDIS`.
// Preserves all 59 fields if RawFields is populated, otherwise generates the
// canonical epgsearch 2.4.7 format.
func FormatSearchTimer(s SearchTimer) string {
	f := make([]string, 59)
	if len(s.RawFields) >= 29 {
		copy(f, s.RawFields)
	} else {
		defaults := []string{
			"0", "", "0", "", "", "0", "0", "0", "0", "1",
			"1", "1", "0", "", "", "1", "0", "0", "1", "",
			"50", "99", "2", "10", "0", "0", "0", "", "0", "0",
			"1", "1", "0", "0", "0", "0", "0", "0", "0", "3",
			"", "1", "0", "0", "0", "0", "0", "0", "0", "0",
			"0", "90", "", "0", "0", "0", "0", "0", "18",
		}
		copy(f, defaults)
	}
	b2s := func(v bool) string {
		if v {
			return "1"
		}
		return "0"
	}
	f[0] = strconv.Itoa(s.ID)
	f[1] = EncodeEpgsearchText(s.Query)
	f[2] = b2s(s.UseTime)
	if s.UseTime {
		f[3] = s.StartTime
		f[4] = s.StopTime
	} else {
		f[3] = ""
		f[4] = ""
	}
	f[5] = strconv.Itoa(s.UseChannel)
	if s.UseChannel > 0 && s.ChannelRange != "" {
		f[6] = s.ChannelRange
	} else {
		f[5] = "0"
		f[6] = "0"
	}
	f[7] = b2s(s.UseCase)
	f[8] = strconv.Itoa(s.Mode)
	f[9] = b2s(s.UseTitle)
	f[10] = b2s(s.UseSubtitle)
	f[11] = b2s(s.UseDesc)
	f[15] = b2s(s.Active)
	f[16] = b2s(s.UseDayOfWeek)
	f[17] = strconv.Itoa(s.DayOfWeek)
	f[19] = EncodeEpgsearchText(s.Directory)
	prio := s.Priority
	if prio <= 0 || prio > 99 {
		prio = 50
	}
	life := s.Lifetime
	if life <= 0 || life > 99 {
		life = 99
	}
	f[20] = strconv.Itoa(prio)
	f[21] = strconv.Itoa(life)
	f[22] = strconv.Itoa(s.MarginStart)
	f[23] = strconv.Itoa(s.MarginStop)
	f[28] = b2s(s.AvoidRepeats)
	return strings.Join(f, ":")
}

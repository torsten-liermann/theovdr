// SPDX-License-Identifier: GPL-2.0-only
package cable

import (
	"encoding/json"
	"fmt"
	"sort"
	"strconv"
	"strings"
)

type mux struct {
	T               tuning
	TSID, Bad       int
	OK, NITComplete bool
	Port            struct{ Flags, Reports int }
	PAT, SDT, NIT   [][]byte
	PMT             map[int][][]byte
}
type Profile struct {
	Network  int
	Entries  map[string]Service
	Stations []Service
	TV       int
}

func validTable(sections [][]byte, kind byte, ext int) bool {
	if len(sections) == 0 || len(sections) > 256 || ext <= 0 || ext > 65535 {
		return false
	}
	for i, s := range sections {
		if len(s) < 12 || len(s) > 1024 || s[0] != kind || s[1]&128 == 0 || 3+l12(s[1:]) != len(s) || word(s[3:]) != ext || s[5]&1 == 0 || s[5] != sections[0][5] || int(s[6]) != i || int(s[7])+1 != len(sections) || crc(s) != 0 {
			return false
		}
	}
	return true
}
func decodeMux(m *mux, out map[string]Service, counts *[4]int) error {
	if m.Bad != 0 || m.Port.Reports < 1 || m.Port.Flags&16 == 0 || !validTable(m.PAT, 0, m.TSID) || !validTable(m.SDT, 66, m.TSID) {
		return fmt.Errorf("Empfang %d", m.T.KHz)
	}
	if m.T.KHz%1000 != 0 || m.T.KHz < 47000 || m.T.KHz > 1002000 || (m.T.QAM != 256 && m.T.QAM != 64) || m.T.Rate != 6900000 {
		return fmt.Errorf("Empfangsparameter %d", m.T.KHz)
	}
	pat := map[int]int{}
	for _, p := range m.PAT {
		if (len(p)-12)%4 != 0 {
			return fmt.Errorf("PAT-Länge")
		}
		for i := 8; i < len(p)-4; i += 4 {
			sid := word(p[i:])
			pid := pidOf(p[i+2:])
			if sid == 0 {
				continue
			}
			if pid < 32 || pid > 8190 || pat[sid] != 0 {
				return fmt.Errorf("PAT-Dienst")
			}
			pat[sid] = pid
		}
	}
	services := map[string]bool{}
	for _, section := range m.SDT {
		if len(section) < 15 {
			return fmt.Errorf("SDT")
		}
		p := section[:len(section)-4]
		onid := word(p[8:])
		if onid == 0 {
			return fmt.Errorf("Netzkennung")
		}
		for off := 11; off < len(p); {
			if off+5 > len(p) {
				return fmt.Errorf("SDT-Rest")
			}
			sid := word(p[off:])
			end := off + 5 + l12(p[off+3:])
			if end > len(p) {
				return fmt.Errorf("SDT-Länge")
			}
			item := Service{ID: fmt.Sprintf("C-%d-%d-%d", onid, m.TSID, sid), KHz: m.T.KHz, Group: "Sonstige", CA: p[off+3]&16 != 0}
			descs := 0
			valid := true
			if !descriptors(p[off+5:end], func(tag byte, d []byte) {
				if tag != 72 {
					return
				}
				descs++
				if len(d) < 3 || int(d[1])+3 > len(d) {
					valid = false
					return
				}
				pos := int(d[1]) + 2
				if pos+1+int(d[pos]) != len(d) {
					valid = false
					return
				}
				item.Group = group(d[0])
				item.Name = label(d[pos+1:])
			}) || descs > 1 || !valid {
				return fmt.Errorf("SDT-Deskriptor")
			}
			off = end
			if pat[sid] == 0 {
				continue
			}
			if services[item.ID] {
				return fmt.Errorf("Dienst doppelt")
			}
			services[item.ID] = true
			free := !item.CA
			if free && item.Group != "Sonstige" {
				if item.Name == "" {
					return fmt.Errorf("DVB-Name %s", item.ID)
				}
				if err := item.tracks(m, sid, onid); err != nil {
					return err
				}
			}
			prior, exists := out[item.ID]
			if exists && prior != item {
				return fmt.Errorf("Widerspruch %s", item.ID)
			}
			if !exists {
				out[item.ID] = item
				counts[map[string]int{"TV": 0, "Radio": 1, "Sonstige": 2}[item.Group]]++
				if !free {
					counts[3]++
				}
			}
		}
	}
	if len(services) == 0 {
		return fmt.Errorf("Frequenz leer")
	}
	return nil
}

// Parse only completed, internally consistent reports. Preserve established
// positions inside each medium, append new services in a deterministic order.
func Parse(data []byte, previous []string) (*Profile, error) {
	if len(data) == 0 || len(data) > 1024*1024 {
		return nil, fmt.Errorf("Berichtsgröße")
	}
	p := &Profile{Entries: map[string]Service{}}
	seen := map[tuning]bool{}
	nit := map[tuning]bool{}
	counts := [4]int{}
	rows, ok, total := 0, 0, 0
	ended, finished := false, false
	for _, line := range strings.Split(strings.TrimSpace(string(data)), "\n") {
		line = strings.TrimSuffix(line, "\r")
		key, body, found := strings.Cut(line, " ")
		if !found || finished {
			return nil, fmt.Errorf("Berichtsformat")
		}
		fields := strings.Fields(body)
		switch key {
		case "PROFILE":
			if total != 0 || ended {
				return nil, fmt.Errorf("Profil")
			}
		case "PLAN":
			if total != 0 || ended || len(fields) != 2 || (fields[0] != "nit" && fields[0] != "profile") {
				return nil, fmt.Errorf("Plan")
			}
			total, _ = strconv.Atoi(fields[1])
			if total < 1 || total > 215 {
				return nil, fmt.Errorf("Frequenzzahl")
			}
		case "MUX":
			rows++
			var m mux
			if ended || rows > 215 || json.Unmarshal([]byte(body), &m) != nil {
				return nil, fmt.Errorf("Frequenzbericht")
			}
			if !m.OK {
				continue
			}
			ok++
			if m.NITComplete {
				if len(m.NIT) == 0 || len(m.NIT[0]) < 8 {
					return nil, fmt.Errorf("NIT-Kopf")
				}
				network := word(m.NIT[0][3:])
				if p.Network != 0 && p.Network != network || !validTable(m.NIT, 64, network) {
					return nil, fmt.Errorf("Netzplan")
				}
				p.Network = network
				if !networkPlan(m.NIT, nit) {
					return nil, fmt.Errorf("NIT-Deskriptor")
				}
			}
			if err := decodeMux(&m, p.Entries, &counts); err != nil {
				return nil, err
			}
			seen[m.T] = true
		case "END":
			if ended || len(fields) != 4 || fields[0] != strconv.Itoa(rows) || fields[1] != strconv.Itoa(ok) || fields[2] != "0" {
				return nil, fmt.Errorf("Suchlauf abgebrochen")
			}
			ended = true
		case "SCAN74":
			if !ended || len(fields) != 12 || fields[0] != "1" || fields[2] != strconv.Itoa(total) || fields[3] != fields[2] || fields[11] != strconv.Itoa(p.Network) {
				return nil, fmt.Errorf("Abschluss")
			}
			for i, n := range counts {
				if fields[i+4] != strconv.Itoa(n) {
					return nil, fmt.Errorf("Dienste %v", counts)
				}
			}
			finished = true
		default:
			return nil, fmt.Errorf("Unbekannte Zeile")
		}
	}
	if !finished || len(nit) == 0 || len(seen) != total || len(p.Entries) > 12000 {
		return nil, fmt.Errorf("Abdeckung")
	}
	for f := range nit {
		if !seen[f] {
			return nil, fmt.Errorf("Fehlende Frequenz %d", f.KHz)
		}
	}
	order := map[string]int{}
	for i, id := range previous {
		order[id] = i + 1
	}
	names := map[string]bool{}
	for _, s := range p.Entries {
		if s.Line == "" {
			continue
		}
		if names[s.Name] {
			return nil, fmt.Errorf("Mehrdeutiger Name %s", s.Name)
		}
		names[s.Name] = true
		if s.Group == "TV" {
			p.TV++
		}
		p.Stations = append(p.Stations, s)
	}
	if p.TV == 0 || len(p.Stations) > 512 {
		return nil, fmt.Errorf("Anzahl %d TV, %d gesamt", p.TV, len(p.Stations))
	}
	sort.Slice(p.Stations, func(i, j int) bool {
		a, b := p.Stations[i], p.Stations[j]
		if a.Group != b.Group {
			return a.Group == "TV"
		}
		x, y := order[a.ID], order[b.ID]
		if x != y {
			return x != 0 && (y == 0 || x < y)
		}
		return a.Name < b.Name
	})
	return p, nil
}
func (p *Profile) List() string {
	var b strings.Builder
	for _, v := range p.Stations {
		fmt.Fprintln(&b, v.Line)
	}
	return b.String()
}

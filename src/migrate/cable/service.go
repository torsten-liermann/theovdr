// SPDX-License-Identifier: GPL-2.0-only
// Produce VDR rows from broadcast fields, never from supplied configuration text.
package cable

import (
	"fmt"
	"strings"
	"unicode"
	"unicode/utf16"
	"unicode/utf8"
)

func label(data []byte) string {
	if len(data) == 0 {
		return ""
	}
	var name strings.Builder
	switch data[0] {
	case 21:
		name.Write(data[1:])
	case 17:
		if len(data)%2 == 0 {
			return ""
		}
		var u []uint16
		for i := 1; i < len(data); i += 2 {
			u = append(u, uint16(word(data[i:])))
		}
		name.WriteString(string(utf16.Decode(u)))
	default:
		page := 0
		if data[0] == 16 {
			if len(data) < 3 || data[1] != 0 || data[2] == 0 {
				return ""
			}
			page = int(data[2])
			data = data[3:]
		} else if data[0] > 0 && data[0] <= 11 {
			page = int(data[0]) + 4
			data = data[1:]
		} else if data[0] < 32 {
			return ""
		}
		if pages[page] == nil {
			return ""
		}
		for len(data) > 0 {
			v := data[0]
			data = data[1:]
			switch {
			case v == 0x86 || v == 0x87:
				continue
			case v >= 32 && v <= 126:
				name.WriteByte(v)
			case v < 160:
				return ""
			case page == 0 && v >= 193 && v <= 207:
				if len(data) == 0 {
					return ""
				}
				a := accents[int(v)*256+int(data[0])]
				if a == "" {
					return ""
				}
				name.WriteString(a)
				data = data[1:]
			default:
				name.WriteRune(pages[page][v-160])
			}
		}
	}
	s := strings.TrimSpace(name.String())
	if !utf8.ValidString(s) || strings.ContainsRune(s, utf8.RuneError) || strings.IndexFunc(s, func(r rune) bool { return unicode.IsControl(r) || unicode.In(r, unicode.Cf) }) >= 0 {
		return ""
	}
	return strings.Join(strings.Fields(strings.NewReplacer(",", " ", ";", " ", ":", " ", "|", " ").Replace(s)), " ")
}

type Service struct {
	ID                   string `json:"id"`
	Name                 string `json:"name"`
	Group                string `json:"group"`
	CA                   bool   `json:"ca"`
	KHz                  int
	Line, Audio          string `json:"-"`
	Video, Main, Caption int    `json:"-"`
}

func group(kind byte) string {
	switch kind {
	case 1, 17, 22, 25, 31, 32:
		return "TV"
	case 2, 10:
		return "Radio"
	}
	return "Sonstige"
}
func (s *Service) tracks(m *mux, sid, onid int) error {
	sections := m.PMT[sid]
	if !validTable(sections, 2, sid) {
		return fmt.Errorf("PMT %s", s.ID)
	}
	seen := map[int]bool{}
	var normal, dolby []string
	videoType := 0
	unsupported := false
	for _, p := range sections {
		if len(p) < 16 {
			return fmt.Errorf("PMT-Größe")
		}
		p = p[:len(p)-4]
		off := 12 + l12(p[10:])
		if off > len(p) || !descriptors(p[12:off], func(tag byte, _ []byte) {
			if tag == 9 {
				s.CA = true
			}
		}) {
			return fmt.Errorf("Programmdaten")
		}
		for off < len(p) {
			if off+5 > len(p) {
				return fmt.Errorf("PMT-Spur")
			}
			pid := pidOf(p[off+1:])
			next := off + 5 + l12(p[off+3:])
			if next > len(p) || pid < 16 || pid > 8190 || seen[pid] {
				return fmt.Errorf("PID %d", pid)
			}
			seen[pid] = true
			lang := "und"
			ac3, sub, malformed := false, false, false
			if !descriptors(p[off+5:next], func(tag byte, d []byte) {
				switch tag {
				case 9:
					s.CA = true
				case 0x6a:
					ac3 = true
				case 0x0a:
					if len(d) < 4 || len(d)%4 != 0 {
						malformed = true
						return
					}
					candidate := strings.ToLower(string(d[:3]))
					if len(candidate) == 3 && strings.IndexFunc(candidate, func(v rune) bool { return v < 'a' || v > 'z' }) < 0 {
						lang = candidate
					}
				case 0x59:
					if len(d) == 0 || len(d)%8 != 0 {
						malformed = true
						return
					}
					for ; len(d) > 0; d = d[8:] {
						if string(d[:3]) == "deu" || string(d[:3]) == "ger" {
							sub = true
						}
					}
				}
			}) || malformed {
				return fmt.Errorf("PMT-Deskriptor")
			}
			switch p[off] {
			case 1, 2, 16, 27, 36:
				if s.Video != 0 {
					unsupported = true
				}
				s.Video = pid
				videoType = int(p[off])
			case 3, 4:
				normal = append(normal, fmt.Sprintf("%d=%s@3", pid, lang))
			case 17:
				if s.Group == "Radio" {
					normal = append(normal, fmt.Sprintf("%d=%s@17", pid, lang))
				}
			case 6:
				if ac3 {
					dolby = append(dolby, fmt.Sprintf("%d=%s@106", pid, lang))
				}
				if sub && s.Caption == 0 {
					s.Caption = pid
				}
			}
			off = next
		}
	}
	if unsupported || s.CA || strings.Trim(s.Name, ". ") == "" || len(s.Name) > 80 ||
		(s.Group == "TV" && videoType != 27) || (s.Group == "Radio" && s.Video != 0) || len(normal)+len(dolby) == 0 {
		return nil
	}
	if s.Group == "TV" && len(normal)+len(dolby) > 4 {
		return fmt.Errorf("Mehr als vier Tonspuren")
	}
	first, full := "0", "0"
	if len(normal) > 0 {
		first = normal[0]
		full = strings.Join(normal, ",")
	}
	if len(dolby) > 0 {
		first = "0;" + dolby[0]
		full += ";" + strings.Join(dolby, ",")
	}
	if _, err := fmt.Sscanf(strings.TrimPrefix(first, "0;"), "%d=", &s.Main); err != nil || s.Main < 32 || s.Video != 0 && s.Video < 32 {
		return fmt.Errorf("Hauptspur")
	}
	s.Audio = full
	v := "0"
	if s.Video != 0 {
		v = fmt.Sprintf("%d=27", s.Video)
	}
	s.Line = fmt.Sprintf("%s;DVB-C:%d:C0M%d:C:%d:%s:%s:0:0:%d:%d:%d:0", s.Name, m.T.KHz, m.T.QAM, m.T.Rate/1000, v, first, sid, onid, m.TSID)
	return nil
}

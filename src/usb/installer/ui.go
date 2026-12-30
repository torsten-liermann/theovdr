// SPDX-License-Identifier: GPL-2.0-only
// Unified VGA console TUI + optional 720x576 ARGB eHD TV OSD renderer,
// driven simultaneously by keyboard (stdin/tty1) and Reel remote control (/run/avgpanel/lircd).
package main

import (
	"bufio"
	"bytes"
	"encoding/binary"
	"fmt"
	"net"
	"os"
	"os/exec"
	"strings"
	"sync"
	"syscall"
	"time"
	"unicode/utf8"
	"unsafe"
)

type InputKey int

const (
	KeyNone InputKey = iota
	KeyUp
	KeyDown
	KeyOk
	KeyBack
	KeyRed
	KeyGreen
	KeyYellow
	KeyBlue
	Key1
	Key2
	Key3
	Key4
	Key5
	Key6
	KeyQuit
)

type Screen struct {
	Title    string
	Subtitle string
	Lines    []string
	Options  []string
	Selected int
	Footer   string
	Warning  string
}

type InputMux struct {
	ch       chan InputKey
	stopOnce sync.Once
	stopCh   chan struct{}
	restore  func()
}

func newInputMux() *InputMux {
	m := &InputMux{
		ch:     make(chan InputKey, 32),
		stopCh: make(chan struct{}),
	}
	m.restore = enableRawTTY(os.Stdin)
	go m.readKeyboard()
	go m.readLIRC("/run/avgpanel/lircd")
	return m
}

func (m *InputMux) Close() {
	m.stopOnce.Do(func() {
		close(m.stopCh)
		if m.restore != nil {
			m.restore()
		}
	})
}

func (m *InputMux) NextKey() InputKey {
	select {
	case k := <-m.ch:
		return k
	case <-m.stopCh:
		return KeyQuit
	}
}

func (m *InputMux) emit(k InputKey) {
	if k == KeyNone {
		return
	}
	select {
	case m.ch <- k:
	default:
	}
}

func enableRawTTY(f *os.File) func() {
	var old syscall.Termios
	if _, _, errno := syscall.Syscall6(syscall.SYS_IOCTL, f.Fd(), syscall.TCGETS, uintptr(unsafe.Pointer(&old)), 0, 0, 0); errno != 0 {
		return nil
	}
	raw := old
	raw.Lflag &^= syscall.ICANON | syscall.ECHO
	raw.Cc[syscall.VMIN] = 1
	raw.Cc[syscall.VTIME] = 0
	_, _, _ = syscall.Syscall6(syscall.SYS_IOCTL, f.Fd(), syscall.TCSETS, uintptr(unsafe.Pointer(&raw)), 0, 0, 0)
	return func() {
		_, _, _ = syscall.Syscall6(syscall.SYS_IOCTL, f.Fd(), syscall.TCSETS, uintptr(unsafe.Pointer(&old)), 0, 0, 0)
	}
}

func (m *InputMux) readKeyboard() {
	buf := make([]byte, 8)
	for {
		n, err := os.Stdin.Read(buf)
		if err != nil || n <= 0 {
			m.emit(KeyQuit)
			return
		}
		b := buf[:n]
		switch {
		case n >= 3 && b[0] == 0x1b && b[1] == '[' && b[2] == 'A':
			m.emit(KeyUp)
		case n >= 3 && b[0] == 0x1b && b[1] == '[' && b[2] == 'B':
			m.emit(KeyDown)
		case b[0] == '\r' || b[0] == '\n' || b[0] == ' ':
			m.emit(KeyOk)
		case b[0] == 0x1b || b[0] == 0x7f || b[0] == '\b' || b[0] == 'n' || b[0] == 'N':
			m.emit(KeyBack)
		case b[0] == 'k' || b[0] == 'w' || b[0] == 'W':
			m.emit(KeyUp)
		case b[0] == 'j' || b[0] == 's' || b[0] == 'S':
			m.emit(KeyDown)
		case b[0] == '1':
			m.emit(Key1)
		case b[0] == '2':
			m.emit(Key2)
		case b[0] == '3':
			m.emit(Key3)
		case b[0] == '4':
			m.emit(Key4)
		case b[0] == '5':
			m.emit(Key5)
		case b[0] == '6':
			m.emit(Key6)
		case b[0] == 'r' || b[0] == 'R':
			m.emit(KeyRed)
		case b[0] == 'g' || b[0] == 'G':
			m.emit(KeyGreen)
		case b[0] == 'y' || b[0] == 'Y':
			m.emit(KeyYellow)
		case b[0] == 'b' || b[0] == 'B':
			m.emit(KeyBlue)
		case b[0] == 'q' || b[0] == 'Q':
			m.emit(KeyQuit)
		}
	}
}

func (m *InputMux) readLIRC(sockPath string) {
	for {
		select {
		case <-m.stopCh:
			return
		default:
		}
		conn, err := net.DialTimeout("unix", sockPath, time.Second)
		if err != nil {
			time.Sleep(500 * time.Millisecond)
			continue
		}
		sc := bufio.NewScanner(conn)
		for sc.Scan() {
			fields := strings.Fields(sc.Text())
			if len(fields) < 3 {
				continue
			}
			// Format: <code> <repeat-hex> <KEY_NAME> <remote>
			if fields[1] != "00" {
				continue // ignore key-repeat bursts in menus
			}
			switch fields[2] {
			case "KEY_UP", "KEY_CHANNELUP":
				m.emit(KeyUp)
			case "KEY_DOWN", "KEY_CHANNELDOWN":
				m.emit(KeyDown)
			case "KEY_OK", "KEY_ENTER":
				m.emit(KeyOk)
			case "KEY_ESC", "KEY_BACK", "KEY_EXIT":
				m.emit(KeyBack)
			case "KEY_RED":
				m.emit(KeyRed)
			case "KEY_GREEN":
				m.emit(KeyGreen)
			case "KEY_YELLOW":
				m.emit(KeyYellow)
			case "KEY_BLUE":
				m.emit(KeyBlue)
			case "KEY_1":
				m.emit(Key1)
			case "KEY_2":
				m.emit(Key2)
			case "KEY_3":
				m.emit(Key3)
			case "KEY_4":
				m.emit(Key4)
			case "KEY_5":
				m.emit(Key5)
			case "KEY_6":
				m.emit(Key6)
			}
		}
		_ = conn.Close()
		time.Sleep(500 * time.Millisecond)
	}
}

const consoleMaxCols = 78

// sanitizeConsoleText ensures only VGA-safe Latin-1/ASCII characters appear (no box glyphs!).
func sanitizeConsoleText(s string) string {
	r := strings.NewReplacer(
		"–", "-",
		"—", "-",
		"·", "-",
		"„", "\"",
		"“", "\"",
		"”", "\"",
		"‚", "'",
		"‘", "'",
		"…", "...",
	)
	return r.Replace(s)
}

func padRunesRight(s string, width int) string {
	s = sanitizeConsoleText(s)
	n := utf8.RuneCountInString(s)
	if n >= width {
		runes := []rune(s)
		return string(runes[:width])
	}
	return s + strings.Repeat(" ", width-n)
}

func wrapConsoleLine(prefix, text string, maxWidth int) []string {
	text = sanitizeConsoleText(text)
	prefix = sanitizeConsoleText(prefix)
	pLen := utf8.RuneCountInString(prefix)
	avail := maxWidth - pLen
	if avail < 8 {
		avail = 8
	}
	if strings.TrimSpace(text) == "" {
		return []string{strings.TrimRight(prefix, " ")}
	}
	indent := strings.Repeat(" ", pLen)
	words := strings.Fields(text)
	var out []string
	cur := ""
	curPrefix := prefix
	for _, w := range words {
		wRunes := []rune(w)
		if cur == "" {
			if len(wRunes) <= avail {
				cur = w
			} else {
				for len(wRunes) > avail {
					out = append(out, curPrefix+string(wRunes[:avail]))
					wRunes = wRunes[avail:]
					curPrefix = indent
				}
				cur = string(wRunes)
			}
			continue
		}
		if utf8.RuneCountInString(cur)+1+len(wRunes) <= avail {
			cur += " " + w
		} else {
			out = append(out, curPrefix+cur)
			curPrefix = indent
			if len(wRunes) <= avail {
				cur = w
			} else {
				for len(wRunes) > avail {
					out = append(out, curPrefix+string(wRunes[:avail]))
					wRunes = wRunes[avail:]
				}
				cur = string(wRunes)
			}
		}
	}
	if cur != "" {
		out = append(out, curPrefix+cur)
	}
	return out
}

// formatConsoleScreen renders a VGA-safe ANSI screen where EVERY visible line is <= 78 columns.
func formatConsoleScreen(s Screen) string {
	var b strings.Builder
	b.WriteString("\x1b[2J\x1b[H")
	b.WriteString("\x1b[1;37;44m")
	b.WriteString(" " + padRunesRight(s.Title, consoleMaxCols-2) + " \x1b[0m\n")
	if s.Subtitle != "" {
		for _, wl := range wrapConsoleLine(" ", s.Subtitle, consoleMaxCols) {
			fmt.Fprintf(&b, "\x1b[36m%s\x1b[0m\n", wl)
		}
	}
	b.WriteString(strings.Repeat("=", consoleMaxCols) + "\n")

	if s.Warning != "" {
		for i, wl := range wrapConsoleLine(" ! ", s.Warning, consoleMaxCols) {
			if i > 0 {
				wl = "   " + strings.TrimLeft(wl, " ")
			}
			fmt.Fprintf(&b, "\x1b[1;33m%s\x1b[0m\n", wl)
		}
		b.WriteString("\n")
	}
	for _, ln := range s.Lines {
		if strings.TrimSpace(ln) == "" {
			b.WriteString("\n")
			continue
		}
		// Preserve leading indentation (e.g. "  Partition: ...")
		lead := len(ln) - len(strings.TrimLeft(ln, " "))
		pref := " " + strings.Repeat(" ", lead)
		for _, wl := range wrapConsoleLine(pref, strings.TrimLeft(ln, " "), consoleMaxCols) {
			b.WriteString(wl + "\n")
		}
	}
	if len(s.Options) > 0 {
		b.WriteString("\n")
		for i, opt := range s.Options {
			optClean := sanitizeConsoleText(opt)
			if i == s.Selected {
				wrapped := wrapConsoleLine(fmt.Sprintf(" > [%d] ", i+1), optClean, consoleMaxCols-1)
				for _, wl := range wrapped {
					b.WriteString("\x1b[0;30;42m" + padRunesRight(wl, consoleMaxCols) + "\x1b[0m\n")
				}
			} else {
				for _, wl := range wrapConsoleLine(fmt.Sprintf("   [%d] ", i+1), optClean, consoleMaxCols) {
					b.WriteString(wl + "\n")
				}
			}
		}
	}
	b.WriteString("\n" + strings.Repeat("-", consoleMaxCols) + "\n")
	footer := s.Footer
	if footer == "" {
		footer = "Bedienung: Pfeiltasten/OK (Fernbedienung oder Tastatur) | Zurück = Abbruch"
	}
	for _, wl := range wrapConsoleLine(" ", footer, consoleMaxCols) {
		b.WriteString(wl + "\n")
	}
	return b.String()
}

// renderScreen draws the screen to VGA/serial console AND (if eHD is ready) to the 720x576 TV OSD!
func renderScreen(s Screen) {
	_, _ = os.Stdout.WriteString(formatConsoleScreen(s))

	// Also render to TV OSD via ehd-osd-blit if eHD is booted
	if fileExistsNonEmpty("/run/usb.ehd_ready") && fileExistsNonEmpty("/usr/bin/ehd-osd-blit") {
		renderScreenToEHD(s)
	}
}

// Compact 5x7 ASCII bitmap font for crisp 720x576 TV OSD rendering without external font deps.
var font5x7 = map[rune][7]uint8{
	' ': {0, 0, 0, 0, 0, 0, 0},
	'!': {4, 4, 4, 4, 4, 0, 4},
	'-': {0, 0, 0, 31, 0, 0, 0},
	'.': {0, 0, 0, 0, 0, 0, 4},
	',': {0, 0, 0, 0, 0, 4, 8},
	':': {0, 4, 0, 0, 0, 4, 0},
	'/': {1, 2, 2, 4, 8, 8, 16},
	'(': {2, 4, 8, 8, 8, 4, 2},
	')': {8, 4, 2, 2, 2, 4, 8},
	'[': {14, 8, 8, 8, 8, 8, 14},
	']': {14, 2, 2, 2, 2, 2, 14},
	'>': {16, 8, 4, 2, 4, 8, 16},
	'=': {0, 0, 31, 0, 31, 0, 0},
	'0': {14, 17, 19, 21, 25, 17, 14},
	'1': {4, 12, 4, 4, 4, 4, 14},
	'2': {14, 17, 1, 2, 4, 8, 31},
	'3': {30, 1, 1, 14, 1, 1, 30},
	'4': {2, 6, 10, 18, 31, 2, 2},
	'5': {31, 16, 30, 1, 1, 17, 14},
	'6': {14, 16, 30, 17, 17, 17, 14},
	'7': {31, 1, 2, 4, 8, 8, 8},
	'8': {14, 17, 17, 14, 17, 17, 14},
	'9': {14, 17, 17, 15, 1, 1, 14},
	'A': {14, 17, 17, 31, 17, 17, 17},
	'B': {30, 17, 17, 30, 17, 17, 30},
	'C': {14, 17, 16, 16, 16, 17, 14},
	'D': {30, 17, 17, 17, 17, 17, 30},
	'E': {31, 16, 16, 30, 16, 16, 31},
	'F': {31, 16, 16, 30, 16, 16, 16},
	'G': {14, 17, 16, 23, 17, 17, 14},
	'H': {17, 17, 17, 31, 17, 17, 17},
	'I': {14, 4, 4, 4, 4, 4, 14},
	'J': {7, 2, 2, 2, 18, 18, 12},
	'K': {17, 18, 20, 24, 20, 18, 17},
	'L': {16, 16, 16, 16, 16, 16, 31},
	'M': {17, 27, 21, 21, 17, 17, 17},
	'N': {17, 25, 21, 19, 17, 17, 17},
	'O': {14, 17, 17, 17, 17, 17, 14},
	'P': {30, 17, 17, 30, 16, 16, 16},
	'Q': {14, 17, 17, 17, 21, 18, 13},
	'R': {30, 17, 17, 30, 20, 18, 17},
	'S': {14, 17, 16, 14, 1, 17, 14},
	'T': {31, 4, 4, 4, 4, 4, 4},
	'U': {17, 17, 17, 17, 17, 17, 14},
	'V': {17, 17, 17, 17, 17, 10, 4},
	'W': {17, 17, 17, 21, 21, 27, 17},
	'X': {17, 17, 10, 4, 10, 17, 17},
	'Y': {17, 17, 10, 4, 4, 4, 4},
	'Z': {31, 1, 2, 4, 8, 16, 31},
}

func foldASCII(s string) string {
	r := strings.NewReplacer(
		"ä", "ae", "ö", "oe", "ü", "ue", "ß", "ss",
		"Ä", "AE", "Ö", "OE", "Ü", "UE",
		"–", "-", "—", "-", "·", "-", "„", "\"", "“", "\"",
	)
	return strings.ToUpper(r.Replace(s))
}

func drawRect(fb []byte, x, y, w, h int, argb uint32) {
	const fbW, fbH = 720, 576
	for py := y; py < y+h; py++ {
		if py < 0 || py >= fbH {
			continue
		}
		for px := x; px < x+w; px++ {
			if px < 0 || px >= fbW {
				continue
			}
			off := (py*fbW + px) * 4
			binary.LittleEndian.PutUint32(fb[off:off+4], argb)
		}
	}
}

func drawText(fb []byte, x, y, scale int, text string, argb uint32) {
	cx := x
	for _, ch := range foldASCII(text) {
		if cx+6*scale >= 700 {
			break
		}
		glyph, ok := font5x7[ch]
		if !ok {
			glyph = font5x7[' ']
		}
		for row := 0; row < 7; row++ {
			bits := glyph[row]
			for col := 0; col < 5; col++ {
				if (bits>>(4-col))&1 != 0 {
					drawRect(fb, cx+col*scale, y+row*scale, scale, scale, argb)
				}
			}
		}
		cx += 6 * scale
	}
}

func renderScreenToEHD(s Screen) {
	const (
		fbW        = 720
		fbH        = 576
		colBg      = 0xFF0D1B26
		colSurface = 0xFF182C3A
		colLime    = 0xFFC0EE69
		colText    = 0xFFF3F8FC
		colDark    = 0xFF0C1820
		colWarn    = 0xFFFFD21F
		colSoft    = 0xFFA9BCCB
	)
	fb := make([]byte, fbW*fbH*4)
	drawRect(fb, 0, 0, fbW, fbH, colBg)
	drawRect(fb, 20, 18, fbW-40, 46, colSurface)
	drawRect(fb, 20, 62, fbW-40, 3, colLime)
	drawText(fb, 34, 32, 2, s.Title, colText)
	y := 76
	if s.Subtitle != "" {
		drawText(fb, 34, y, 2, s.Subtitle, colSoft)
		y += 24
	}
	if s.Warning != "" {
		drawText(fb, 34, y, 2, "! "+s.Warning, colWarn)
		y += 24
	}
	for _, ln := range s.Lines {
		if y > 340 {
			break
		}
		drawText(fb, 34, y, 2, ln, colText)
		y += 20
	}
	y += 10
	for i, opt := range s.Options {
		if y > 500 {
			break
		}
		if i == s.Selected {
			drawRect(fb, 24, y-4, fbW-48, 28, colLime)
			drawText(fb, 34, y+2, 2, fmt.Sprintf("> [%d] %s", i+1, opt), colDark)
		} else {
			drawRect(fb, 24, y-4, fbW-48, 28, colSurface)
			drawText(fb, 34, y+2, 2, fmt.Sprintf("  [%d] %s", i+1, opt), colText)
		}
		y += 34
	}
	drawRect(fb, 20, 526, fbW-40, 32, colSurface)
	footer := s.Footer
	if footer == "" {
		footer = "HOCH/RUNTER + OK (FERNBEDIENUNG/TASTATUR) | ZURUECK = ABBRUCH"
	}
	drawText(fb, 30, 535, 1, footer, colSoft)

	cmd := exec.Command("/usr/bin/ehd-osd-blit")
	cmd.Stdin = bytes.NewReader(fb)
	_ = cmd.Run()
}

// SPDX-License-Identifier: GPL-2.0-only
// ReelBox Avantgarde II – Einfache, atomare 378->VDR-Datenuebernahme (avg-migrate-std).
//
// Erstuebernahme (einmalig, wenn /aufnahme/vdr fehlt/leer ist):
//   Sender, Gruppen, Favoriten, Einstellungen, Timer, Serienregeln, Vormerkungen,
//   EPG und Aufnahmen vollstaendig in Staging-Verzeichnissen neben dem Ziel anlegen,
//   pruefen und in einem Schritt umbenennen. Jeder Lesefehler bricht klar ab.
// Folgestarts:
//   Timer, Sender und Einstellungen werden nie wieder abgeglichen. Nur neue 378-Aufnahmen
//   werden ergaenzt, unter 378 geloeschte R2-konform ausgeblendet, und bei unter 378
//   geaenderten Timern wird eine Meldung fuer das TV-OSD geschrieben.
package main

import (
	"bytes"
	"crypto/sha256"
	"encoding/binary"
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"math"
	"net/netip"
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"strconv"
	"strings"
	"time"
	_ "time/tzdata"
	"unicode"
	"unicode/utf8"

	"vdrinstall.local/migrate/cable"
)

var (
	berlinLoc = func() *time.Location {
		loc, err := time.LoadLocation("Europe/Berlin")
		if err != nil {
			panic("Europe/Berlin tzdata fehlt: " + err.Error())
		}
		return loc
	}()
	dvbIDPattern = regexp.MustCompile(`^C-[0-9]+-[0-9]+-[0-9]+$`)
)

func init() { time.Local = berlinLoc }

type scanState struct {
	Version int
	Order   []string
	Report  []byte
	Digest  string
}

func (d scanState) hash() string {
	d.Digest = ""
	b, _ := json.Marshal(d)
	return fmt.Sprintf("%x", sha256.Sum256(b))
}

type placeState struct {
	Order []string `json:"order"`
}

type preferences struct {
	Version   int      `json:"version"`
	Favorites []string `json:"favorites"`
	Last      *string  `json:"last"`
	Language  string   `json:"language"`
	Volume    int      `json:"volume"`
	Subtitles bool     `json:"subtitles"`
}

type tvGroup struct {
	Name string
	IDs  []string
}

type tvGroups struct {
	Names  map[string]string `json:",omitempty"`
	Groups []tvGroup
	Hidden []string
}

type recorderPrefs struct{ Before, After, Minutes int }
type viewerPrefs struct{ Captions, Inactive, Volume int }
type toneChoice struct{ Type int }
type ipv4Profile struct{ Address, Gateway, DNS string }

type switchEntry struct {
	Service, Title string
	Start, End     int64
}

type booking struct {
	TimerPriority, TimerLifetime    int
	TVMarks, TVName, TVFolder       string
	TrashState, SearchID            string
	ID, Channel, Station, Title     string
	Subtitle, Description           string
	DurationMS, Start, End          int64
	From, Until                     int64
	State                           string
}

type recordEntry struct {
	booking
}

type tvMark struct {
	Offset int64
	MS     uint32
}

type searchRule struct {
	ID, Query, Channel                       string
	Paused, Exact, SkipRepeats               bool
	Days, Before, After, Scope, Weekdays     int
	FromMinute, UntilMinute                  int
	First, Last                              int64
}

type channelRow struct {
	ID, Line string
	Radio    bool
}

type SyncState struct {
	Version           int               `json:"version"`
	BaseConfigDone    bool              `json:"base_config_done"`
	SeenRecordings    map[string]string `json:"seen_recordings"`
	TimersFingerprint string            `json:"timers_fingerprint"`
}

type MigrationReport struct {
	Version        int      `json:"version"`
	Modus          string   `json:"modus"`
	Lauf           int      `json:"lauf"`
	ZeitpunktUTC   string   `json:"zeitpunkt_utc"`
	Zeitzone       string   `json:"zeitzone"`
	KanalQuelle    string   `json:"kanal_quelle"`
	Sender         int      `json:"sender"`
	Timer          int      `json:"timer"`
	TimerGeaendert bool     `json:"timer_378_geaendert"`
	Serienregeln   int      `json:"serienregeln"`
	Aufnahmen      int      `json:"aufnahmen"`
	AufnahmenNeu   int      `json:"aufnahmen_neu"`
	AufnahmenAusg  int      `json:"aufnahmen_ausgeblendet"`
	IPv4Statisch   bool     `json:"ipv4_statisch"`
	Fehler         []string `json:"fehler"`
}

const staticSetupDefaults = `DefaultLifetime = 99
DefaultPriority = 50
EPGPauseAfterScan = 1
EPGScanTimeout = 5
FontFix = DejaVu Sans Mono:Bold
FontFixSize = 16
FontOsd = Lato:Regular
FontOsdSize = 20
FontSml = Lato:Regular
FontSmlSize = 16
MinEventTimeout = 6
MultiSpeedMode = 1
OSDHeight = 576
OSDHeightP = 1.000000
OSDLanguage = de_DE
OSDLeft = 0
OSDLeftP = 0.000000
OSDSkin = avg
OSDTheme = reelbox
OSDTop = 0
OSDTopP = 0.000000
OSDWidth = 720
OSDWidthP = 1.000000
PrimaryDVB = 1
ProgressDisplayTime = 5
SVDRPHostName = reelbox
SetSystemTime = 1
ShowInfoOnChSwitch = 1
ShowReplayMode = 1
TimeSource = C
UpdateChannels = 3
avgsetup.SetupCompleted = 1
epgsearch.AddSubtitleToTimerMode = 2
epgsearch.AllowedErrors = 2
epgsearch.CheckConflictsAfterTimerProg = 1
epgsearch.CheckConflictsIntervall = 30
epgsearch.CheckConflictsMinDuration = 0
epgsearch.CheckConflictsOnRecording = 1
epgsearch.CheckConflictsWithinLimit = 60
epgsearch.CheckTimerConflicts = 1
epgsearch.CheckTimerConflictsDays = 14
epgsearch.DefLifetime = 99
epgsearch.DefPriority = 50
epgsearch.HideMenu = 0
epgsearch.MainMenuEntry = Suchtimer
epgsearch.NoAnnounceWhileReplay = 1
epgsearch.NoConflMsgWhileReplay = 1
epgsearch.ReplaceOrgSchedule = 0
epgsearch.SVDRPPort = 26419
epgsearch.UpdateIntervall = 30
epgsearch.UseSearchTimers = 1
femon.AnalStream = 1
femon.CalcInterval = 20
femon.DisplayMode = 1
femon.Downscale = 0
femon.GreenLimit = 66
femon.HideMenu = 0
femon.Position = 0
femon.RedLimit = 33
femon.Skin = 0
femon.Theme = 0
femon.UpdateInterval = 5
femon.UseSvdrp = 0
osdteletext.HideMainMenu = 0
osdteletext.OSDbackTrans = 220
osdteletext.OSDframePix = 0
osdteletext.OSDheightPct = 100
osdteletext.OSDleftPct = 0
osdteletext.OSDtopPct = 0
osdteletext.OSDwidthPct = 100
osdteletext.autoUpdatePage = 1
osdteletext.colorMode4bpp = 0
osdteletext.lineMode24 = 0
osdteletext.showClock = 1
osdteletext.txtFontName = DejaVu Sans Mono:Bold
reelbox.AudioOverHD = 1
reelbox.AudioOverHDMI = 1
reelbox.HDDM = 1
reelbox.HDDisplayType = 1
reelbox.HDResolution = 1
reelbox.HDintProg = 0
reelbox.HDnorm = 0
reelbox.TRCLosd = 1
reelbox.UseHdExt = 1
streamdev-server.AllowSuspend = 0
streamdev-server.HTTPPriority = -10
streamdev-server.HTTPServerPort = 3000
streamdev-server.IGMPPriority = -10
streamdev-server.MaxClients = 6
streamdev-server.StartHTTPServer = 1
streamdev-server.StartSuspended = 0
streamdev-server.VTPPriority = -10
tvguide.noEpgChannelsMode = 1
tvguide.radioChannelsMode = 1
tvguide.replaceOriginalSchedule = 1
tvguide.showMainMenuEntry = 0
`

func newSyncState() SyncState {
	return SyncState{Version: 3, SeenRecordings: map[string]string{}}
}

func failAt(step string) {
	if want := os.Getenv("AVG_MIGRATE_FAIL_AT"); want != "" && want == step {
		fmt.Fprintf(os.Stderr, "migrate-std: simulierter Abbruch bei %s\n", step)
		os.Exit(99)
	}
}

func syncDir(dir string) error {
	d, err := os.Open(dir)
	if err != nil {
		return err
	}
	sErr := d.Sync()
	cErr := d.Close()
	if sErr != nil {
		return sErr
	}
	return cErr
}

func writeAtomic(path string, data []byte, mode os.FileMode) error {
	dir := filepath.Dir(path)
	if err := os.MkdirAll(dir, 0755); err != nil {
		return err
	}
	tmp, err := os.CreateTemp(dir, ".mig-*.tmp")
	if err != nil {
		return err
	}
	tmpName := tmp.Name()
	cleanup := true
	defer func() {
		if cleanup {
			_ = os.Remove(tmpName)
		}
	}()
	if _, err = tmp.Write(data); err != nil {
		_ = tmp.Close()
		return err
	}
	if err = tmp.Chmod(mode); err != nil {
		_ = tmp.Close()
		return err
	}
	if err = tmp.Sync(); err != nil {
		_ = tmp.Close()
		return err
	}
	if err = tmp.Close(); err != nil {
		return err
	}
	if err = os.Rename(tmpName, path); err != nil {
		return err
	}
	cleanup = false
	return syncDir(dir)
}

func fileExists(p string) bool {
	_, err := os.Lstat(p)
	return err == nil
}

// readJSONFileStrict trennt "nicht vorhanden" (false, nil) strikt von jedem
// E/A-, Typ-, Groessen- oder JSON-Fehler (true, err).
func readJSONFileStrict(path string, maxBytes int64, dst any) (bool, error) {
	fi, err := os.Lstat(path)
	if err != nil {
		if os.IsNotExist(err) {
			return false, nil
		}
		return true, fmt.Errorf("stat %s: %w", path, err)
	}
	if !fi.Mode().IsRegular() {
		return true, fmt.Errorf("%s ist keine regulaere Datei", path)
	}
	f, err := os.Open(path)
	if err != nil {
		return true, fmt.Errorf("oeffnen %s: %w", path, err)
	}
	defer f.Close()
	data, err := io.ReadAll(io.LimitReader(f, maxBytes+1))
	if err != nil {
		return true, fmt.Errorf("lesen %s: %w", path, err)
	}
	if int64(len(data)) > maxBytes {
		return true, fmt.Errorf("%s ueberschreitet Groessenlimit (%d B)", path, maxBytes)
	}
	if len(bytes.TrimSpace(data)) == 0 {
		return true, fmt.Errorf("%s ist leer", path)
	}
	dec := json.NewDecoder(bytes.NewReader(data))
	if err := dec.Decode(dst); err != nil {
		return true, fmt.Errorf("beschaedigtes JSON in %s: %w", path, err)
	}
	var extra any
	if err := dec.Decode(&extra); err != io.EOF {
		return true, fmt.Errorf("unerwartete Nachlaufdaten in %s", path)
	}
	return true, nil
}

func readSyncStateStrict(path string) (SyncState, []byte, string, error) {
	fi, err := os.Lstat(path)
	if err != nil {
		if os.IsNotExist(err) {
			return SyncState{}, nil, "missing", nil
		}
		return SyncState{}, nil, "corrupt", err
	}
	if !fi.Mode().IsRegular() {
		return SyncState{}, nil, "corrupt", fmt.Errorf("%s ist keine regulaere Datei", path)
	}
	f, err := os.Open(path)
	if err != nil {
		return SyncState{}, nil, "corrupt", err
	}
	defer f.Close()
	raw, err := io.ReadAll(io.LimitReader(f, (8<<20)+1))
	if err != nil || len(raw) > 8<<20 || len(bytes.TrimSpace(raw)) == 0 {
		return SyncState{}, nil, "corrupt", fmt.Errorf("Abgleichsdatei unlesbar/leer (%v)", err)
	}
	var st SyncState
	dec := json.NewDecoder(bytes.NewReader(raw))
	dec.DisallowUnknownFields()
	if err := dec.Decode(&st); err != nil {
		return SyncState{}, nil, "corrupt", fmt.Errorf("ungueltiges JSON: %w", err)
	}
	var extra any
	if err := dec.Decode(&extra); err != io.EOF {
		return SyncState{}, nil, "corrupt", fmt.Errorf("Nachlaufdaten in Abgleichsdatei")
	}
	if st.Version < 3 || !st.BaseConfigDone {
		return SyncState{}, nil, "corrupt", fmt.Errorf("ungueltige Struktur (v=%d done=%t)", st.Version, st.BaseConfigDone)
	}
	if st.SeenRecordings == nil {
		st.SeenRecordings = map[string]string{}
	}
	return st, raw, "ok", nil
}

func loadOrRecoverSyncState(cfgDst string) (SyncState, bool, error) {
	statePath := filepath.Join(cfgDst, "migration-378.state.json")
	bakPath := filepath.Join(cfgDst, "migration-378.state.json.bak")
	st, _, status, err := readSyncStateStrict(statePath)
	if status == "ok" {
		return st, false, nil
	}
	bakSt, bakRaw, bakStatus, bakErr := readSyncStateStrict(bakPath)
	if bakStatus == "ok" {
		if werr := writeAtomic(statePath, bakRaw, 0644); werr != nil {
			return SyncState{}, false, fmt.Errorf("Wiederherstellung aus .bak: %w", werr)
		}
		return bakSt, true, nil
	}
	return SyncState{}, false, fmt.Errorf("Abgleichsdatei fehlt/beschaedigt (%s: %v), .bak (%s: %v)", status, err, bakStatus, bakErr)
}

func saveSyncStateWithBackup(cfgDst string, st SyncState) error {
	statePath := filepath.Join(cfgDst, "migration-378.state.json")
	bakPath := filepath.Join(cfgDst, "migration-378.state.json.bak")
	newBytes, err := json.MarshalIndent(st, "", "  ")
	if err != nil {
		return err
	}
	newBytes = append(newBytes, '\n')
	if _, prevRaw, prevStatus, _ := readSyncStateStrict(statePath); prevStatus == "ok" {
		if err := writeAtomic(bakPath, prevRaw, 0644); err != nil {
			return fmt.Errorf("state.json.bak: %w", err)
		}
		return writeAtomic(statePath, newBytes, 0644)
	}
	if err := writeAtomic(statePath, newBytes, 0644); err != nil {
		return fmt.Errorf("state.json: %w", err)
	}
	failAt("after_state_json")
	if err := writeAtomic(bakPath, newBytes, 0644); err != nil {
		return fmt.Errorf("state.json.bak: %w", err)
	}
	failAt("after_state_bak")
	return nil
}

func dirIsEmptyOrMissing(dir string) (missing, empty bool, err error) {
	fi, e := os.Lstat(dir)
	if e != nil {
		if os.IsNotExist(e) {
			return true, true, nil
		}
		return false, false, e
	}
	if !fi.IsDir() {
		return false, false, fmt.Errorf("%s ist kein Verzeichnis", dir)
	}
	entries, e := os.ReadDir(dir)
	if e != nil {
		return false, false, e
	}
	return false, len(entries) == 0, nil
}

func cleanupStaleStagingDirs(parent, prefix string) error {
	entries, err := os.ReadDir(parent)
	if err != nil {
		if os.IsNotExist(err) {
			return nil
		}
		return err
	}
	for _, e := range entries {
		if e.IsDir() && strings.HasPrefix(e.Name(), prefix) {
			if err := os.RemoveAll(filepath.Join(parent, e.Name())); err != nil {
				return err
			}
		}
	}
	return nil
}

func parseVDRChannelLines(raw string) []channelRow {
	var rows []channelRow
	seen := map[string]bool{}
	for _, line := range strings.Split(raw, "\n") {
		line = strings.TrimSpace(line)
		if line == "" || strings.HasPrefix(line, ":") {
			continue
		}
		f := strings.Split(line, ":")
		if len(f) != 13 || f[3] != "C" {
			continue
		}
		id := "C-" + f[10] + "-" + f[11] + "-" + f[9]
		if !dvbIDPattern.MatchString(id) || seen[id] {
			continue
		}
		seen[id] = true
		rows = append(rows, channelRow{ID: id, Line: line, Radio: f[5] == "0" || f[5] == ""})
	}
	return rows
}

func renameChannelLine(line, newName string) string {
	clean := strings.TrimSpace(strings.NewReplacer(":", " ", ";", " ", "\n", " ", "\r", " ").Replace(newName))
	if clean == "" || !utf8.ValidString(clean) {
		return line
	}
	f := strings.Split(line, ":")
	if len(f) != 13 {
		return line
	}
	if _, prov, ok := strings.Cut(f[0], ";"); ok {
		f[0] = clean + ";" + prov
	} else {
		f[0] = clean
	}
	return strings.Join(f, ":")
}

func loadBaseChannelsStrict(planDir, defaultConf string) ([]channelRow, string, error) {
	if planDir != "" {
		var sc scanState
		hasScan, err := readJSONFileStrict(filepath.Join(planDir, "sender.json"), 4<<20, &sc)
		if err != nil {
			return nil, "", err
		}
		if hasScan {
			if sc.Version < 2 || len(sc.Report) == 0 || (sc.Digest != "" && sc.hash() != sc.Digest) {
				return nil, "", fmt.Errorf("sender.json unvollstaendig oder Pruefsumme ungueltig")
			}
			prof, perr := cable.Parse(sc.Report, sc.Order)
			if perr != nil || len(prof.Stations) == 0 {
				return nil, "", fmt.Errorf("sender.json nicht auswertbar: %v", perr)
			}
			var rows []channelRow
			seen := map[string]bool{}
			for _, st := range prof.Stations {
				if st.Line != "" && !seen[st.ID] {
					seen[st.ID] = true
					rows = append(rows, channelRow{ID: st.ID, Line: st.Line, Radio: st.Group == "Radio"})
				}
			}
			if len(rows) > 0 {
				return rows, "sender.json", nil
			}
		}
		scanPath := filepath.Join(planDir, "start.scan")
		if raw, err := os.ReadFile(scanPath); err == nil {
			if rows := parseVDRChannelLines(string(raw)); len(rows) > 0 {
				return rows, "start.scan", nil
			}
		} else if !os.IsNotExist(err) {
			return nil, "", fmt.Errorf("lesen %s: %w", scanPath, err)
		}
	}
	if defaultConf != "" {
		if raw, err := os.ReadFile(defaultConf); err == nil {
			if rows := parseVDRChannelLines(string(raw)); len(rows) > 0 {
				return rows, "default", nil
			}
		} else if !os.IsNotExist(err) {
			return nil, "", fmt.Errorf("lesen %s: %w", defaultConf, err)
		}
	}
	return nil, "none", nil
}

func buildChannelsConfStrict(rows []channelRow, planDir string) (string, map[string]int, int, error) {
	byID := make(map[string]channelRow, len(rows))
	order := make([]string, 0, len(rows))
	for _, r := range rows {
		byID[r.ID] = r
		order = append(order, r.ID)
	}
	var pl placeState
	var prof preferences
	var groups tvGroups
	hasProf, hasGroups := false, false
	if planDir != "" {
		hasPl, err := readJSONFileStrict(filepath.Join(planDir, "plaetze.json"), 512<<10, &pl)
		if err != nil {
			return "", nil, 0, err
		}
		if hasPl && len(pl.Order) > 0 {
			var reordered []string
			used := map[string]bool{}
			for _, id := range pl.Order {
				if _, ok := byID[id]; ok && !used[id] {
					reordered = append(reordered, id)
					used[id] = true
				}
			}
			for _, id := range order {
				if !used[id] {
					reordered = append(reordered, id)
				}
			}
			order = reordered
		}
		if hasProf, err = readJSONFileStrict(filepath.Join(planDir, "profil.json"), 512<<10, &prof); err != nil {
			return "", nil, 0, err
		}
		if hasGroups, err = readJSONFileStrict(filepath.Join(planDir, "sendergruppen.json"), 512<<10, &groups); err != nil {
			return "", nil, 0, err
		}
	}
	hidden := map[string]bool{}
	if hasGroups {
		for _, id := range groups.Hidden {
			hidden[id] = true
		}
		for id, label := range groups.Names {
			if r, ok := byID[id]; ok {
				r.Line = renameChannelLine(r.Line, label)
				byID[id] = r
			}
		}
	}
	var out strings.Builder
	numByID := map[string]int{}
	placed := map[string]bool{}
	chNum := 0
	emitGroup := func(title string, ids []string) {
		var valid []channelRow
		for _, id := range ids {
			if !placed[id] {
				if r, ok := byID[id]; ok {
					valid = append(valid, r)
					placed[id] = true
				}
			}
		}
		if len(valid) == 0 {
			return
		}
		if clean := strings.TrimSpace(strings.NewReplacer(":", " ", "\n", " ", "\r", " ").Replace(title)); clean != "" {
			fmt.Fprintf(&out, ":%s\n", clean)
		}
		for _, r := range valid {
			chNum++
			numByID[r.ID] = chNum
			fmt.Fprintf(&out, "%s\n", r.Line)
		}
	}
	if hasProf && len(prof.Favorites) > 0 {
		var favs []string
		for _, id := range prof.Favorites {
			if !hidden[id] {
				favs = append(favs, id)
			}
		}
		emitGroup("Favoriten", favs)
	}
	if hasGroups {
		for _, g := range groups.Groups {
			var members []string
			for _, id := range g.IDs {
				if !hidden[id] {
					members = append(members, id)
				}
			}
			emitGroup(g.Name, members)
		}
	}
	var restTV, restRadio, hiddenList []string
	for _, id := range order {
		if placed[id] {
			continue
		}
		if hidden[id] {
			hiddenList = append(hiddenList, id)
		} else if byID[id].Radio {
			restRadio = append(restRadio, id)
		} else {
			restTV = append(restTV, id)
		}
	}
	if chNum > 0 {
		emitGroup("TV", restTV)
	} else {
		emitGroup("", restTV)
	}
	emitGroup("Radio", restRadio)
	emitGroup("Ausgeblendet", hiddenList)
	return out.String(), numByID, chNum, nil
}

func buildSetupConfStrict(planDir string, numByID map[string]int) (string, error) {
	marginStart, marginStop, instantMin := 2, 10, 180
	curVol, curCh, minInact := 200, 1, 0
	audioLang, subtitles, useAC3 := "deu", 0, 0

	if planDir != "" {
		var rec recorderPrefs
		if ok, err := readJSONFileStrict(filepath.Join(planDir, "rekorder.json"), 4<<10, &rec); err != nil {
			return "", err
		} else if ok {
			if rec.Before > 0 && rec.Before <= 60 {
				marginStart = rec.Before
			}
			if rec.After > 0 && rec.After <= 60 {
				marginStop = rec.After
			}
			if rec.Minutes >= 15 && rec.Minutes <= 360 {
				instantMin = rec.Minutes
			}
		}
		var prof preferences
		if ok, err := readJSONFileStrict(filepath.Join(planDir, "profil.json"), 512<<10, &prof); err != nil {
			return "", err
		} else if ok {
			if prof.Volume >= 0 && prof.Volume <= 100 {
				curVol = (prof.Volume * 255) / 100
			}
			if len(prof.Language) == 3 {
				audioLang = prof.Language
			}
			if prof.Subtitles {
				subtitles = 1
			}
			if prof.Last != nil {
				if n, found := numByID[*prof.Last]; found && n > 0 {
					curCh = n
				}
			}
		}
		var view viewerPrefs
		if ok, err := readJSONFileStrict(filepath.Join(planDir, "bedienung.json"), 4<<10, &view); err != nil {
			return "", err
		} else if ok {
			if view.Captions == 1 {
				subtitles = 1
			}
			if view.Volume > 0 && view.Volume <= 10 && prof.Version == 0 {
				curVol = (view.Volume * 255) / 10
			}
			inactMap := []int{0, 30, 60, 120, 180, 240}
			if view.Inactive >= 0 && view.Inactive < len(inactMap) {
				minInact = inactMap[view.Inactive]
			}
		}
		var tones map[string]toneChoice
		if ok, err := readJSONFileStrict(filepath.Join(planDir, "tonwahl.json"), 256<<10, &tones); err != nil {
			return "", err
		} else if ok {
			for _, tc := range tones {
				if tc.Type == 106 {
					useAC3 = 1
					break
				}
			}
		}
	}

	lines := strings.Split(strings.TrimSpace(staticSetupDefaults), "\n")
	lines = append(lines,
		fmt.Sprintf("AudioLanguages = %s", audioLang),
		fmt.Sprintf("CurrentChannel = %d", curCh),
		fmt.Sprintf("CurrentVolume = %d", curVol),
		fmt.Sprintf("DisplaySubtitles = %d", subtitles),
		fmt.Sprintf("InstantRecordTime = %d", instantMin),
		fmt.Sprintf("MarginStart = %d", marginStart),
		fmt.Sprintf("MarginStop = %d", marginStop),
		fmt.Sprintf("MinUserInactivity = %d", minInact),
		fmt.Sprintf("SubtitleLanguages = %s", audioLang),
		fmt.Sprintf("UseDolbyDigital = %d", useAC3),
		fmt.Sprintf("epgsearch.DefMarginStart = %d", marginStart),
		fmt.Sprintf("epgsearch.DefMarginStop = %d", marginStop),
		fmt.Sprintf("reelbox.Ac3 = %d", useAC3),
	)
	sort.Strings(lines)
	return strings.Join(lines, "\n") + "\n", nil
}

// Einmalige Timer-/Suchtimer-/Vormerkungs-Uebernahme (nur Erststart in Staging!).
func writeInitialTimers(catalogue []recordEntry, stageCfg string) (int, error) {
	var out strings.Builder
	seen := map[string]bool{}
	for _, e := range catalogue {
		if e.State != "scheduled" || e.From <= 0 || e.Until <= e.From || !dvbIDPattern.MatchString(e.Channel) {
			continue
		}
		prio, life := 50, 99
		if e.TimerPriority > 0 && e.TimerPriority <= 100 && e.TimerLifetime > 0 && e.TimerLifetime <= 100 {
			prio, life = e.TimerPriority-1, e.TimerLifetime-1
		}
		tFrom := time.Unix(e.From, 0).In(berlinLoc)
		tUntil := time.Unix(e.Until, 0).In(berlinLoc)
		name := e.Title
		if e.TVName != "" {
			name = e.TVName
		}
		if e.TVFolder != "" {
			name = e.TVFolder + "~" + name
		}
		line := fmt.Sprintf("1:%s:%s:%s:%s:%d:%d:%s:",
			e.Channel, tFrom.Format("2006-01-02"), tFrom.Format("1504"), tUntil.Format("1504"),
			prio, life, strings.ReplaceAll(name, ":", "|"))
		if !seen[line] {
			out.WriteString(line + "\n")
			seen[line] = true
		}
	}
	return len(seen), writeAtomic(filepath.Join(stageCfg, "timers.conf"), []byte(out.String()), 0644)
}

func writeInitialSwitchTimers(switches []switchEntry, stageCfg string) error {
	var lines []string
	seen := map[string]bool{}
	for _, e := range switches {
		if !dvbIDPattern.MatchString(e.Service) || e.Start <= 0 {
			continue
		}
		line := fmt.Sprintf("%s:0:%d:1:0:0", e.Service, e.Start)
		if !seen[line] {
			lines = append(lines, line)
			seen[line] = true
		}
	}
	if len(lines) == 0 {
		return nil
	}
	return writeAtomic(filepath.Join(stageCfg, "plugins", "epgsearch", "epgsearchswitchtimers.conf"), []byte(strings.Join(lines, "\n")+"\n"), 0644)
}

func mapWeekdaysToEpgsearch(mask378 int) (int, int) {
	mask378 &= 0x7f
	if mask378 == 0 || mask378 == 0x7f {
		return 0, 0
	}
	epgMask := 0
	for b := 0; b < 7; b++ {
		if mask378&(1<<b) != 0 {
			epgMask |= 1 << ((b + 1) % 7)
		}
	}
	if epgMask&(epgMask-1) == 0 {
		for i := 0; i < 7; i++ {
			if epgMask == (1 << i) {
				return 1, i
			}
		}
	}
	return 1, -epgMask
}

func writeInitialSearchTimers(rules []searchRule, catalogue []recordEntry, stageCfg string) (int, error) {
	epgDir := filepath.Join(stageCfg, "plugins", "epgsearch")
	if err := os.MkdirAll(epgDir, 0755); err != nil {
		return 0, err
	}
	searchIDMap := map[string]int{}
	var lines []string
	for _, r := range rules {
		q := strings.TrimSpace(r.Query)
		if q == "" {
			continue
		}
		id := len(lines) + 1
		mode := 0
		if r.Exact {
			mode = 3
		}
		useTime, startStr, stopStr := 0, "", ""
		if r.FromMinute >= 0 && r.FromMinute < 1440 && r.UntilMinute >= 0 && r.UntilMinute < 1440 && r.FromMinute != r.UntilMinute {
			useTime = 1
			startStr = fmt.Sprintf("%02d%02d", r.FromMinute/60, r.FromMinute%60)
			stopStr = fmt.Sprintf("%02d%02d", r.UntilMinute/60, r.UntilMinute%60)
		} else if r.First > 0 && r.Last > r.First {
			useTime = 1
			startStr = time.Unix(r.First, 0).In(berlinLoc).Format("1504")
			stopStr = time.Unix(r.Last, 0).In(berlinLoc).Format("1504")
		}
		useCh, chRange := 0, "0"
		if dvbIDPattern.MatchString(r.Channel) {
			useCh, chRange = 1, r.Channel
		}
		useSub, useDesc, useTimer, avoidRep := 0, 0, 1, 0
		if r.Scope >= 1 {
			useSub = 1
		}
		if r.Scope >= 2 {
			useDesc = 1
		}
		if r.Paused {
			useTimer = 0
		}
		if r.SkipRepeats {
			avoidRep = 1
		}
		wmask := r.Weekdays
		if wmask == 0 {
			wmask = r.Days
		}
		useDow, dow := mapWeekdaysToEpgsearch(wmask)
		beforeM, afterM := r.Before, r.After
		if beforeM == 0 && afterM == 0 {
			beforeM, afterM = 2, 10
		}
		encQ := strings.ReplaceAll(strings.ReplaceAll(q, "|", "!^pipe^!"), ":", "|")
		// Exakte 39-Felder-Zeile fuer epgsearch.conf
		lines = append(lines, fmt.Sprintf("%d:%s:%d:%s:%s:%d:%s:0:%d:1:%d:%d:0:::%d:%d:%d:0::50:99:%d:%d:0:0:0::%d:0:1:1:0:0:0:0:0:0:0",
			id, encQ, useTime, startStr, stopStr, useCh, chRange, mode, useSub, useDesc,
			useTimer, useDow, dow, beforeM, afterM, avoidRep))
		rKey := r.ID
		if rKey == "" {
			rKey = q + "|" + r.Channel
		}
		searchIDMap[rKey] = id
	}
	if len(lines) > 0 {
		if err := writeAtomic(filepath.Join(epgDir, "epgsearch.conf"), []byte(strings.Join(lines, "\n")+"\n"), 0644); err != nil {
			return 0, err
		}
	}
	failAt("after_searchtimers")

	var doneBuf strings.Builder
	for _, e := range catalogue {
		if e.Subtitle == "" || !dvbIDPattern.MatchString(e.Channel) || (e.State != "saved" && e.State != "partial" && e.State != "scheduled") {
			continue
		}
		sid := -1
		if mapped, ok := searchIDMap[e.SearchID]; ok {
			sid = mapped
		}
		dur := int(e.End - e.Start)
		if dur <= 0 {
			dur = int(e.DurationMS / 1000)
		}
		if dur <= 0 {
			dur = 1800
		}
		fmt.Fprintf(&doneBuf, "R %d %d %d\nC %s\nT %s\nS %s\n", e.Start, dur, sid, e.Channel,
			strings.ReplaceAll(e.Title, "\n", " "), strings.ReplaceAll(e.Subtitle, "\n", " "))
		if e.Description != "" {
			fmt.Fprintf(&doneBuf, "D %s\n", strings.ReplaceAll(e.Description, "\n", "|"))
		}
		doneBuf.WriteString("r\n")
	}
	if doneBuf.Len() > 0 {
		if err := writeAtomic(filepath.Join(epgDir, "epgsearchdone.data"), []byte(doneBuf.String()), 0644); err != nil {
			return 0, err
		}
	}
	return len(lines), nil
}

func computeTimersFingerprint(catalogue []recordEntry, rules []searchRule, switches []switchEntry) string {
	var parts []string
	for _, e := range catalogue {
		if e.State == "scheduled" && e.From > 0 && e.Until > e.From {
			parts = append(parts, fmt.Sprintf("T|%s|%s|%d|%d|%s|%s|%s|%d|%d",
				e.ID, e.Channel, e.From, e.Until, e.Title, e.TVName, e.TVFolder, e.TimerPriority, e.TimerLifetime))
		}
	}
	for _, r := range rules {
		parts = append(parts, fmt.Sprintf("S|%s|%t|%s|%s|%t|%t|%d|%d|%d|%d|%d|%d|%d|%d",
			r.ID, r.Paused, r.Query, r.Channel, r.Exact, r.SkipRepeats,
			r.Days, r.Weekdays, r.First, r.Last, r.FromMinute, r.UntilMinute, r.Before, r.After))
	}
	for _, sw := range switches {
		parts = append(parts, fmt.Sprintf("W|%s|%d|%d|%s", sw.Service, sw.Start, sw.End, sw.Title))
	}
	sort.Strings(parts)
	return fmt.Sprintf("%x", sha256.Sum256([]byte(strings.Join(parts, "\n"))))
}

// decodeISO885915Byte / ensureUTF8Lines entspricht vdrsystem/migrate/main.go:
// konvertiert uebernommene 378-Dateien (fernsehprogramm.vdr, info) von ISO-8859-15/CP1252 nach UTF-8.
func decodeISO885915Byte(b byte) rune {
	switch b {
	case 0x80:
		return '€'
	case 0x82:
		return '‚'
	case 0x84:
		return '„'
	case 0x85:
		return '…'
	case 0x8B:
		return '‹'
	case 0x91:
		return '‘'
	case 0x92:
		return '’'
	case 0x93:
		return '“'
	case 0x94:
		return '”'
	case 0x95:
		return '•'
	case 0x96:
		return '–'
	case 0x97:
		return '—'
	case 0x9B:
		return '›'
	case 0xA4:
		return '€'
	case 0xA6:
		return 'Š'
	case 0xA8:
		return 'š'
	case 0xB4:
		return 'Ž'
	case 0xB8:
		return 'ž'
	case 0xBC:
		return 'Œ'
	case 0xBD:
		return 'œ'
	case 0xBE:
		return 'Ÿ'
	default:
		return rune(b)
	}
}

func ensureUTF8Lines(raw []byte) []byte {
	if utf8.Valid(raw) {
		return raw
	}
	var out bytes.Buffer
	out.Grow(len(raw) + len(raw)/16)
	start := 0
	for start < len(raw) {
		nl := bytes.IndexByte(raw[start:], '\n')
		var line []byte
		if nl < 0 {
			line = raw[start:]
			start = len(raw)
		} else {
			line = raw[start : start+nl+1]
			start += nl + 1
		}
		if utf8.Valid(line) {
			out.Write(line)
			continue
		}
		for _, b := range line {
			if b < 0x80 {
				out.WriteByte(b)
			} else {
				out.WriteRune(decodeISO885915Byte(b))
			}
		}
	}
	return out.Bytes()
}

func migrateEPGStrict(planDir, stageCfg string) error {
	if planDir == "" {
		return nil
	}
	p := filepath.Join(planDir, "fernsehprogramm.vdr")
	raw, err := os.ReadFile(p)
	if err != nil {
		if os.IsNotExist(err) {
			return nil
		}
		return fmt.Errorf("lesen %s: %w", p, err)
	}
	if len(raw) <= 80 || !bytes.HasPrefix(raw, []byte("AVG-DVB-C-EPG-1\n")) {
		return fmt.Errorf("beschaedigter Kopf in %s", p)
	}
	payload := raw[80:]
	sum := sha256.Sum256(payload)
	if !bytes.Equal(raw[48:80], sum[:]) {
		return fmt.Errorf("Pruefsummenfehler in %s", p)
	}
	return writeAtomic(filepath.Join(stageCfg, "epg.data"), ensureUTF8Lines(payload), 0644)
}

func migrateIPv4Strict(planDir, outFile string) (bool, error) {
	if planDir == "" || outFile == "" {
		return false, nil
	}
	var p ipv4Profile
	ok, err := readJSONFileStrict(filepath.Join(planDir, "ipv4.json"), 16<<10, &p)
	if err != nil || !ok || p.Address == "" {
		return false, err
	}
	pfx, err := netip.ParsePrefix(p.Address)
	if err != nil || !pfx.Addr().Is4() || !pfx.Addr().IsPrivate() || pfx.Bits() < 8 || pfx.Bits() > 30 {
		return false, fmt.Errorf("ungueltige IPv4-Adresse in ipv4.json: %q", p.Address)
	}
	gw, dns := "-", "-"
	if p.Gateway != "" {
		a, err := netip.ParseAddr(p.Gateway)
		if err != nil || !a.Is4() || !a.IsPrivate() || !pfx.Contains(a) {
			return false, fmt.Errorf("ungueltiges Gateway in ipv4.json: %q", p.Gateway)
		}
		gw = a.String()
	}
	if p.DNS != "" {
		a, err := netip.ParseAddr(p.DNS)
		if err != nil || !a.Is4() || !a.IsPrivate() {
			return false, fmt.Errorf("ungueltiger DNS in ipv4.json: %q", p.DNS)
		}
		dns = a.String()
	}
	return true, writeAtomic(outFile, []byte(fmt.Sprintf("%s %d %s %s\n", pfx.Addr().String(), pfx.Bits(), gw, dns)), 0644)
}

func sanitizeVDRPath(s string) string {
	s = strings.TrimSpace(s)
	var b strings.Builder
	for _, r := range s {
		if r == '/' || r == '\\' || r == ':' || r == '~' || r == ' ' || unicode.IsControl(r) {
			b.WriteByte('_')
		} else {
			b.WriteRune(r)
		}
	}
	out := strings.Trim(b.String(), "._")
	if out == "" {
		return "Aufnahme"
	}
	if len(out) > 120 {
		return out[:120]
	}
	return out
}

func offsetToFrame(indexData []byte, targetOffset int64) int {
	if targetOffset <= 0 || len(indexData) < 8 {
		return 0
	}
	best := 0
	for i := 0; i < len(indexData)/8; i++ {
		entry := binary.LittleEndian.Uint64(indexData[i*8 : (i+1)*8])
		off := int64(entry & 0xFFFFFFFFFF)
		fileNum := (entry >> 41) & 0x7FFF
		if fileNum == 1 && off <= targetOffset {
			best = i
		} else if fileNum > 1 || off > targetOffset {
			break
		}
	}
	return best
}

func formatMarks(tvMarks string, fps float64) string {
	if strings.TrimSpace(tvMarks) == "" {
		return ""
	}
	if fps <= 0 {
		fps = 25.0
	}
	var out strings.Builder
	for _, tok := range strings.Fields(tvMarks) {
		ms, err := strconv.ParseInt(tok, 10, 64)
		if err != nil || ms < 0 {
			continue
		}
		sec := ms / 1000
		fr := int(math.Round(float64(ms%1000)*fps/1000.0)) + 1
		if fr > int(fps) {
			fr = int(fps)
		} else if fr < 1 {
			fr = 1
		}
		fmt.Fprintf(&out, "%d:%02d:%02d.%02d\n", sec/3600, (sec%3600)/60, sec%60, fr)
	}
	return out.String()
}

func parseInfoFPS(infoText string) float64 {
	for _, line := range strings.Split(infoText, "\n") {
		if strings.HasPrefix(line, "F ") {
			if v, err := strconv.ParseFloat(strings.TrimSpace(line[2:]), 64); err == nil && v > 0 {
				return v
			}
		}
	}
	return 25.0
}

func safeReplaceManagedSymlink(dstLink, wantTarget string, allowedOld []string) error {
	fi, err := os.Lstat(dstLink)
	if err != nil {
		if os.IsNotExist(err) {
			return os.Symlink(wantTarget, dstLink)
		}
		return err
	}
	if fi.Mode()&os.ModeSymlink == 0 {
		return fmt.Errorf("R2: regulaere Datei %s wird nicht ersetzt", dstLink)
	}
	cur, err := os.Readlink(dstLink)
	if err != nil {
		return err
	}
	if cur == wantTarget {
		return nil
	}
	for _, okTarget := range allowedOld {
		if cur == okTarget {
			if err := os.Remove(dstLink); err != nil {
				return err
			}
			return os.Symlink(wantTarget, dstLink)
		}
	}
	return fmt.Errorf("R2: Verweis %s zeigt auf unerwartetes Ziel %q", dstLink, cur)
}

// recManagedBy378 prueft R2-konform, dass alle .ts-Eintraege im Verzeichnis Symlinks
// auf eines der erlaubten 378-Praefixe sind (keine regulaeren VDR-.ts-Dateien!).
func recManagedBy378(dstRec string, allowedPrefixes ...string) bool {
	fi, err := os.Lstat(dstRec)
	if err != nil || !fi.IsDir() || fi.Mode()&os.ModeSymlink != 0 {
		return false
	}
	entries, err := os.ReadDir(dstRec)
	if err != nil {
		return false
	}
	tsCount := 0
	for _, e := range entries {
		if !strings.HasSuffix(e.Name(), ".ts") {
			continue
		}
		p := filepath.Join(dstRec, e.Name())
		efi, err := os.Lstat(p)
		if err != nil || efi.Mode()&os.ModeSymlink == 0 {
			return false
		}
		et, err := os.Readlink(p)
		if err != nil {
			return false
		}
		ok := false
		for _, pref := range allowedPrefixes {
			if pref != "" && strings.HasPrefix(et, pref) {
				ok = true
				break
			}
		}
		if !ok {
			return false
		}
		tsCount++
	}
	return tsCount > 0
}

func hardenExistingRec(dstRec, srcRec, roSrcRec string, tsFiles []string) error {
	for _, rn := range tsFiles {
		want := filepath.Join(roSrcRec, rn)
		if err := safeReplaceManagedSymlink(filepath.Join(dstRec, rn), want, []string{want, filepath.Join(srcRec, rn)}); err != nil {
			return err
		}
	}
	dstIdx := filepath.Join(dstRec, "index")
	if fi, err := os.Lstat(dstIdx); err == nil && fi.Mode()&os.ModeSymlink != 0 {
		if cur, rerr := os.Readlink(dstIdx); rerr == nil &&
			(cur == filepath.Join(srcRec, "index") || cur == filepath.Join(roSrcRec, "index")) {
			if err := os.Remove(dstIdx); err != nil {
				return err
			}
			idxData, rerr := os.ReadFile(filepath.Join(srcRec, "index"))
			if rerr != nil {
				return rerr
			}
			if len(idxData) > 0 {
				return writeAtomic(dstIdx, idxData, 0644)
			}
		}
	}
	return nil
}

type srcRecItem struct {
	key, dirName, srcRec, roSrcRec, avgID string
	meta                                  *recordEntry
	tsFiles                               []string
	hasIndex, isTrash                     bool
	recSuffix, title, folder              string
}

func scan378RecordingsStrict(srcRoot, roVideoPrefix string, byID map[string]*recordEntry) ([]srcRecItem, error) {
	srcVideo := filepath.Join(srcRoot, "video")
	if roVideoPrefix == "" {
		roVideoPrefix = srcVideo
	}
	entries, err := os.ReadDir(srcVideo)
	if err != nil {
		if os.IsNotExist(err) {
			return nil, nil
		}
		return nil, fmt.Errorf("lesen %s: %w", srcVideo, err)
	}
	sort.Slice(entries, func(i, j int) bool { return entries[i].Name() < entries[j].Name() })
	var items []srcRecItem
	for _, dir := range entries {
		if !dir.IsDir() {
			continue
		}
		name := dir.Name()
		fullDir := filepath.Join(srcVideo, name)
		subs, err := os.ReadDir(fullDir)
		if err != nil {
			return nil, fmt.Errorf("lesen %s: %w", fullDir, err)
		}
		sort.Slice(subs, func(i, j int) bool { return subs[i].Name() < subs[j].Name() })
		var meta *recordEntry
		avgID := ""
		if strings.HasPrefix(name, "AVG") {
			avgID = strings.TrimPrefix(name, "AVG")
			meta = byID[avgID]
		}
		for _, sub := range subs {
			if !sub.IsDir() || (!strings.HasSuffix(sub.Name(), ".rec") && !strings.HasSuffix(sub.Name(), ".del")) {
				continue
			}
			srcRec := filepath.Join(fullDir, sub.Name())
			recFiles, err := os.ReadDir(srcRec)
			if err != nil {
				return nil, fmt.Errorf("lesen %s: %w", srcRec, err)
			}
			var tsFiles []string
			hasIndex := false
			for _, rf := range recFiles {
				if !rf.IsDir() && strings.HasSuffix(rf.Name(), ".ts") {
					tsFiles = append(tsFiles, rf.Name())
				} else if !rf.IsDir() && rf.Name() == "index" {
					hasIndex = true
				}
			}
			if len(tsFiles) == 0 {
				continue
			}
			sort.Strings(tsFiles)
			isTrash := strings.HasSuffix(sub.Name(), ".del")
			recSuffix, title, folder := sub.Name(), name, ""
			if meta != nil {
				if meta.TVName != "" {
					title = meta.TVName
				} else if meta.Title != "" {
					title = meta.Title
				}
				folder = meta.TVFolder
				if meta.TrashState != "" {
					isTrash = true
					if strings.HasSuffix(recSuffix, ".rec") {
						recSuffix = strings.TrimSuffix(recSuffix, ".rec") + ".del"
					}
				}
			}
			subBase := strings.TrimSuffix(strings.TrimSuffix(sub.Name(), ".rec"), ".del")
			items = append(items, srcRecItem{
				key: name + "/" + subBase, dirName: name, srcRec: srcRec,
				roSrcRec: filepath.Join(roVideoPrefix, name, sub.Name()), avgID: avgID,
				meta: meta, tsFiles: tsFiles, hasIndex: hasIndex, isTrash: isTrash,
				recSuffix: recSuffix, title: title, folder: folder,
			})
		}
	}
	return items, nil
}

func findFreeRecRel(item srcRecItem, title string, checkRoots ...string) (string, bool, error) {
	baseTitle := sanitizeVDRPath(title)
	suffix := item.avgID
	if len(suffix) > 8 {
		suffix = suffix[:8]
	}
	if suffix == "" {
		suffix = sanitizeVDRPath(item.dirName)
	}
	sep := string(filepath.Separator)
	for attempt := 0; attempt < 10000; attempt++ {
		t := baseTitle
		if attempt == 1 {
			t = baseTitle + "_" + suffix
		} else if attempt > 1 {
			t = fmt.Sprintf("%s_%s_%d", baseTitle, suffix, attempt)
		}
		rel := filepath.Join(t, item.recSuffix)
		if item.folder != "" {
			rel = filepath.Join(sanitizeVDRPath(item.folder), rel)
		}
		free, sameSrc := true, false
		for _, root := range checkRoots {
			if root == "" {
				continue
			}
			cand := filepath.Join(root, rel)
			if _, lerr := os.Lstat(cand); os.IsNotExist(lerr) {
				continue
			} else if lerr == nil && recManagedBy378(cand, item.roSrcRec+sep, item.srcRec+sep) {
				sameSrc = true
				continue
			}
			free = false
			break
		}
		if free {
			return rel, sameSrc, nil
		}
	}
	return "", false, fmt.Errorf("kein freier Zielname fuer %s", item.key)
}

func writeSingleRecordingStrict(item srcRecItem, writeRoot string, checkRoots []string, tvPoints map[string]tvMark) (string, error) {
	var infoText string
	if raw, err := os.ReadFile(filepath.Join(item.srcRec, "info")); err == nil {
		infoText = string(ensureUTF8Lines(raw))
	} else if !os.IsNotExist(err) {
		return "", fmt.Errorf("lesen %s/info: %w", item.srcRec, err)
	}
	title := item.title
	if item.meta == nil && infoText != "" {
		for _, l := range strings.Split(infoText, "\n") {
			if strings.HasPrefix(l, "T ") && strings.TrimSpace(l[2:]) != "" {
				title = strings.TrimSpace(l[2:])
				break
			}
		}
	}
	var indexData []byte
	if item.hasIndex {
		var err error
		if indexData, err = os.ReadFile(filepath.Join(item.srcRec, "index")); err != nil {
			return "", fmt.Errorf("lesen %s/index: %w", item.srcRec, err)
		}
	}
	rel, alreadyThere, err := findFreeRecRel(item, title, checkRoots...)
	if err != nil {
		return "", err
	}
	if alreadyThere && len(checkRoots) > 1 && checkRoots[1] != "" {
		existing := filepath.Join(checkRoots[1], rel)
		if fi, e := os.Stat(existing); e == nil && fi.IsDir() && fileExists(filepath.Join(existing, "info")) {
			return rel, hardenExistingRec(existing, item.srcRec, item.roSrcRec, item.tsFiles)
		}
	}
	dstRec := filepath.Join(writeRoot, rel)
	if err := os.MkdirAll(dstRec, 0755); err != nil {
		return "", err
	}
	for _, rn := range item.tsFiles {
		want := filepath.Join(item.roSrcRec, rn)
		if err := safeReplaceManagedSymlink(filepath.Join(dstRec, rn), want, []string{want, filepath.Join(item.srcRec, rn)}); err != nil {
			return "", err
		}
	}
	if len(indexData) > 0 && !fileExists(filepath.Join(dstRec, "index")) {
		if err := writeAtomic(filepath.Join(dstRec, "index"), indexData, 0644); err != nil {
			return "", err
		}
	}
	var infoBuf strings.Builder
	hasC, hasT, hasS, hasD := false, false, false, false
	for _, l := range strings.Split(infoText, "\n") {
		if l == "" {
			continue
		}
		infoBuf.WriteString(l + "\n")
		hasC = hasC || strings.HasPrefix(l, "C ")
		hasT = hasT || strings.HasPrefix(l, "T ")
		hasS = hasS || strings.HasPrefix(l, "S ")
		hasD = hasD || strings.HasPrefix(l, "D ")
	}
	if item.meta != nil {
		if !hasC && item.meta.Channel != "" {
			fmt.Fprintf(&infoBuf, "C %s %s\n", item.meta.Channel, item.meta.Station)
		}
		if !hasT {
			t := item.meta.Title
			if item.meta.TVName != "" {
				t = item.meta.TVName
			}
			if t != "" {
				fmt.Fprintf(&infoBuf, "T %s\n", strings.ReplaceAll(t, "\n", " "))
			}
		}
		if !hasS && item.meta.Subtitle != "" {
			fmt.Fprintf(&infoBuf, "S %s\n", strings.ReplaceAll(item.meta.Subtitle, "\n", " "))
		}
		if !hasD && item.meta.Description != "" {
			fmt.Fprintf(&infoBuf, "D %s\n", strings.ReplaceAll(item.meta.Description, "\n", "|"))
		}
	} else if !hasT {
		fmt.Fprintf(&infoBuf, "T %s\n", title)
	}
	if !fileExists(filepath.Join(dstRec, "info")) {
		if err := writeAtomic(filepath.Join(dstRec, "info"), []byte(infoBuf.String()), 0644); err != nil {
			return "", err
		}
	}
	fps := parseInfoFPS(infoText)
	if item.avgID != "" {
		if mark, ok := tvPoints[item.avgID]; ok && (mark.Offset > 0 || mark.MS > 0) {
			frame := offsetToFrame(indexData, mark.Offset)
			if frame <= 0 && mark.MS > 0 {
				frame = int(math.Round(float64(mark.MS) * fps / 1000.0))
				if frame < 1 {
					frame = 1
				}
			}
			if frame > 0 && !fileExists(filepath.Join(dstRec, "resume")) {
				if err := writeAtomic(filepath.Join(dstRec, "resume"), []byte(fmt.Sprintf("I %d\n", frame)), 0644); err != nil {
					return "", err
				}
			}
		}
	}
	if item.meta != nil && strings.TrimSpace(item.meta.TVMarks) != "" {
		if m := formatMarks(item.meta.TVMarks, fps); m != "" && !fileExists(filepath.Join(dstRec, "marks")) {
			if err := writeAtomic(filepath.Join(dstRec, "marks"), []byte(m), 0644); err != nil {
				return "", err
			}
		}
	}
	return rel, syncDir(dstRec)
}

func renameRecDirSafe(srcDir, newSuffix string) (string, error) {
	parent := filepath.Dir(srcDir)
	stem := strings.TrimSuffix(strings.TrimSuffix(filepath.Base(srcDir), ".rec"), ".del")
	for attempt := 0; attempt < 1000; attempt++ {
		name := stem + newSuffix
		if attempt > 0 {
			name = fmt.Sprintf("%s_%d%s", stem, attempt, newSuffix)
		}
		dst := filepath.Join(parent, name)
		if _, err := os.Lstat(dst); os.IsNotExist(err) {
			if err := os.Rename(srcDir, dst); err != nil {
				return "", err
			}
			return dst, syncDir(parent)
		}
	}
	return "", fmt.Errorf("kein freier Ausblendename fuer %s", srcDir)
}

func syncFollowUpRecordingsStrict(srcRoot, roVideoPrefix, videoDst string, items []srcRecItem, tvPoints map[string]tvMark, state *SyncState) (total, added, hidden int, changed bool, err error) {
	srcVideo := filepath.Join(srcRoot, "video")
	if roVideoPrefix == "" {
		roVideoPrefix = srcVideo
	}
	sep := string(filepath.Separator)
	present := make(map[string]bool, len(items))
	for _, item := range items {
		present[item.key] = true
		if prevRel, seen := state.SeenRecordings[item.key]; seen {
			if prevRel != "" {
				existing := filepath.Join(videoDst, prevRel)
				if fi, e := os.Stat(existing); e == nil && fi.IsDir() {
					if err = hardenExistingRec(existing, item.srcRec, item.roSrcRec, item.tsFiles); err != nil {
						return
					}
					if item.isTrash && strings.HasSuffix(prevRel, ".rec") && recManagedBy378(existing, item.roSrcRec+sep, item.srcRec+sep) {
						newAbs, rerr := renameRecDirSafe(existing, ".del")
						if rerr != nil {
							err = rerr
							return
						}
						if newRel, rerr := filepath.Rel(videoDst, newAbs); rerr == nil {
							state.SeenRecordings[item.key] = newRel
							changed = true
						}
					}
					total++
				}
			}
			continue
		}
		rel, werr := writeSingleRecordingStrict(item, videoDst, []string{videoDst}, tvPoints)
		if werr != nil {
			err = werr
			return
		}
		state.SeenRecordings[item.key] = rel
		changed = true
		added++
		total++
	}
	keys := make([]string, 0, len(state.SeenRecordings))
	for k := range state.SeenRecordings {
		keys = append(keys, k)
	}
	sort.Strings(keys)
	for _, k := range keys {
		prevRel := state.SeenRecordings[k]
		if prevRel == "" || present[k] {
			continue
		}
		dirName, _, _ := strings.Cut(k, "/")
		existing := filepath.Join(videoDst, prevRel)
		if fi, e := os.Lstat(existing); e == nil && fi.IsDir() &&
			(strings.HasSuffix(prevRel, ".rec") || strings.HasSuffix(prevRel, ".del")) &&
			recManagedBy378(existing, filepath.Join(roVideoPrefix, dirName)+sep, filepath.Join(srcVideo, dirName)+sep) {
			if _, rerr := renameRecDirSafe(existing, ".378-ausgeblendet"); rerr != nil {
				err = rerr
				return
			}
			hidden++
		}
		state.SeenRecordings[k] = ""
		changed = true
	}
	return
}

func copyDefaults(defaultsDir, cfgDst string) error {
	if defaultsDir == "" {
		return nil
	}
	if _, err := os.Stat(defaultsDir); os.IsNotExist(err) {
		return nil
	}
	return filepath.Walk(defaultsDir, func(path string, info os.FileInfo, err error) error {
		if err != nil || info.IsDir() {
			return err
		}
		rel, err := filepath.Rel(defaultsDir, path)
		if err != nil || rel == "channels.conf.default" || rel == "setup.conf.factory" {
			return nil
		}
		dst := filepath.Join(cfgDst, rel)
		if !fileExists(dst) {
			raw, e := os.ReadFile(path)
			if e != nil {
				return e
			}
			return writeAtomic(dst, raw, 0644)
		}
		return nil
	})
}

func loadPlanCollectionsStrict(planDir string) ([]recordEntry, map[string]tvMark, []searchRule, []switchEntry, error) {
	var cat []recordEntry
	tvPos := map[string]tvMark{}
	var rules []searchRule
	var sw []switchEntry
	if planDir == "" {
		return cat, tvPos, rules, sw, nil
	}
	if _, err := readJSONFileStrict(filepath.Join(planDir, "aufnahmen.json"), 16<<20, &cat); err != nil {
		return nil, nil, nil, nil, err
	}
	if _, err := readJSONFileStrict(filepath.Join(planDir, "tvpositionen.json"), 8<<20, &tvPos); err != nil {
		return nil, nil, nil, nil, err
	}
	if _, err := readJSONFileStrict(filepath.Join(planDir, "suchtimer.json"), 1<<20, &rules); err != nil {
		return nil, nil, nil, nil, err
	}
	if _, err := readJSONFileStrict(filepath.Join(planDir, "umschalten.json"), 256<<10, &sw); err != nil {
		return nil, nil, nil, nil, err
	}
	return cat, tvPos, rules, sw, nil
}

func writeReport(cfgDir string, rep MigrationReport) error {
	jb, err := json.MarshalIndent(rep, "", "  ")
	if err != nil {
		return err
	}
	if err := writeAtomic(filepath.Join(cfgDir, "migration-378.report.json"), append(jb, '\n'), 0644); err != nil {
		return err
	}
	failAt("after_report_json")
	txt := fmt.Sprintf("ReelBox AVG II – Datenuebernahme (Lauf #%d, Modus=%s, TZ=%s, %s)\nSender=%d Timer=%d(378_geaendert=%t) Serien=%d Aufnahmen=%d(neu=%d,ausgeb=%d) IPv4=%t Fehler=%d\n",
		rep.Lauf, rep.Modus, rep.Zeitzone, rep.ZeitpunktUTC, rep.Sender, rep.Timer, rep.TimerGeaendert,
		rep.Serienregeln, rep.Aufnahmen, rep.AufnahmenNeu, rep.AufnahmenAusg, rep.IPv4Statisch, len(rep.Fehler))
	if err := writeAtomic(filepath.Join(cfgDir, "migration-378.report.txt"), []byte(txt), 0644); err != nil {
		return err
	}
	failAt("after_report_txt")
	return nil
}

func runRAMFallback(planDir, cfgDst, videoDst, defaultsDir, ipv4Out string) error {
	for _, d := range []string{filepath.Join(cfgDst, "themes"), filepath.Join(cfgDst, "plugins", "epgsearch"), filepath.Join(cfgDst, "plugins", "streamdev-server"), videoDst} {
		if err := os.MkdirAll(d, 0755); err != nil {
			return err
		}
	}
	if err := copyDefaults(defaultsDir, cfgDst); err != nil {
		return err
	}
	_, _ = migrateIPv4Strict(planDir, ipv4Out)
	if !fileExists(filepath.Join(cfgDst, "channels.conf")) {
		rows, _, err := loadBaseChannelsStrict(planDir, filepath.Join(defaultsDir, "channels.conf.default"))
		if err != nil || len(rows) == 0 {
			rows, _, _ = loadBaseChannelsStrict("", filepath.Join(defaultsDir, "channels.conf.default"))
		}
		chConf, _, _, err := buildChannelsConfStrict(rows, planDir)
		if err != nil {
			chConf, _, _, _ = buildChannelsConfStrict(rows, "")
		}
		if err := writeAtomic(filepath.Join(cfgDst, "channels.conf"), []byte(chConf), 0644); err != nil {
			return err
		}
	}
	if !fileExists(filepath.Join(cfgDst, "setup.conf")) {
		setupConf, err := buildSetupConfStrict(planDir, map[string]int{})
		if err != nil {
			setupConf, _ = buildSetupConfStrict("", map[string]int{})
		}
		if err := writeAtomic(filepath.Join(cfgDst, "setup.conf"), []byte(setupConf), 0644); err != nil {
			return err
		}
	}
	fmt.Printf("migrate-std(ram-fallback): Grundeinstellungen bereit\n")
	return nil
}

func runFirstMigration(srcRoot, planDir, roPrefix, cfgDst, videoDst, defaultsDir, ipv4Out, pairID string, now int64) error {
	cfgParent, vidParent := filepath.Dir(cfgDst), filepath.Dir(videoDst)
	if err := os.MkdirAll(cfgParent, 0755); err != nil {
		return err
	}
	if err := os.MkdirAll(vidParent, 0755); err != nil {
		return err
	}
	if err := cleanupStaleStagingDirs(cfgParent, ".vdr.staging."); err != nil {
		return err
	}
	if err := cleanupStaleStagingDirs(vidParent, ".vdr-video.staging."); err != nil {
		return err
	}

	ipOK, err := migrateIPv4Strict(planDir, ipv4Out)
	if err != nil {
		return err
	}
	cat, tvPos, rules, sw, err := loadPlanCollectionsStrict(planDir)
	if err != nil {
		return err
	}
	byID := make(map[string]*recordEntry, len(cat))
	for i := range cat {
		byID[cat[i].ID] = &cat[i]
	}
	rows, chSrc, err := loadBaseChannelsStrict(planDir, filepath.Join(defaultsDir, "channels.conf.default"))
	if err != nil {
		return err
	}
	chConf, numByID, chCnt, err := buildChannelsConfStrict(rows, planDir)
	if err != nil {
		return err
	}
	setupConf, err := buildSetupConfStrict(planDir, numByID)
	if err != nil {
		return err
	}
	items, err := scan378RecordingsStrict(srcRoot, roPrefix, byID)
	if err != nil {
		return err
	}

	stageCfg, err := os.MkdirTemp(cfgParent, ".vdr.staging.")
	if err != nil {
		return err
	}
	stageVideo, err := os.MkdirTemp(vidParent, ".vdr-video.staging.")
	if err != nil {
		_ = os.RemoveAll(stageCfg)
		return err
	}
	commitOK := false
	defer func() {
		if !commitOK {
			_ = os.RemoveAll(stageCfg)
			_ = os.RemoveAll(stageVideo)
		}
	}()
	if err := os.Chmod(stageCfg, 0755); err != nil {
		return err
	}
	if err := os.Chmod(stageVideo, 0755); err != nil {
		return err
	}
	failAt("stage_created")

	for _, d := range []string{filepath.Join(stageCfg, "themes"), filepath.Join(stageCfg, "plugins", "epgsearch"), filepath.Join(stageCfg, "plugins", "streamdev-server")} {
		if err := os.MkdirAll(d, 0755); err != nil {
			return err
		}
	}
	if err := copyDefaults(defaultsDir, stageCfg); err != nil {
		return err
	}
	failAt("after_defaults")
	if err := writeAtomic(filepath.Join(stageCfg, "channels.conf"), []byte(chConf), 0644); err != nil {
		return err
	}
	failAt("after_channels")
	if err := writeAtomic(filepath.Join(stageCfg, "setup.conf"), []byte(setupConf), 0644); err != nil {
		return err
	}
	failAt("after_setup")
	tCnt, err := writeInitialTimers(cat, stageCfg)
	if err != nil {
		return err
	}
	failAt("after_timers")
	if err := writeInitialSwitchTimers(sw, stageCfg); err != nil {
		return err
	}
	failAt("after_switchtimers")
	sCnt, err := writeInitialSearchTimers(rules, cat, stageCfg)
	if err != nil {
		return err
	}
	failAt("after_epgsearchdone")
	if err := migrateEPGStrict(planDir, stageCfg); err != nil {
		return err
	}
	failAt("after_epg")
	if pairID != "" {
		if err := writeAtomic(filepath.Join(stageCfg, ".disk-pair-id"), []byte(pairID+"\n"), 0644); err != nil {
			return err
		}
	}
	failAt("after_pair_id")

	vidMissing, vidEmpty, err := dirIsEmptyOrMissing(videoDst)
	if err != nil {
		return err
	}
	checkRoots := []string{stageVideo}
	existingVid := ""
	if !vidMissing && !vidEmpty {
		existingVid = videoDst
		checkRoots = append(checkRoots, videoDst)
	}
	state := newSyncState()
	for i, item := range items {
		rel, err := writeSingleRecordingStrict(item, stageVideo, checkRoots, tvPos)
		if err != nil {
			return err
		}
		state.SeenRecordings[item.key] = rel
		failAt(fmt.Sprintf("rec_%d", i+1))
	}
	state.BaseConfigDone = true
	state.TimersFingerprint = computeTimersFingerprint(cat, rules, sw)

	rep := MigrationReport{
		Version: 3, Modus: "first", Lauf: 1, ZeitpunktUTC: time.Unix(now, 0).UTC().Format(time.RFC3339),
		Zeitzone: berlinLoc.String(), KanalQuelle: chSrc, Sender: chCnt, Timer: tCnt, Serienregeln: sCnt,
		Aufnahmen: len(items), AufnahmenNeu: len(items), IPv4Statisch: ipOK, Fehler: []string{},
	}
	if err := writeReport(stageCfg, rep); err != nil {
		return err
	}
	if err := saveSyncStateWithBackup(stageCfg, state); err != nil {
		return err
	}

	// Vollstaendigkeitspruefung vor dem Umbenennen
	for _, fn := range []string{"migration-378.state.json", "migration-378.state.json.bak"} {
		if _, _, st, err := readSyncStateStrict(filepath.Join(stageCfg, fn)); st != "ok" {
			return fmt.Errorf("Pruefung %s: %v", fn, err)
		}
	}
	for _, fn := range []string{"channels.conf", "setup.conf", "timers.conf", "migration-378.report.json"} {
		if fi, err := os.Lstat(filepath.Join(stageCfg, fn)); err != nil || !fi.Mode().IsRegular() {
			return fmt.Errorf("Pruefung Pflichtdatei %s fehlgeschlagen", fn)
		}
	}
	if pairID != "" {
		if raw, err := os.ReadFile(filepath.Join(stageCfg, ".disk-pair-id")); err != nil || strings.TrimSpace(string(raw)) != pairID {
			return fmt.Errorf("Pruefung .disk-pair-id fehlgeschlagen")
		}
	}
	for k, rel := range state.SeenRecordings {
		p1 := filepath.Join(stageVideo, rel)
		p2 := filepath.Join(existingVid, rel)
		if !(fileExists(filepath.Join(p1, "info")) || (existingVid != "" && fileExists(filepath.Join(p2, "info")))) {
			return fmt.Errorf("Pruefung Aufnahme %s (%s) fehlgeschlagen", k, rel)
		}
	}
	if err := syncDir(stageCfg); err != nil {
		return err
	}
	if err := syncDir(stageVideo); err != nil {
		return err
	}
	failAt("after_verify")

	// Atomares Umbenennen: Video, dann Config (letzter Schritt macht Erstuebernahme sichtbar)
	if vidMissing || vidEmpty {
		if !vidMissing {
			if err := os.Remove(videoDst); err != nil {
				return err
			}
		}
		if err := os.Rename(stageVideo, videoDst); err != nil {
			return err
		}
		if err := syncDir(vidParent); err != nil {
			return err
		}
	} else {
		for _, rel := range state.SeenRecordings {
			src := filepath.Join(stageVideo, rel)
			if !fileExists(src) {
				continue
			}
			dst := filepath.Join(videoDst, rel)
			if err := os.MkdirAll(filepath.Dir(dst), 0755); err != nil {
				return err
			}
			if !fileExists(dst) {
				if err := os.Rename(src, dst); err != nil {
					return err
				}
				if err := syncDir(filepath.Dir(dst)); err != nil {
					return err
				}
			}
		}
		if err := os.RemoveAll(stageVideo); err != nil {
			return err
		}
	}
	failAt("after_video_rename")

	if cfgMissing, cfgEmpty, err := dirIsEmptyOrMissing(cfgDst); err != nil {
		return err
	} else if !cfgMissing && cfgEmpty {
		if err := os.Remove(cfgDst); err != nil {
			return err
		}
	}
	if err := os.Rename(stageCfg, cfgDst); err != nil {
		return err
	}
	if err := syncDir(cfgParent); err != nil {
		return err
	}
	commitOK = true
	fmt.Printf("migrate-std: modus=first tz=%s quelle=%s sender=%d timer=%d aufnahmen=%d serien=%d ipv4=%t fehler=0\n",
		rep.Zeitzone, chSrc, chCnt, tCnt, len(items), sCnt, ipOK)
	return nil
}

func runFollowUpSync(srcRoot, planDir, roPrefix, cfgDst, videoDst, ipv4Out, noticeOut string, now int64) (int, error) {
	state, recovered, stateErr := loadOrRecoverSyncState(cfgDst)
	if stateErr != nil {
		return 2, fmt.Errorf("R1: %w – nichts auf Partition 2 geaendert", stateErr)
	}
	if recovered {
		fmt.Fprintf(os.Stderr, "migrate-std: HINWEIS migration-378.state.json aus .bak wiederhergestellt\n")
	}
	ipOK, err := migrateIPv4Strict(planDir, ipv4Out)
	if err != nil {
		return 1, err
	}
	cat, tvPos, rules, sw, err := loadPlanCollectionsStrict(planDir)
	if err != nil {
		return 1, err
	}
	byID := make(map[string]*recordEntry, len(cat))
	for i := range cat {
		byID[cat[i].ID] = &cat[i]
	}
	items, err := scan378RecordingsStrict(srcRoot, roPrefix, byID)
	if err != nil {
		return 1, err
	}
	if err := os.MkdirAll(videoDst, 0755); err != nil {
		return 1, err
	}
	total, added, hidden, recChanged, err := syncFollowUpRecordingsStrict(srcRoot, roPrefix, videoDst, items, tvPos, &state)
	if err != nil {
		return 1, err
	}
	curFP := computeTimersFingerprint(cat, rules, sw)
	timersChanged := state.TimersFingerprint != "" && curFP != state.TimersFingerprint
	if timersChanged {
		state.TimersFingerprint = curFP
		if noticeOut != "" {
			if err := writeAtomic(noticeOut, []byte("Hinweis: Unter 378 wurden Timer geaendert - bitte Timerliste in VDR pruefen\n"), 0644); err != nil {
				return 1, err
			}
		}
	}
	if recChanged || timersChanged || recovered {
		if err := saveSyncStateWithBackup(cfgDst, state); err != nil {
			return 1, err
		}
		runNum := 2
		var prev MigrationReport
		if ok, err := readJSONFileStrict(filepath.Join(cfgDst, "migration-378.report.json"), 1<<20, &prev); err == nil && ok && prev.Lauf >= 1 {
			runNum = prev.Lauf + 1
		}
		rep := MigrationReport{
			Version: 3, Modus: "recordings-only", Lauf: runNum, ZeitpunktUTC: time.Unix(now, 0).UTC().Format(time.RFC3339),
			Zeitzone: berlinLoc.String(), TimerGeaendert: timersChanged, Aufnahmen: total, AufnahmenNeu: added,
			AufnahmenAusg: hidden, IPv4Statisch: ipOK, Fehler: []string{},
		}
		if err := writeReport(cfgDst, rep); err != nil {
			return 1, err
		}
	}
	fmt.Printf("migrate-std: modus=recordings-only tz=%s aufnahmen=%d(neu=%d,ausgeb=%d) timer_378_geaendert=%t ipv4=%t fehler=0\n",
		berlinLoc.String(), total, added, hidden, timersChanged, ipOK)
	return 0, nil
}

func main() {
	srcRoot := flag.String("src", "/aufnahme", "378-Archivwurzel (nur lesend)")
	roVideoPrefix := flag.String("ro-video-prefix", "", "Schreibgeschuetztes Bind-Mount-Praefix fuer .ts-Symlinks")
	cfgDst := flag.String("cfg", "/aufnahme/vdr", "Dauerhafte VDR-Konfiguration")
	videoDst := flag.String("video", "/aufnahme/vdr-video", "Dauerhaftes VDR-Videoverzeichnis")
	defaultsDir := flag.String("defaults", "/etc/vdr", "Vorgabedateien")
	ipv4Out := flag.String("ipv4-out", "/run/ipv4.profile", "Laufzeitdatei fuer statisches IPv4-Profil")
	pairID := flag.String("pair-id", "", "Paarungskennung fuer .disk-pair-id bei Erstuebernahme")
	noticeOut := flag.String("notice-out", "", "Ausgabedatei fuer TV-Hinweis bei unter 378 geaenderten Timern")
	ramFallback := flag.Bool("ram-fallback", false, "Nur begrenzte Grundeinstellungen fuer RAM-Notbetrieb")
	nowFlag := flag.Int64("now", 0, "Optionaler Unix-Zeitstempel fuer Tests")
	flag.Parse()

	now := *nowFlag
	if now <= 0 {
		now = time.Now().Unix()
	}
	planDir := ""
	planPath := filepath.Join(*srcRoot, "plan")
	if st, err := os.Stat(planPath); err == nil {
		if !st.IsDir() && !*ramFallback {
			fmt.Fprintf(os.Stderr, "migrate-std: FEHLER: %s ist kein Verzeichnis\n", planPath)
			os.Exit(1)
		}
		if st.IsDir() {
			planDir = planPath
		}
	} else if !os.IsNotExist(err) && !*ramFallback {
		fmt.Fprintf(os.Stderr, "migrate-std: FEHLER: %s nicht lesbar: %v\n", planPath, err)
		os.Exit(1)
	}

	if *ramFallback {
		if err := runRAMFallback(planDir, *cfgDst, *videoDst, *defaultsDir, *ipv4Out); err != nil {
			fmt.Fprintf(os.Stderr, "migrate-std(ram-fallback): FEHLER: %v\n", err)
			os.Exit(1)
		}
		return
	}

	roPrefix := *roVideoPrefix
	if roPrefix == "" {
		if fi, err := os.Stat("/run/archiv-378-ro/video"); err == nil && fi.IsDir() {
			roPrefix = "/run/archiv-378-ro/video"
		} else {
			roPrefix = filepath.Join(*srcRoot, "video")
		}
	}

	cfgMissing, cfgEmpty, err := dirIsEmptyOrMissing(*cfgDst)
	if err != nil {
		fmt.Fprintf(os.Stderr, "migrate-std: FEHLER: %v\n", err)
		os.Exit(1)
	}
	if cfgMissing || cfgEmpty {
		if err := runFirstMigration(*srcRoot, planDir, roPrefix, *cfgDst, *videoDst, *defaultsDir, *ipv4Out, *pairID, now); err != nil {
			fmt.Fprintf(os.Stderr, "migrate-std: FEHLER Erstuebernahme: %v\n", err)
			os.Exit(1)
		}
		return
	}
	if rc, err := runFollowUpSync(*srcRoot, planDir, roPrefix, *cfgDst, *videoDst, *ipv4Out, *noticeOut, now); err != nil {
		fmt.Fprintf(os.Stderr, "migrate-std: FEHLER: %v\n", err)
		os.Exit(rc)
	}
}

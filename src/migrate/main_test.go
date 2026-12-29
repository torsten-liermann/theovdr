package main

import (
	"crypto/sha256"
	"encoding/binary"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func hashTree(t *testing.T, root string) map[string]string {
	t.Helper()
	out := map[string]string{}
	err := filepath.Walk(root, func(p string, info os.FileInfo, err error) error {
		if err != nil {
			return err
		}
		rel, _ := filepath.Rel(root, p)
		if info.IsDir() {
			out["D:"+rel] = fmt.Sprintf("%o", info.Mode().Perm())
			return nil
		}
		raw, e := os.ReadFile(p)
		if e != nil {
			return e
		}
		out["F:"+rel] = fmt.Sprintf("%x", sha256.Sum256(raw))
		return nil
	})
	if err != nil {
		t.Fatalf("hashTree %s: %v", root, err)
	}
	return out
}

func makeIndexBytes(frames int) []byte {
	buf := make([]byte, frames*8)
	for i := 0; i < frames; i++ {
		off := uint64(i * 188 * 10)
		entry := off | (uint64(1) << 41)
		binary.LittleEndian.PutUint64(buf[i*8:(i+1)*8], entry)
	}
	return buf
}

func TestFirstMigrationLarge378DatasetAtomicAndImmutable(t *testing.T) {
	tmp := t.TempDir()
	src := filepath.Join(tmp, "aufnahme")
	plan := filepath.Join(src, "plan")
	video := filepath.Join(src, "video")
	cfgDst := filepath.Join(tmp, "vdr")
	vidDst := filepath.Join(tmp, "vdr-video")
	defDir := filepath.Join(tmp, "defaults")
	for _, d := range []string{plan, video, defDir} {
		if err := os.MkdirAll(d, 0755); err != nil {
			t.Fatal(err)
		}
	}

	var scanLines []string
	var chIDs []string
	for i := 1; i <= 320; i++ {
		sid := 10000 + i
		tid := 1000 + (i / 20)
		freq := 330000 + (i/20)*8000
		id := fmt.Sprintf("C-1-%d-%d", tid, sid)
		chIDs = append(chIDs, id)
		if i <= 280 {
			scanLines = append(scanLines, fmt.Sprintf("TV Sender %03d;Kabel:%d:C0M256:C:6900:%d=27:%d=deu@3:0:0:%d:1:%d:0",
				i, freq, 1000+i, 2000+i, sid, tid))
		} else {
			scanLines = append(scanLines, fmt.Sprintf("Radio %03d;Kabel:%d:C0M256:C:6900:0:%d=deu@3:0:0:%d:1:%d:0",
				i, freq, 2000+i, sid, tid))
		}
	}
	_ = os.WriteFile(filepath.Join(plan, "start.scan"), []byte(strings.Join(scanLines, "\n")+"\n"), 0644)

	prof := preferences{
		Version: 2, Favorites: chIDs[:20], Last: &chIDs[4],
		Language: "deu", Volume: 75, Subtitles: true,
	}
	b, _ := json.Marshal(prof)
	_ = os.WriteFile(filepath.Join(plan, "profil.json"), b, 0644)

	groups := tvGroups{
		Names: map[string]string{
			chIDs[0]: "Erstes Programm", chIDs[1]: "Zweites Programm",
			chIDs[2]: "Drittes Programm", chIDs[3]: "Kultur HD", chIDs[4]: "Info HD",
		},
		Groups: []tvGroup{
			{Name: "Nachrichten", IDs: chIDs[20:35]},
			{Name: "Sport", IDs: chIDs[35:50]},
			{Name: "Film", IDs: chIDs[50:65]},
			{Name: "Kinder", IDs: chIDs[65:75]},
		},
		Hidden: chIDs[260:270],
	}
	b, _ = json.Marshal(groups)
	_ = os.WriteFile(filepath.Join(plan, "sendergruppen.json"), b, 0644)

	_ = os.WriteFile(filepath.Join(plan, "rekorder.json"), []byte(`{"Before":4,"After":12,"Minutes":120}`), 0644)
	_ = os.WriteFile(filepath.Join(plan, "bedienung.json"), []byte(`{"Inactive":3,"Captions":1,"Volume":7}`), 0644)
	_ = os.WriteFile(filepath.Join(plan, "tonwahl.json"), []byte(`{"C-1-1000-10001":{"PID":6120,"Type":106,"Lang":"deu"}}`), 0644)
	_ = os.WriteFile(filepath.Join(plan, "ipv4.json"), []byte(`{"Address":"192.168.1.76/24","Gateway":"192.168.1.1","DNS":"192.168.1.1"}`), 0644)

	now := int64(1800000000)
	var cat []recordEntry
	tvPos := map[string]tvMark{}
	for i := 0; i < 45; i++ {
		start := now + int64(3600*(i+1))
		cat = append(cat, recordEntry{
			booking: booking{
				ID: fmt.Sprintf("tim%04d", i), Channel: chIDs[i%50],
				Station: fmt.Sprintf("TV Sender %03d", (i%50)+1), Title: fmt.Sprintf("Geplante Sendung %02d", i+1),
				TVFolder: "Serien", Start: start, End: start + 3600, From: start - 120, Until: start + 4200,
				TimerPriority: 61, TimerLifetime: 100, State: "scheduled",
			},
		})
	}
	for i := 0; i < 65; i++ {
		id := fmt.Sprintf("rec%04d", i)
		recDir := filepath.Join(video, "AVG"+id, fmt.Sprintf("2026-12-%02d.20.15.%d-0.rec", 1+(i%25), (i%9)+1))
		if err := os.MkdirAll(recDir, 0755); err != nil {
			t.Fatal(err)
		}
		_ = os.WriteFile(filepath.Join(recDir, "00001.ts"), make([]byte, 188*200), 0644)
		_ = os.WriteFile(filepath.Join(recDir, "index"), makeIndexBytes(200), 0644)
		_ = os.WriteFile(filepath.Join(recDir, "info"), []byte(fmt.Sprintf("C %s Sender\nF 25\n", chIDs[i%40])), 0644)
		trash, state := "", "saved"
		if i >= 55 {
			trash, state = "saved", "cancelled"
		}
		marks := ""
		if i < 15 {
			marks = "30000 90000 180000"
		}
		if i < 20 {
			tvPos[id] = tvMark{Offset: 188 * 10 * 42, MS: 42000}
		}
		cat = append(cat, recordEntry{
			booking: booking{
				ID: id, Channel: chIDs[i%40], Station: fmt.Sprintf("TV Sender %03d", (i%40)+1),
				Title: fmt.Sprintf("Aufnahme Titel %02d", i+1), Subtitle: fmt.Sprintf("Folge %02d", i+1),
				Description: "Beschreibung", TVFolder: fmt.Sprintf("Ordner%d", i%3), TVMarks: marks,
				TrashState: trash, SearchID: "sr01", Start: now - 86400 - int64(i*3600),
				End: now - 82800 - int64(i*3600), From: now - 86520 - int64(i*3600),
				Until: now - 82200 - int64(i*3600), State: state,
			},
		})
	}
	b, _ = json.Marshal(cat)
	_ = os.WriteFile(filepath.Join(plan, "aufnahmen.json"), b, 0644)
	b, _ = json.Marshal(tvPos)
	_ = os.WriteFile(filepath.Join(plan, "tvpositionen.json"), b, 0644)

	rules := []searchRule{
		{ID: "sr01", Query: "Tatort", Channel: chIDs[0], SkipRepeats: true, Before: 5, After: 15},
		{ID: "sr02", Query: "Tagesschau", Channel: chIDs[1], Exact: true, Days: 62, First: now + 7200, Last: now + 8100},
		{ID: "sr03", Query: "Dokumentation", Paused: true},
	}
	b, _ = json.Marshal(rules)
	_ = os.WriteFile(filepath.Join(plan, "suchtimer.json"), b, 0644)

	sw := []switchEntry{
		{Service: chIDs[0], Title: "Nachrichten", Start: now + 600, End: now + 1800},
		{Service: chIDs[2], Title: "Konzert", Start: now + 3600, End: now + 7200},
	}
	b, _ = json.Marshal(sw)
	_ = os.WriteFile(filepath.Join(plan, "umschalten.json"), b, 0644)

	epgPayload := []byte("C C-1-1000-10001 TV Sender 001\nE 1 1800001000 1800 4E 0\nT Sendung\ne\nc\n")
	epgHdr := make([]byte, 80)
	copy(epgHdr, []byte("AVG-DVB-C-EPG-1\n"))
	sum := sha256.Sum256(epgPayload)
	copy(epgHdr[48:80], sum[:])
	_ = os.WriteFile(filepath.Join(plan, "fernsehprogramm.vdr"), append(epgHdr, epgPayload...), 0644)

	beforeHashes := hashTree(t, src)
	roPrefix := "/run/archiv-378-ro/video"
	ipv4Out := filepath.Join(tmp, "ipv4.profile")
	if err := runFirstMigration(src, plan, roPrefix, cfgDst, vidDst, defDir, ipv4Out, "11111111-2222-3333-4444-555555555555", now); err != nil {
		t.Fatalf("runFirstMigration failed: %v", err)
	}
	setupRaw, err := os.ReadFile(filepath.Join(cfgDst, "setup.conf"))
	if err != nil || !strings.Contains(string(setupRaw), "MinEventTimeout = 6\n") {
		t.Fatalf("setup.conf missing MinEventTimeout = 6: err=%v", err)
	}

	// Verify index is a REGULAR file and 00001.ts points to roPrefix
	sampleRec := filepath.Join(vidDst, "Ordner0", "Aufnahme_Titel_01", "2026-12-01.20.15.1-0.rec")
	if fi, err := os.Lstat(filepath.Join(sampleRec, "index")); err != nil || fi.Mode()&os.ModeSymlink != 0 || !fi.Mode().IsRegular() {
		t.Fatalf("index must be regular, got err=%v mode=%v", err, fi)
	}
	if target, err := os.Readlink(filepath.Join(sampleRec, "00001.ts")); err != nil || !strings.HasPrefix(target, roPrefix+"/") {
		t.Fatalf("00001.ts must point to %s, got %q (err=%v)", roPrefix, target, err)
	}

	// Native VDR recording survives follow-up sync
	nativeRec := filepath.Join(vidDst, "Neue_VDR_Aufnahme", "2026-12-27.01.00.1-0.rec")
	_ = os.MkdirAll(nativeRec, 0755)
	_ = os.WriteFile(filepath.Join(nativeRec, "00001.ts"), []byte("NATIVE-VDR-DATA"), 0644)

	if rc, err := runFollowUpSync(src, plan, roPrefix, cfgDst, vidDst, ipv4Out, "", now+3600); err != nil || rc != 0 {
		t.Fatalf("runFollowUpSync failed: rc=%d err=%v", rc, err)
	}
	if raw, err := os.ReadFile(filepath.Join(nativeRec, "00001.ts")); err != nil || string(raw) != "NATIVE-VDR-DATA" {
		t.Fatalf("native VDR recording harmed on follow-up sync")
	}

	// 378 source 100% immutable
	afterHashes := hashTree(t, src)
	if len(beforeHashes) != len(afterHashes) {
		t.Fatalf("378 count changed: %d vs %d", len(beforeHashes), len(afterHashes))
	}
	for k, v := range beforeHashes {
		if afterHashes[k] != v {
			t.Fatalf("378 modified at %s", k)
		}
	}
}

func TestTimezoneEuropeBerlinWallClockTimes(t *testing.T) {
	t.Setenv("TZ", "CET-1CEST,M3.5.0/2,M10.5.0/3")
	t.Setenv("ZONEINFO", filepath.Join(t.TempDir(), "missing-zoneinfo"))

	tmp := t.TempDir()
	cfg := filepath.Join(tmp, "cfg")
	_ = os.MkdirAll(cfg, 0755)

	var cat []recordEntry
	_ = json.Unmarshal([]byte(`[
		{"ID":"w","Channel":"C-1-1079-11110","Title":"Winter","From":1798312500,"Until":1798315200,"State":"scheduled"},
		{"ID":"s","Channel":"C-1-1079-11110","Title":"Sommer","From":1782497700,"Until":1782500400,"State":"scheduled"},
		{"ID":"sp","Channel":"C-1-1079-11110","Title":"Fruehling","From":1774744200,"Until":1774747800,"State":"scheduled"},
		{"ID":"fa","Channel":"C-1-1079-11110","Title":"Herbst","From":1792884600,"Until":1792895400,"State":"scheduled"},
		{"ID":"past","Channel":"C-1-1079-11110","Title":"Vergangen","From":1704222900,"Until":1704225600,"State":"scheduled"}
	]`), &cat)

	after, err := writeInitialTimers(cat, cfg)
	if err != nil || after != 5 {
		t.Fatalf("timers failed: after=%d err=%v", after, err)
	}
	raw, _ := os.ReadFile(filepath.Join(cfg, "timers.conf"))
	got := string(raw)
	for _, want := range []string{
		"1:C-1-1079-11110:2026-12-26:2015:2100:50:99:Winter:",
		"1:C-1-1079-11110:2026-06-26:2015:2100:50:99:Sommer:",
		"1:C-1-1079-11110:2026-03-29:0130:0330:50:99:Fruehling:",
		"1:C-1-1079-11110:2026-10-25:0130:0330:50:99:Herbst:",
		"1:C-1-1079-11110:2024-01-02:2015:2100:50:99:Vergangen:",
	} {
		if !strings.Contains(got, want) {
			t.Fatalf("missing %q in timers.conf:\n%s", want, got)
		}
	}

	var rules []searchRule
	_ = json.Unmarshal([]byte(`[
		{"ID":"r1","Query":"Tatort:A|B","Channel":"C-1-1079-11110","SkipRepeats":true,"Before":4,"After":12,"Scope":2,"Weekdays":31,"FromMinute":1185,"UntilMinute":1380},
		{"ID":"r2","Query":"Kalender","Channel":"C-1-1051-10301","Exact":true,"Days":1,"First":1798312500,"Last":1798315200}
	]`), &rules)
	sA, err := writeInitialSearchTimers(rules, cat, cfg)
	if err != nil || sA != 2 {
		t.Fatalf("searchtimers failed: sA=%d err=%v", sA, err)
	}
	epgRaw, _ := os.ReadFile(filepath.Join(cfg, "plugins", "epgsearch", "epgsearch.conf"))
	if !strings.Contains(string(epgRaw), ":1:2015:2100:1:C-1-1051-10301:") {
		t.Fatalf("calendar search timer missing Europe/Berlin 2015:2100:\n%s", string(epgRaw))
	}
}

func TestReturnTo378RecordingsAndTimerNotice(t *testing.T) {
	tmp := t.TempDir()
	src := filepath.Join(tmp, "aufnahme")
	plan := filepath.Join(src, "plan")
	video := filepath.Join(src, "video")
	cfg := filepath.Join(tmp, "vdr")
	vid := filepath.Join(tmp, "vdr-video")
	defs := filepath.Join(tmp, "defaults")
	for _, d := range []string{plan, video, defs} {
		_ = os.MkdirAll(d, 0755)
	}
	_ = os.WriteFile(filepath.Join(plan, "start.scan"),
		[]byte("ZDF HD;DVB-C:450000:C0M256:C:6900:6110=27:0;6120=deu@106:0:0:11110:1:1079:0\n"), 0644)

	addRec := func(id, tsDir, title string) recordEntry {
		d := filepath.Join(video, "AVG"+id, tsDir)
		_ = os.MkdirAll(d, 0755)
		_ = os.WriteFile(filepath.Join(d, "00001.ts"), make([]byte, 188*20), 0644)
		_ = os.WriteFile(filepath.Join(d, "index"), makeIndexBytes(20), 0644)
		_ = os.WriteFile(filepath.Join(d, "info"), []byte("C C-1-1079-11110 ZDF\nT "+title+"\nF 25\n"), 0644)
		return recordEntry{
			booking: booking{
				ID: id, Channel: "C-1-1079-11110", Title: title, State: "saved",
				Start: 1798000000, End: 1798003600, From: 1797999880, Until: 1798004200,
			},
		}
	}

	cat := []recordEntry{
		addRec("r1", "2026-12-10.20.15.1-0.rec", "Film Eins"),
		addRec("r2", "2026-12-11.20.15.1-0.rec", "Film Zwei"),
		{booking: booking{ID: "t1", Channel: "C-1-1079-11110", Title: "Timer Eins", From: 1798312500, Until: 1798315200, State: "scheduled"}},
	}
	b, _ := json.Marshal(cat)
	_ = os.WriteFile(filepath.Join(plan, "aufnahmen.json"), b, 0644)

	if err := runFirstMigration(src, plan, video, cfg, vid, defs, "", "", 1798100000); err != nil {
		t.Fatalf("first migration: %v", err)
	}
	origTimers, _ := os.ReadFile(filepath.Join(cfg, "timers.conf"))

	// Under 378: delete r2, add r3, add t2!
	_ = os.RemoveAll(filepath.Join(video, "AVGr2"))
	cat2 := []recordEntry{
		cat[0],
		addRec("r3", "2026-12-25.20.15.1-0.rec", "Film Drei"),
		cat[2],
		{booking: booking{ID: "t2", Channel: "C-1-1079-11110", Title: "Timer Zwei", From: 1798485300, Until: 1798488000, State: "scheduled"}},
	}
	b, _ = json.Marshal(cat2)
	_ = os.WriteFile(filepath.Join(plan, "aufnahmen.json"), b, 0644)

	noticePath := filepath.Join(tmp, "notice.txt")
	if rc, err := runFollowUpSync(src, plan, video, cfg, vid, "", noticePath, 1798200000); err != nil || rc != 0 {
		t.Fatalf("follow-up sync: rc=%d err=%v", rc, err)
	}
	if !fileExists(filepath.Join(vid, "Film_Drei", "2026-12-25.20.15.1-0.rec", "00001.ts")) {
		t.Fatalf("new 378 recording missing")
	}
	if fileExists(filepath.Join(vid, "Film_Zwei", "2026-12-11.20.15.1-0.rec")) {
		t.Fatalf("deleted 378 recording still visible as .rec")
	}
	if !fileExists(filepath.Join(vid, "Film_Zwei", "2026-12-11.20.15.1-0.378-ausgeblendet", "info")) {
		t.Fatalf("expected R2-safe rename to .378-ausgeblendet preserving info")
	}
	afterTimers, _ := os.ReadFile(filepath.Join(cfg, "timers.conf"))
	if string(afterTimers) != string(origTimers) {
		t.Fatalf("timers.conf must NEVER be modified on follow-up sync")
	}
	notice, _ := os.ReadFile(noticePath)
	if !strings.Contains(string(notice), "378") || !strings.Contains(string(notice), "Timer") {
		t.Fatalf("missing timer change notice, got %q", string(notice))
	}
}

func TestCollisionFreeNameStrictErrorsAndCorruptStateRecovery(t *testing.T) {
	tmp := t.TempDir()
	src := filepath.Join(tmp, "aufnahme")
	plan := filepath.Join(src, "plan")
	video := filepath.Join(src, "video")
	cfg := filepath.Join(tmp, "vdr")
	vid := filepath.Join(tmp, "vdr-video")
	defs := filepath.Join(tmp, "defaults")
	for _, d := range []string{plan, video, vid, defs} {
		_ = os.MkdirAll(d, 0755)
	}
	_ = os.WriteFile(filepath.Join(plan, "start.scan"),
		[]byte("ZDF HD;DVB-C:450000:C0M256:C:6900:6110=27:0;6120=deu@106:0:0:11110:1:1079:0\n"), 0644)

	tsDir := "2026-12-20.20.15.1-0.rec"
	srcRec := filepath.Join(video, "AVGcol1", tsDir)
	_ = os.MkdirAll(srcRec, 0755)
	_ = os.WriteFile(filepath.Join(srcRec, "00001.ts"), make([]byte, 188*5), 0644)
	_ = os.WriteFile(filepath.Join(srcRec, "info"), []byte("C C-1-1079-11110 ZDF\nT Tatort\nF 25\n"), 0644)

	for _, name := range []string{"Tatort", "Tatort_col1"} {
		d := filepath.Join(vid, name, tsDir)
		_ = os.MkdirAll(d, 0755)
		_ = os.WriteFile(filepath.Join(d, "00001.ts"), []byte("KEEP-"+name), 0644)
	}

	if err := runFirstMigration(src, plan, video, cfg, vid, defs, "", "", 1798100000); err != nil {
		t.Fatalf("first migration with collisions: %v", err)
	}
	for _, name := range []string{"Tatort", "Tatort_col1"} {
		p := filepath.Join(vid, name, tsDir, "00001.ts")
		fi, err := os.Lstat(p)
		if err != nil || fi.Mode()&os.ModeSymlink != 0 {
			t.Fatalf("regular file %s replaced", p)
		}
		b, _ := os.ReadFile(p)
		if string(b) != "KEEP-"+name {
			t.Fatalf("content changed in %s", p)
		}
	}
	freeLink := filepath.Join(vid, "Tatort_col1_2", tsDir, "00001.ts")
	if target, err := os.Readlink(freeLink); err != nil || target != filepath.Join(srcRec, "00001.ts") {
		t.Fatalf("expected symlink at %s, got %q err=%v", freeLink, target, err)
	}

	// Corrupt state recovery from .bak + dual corruption R1
	_ = os.WriteFile(filepath.Join(cfg, "migration-378.state.json"), []byte("{corrupt"), 0644)
	recSt, recovered, err := loadOrRecoverSyncState(cfg)
	if err != nil || !recovered || !recSt.BaseConfigDone {
		t.Fatalf("expected .bak recovery, got rec=%t err=%v", recovered, err)
	}
	_ = os.WriteFile(filepath.Join(cfg, "migration-378.state.json"), []byte("{corrupt1"), 0644)
	_ = os.WriteFile(filepath.Join(cfg, "migration-378.state.json.bak"), []byte("{corrupt2"), 0644)
	if _, _, err := loadOrRecoverSyncState(cfg); err == nil {
		t.Fatalf("expected error on dual corruption")
	}

	// Strict JSON read error on corrupt aufnahmen.json
	badDir := filepath.Join(tmp, "bad")
	_ = os.MkdirAll(filepath.Join(badDir, "plan"), 0755)
	_ = os.WriteFile(filepath.Join(badDir, "plan", "aufnahmen.json"), []byte(`[{"ID":"broken`), 0644)
	if err := runFirstMigration(badDir, filepath.Join(badDir, "plan"), filepath.Join(badDir, "video"),
		filepath.Join(tmp, "bad_cfg"), filepath.Join(tmp, "bad_vid"), defs, "", "", 1798100000); err == nil {
		t.Fatalf("expected error on corrupt aufnahmen.json")
	}
}

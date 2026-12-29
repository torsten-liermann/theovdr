// SPDX-License-Identifier: GPL-2.0-only
package server

import (
	"bufio"
	"bytes"
	"encoding/binary"
	"fmt"
	"io"
	"math"
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"

	"vdrsystem.local/avgphone/svdrp"
)

const (
	defaultLocalMetaTimeout = 400 * time.Millisecond
	defaultNASMetaTimeout   = 350 * time.Millisecond
	localMetaConcurrency    = 4
	nasMetaConcurrency      = 2
)

type recDiskMeta struct {
	exists          bool
	hasDuration     bool
	durationSeconds float64
	sizeBytes       int64
	sizeMB          int
	hasResume       bool
	resumeFrame     int
	resumeSeconds   float64
	isNew           bool
	marks           []svdrp.CutMark
	editedFileName  string
	editedExists    bool
	dev             uint64
	ino             uint64
}

func (s *Server) isNASPath(p string) bool {
	if p == "" || s.nasDir == "" {
		return false
	}
	c := filepath.Clean(p)
	d := s.nasDir
	return c == d || strings.HasPrefix(c, d+string(filepath.Separator))
}

// enrichRecordingsMetadata reads position (resume), marks, duration (index),
// size, and cut-target status directly from disk with strict timeouts,
// completely separated between internal disk and NAS storage so a hung NAS
// never blocks VDR or internal-disk recordings.
func (s *Server) enrichRecordingsMetadata(recs []RecordingDetail) (hadTimeout bool) {
	if len(recs) == 0 {
		return false
	}
	var localIdx, nasIdx []int
	for i := range recs {
		if s.isNASPath(recs[i].FileName) {
			recs[i].OnNAS = true
			nasIdx = append(nasIdx, i)
		} else {
			localIdx = append(localIdx, i)
		}
	}

	nasSkip := false
	if len(nasIdx) > 0 && s.cfg.NAS != nil {
		st := s.cfg.NAS.Status()
		// Dead NAS mount awaiting detach: do not touch it at all.
		if st.DetachPending || st.Phase == "detach_pending" {
			nasSkip = true
		}
	}

	var localTimeout, nasTimeout bool
	var wg sync.WaitGroup
	if len(localIdx) > 0 {
		wg.Add(1)
		go func() {
			defer wg.Done()
			localTimeout = s.enrichBucket(recs, localIdx, s.localMetaGate, s.localMetaTimeout)
		}()
	}
	if len(nasIdx) > 0 {
		if nasSkip {
			nasTimeout = true
			for _, idx := range nasIdx {
				recs[idx].MetaTimeout = true
			}
		} else {
			wg.Add(1)
			go func() {
				defer wg.Done()
				nasTimeout = s.enrichBucket(recs, nasIdx, s.nasMetaGate, s.nasMetaTimeout)
			}()
		}
	}
	wg.Wait()
	return localTimeout || nasTimeout
}

func (s *Server) enrichBucket(recs []RecordingDetail, indices []int, gate chan struct{}, budget time.Duration) (timedOut bool) {
	deadline := time.Now().Add(budget)
	for _, idx := range indices {
		rem := time.Until(deadline)
		if rem <= 0 {
			recs[idx].MetaTimeout = true
			timedOut = true
			continue
		}
		meta, ok := readMetaWithGate(recs[idx], gate, rem)
		if !ok {
			recs[idx].MetaTimeout = true
			timedOut = true
			continue
		}
		if !meta.exists {
			// Synthetic/non-existent path (e.g. fake SVDRP unit tests): keep JSON fields as-is.
			continue
		}
		applyDiskMeta(&recs[idx], meta)
	}
	return timedOut
}

func readMetaWithGate(rec RecordingDetail, gate chan struct{}, timeout time.Duration) (recDiskMeta, bool) {
	timer := time.NewTimer(timeout)
	defer timer.Stop()
	select {
	case gate <- struct{}{}:
	case <-timer.C:
		return recDiskMeta{}, false
	}
	ch := make(chan recDiskMeta, 1)
	go func() {
		defer func() { <-gate }()
		ch <- readRecordingMetaFromDisk(rec)
	}()
	select {
	case m := <-ch:
		return m, true
	case <-timer.C:
		return recDiskMeta{}, false
	}
}

func (s *Server) statRecordingDevIno(fileName string) (dev, ino uint64, ok bool) {
	gate := s.localMetaGate
	timeout := s.localMetaTimeout
	if s.isNASPath(fileName) {
		gate = s.nasMetaGate
		timeout = s.nasMetaTimeout
	}
	timer := time.NewTimer(timeout)
	defer timer.Stop()
	select {
	case gate <- struct{}{}:
	case <-timer.C:
		return 0, 0, false
	}
	type res struct {
		dev uint64
		ino uint64
		ok  bool
	}
	ch := make(chan res, 1)
	go func() {
		defer func() { <-gate }()
		fi, err := os.Stat(fileName)
		if err != nil {
			ch <- res{}
			return
		}
		st, ok := fi.Sys().(*syscall.Stat_t)
		if !ok {
			ch <- res{}
			return
		}
		ch <- res{dev: uint64(st.Dev), ino: uint64(st.Ino), ok: true}
	}()
	select {
	case r := <-ch:
		return r.dev, r.ino, r.ok
	case <-timer.C:
		return 0, 0, false
	}
}

func applyDiskMeta(rec *RecordingDetail, m recDiskMeta) {
	if m.hasDuration {
		rec.DurationSeconds = m.durationSeconds
	}
	rec.SizeBytes = m.sizeBytes
	rec.SizeMB = m.sizeMB
	if m.hasResume {
		rec.ResumeFrame = m.resumeFrame
		rec.ResumeSeconds = m.resumeSeconds
		rec.New = m.isNew
	}
	rec.Marks = m.marks
	rec.EditedFileName = m.editedFileName
	rec.EditedExists = m.editedExists
	if m.dev != 0 || m.ino != 0 {
		rec.Dev = m.dev
		rec.Ino = m.ino
	}
}

func readRecordingMetaFromDisk(rec RecordingDetail) recDiskMeta {
	var out recDiskMeta
	dir := rec.FileName
	if dir == "" {
		return out
	}
	fi, err := os.Stat(dir)
	if err != nil || !fi.IsDir() {
		return out
	}
	out.exists = true
	if st, ok := fi.Sys().(*syscall.Stat_t); ok {
		out.dev = uint64(st.Dev)
		out.ino = uint64(st.Ino)
	}

	fps := rec.FPS
	if fps <= 0 {
		fps = 25.0
	}

	// 1. Directory size & index length (each tIndexTs/tIndexPes entry is 8 bytes).
	indexName := "index"
	resumeName := "resume"
	marksName := "marks"
	if rec.IsPes {
		indexName = "index.vdr"
		resumeName = "resume.vdr"
		marksName = "marks.vdr"
	}
	if entries, err := os.ReadDir(dir); err == nil {
		var total int64
		for _, e := range entries {
			info, ierr := e.Info()
			if ierr != nil || !info.Mode().IsRegular() {
				continue
			}
			sz := info.Size()
			total += sz
			if e.Name() == indexName {
				numFrames := sz / 8
				if numFrames >= 0 {
					out.hasDuration = true
					out.durationSeconds = float64(int(float64(numFrames) / fps))
				}
			}
		}
		out.sizeBytes = total
		if total > 0 {
			out.sizeMB = int((total + (1 << 20) - 1) / (1 << 20))
		}
	}

	// 2. Resume position (matching vdr284/recording.c cResumeFile::Read).
	out.hasResume = true
	out.isNew = true
	resumePath := filepath.Join(dir, resumeName)
	if frame, ok := readVDRResume(resumePath, rec.IsPes); ok {
		if frame > 0 {
			out.resumeFrame = frame
			out.resumeSeconds = math.Round((float64(frame)/fps)*100) / 100
			out.isNew = false
		}
	}

	// 3. Cut marks (matching vdr284/recording.c cMarks::Load / cMark::Parse).
	marksPath := filepath.Join(dir, marksName)
	out.marks = readVDRMarks(marksPath, fps)

	// 4. Cut target path & existence (matching vdr284/cutter.c cCutter::EditedFileName).
	if len(out.marks) > 0 {
		if edited := computeEditedFileName(dir, rec.Start, out.marks[0].Frame, fps); edited != "" && edited != dir {
			out.editedFileName = edited
			if _, serr := os.Stat(edited); serr == nil {
				out.editedExists = true
			}
		}
	}

	return out
}

func readVDRResume(path string, isPes bool) (int, bool) {
	f, err := os.Open(path)
	if err != nil {
		return -1, false
	}
	defer f.Close()
	if fi, err := f.Stat(); err == nil {
		// Match VDR: if user write bit is missing, treat as no resume.
		if fi.Mode()&0200 == 0 {
			return -1, false
		}
	}
	if isPes {
		var frame int32
		if err := binary.Read(f, binary.LittleEndian, &frame); err != nil {
			return -1, false
		}
		return int(frame), true
	}
	data, err := io.ReadAll(io.LimitReader(f, 4096))
	if err != nil {
		return -1, false
	}
	frame := -1
	sc := bufio.NewScanner(bytes.NewReader(data))
	for sc.Scan() {
		line := strings.TrimSpace(sc.Text())
		if len(line) >= 2 && line[0] == 'I' {
			val := strings.TrimSpace(line[1:])
			if n, err := strconv.Atoi(val); err == nil {
				frame = n
			}
		}
	}
	return frame, frame >= 0
}

func readVDRMarks(path string, fps float64) []svdrp.CutMark {
	f, err := os.Open(path)
	if err != nil {
		return []svdrp.CutMark{}
	}
	defer f.Close()
	data, err := io.ReadAll(io.LimitReader(f, 256*1024))
	if err != nil {
		return []svdrp.CutMark{}
	}
	marks := []svdrp.CutMark{}
	sc := bufio.NewScanner(bytes.NewReader(data))
	for sc.Scan() {
		line := strings.TrimSpace(sc.Text())
		if line == "" || strings.HasPrefix(line, "#") {
			continue
		}
		posStr, comment, _ := strings.Cut(line, " ")
		comment = strings.TrimSpace(comment)
		frame, ok := parseHMSFToIndex(posStr, fps)
		if !ok {
			continue
		}
		sec := math.Round((float64(frame)/fps)*100) / 100
		marks = append(marks, svdrp.CutMark{
			Frame:   frame,
			Seconds: sec,
			Comment: comment,
		})
	}
	sort.Slice(marks, func(i, j int) bool {
		return marks[i].Frame < marks[j].Frame
	})
	return marks
}

func parseHMSFToIndex(s string, fps float64) (int, bool) {
	if s == "" {
		return 0, false
	}
	if !strings.Contains(s, ":") {
		n, err := strconv.Atoi(s)
		if err != nil {
			return 0, false
		}
		return n, true
	}
	var h, m, sec, frac int
	parts := strings.Split(s, ":")
	if len(parts) != 3 {
		return 0, false
	}
	var err error
	if h, err = strconv.Atoi(parts[0]); err != nil {
		return 0, false
	}
	if m, err = strconv.Atoi(parts[1]); err != nil {
		return 0, false
	}
	secPart := parts[2]
	if dot := strings.IndexByte(secPart, '.'); dot >= 0 {
		if sec, err = strconv.Atoi(secPart[:dot]); err != nil {
			return 0, false
		}
		if frac, err = strconv.Atoi(secPart[dot+1:]); err != nil {
			return 0, false
		}
	} else {
		if sec, err = strconv.Atoi(secPart); err != nil {
			return 0, false
		}
	}
	totalSec := float64(h*3600 + m*60 + sec)
	return int(math.Round(totalSec*fps)) + frac, true
}

// computeEditedFileName mirrors VDR's cCutter::EditedFileName (cutter.c:722-730):
// shifts recording start time by rounded minutes of first begin mark and prefixes
// the recording's title directory with '%'.
func computeEditedFileName(fileName string, startUnix int64, firstMarkFrame int, fps float64) string {
	clean := filepath.Clean(fileName)
	recBase := filepath.Base(clean)     // e.g. 2026-12-26.20.15.1-0.rec
	titleDir := filepath.Dir(clean)     // e.g. /video/%Testsendung
	parentDir := filepath.Dir(titleDir) // e.g. /video
	titleBase := filepath.Base(titleDir)
	if titleBase == "" || titleBase == "." || titleBase == "/" {
		return ""
	}
	newRecBase := recBase
	if startUnix > 0 && fps > 0 && len(recBase) >= 16 && recBase[4] == '-' && recBase[7] == '-' && recBase[10] == '.' && recBase[13] == '.' {
		deltaMin := int(float64(firstMarkFrame)/fps+30) / 60
		shifted := startUnix + int64(deltaMin*60)
		tsPrefix := svdrp.GermanUnix(shifted).Format("2006-01-02.15.04")
		newRecBase = tsPrefix + recBase[16:]
	}
	return filepath.Join(parentDir, fmt.Sprintf("%%%s", titleBase), newRecBase)
}

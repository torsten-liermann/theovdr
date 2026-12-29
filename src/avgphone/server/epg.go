// SPDX-License-Identifier: GPL-2.0-only
package server

import (
	"context"
	"encoding/json"
	"fmt"
	"net/http"
	"runtime"
	"sort"
	"strconv"
	"strings"
	"sync"
	"time"

	"vdrsystem.local/avgphone/svdrp"
)

const (
	epgScheduleTTL         = 5 * time.Minute
	epgNowNextTTL          = 30 * time.Second
	epgMaxCachedChannels   = 250
	epgMaxEventsPerChannel = 48
	epgMaxTotalEvents      = 4000
	epgHorizonPastSec      = 2 * 3600
	epgHorizonFutureSec    = 8 * 24 * 3600
	epgPageLimit           = 10
)

// EventTimerState mirrors VDR's FindEventTimer / IsSimpleDeletableSingleTimer decision.
type EventTimerState struct {
	Result      string `json:"result"` // "none" | "deletable" | "mehrdeutig"
	Action      string `json:"action"` // "record" | "delete" | "timers" | "none"
	WillRecord  bool   `json:"willRecord"`
	Recording   bool   `json:"recording"`
	HasPartial  bool   `json:"hasPartial,omitempty"`
	HasDisabled bool   `json:"hasDisabled,omitempty"`
	MatchCount  int    `json:"matchCount,omitempty"`
	TimerID     int    `json:"timerId,omitempty"`
	TimerCheck  string `json:"timerCheck,omitempty"`
}

// EPGEvent represents one EPG entry from `PLUG avgweb EPG` or `EVDESC`.
// Matrix and Now/Next entries omit Description; long texts are loaded on demand via EVDESC.
type EPGEvent struct {
	EventID     uint32           `json:"eventId"`
	ChannelID   string           `json:"channelId"`
	ChannelName string           `json:"channelName,omitempty"`
	Slot        string           `json:"slot,omitempty"`
	Start       int64            `json:"start"`
	Duration    int64            `json:"duration"`
	End         int64            `json:"end"`
	Title       string           `json:"title"`
	Subtitle    string           `json:"subtitle,omitempty"`
	Description string           `json:"description,omitempty"`
	VPS         int64            `json:"vps,omitempty"`
	Timer       *EventTimerState `json:"timer,omitempty"`
}

type epgRow struct {
	Channel svdrp.Channel `json:"channel"`
	Events  []EPGEvent    `json:"events"`
	Now     *EPGEvent     `json:"now,omitempty"`
	Next    *EPGEvent     `json:"next,omitempty"`
}

type epgWindowRange struct {
	from    int64
	to      int64
	expires time.Time
}

type epgChannelCache struct {
	events   map[int64]EPGEvent // keyed by Start; NEVER stores Description
	windows  []epgWindowRange
	lastUsed time.Time
}

type epgNowNextEntry struct {
	now      *EPGEvent
	next     *EPGEvent
	expires  time.Time
	lastUsed time.Time
}

type epgInFlight struct {
	done   chan struct{}
	events []EPGEvent
	err    error
}

// epgStore caches summary EPG data strictly bounded by time window AND total
// entry count. Long texts (Description) are never stored here; they are loaded
// on demand via `PLUG avgweb EVDESC` when a broadcast is opened.
type epgStore struct {
	mu          sync.Mutex
	epoch       uint64
	channels    map[string]*epgChannelCache
	nowNext     map[string]epgNowNextEntry
	flight      map[string]*epgInFlight
	totalEvents int
}

func newEPGStore() *epgStore {
	return &epgStore{
		channels: make(map[string]*epgChannelCache),
		nowNext:  make(map[string]epgNowNextEntry),
		flight:   make(map[string]*epgInFlight),
	}
}

// EPGCacheStats returns the current number of cached channels and summary events.
func (s *Server) EPGCacheStats() (channels int, events int) {
	s.epg.mu.Lock()
	defer s.epg.mu.Unlock()
	return len(s.epg.channels), s.epg.totalEvents
}

func (st *epgStore) syncEpochLocked(epoch uint64) {
	if st.epoch != epoch {
		st.epoch = epoch
		for k := range st.channels {
			delete(st.channels, k)
		}
		for k := range st.nowNext {
			delete(st.nowNext, k)
		}
		st.totalEvents = 0
	}
}

func (st *epgStore) pruneChannelLocked(chID string, cc *epgChannelCache, now time.Time) {
	nowSec := now.Unix()
	minEnd := nowSec - epgHorizonPastSec
	maxStart := nowSec + epgHorizonFutureSec

	keptWin := cc.windows[:0]
	for _, w := range cc.windows {
		if now.Before(w.expires) && w.to > minEnd && w.from < maxStart {
			keptWin = append(keptWin, w)
		}
	}
	cc.windows = keptWin

	prev := len(cc.events)
	for start, ev := range cc.events {
		if ev.End < minEnd || ev.Start > maxStart || !eventInWindows(ev, cc.windows) {
			delete(cc.events, start)
		}
	}
	if len(cc.events) > epgMaxEventsPerChannel {
		// Keep only the newest/nearest events within per-channel budget.
		keys := make([]int64, 0, len(cc.events))
		for k := range cc.events {
			keys = append(keys, k)
		}
		sort.Slice(keys, func(i, j int) bool {
			di := abs64(keys[i] - nowSec)
			dj := abs64(keys[j] - nowSec)
			return di < dj
		})
		for _, k := range keys[epgMaxEventsPerChannel:] {
			delete(cc.events, k)
		}
	}
	st.totalEvents += len(cc.events) - prev
	if len(cc.windows) == 0 && len(cc.events) == 0 {
		delete(st.channels, chID)
	}
}

func (st *epgStore) enforceBudgetLocked(now time.Time) {
	// Prune expired nowNext entries first.
	for id, ent := range st.nowNext {
		if !now.Before(ent.expires) {
			delete(st.nowNext, id)
		}
	}
	for len(st.nowNext) > epgMaxCachedChannels {
		var oldestID string
		var oldestT time.Time
		for id, ent := range st.nowNext {
			if oldestID == "" || ent.lastUsed.Before(oldestT) {
				oldestID = id
				oldestT = ent.lastUsed
			}
		}
		if oldestID == "" {
			break
		}
		delete(st.nowNext, oldestID)
	}

	// Evict least-recently-used channel caches until both channel and total event caps hold.
	for len(st.channels) > epgMaxCachedChannels || st.totalEvents > epgMaxTotalEvents {
		var victimID string
		var victimT time.Time
		for id, cc := range st.channels {
			if victimID == "" || cc.lastUsed.Before(victimT) {
				victimID = id
				victimT = cc.lastUsed
			}
		}
		if victimID == "" {
			break
		}
		st.totalEvents -= len(st.channels[victimID].events)
		delete(st.channels, victimID)
	}
	if st.totalEvents < 0 {
		st.totalEvents = 0
	}
}

func eventInWindows(ev EPGEvent, wins []epgWindowRange) bool {
	for _, w := range wins {
		if ev.End > w.from && ev.Start < w.to {
			return true
		}
	}
	return false
}

func abs64(v int64) int64 {
	if v < 0 {
		return -v
	}
	return v
}

func (cc *epgChannelCache) windowCovered(from, to int64, now time.Time) bool {
	for _, w := range cc.windows {
		if now.Before(w.expires) && w.from <= from && w.to >= to {
			return true
		}
	}
	return false
}

func (cc *epgChannelCache) sortedEvents(from, to int64) []EPGEvent {
	out := make([]EPGEvent, 0, len(cc.events))
	for _, ev := range cc.events {
		if ev.End > from && ev.Start < to {
			out = append(out, ev)
		}
	}
	sort.Slice(out, func(i, j int) bool {
		return out[i].Start < out[j].Start
	})
	return out
}

type epgMetaLine struct {
	Meta      bool  `json:"_meta"`
	Truncated bool  `json:"truncated"`
	NextFrom  int64 `json:"nextFrom"`
}

func parseAvgwebEPGLines(lines []string) (events []EPGEvent, truncated bool, nextFrom int64) {
	for _, line := range lines {
		line = strings.TrimSpace(line)
		if line == "" {
			continue
		}
		if strings.Contains(line, `"_meta":true`) {
			var m epgMetaLine
			if err := json.Unmarshal([]byte(line), &m); err == nil && m.Meta {
				truncated = m.Truncated
				nextFrom = m.NextFrom
				continue
			}
		}
		var ev EPGEvent
		if err := json.Unmarshal([]byte(line), &ev); err == nil && ev.Start > 0 {
			ev.Description = "" // never retain long text in summary cache
			events = append(events, ev)
		}
	}
	return events, truncated, nextFrom
}

// getChannelWindow fetches all events overlapping [from, to] for one channel via
// bounded `PLUG avgweb EPG` pages (typically 1 call per channel for the matrix),
// yielding to priority remote keys between pages.
func (s *Server) getChannelWindow(ctx context.Context, chID string, from, to int64) ([]EPGEvent, error) {
	epoch := s.cfg.SVDRP.EPGEpoch()
	winFrom := (from / 1800) * 1800
	winTo := ((to + 1799) / 1800) * 1800
	if winTo <= winFrom {
		winTo = winFrom + 1800
	}
	cacheable := (winTo - winFrom) <= 12*3600
	key := fmt.Sprintf("win:%s:%d:%d", chID, winFrom, winTo)

	for {
		now := time.Now()
		s.epg.mu.Lock()
		s.epg.syncEpochLocked(epoch)
		if cacheable {
			if cc, ok := s.epg.channels[chID]; ok {
				s.epg.pruneChannelLocked(chID, cc, now)
				if cc.windowCovered(winFrom, winTo, now) {
					cc.lastUsed = now
					evs := cc.sortedEvents(from, to)
					s.epg.mu.Unlock()
					return evs, nil
				}
			}
		}
		if fl, ok := s.epg.flight[key]; ok {
			s.epg.mu.Unlock()
			select {
			case <-fl.done:
				if fl.err != nil {
					return nil, fl.err
				}
				return fl.events, nil
			case <-ctx.Done():
				return nil, ctx.Err()
			}
		}
		fl := &epgInFlight{done: make(chan struct{})}
		s.epg.flight[key] = fl
		s.epg.mu.Unlock()

		var fetched []EPGEvent
		var fetchErr error
		cursor := winFrom
		for page := 0; cursor < winTo && page < 20; page++ {
			if s.cfg.SVDRP.HasPriorityPending() {
				runtime.Gosched()
			}
			resp, err := s.avgwebBackground(ctx, "EPG", map[string]any{
				"channelId":  chID,
				"from":       cursor,
				"to":         winTo,
				"limit":      epgPageLimit,
				"withDesc":   false,
				"withTimers": true,
			})
			if err != nil {
				fetchErr = err
				break
			}
			if resp.Code == 901 {
				break
			}
			if resp.Code != 900 {
				fetchErr = fmt.Errorf("avgweb EPG: %s", resp.Text())
				break
			}
			evs, trunc, nextFrom := parseAvgwebEPGLines(resp.Lines)
			fetched = append(fetched, evs...)
			if !trunc || nextFrom <= cursor {
				break
			}
			cursor = nextFrom
		}

		// Deduplicate & sort fetched events for caller response.
		if fetchErr == nil && len(fetched) > 1 {
			byStart := make(map[int64]EPGEvent, len(fetched))
			for _, ev := range fetched {
				byStart[ev.Start] = ev
			}
			fetched = fetched[:0]
			for _, ev := range byStart {
				if ev.End > from && ev.Start < to {
					fetched = append(fetched, ev)
				}
			}
			sort.Slice(fetched, func(i, j int) bool { return fetched[i].Start < fetched[j].Start })
		}

		s.epg.mu.Lock()
		if fetchErr == nil && cacheable && len(fetched) <= epgMaxEventsPerChannel {
			nowT := time.Now()
			cc, ok := s.epg.channels[chID]
			if !ok {
				cc = &epgChannelCache{events: make(map[int64]EPGEvent)}
				s.epg.channels[chID] = cc
			}
			cc.lastUsed = nowT
			cc.windows = append(cc.windows, epgWindowRange{
				from:    winFrom,
				to:      winTo,
				expires: nowT.Add(epgScheduleTTL),
			})
			prev := len(cc.events)
			for _, ev := range fetched {
				ev.Description = ""
				cc.events[ev.Start] = ev
			}
			s.epg.totalEvents += len(cc.events) - prev
			s.epg.pruneChannelLocked(chID, cc, nowT)
			s.epg.enforceBudgetLocked(nowT)
		}
		fl.events = fetched
		fl.err = fetchErr
		delete(s.epg.flight, key)
		close(fl.done)
		s.epg.mu.Unlock()
		return fetched, fetchErr
	}
}

// getChannelNowNext fetches only NOW and NEXT for one channel in a single
// `PLUG avgweb EPG` call (no long descriptions).
func (s *Server) getChannelNowNext(ctx context.Context, chID string, nowSec int64) (*EPGEvent, *EPGEvent, error) {
	epoch := s.cfg.SVDRP.EPGEpoch()
	key := "nn:" + chID

	for {
		now := time.Now()
		s.epg.mu.Lock()
		s.epg.syncEpochLocked(epoch)
		if cc, ok := s.epg.channels[chID]; ok && cc.windowCovered(nowSec, nowSec+3600, now) {
			cc.lastUsed = now
			evs := cc.sortedEvents(nowSec-3600, nowSec+7200)
			s.epg.mu.Unlock()
			c, n := pickNowNext(evs, nowSec)
			return c, n, nil
		}
		if ent, ok := s.epg.nowNext[chID]; ok && now.Before(ent.expires) {
			ent.lastUsed = now
			s.epg.nowNext[chID] = ent
			c, n := ent.now, ent.next
			s.epg.mu.Unlock()
			return c, n, nil
		}
		if fl, ok := s.epg.flight[key]; ok {
			s.epg.mu.Unlock()
			select {
			case <-fl.done:
				if fl.err != nil {
					return nil, nil, fl.err
				}
				continue
			case <-ctx.Done():
				return nil, nil, ctx.Err()
			}
		}
		fl := &epgInFlight{done: make(chan struct{})}
		s.epg.flight[key] = fl
		s.epg.mu.Unlock()

		if s.cfg.SVDRP.HasPriorityPending() {
			runtime.Gosched()
		}
		var curEv, nextEv *EPGEvent
		resp, err := s.avgwebBackground(ctx, "EPG", map[string]any{
			"channelId":  chID,
			"mode":       "nownext",
			"withDesc":   false,
			"withTimers": true,
		})
		if err == nil && resp.Code == 900 {
			evs, _, _ := parseAvgwebEPGLines(resp.Lines)
			for i := range evs {
				e := evs[i]
				if e.Slot == "now" && curEv == nil {
					curEv = &e
				} else if e.Slot == "next" && nextEv == nil {
					nextEv = &e
				}
			}
		} else if err == nil && resp.Code != 901 {
			err = fmt.Errorf("avgweb EPG nownext: %s", resp.Text())
		}

		ttl := epgNowNextTTL
		if curEv != nil && curEv.End > nowSec {
			rem := time.Duration(curEv.End-nowSec) * time.Second
			if rem < ttl && rem >= 5*time.Second {
				ttl = rem
			}
		}

		s.epg.mu.Lock()
		if err == nil {
			nowT := time.Now()
			s.epg.nowNext[chID] = epgNowNextEntry{
				now:      curEv,
				next:     nextEv,
				expires:  nowT.Add(ttl),
				lastUsed: nowT,
			}
			s.epg.enforceBudgetLocked(nowT)
		}
		fl.err = err
		delete(s.epg.flight, key)
		close(fl.done)
		s.epg.mu.Unlock()
		return curEv, nextEv, err
	}
}

func pickNowNext(allEvs []EPGEvent, nowSec int64) (*EPGEvent, *EPGEvent) {
	var curEv, nextEv *EPGEvent
	for i := range allEvs {
		ev := allEvs[i]
		if ev.Start <= nowSec && ev.End > nowSec && curEv == nil {
			c := ev
			curEv = &c
		} else if ev.Start >= nowSec && nextEv == nil {
			n := ev
			nextEv = &n
		}
		if curEv != nil && nextEv != nil {
			break
		}
	}
	return curEv, nextEv
}

// handleEPGEventDetail fetches the full long description AND fresh authoritative
// timer status for a single event on demand (`PLUG avgweb EVDESC`).
func (s *Server) handleEPGEventDetail(w http.ResponseWriter, r *http.Request) {
	q := r.URL.Query()
	chID := strings.TrimSpace(q.Get("channelId"))
	evID, _ := strconv.ParseUint(strings.TrimSpace(q.Get("eventId")), 10, 32)
	start, _ := strconv.ParseInt(strings.TrimSpace(q.Get("start")), 10, 64)
	if chID == "" || (evID == 0 && start <= 0) {
		writeErr(w, http.StatusBadRequest, "channelId und eventId oder start erforderlich")
		return
	}
	resp, err := s.avgwebDo(r.Context(), "EVDESC", map[string]any{
		"channelId": chID,
		"eventId":   evID,
		"start":     start,
	})
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	if resp.Code != 900 {
		writeAvgwebError(w, resp)
		return
	}
	var ev EPGEvent
	if err := json.Unmarshal([]byte(resp.Text()), &ev); err != nil {
		writeErr(w, http.StatusBadGateway, "Ungültige Sendungsantwort von VDR")
		return
	}
	writeJSON(w, http.StatusOK, ev)
}

// handleEPGEventTimer queries VDR's authoritative timer assignment for an event
// (`PLUG avgweb EVTIMER` -> none | deletable | mehrdeutig).
func (s *Server) handleEPGEventTimer(w http.ResponseWriter, r *http.Request) {
	q := r.URL.Query()
	chID := strings.TrimSpace(q.Get("channelId"))
	evID, _ := strconv.ParseUint(strings.TrimSpace(q.Get("eventId")), 10, 32)
	start, _ := strconv.ParseInt(strings.TrimSpace(q.Get("start")), 10, 64)
	if chID == "" || (evID == 0 && start <= 0) {
		writeErr(w, http.StatusBadRequest, "channelId und eventId oder start erforderlich")
		return
	}
	resp, err := s.avgwebDo(r.Context(), "EVTIMER", map[string]any{
		"channelId": chID,
		"eventId":   evID,
		"start":     start,
	})
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	if resp.Code != 900 {
		writeAvgwebError(w, resp)
		return
	}
	var st EventTimerState
	if err := json.Unmarshal([]byte(resp.Text()), &st); err != nil {
		writeErr(w, http.StatusBadGateway, "Ungültige Timer-Zuordnung von VDR")
		return
	}
	writeJSON(w, http.StatusOK, st)
}

func (s *Server) handleEPG(w http.ResponseWriter, r *http.Request) {
	q := r.URL.Query()
	search := strings.TrimSpace(q.Get("q"))
	groupFilter := strings.TrimSpace(q.Get("group"))
	chFilter := strings.TrimSpace(q.Get("channel"))
	mode := strings.ToLower(strings.TrimSpace(q.Get("mode")))

	now := svdrp.GermanNow().Unix()
	from := now - 15*60
	to := now + 180*60
	if v, err := strconv.ParseInt(q.Get("from"), 10, 64); err == nil && v > 0 {
		from = v
	}
	if v, err := strconv.ParseInt(q.Get("to"), 10, 64); err == nil && v > from {
		to = v
	}
	offset := 0
	if v, err := strconv.Atoi(q.Get("offset")); err == nil && v > 0 {
		offset = v
	}
	limit := 0
	if v, err := strconv.Atoi(q.Get("limit")); err == nil && v > 0 {
		limit = v
	}

	chResp, err := s.cfg.SVDRP.CachedBackground(r.Context(), "LSTC :ids :groups", 5*time.Second)
	if err != nil {
		s.writeVDRFault(w, err)
		return
	}
	channels, groups := svdrp.ParseChannels(chResp.Lines)

	var selected []svdrp.Channel
	for _, ch := range channels {
		if chFilter != "" && ch.ID != chFilter && strconv.Itoa(ch.Number) != chFilter {
			continue
		}
		if groupFilter != "" && !strings.EqualFold(ch.Group, groupFilter) {
			continue
		}
		selected = append(selected, ch)
	}

	// Search inside VDR per channel without caching full 7-day descriptions in Go.
	if search != "" {
		type hit struct {
			Channel svdrp.Channel `json:"channel"`
			Event   EPGEvent      `json:"event"`
		}
		var hits []hit
		for _, ch := range selected {
			if s.cfg.SVDRP.HasPriorityPending() {
				runtime.Gosched()
			}
			resp, err := s.avgwebBackground(r.Context(), "EPG", map[string]any{
				"channelId":  ch.ID,
				"q":          search,
				"from":       now,
				"limit":      20,
				"withDesc":   false,
				"withTimers": true,
			})
			if err != nil {
				s.writeVDRFault(w, err)
				return
			}
			if resp.Code == 900 {
				evs, _, _ := parseAvgwebEPGLines(resp.Lines)
				for _, ev := range evs {
					hits = append(hits, hit{Channel: ch, Event: ev})
				}
			}
			if len(hits) >= 200 {
				break
			}
		}
		sort.Slice(hits, func(i, j int) bool {
			if hits[i].Event.Start != hits[j].Event.Start {
				return hits[i].Event.Start < hits[j].Event.Start
			}
			return hits[i].Channel.Number < hits[j].Channel.Number
		})
		if len(hits) > 200 {
			hits = hits[:200]
		}
		writeJSON(w, http.StatusOK, map[string]any{
			"now":    now,
			"query":  search,
			"hits":   hits,
			"groups": groups,
		})
		return
	}

	totalChannels := len(selected)
	if offset > len(selected) {
		offset = len(selected)
	}
	page := selected[offset:]
	if limit > 0 && len(page) > limit {
		page = page[:limit]
	}
	hasMore := offset+len(page) < totalChannels

	if mode == "nownext" {
		rows := make([]epgRow, 0, len(page))
		for _, ch := range page {
			curEv, nextEv, err := s.getChannelNowNext(r.Context(), ch.ID, now)
			if err != nil {
				s.writeVDRFault(w, err)
				return
			}
			rows = append(rows, epgRow{
				Channel: ch,
				Now:     curEv,
				Next:    nextEv,
			})
		}
		writeJSON(w, http.StatusOK, map[string]any{
			"now":           now,
			"mode":          "nownext",
			"groups":        groups,
			"rows":          rows,
			"offset":        offset,
			"limit":         limit,
			"totalChannels": totalChannels,
			"hasMore":       hasMore,
		})
		return
	}

	rows := make([]epgRow, 0, len(page))
	for _, ch := range page {
		window, err := s.getChannelWindow(r.Context(), ch.ID, from, to)
		if err != nil {
			s.writeVDRFault(w, err)
			return
		}
		curEv, nextEv := pickNowNext(window, now)
		rows = append(rows, epgRow{
			Channel: ch,
			Events:  window,
			Now:     curEv,
			Next:    nextEv,
		})
	}

	writeJSON(w, http.StatusOK, map[string]any{
		"now":           now,
		"from":          from,
		"to":            to,
		"groups":        groups,
		"rows":          rows,
		"offset":        offset,
		"limit":         limit,
		"totalChannels": totalChannels,
		"hasMore":       hasMore,
	})
}

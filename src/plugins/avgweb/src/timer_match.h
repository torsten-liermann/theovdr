/* SPDX-License-Identifier: GPL-2.0-only
 * Exact VDR event-to-timer matching rules matching work/netboot/tvguide/patches
 * (ResolveScheduleEvent, IsTimerRecordingEvent, IsSimpleDeletableSingleTimer,
 * TimerMatchForEvent, InspectEventTimers / FindEventTimer).
 */
#ifndef AVGWEB_TIMER_MATCH_H
#define AVGWEB_TIMER_MATCH_H

#include <algorithm>
#include <cstdlib>
#include <string>
#include <vdr/channels.h>
#include <vdr/config.h>
#include <vdr/epg.h>
#include <vdr/timers.h>

namespace avgweb {

enum eEventTimerAction {
    etaNone = 0,
    etaRecord,
    etaDeleteSingle,
    etaAmbiguous
};

// Pure read-only equivalent of cTimer::ToText(true) that never mutates
// cTimer's internal mutable pattern/file buffers under a read lock.
inline std::string TimerCheckLine(const cTimer *timer)
{
    if (!timer || !timer->Channel())
        return "";
    cString chId = timer->Channel()->GetChannelID().ToString();
    cString dayStr = cTimer::PrintDay(timer->Day(), timer->WeekDays(), true);
    cString pf = timer->PatternAndFile();
    std::string pfEsc(*pf ? *pf : "");
    for (char &c : pfEsc) {
        if (c == ':')
            c = '|';
    }
    const char *aux = timer->Aux() ? timer->Aux() : "";
    cString line = cString::sprintf("%u:%s:%s:%04d:%04d:%d:%d:%s:%s",
                                    timer->Flags(), *chId, *dayStr,
                                    timer->Start(), timer->Stop(),
                                    timer->Priority(), timer->Lifetime(),
                                    pfEsc.c_str(), aux);
    std::string out(*line ? *line : "");
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r'))
        out.pop_back();
    return out;
}

inline const cEvent *ResolveScheduleEvent(const cSchedules *schedules,
                                          tChannelID channelId,
                                          tEventID eventId,
                                          time_t startTime)
{
    if (!schedules || !channelId.Valid())
        return nullptr;
    const cSchedule *sched = schedules->GetSchedule(channelId);
    if (!sched)
        return nullptr;
    if (eventId != 0) {
        const cEvent *ev = sched->GetEventById(eventId);
        if (ev && ev->Schedule() == sched) {
            if (startTime == 0 || std::labs(static_cast<long>(ev->StartTime() - startTime)) <= 30 * 60)
                return ev;
        }
        return nullptr;
    }
    if (startTime > 0) {
        const cEvent *ev = sched->GetEventByTime(startTime);
        if (ev && ev->Schedule() == sched)
            return ev;
    }
    return nullptr;
}

inline bool IsTimerRecordingEvent(const cTimer *timer, const cEvent *event)
{
    if (!timer || !event || !timer->Recording())
        return false;
    if (timer->HasFlags(tfVps) && event->Vps()) {
        if (timer->Event())
            return timer->Event() == event;
        return timer->StartTime() == event->Vps();
    }
    if (timer->HasFlags(tfSpawned) && timer->Event())
        return timer->Event() == event;
    time_t curStart = timer->StartTimeEvent();
    time_t curStop = timer->StopTimeEvent();
    if (curStop <= curStart)
        return false;
    return curStart <= event->StartTime() && event->EndTime() <= curStop;
}

inline bool IsSimpleDeletableSingleTimer(const cChannels *channels,
                                         const cTimer *timer,
                                         const cEvent *event)
{
    if (!channels || !timer || !event || !timer->Channel())
        return false;
    if (!(timer->Channel()->GetChannelID() == event->ChannelID()))
        return false;
    if (!timer->Local())
        return false;
    if (!timer->IsSingleEvent() || timer->IsPatternTimer() || timer->HasFlags(tfSpawned))
        return false;
    if (!timer->HasFlags(tfActive) || timer->Recording())
        return false;
    if (timer->Matches(event) != tmFull)
        return false;

    if (timer->HasFlags(tfVps)) {
        if (event->Vps() == 0)
            return false;
        time_t tStart = 0, tStop = 0;
        timer->CalcStartStopTime(tStart, tStop, event->Vps());
        if (tStart != event->Vps())
            return false;
        if (const cSchedule *sched = event->Schedule()) {
            if (sched->Events()) {
                for (const cEvent *other = sched->Events()->First(); other; other = sched->Events()->Next(other)) {
                    if (other != event && other->Vps() == tStart)
                        return false;
                }
            }
        }
        return true;
    }

    const cSchedule *sched = event->Schedule();
    if (!sched || !sched->Events())
        return false;

    time_t tStart = 0, tStop = 0;
    timer->CalcStartStopTime(tStart, tStop, event->StartTime());
    for (const cEvent *other = sched->Events()->First(); other; other = sched->Events()->Next(other)) {
        if (other == event)
            continue;
        if (other->EndTime() <= other->StartTime())
            continue;
        if (other->StartTime() >= tStop)
            break;
        if (other->EndTime() <= tStart)
            continue;
        if (tStart <= other->StartTime() && other->EndTime() <= tStop)
            return false;
    }
    return true;
}

inline eTimerMatch TimerMatchForEvent(const cChannels *channels,
                                      const cTimer *timer,
                                      const cEvent *event)
{
    if (!channels || !timer || !event || !timer->Channel())
        return tmNone;
    if (!(timer->Channel()->GetChannelID() == event->ChannelID()))
        return tmNone;

    eTimerMatch match = timer->Matches(event);
    if (match == tmNone)
        return tmNone;

    if (timer->IsPatternTimer())
        return match;

    if (timer->HasFlags(tfSpawned)) {
        if (const cEvent *assigned = timer->Event())
            return (assigned == event) ? match : tmNone;
    }

    if (timer->HasFlags(tfVps) && event->Vps())
        return match;

    time_t tStart = 0, tStop = 0;
    timer->CalcStartStopTime(tStart, tStop, event->StartTime());
    time_t effStart = tStart + Setup.MarginStart * 60;
    time_t effStop = tStop - Setup.MarginStop * 60;
    if (effStop > effStart) {
        time_t lo = std::max(effStart, event->StartTime());
        time_t hi = std::min(effStop, event->EndTime());
        time_t ov = (hi > lo) ? (hi - lo) : 0;
        time_t minOv = std::min<time_t>(60, std::max<time_t>(1, event->Duration()));
        if (ov < minOv)
            return tmNone;
    }
    return match;
}

struct EventTimerInfo {
    bool willRecordFull = false;
    bool isRecording = false;
    bool hasPartial = false;
    bool hasDisabled = false;
    int matchCount = 0;
    int fullTimerId = 0;
    std::string fullTimerCheck;
    int simpleTimerId = 0;
    std::string simpleTimerCheck;
    eEventTimerAction action = etaNone;
};

inline EventTimerInfo FindEventTimer(const cTimers *timers,
                                     const cChannels *channels,
                                     const cEvent *event,
                                     time_t now = 0)
{
    EventTimerInfo info;
    if (!timers || !channels || !event)
        return info;
    if (now == 0)
        now = time(nullptr);

    int matchCount = 0;
    const cTimer *onlyMatch = nullptr;
    const cTimer *fullTimer = nullptr;
    int fullCount = 0;

    bool hasActiveNonPatternFull = false;
    bool hasActivePatternFull = false;
    bool hasSpawnedForEvent = false;
    bool hasActiveSpawnedFull = false;
    bool hasDisabledSpawned = false;
    bool hasActiveRecording = false;
    bool hasPartial = false;
    bool hasDisabled = false;

    for (const cTimer *ti = timers->First(); ti; ti = timers->Next(ti)) {
        bool isDisabledSpawned = ti->HasFlags(tfSpawned) && ti->Local() &&
                                 ti->Event() == event && !ti->HasFlags(tfActive);
        eTimerMatch m = isDisabledSpawned ? tmFull : TimerMatchForEvent(channels, ti, event);
        if (m == tmNone)
            continue;

        matchCount++;
        onlyMatch = ti;

        bool active = ti->HasFlags(tfActive);
        if (ti->HasFlags(tfSpawned)) {
            hasSpawnedForEvent = true;
            if (active && m == tmFull) {
                hasActiveSpawnedFull = true;
                fullTimer = ti;
                fullCount++;
                if (IsTimerRecordingEvent(ti, event))
                    hasActiveRecording = true;
            } else if (!active) {
                hasDisabledSpawned = true;
                hasDisabled = true;
            } else {
                hasPartial = true;
            }
        } else if (ti->IsPatternTimer()) {
            if (active && m == tmFull && event->EndTime() > now) {
                hasActivePatternFull = true;
                if (!fullTimer)
                    fullTimer = ti;
                fullCount++;
            } else if (!active) {
                hasDisabled = true;
            }
        } else {
            if (active && m == tmFull) {
                hasActiveNonPatternFull = true;
                fullTimer = ti;
                fullCount++;
                if (IsTimerRecordingEvent(ti, event))
                    hasActiveRecording = true;
            } else if (!active) {
                hasDisabled = true;
            } else if (m == tmPartial) {
                hasPartial = true;
            }
        }
    }

    info.matchCount = matchCount;
    if (event->EndTime() <= now && !event->IsRunning() && !hasActiveRecording) {
        info.action = etaNone;
        return info;
    }

    bool willRecord = hasActiveNonPatternFull || hasActiveSpawnedFull ||
                      (hasActivePatternFull && !hasSpawnedForEvent);
    if (hasDisabledSpawned)
        willRecord = false;

    info.willRecordFull = willRecord;
    info.isRecording = willRecord && hasActiveRecording;
    info.hasPartial = hasPartial;
    info.hasDisabled = hasDisabled;

    if (willRecord && fullCount == 1 && fullTimer) {
        info.fullTimerId = fullTimer->Id();
        info.fullTimerCheck = TimerCheckLine(fullTimer);
    }

    if (matchCount == 0) {
        info.action = etaRecord;
    } else if (matchCount == 1 && IsSimpleDeletableSingleTimer(channels, onlyMatch, event)) {
        info.action = etaDeleteSingle;
        info.simpleTimerId = onlyMatch->Id();
        info.simpleTimerCheck = TimerCheckLine(onlyMatch);
    } else {
        info.action = etaAmbiguous;
    }
    return info;
}

} // namespace avgweb

#endif // AVGWEB_TIMER_MATCH_H
